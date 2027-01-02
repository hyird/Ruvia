#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>

#include "fields/http_field_kind.h"
#include "fields/http_field_text.h"
#include "fields/http_field_validation.h"
#include "message/http_message_access.h"
#include "message/http_message_framing_fields.h"
#include "message/http_response_framing.h"
#include "multiplexed/http_binary_message.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_date.h"
#include "ruvia/http_field_section_budget.h"
#include "ruvia/http_header.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "websocket/websocket_negotiation.h"

namespace ruvia::detail {

// One synchronous submission. Descriptors borrow the input and this object's
// formatted values until nghttp2_submit_* or nghttp3_conn_submit_* copies them.
// Both backends lowercase copied names (nghttp3_nva_copy in nghttp3); only
// permanently stored lowercase names may bypass that copy.
template <typename nv_type, std::uint8_t never_index_flag, std::uint8_t no_copy_name_flag>
class http_binary_field_section final {
public:
    http_binary_field_section() noexcept = default;
    http_binary_field_section(const http_binary_field_section&) = delete;
    http_binary_field_section& operator=(const http_binary_field_section&) = delete;
    http_binary_field_section(http_binary_field_section&&) = delete;
    http_binary_field_section& operator=(http_binary_field_section&&) = delete;

    [[nodiscard]] std::span<const nv_type> nv() const& noexcept RUVIA_LIFETIMEBOUND {
        return fields_.view();
    }
    std::span<const nv_type> nv() const&& = delete;

    // Only a validated plan reaches native descriptor allocation.
    void prepare_request(const binary_request_plan& plan) {
        const auto& request = plan.request_;
        // The forwarding API carries provenance, not the original per-line
        // N bits. Preserve even an unknown never-indexed value across hops
        // (RFC 7541 §6.2.3, RFC 9204 §7.1.3), including pseudo-fields.
        const bool forwarded = request.field_source_ == http_request_field_source::forwarded;
        const auto fixed_name = static_cast<std::uint8_t>(no_copy_name_flag | (forwarded ? never_index_flag : 0));
        const bool standard_connect = plan.method_ == http_known_method::connect && plan.protocol_.empty();
        const bool expect_continue = request.expectation_ == http_client_request_expectation::continue_;
        const auto length = plan.content_length();
        const auto pseudo_count = standard_connect ? 2U : 3U + static_cast<unsigned>(plan.authority_.has_value()) + static_cast<unsigned>(!plan.protocol_.empty());
        fields_.reserve(pseudo_count + plan.offer_.size() + request.headers_.size() + static_cast<std::size_t>(plan.emit_empty_host_) + static_cast<std::size_t>(expect_continue) + static_cast<std::size_t>(!length.empty()));
        add(":method", request.method_, fixed_name);
        if (!plan.protocol_.empty()) {
            add(":protocol", plan.protocol_, fixed_name);
        }
        if (!standard_connect) {
            add(":scheme", request.scheme_, fixed_name);
        }
        if (plan.authority_) {
            add(":authority", *plan.authority_, fixed_name);
        }
        if (!standard_connect) {
            add(":path", request.target_, fixed_name);
        }
        // RFC 9110 §7.2: a user agent sends Host first among regular
        // fields. Even a locally built request can copy individual lines
        // from a peer; moving Host first must preserve its indexing policy.
        if (plan.generated_host_) {
            add("host", *plan.generated_host_, static_cast<std::uint8_t>(no_copy_name_flag | (plan.host_forwarded_ ? never_index_flag : 0)));
        }
        std::size_t index = 0;
        for (const auto& field : plan.offer_) {
            add_field(field.name(), field.value(), plan.names_.at(index++, field.name()));
        }
        for (const auto& field : request.headers_) {
            const auto& classification = plan.names_.at(index++, field.name());
            if (classification.kind_ == http_field_kind::host && plan.generated_host_) {
                continue;
            }
            add_field(field.name(), plan.wire_value(classification.kind_, field.value()), classification, forwarded || field.forwarded());
        }
        if (expect_continue) {
            add("expect", http_continue_expectation_token, fixed_name);
        }
        if (!length.empty()) {
            add("content-length", length, fixed_name);
        }
    }

    [[nodiscard]] bool prepare_interim_response(const http_interim_response_head& response, std::uint64_t limit) {
        const auto headers = response.headers();
        status_ = http_status_code_token(response.status());
        const auto status = http_status_code_token_view(status_);
        binary_field_section_size section_size(limit);
        if (headers.size() > max_http_header_fields || !section_size.add(":status", status)) {
            return false;
        }
        http_unframed_response_sender_validator validator;
        binary_field_names names;
        for (const auto& field : headers) {
            const auto* classification = validator.validate_interim(field);
            if (!classification || classification->forbidden_in_binary_response() || !section_size.add(field.name(), field.value())) {
                return false;
            }
            names.record(*classification);
        }
        if (!validator.complete(headers)) {
            return false;
        }
        fields_.reserve(headers.size() + 1);
        add(":status", status, no_copy_name_flag);
        add_response_fields(headers, names, validator);
        return true;
    }

    [[nodiscard]] bool prepare_response(const http_response& response, const http_framed_response_head_plan& plan, std::uint64_t limit, std::optional<std::time_t> generated_date) {
        status_ = http_status_code_token(plan.body_plan().response_status());
        const auto status = http_status_code_token_view(status_);
        binary_field_section_size section_size(limit);
        if (!section_size.add(":status", status)) {
            return false;
        }
        // A chunked hint has no binary form. Only the framing plan can emit
        // Content-Length, including when it replaces an application field.
        constexpr auto writer_framed_bits = response_header_content_length | response_header_transfer_encoding;
        const auto& headers = response.headers();
        std::size_t field_count = 0;
        bool forwarded_length = false;
        for (const auto& header : headers) {
            const auto bit = http_response_header_access::known_bit(header);
            if ((bit & writer_framed_bits) != 0) {
                // Canonicalizing the decimal value must not drop the forwarding
                // policy of a retained Content-Length (RFC 9204 §7.1.3).
                if (bit == response_header_content_length) {
                    forwarded_length = header.forwarded();
                }
                continue;
            }
            if (!section_size.add(header.name(), header.value())) {
                return false;
            }
            ++field_count;
        }
        const auto date = prepare_date(generated_date, response_has_known_header(headers, response_header_date));
        if (!date.empty()) {
            if (!section_size.add("date", date)) {
                return false;
            }
            ++field_count;
        }
        std::string_view length;
        if (const auto content_length = plan.content_length()) {
            length = format_decimal(content_length_, *content_length);
            if (!section_size.add("content-length", length)) {
                return false;
            }
            ++field_count;
        }
        if (field_count > max_http_header_fields) {
            return false;
        }

        fields_.reserve(field_count + 1);
        add(":status", status, no_copy_name_flag);
        for (const auto& header : headers) {
            const auto bit = http_response_header_access::known_bit(header);
            if ((bit & writer_framed_bits) != 0) {
                continue;
            }
            const auto& field = bit == 0 ? classify_http_field_name(header.name()) : response_known_header(bit);
            const auto value = bit == response_header_last_modified ? response_last_modified_value(headers, header, date, modified_) : header.value();
            add_field(header.name(), value, field, header.forwarded());
        }
        if (!date.empty()) {
            add("date", date, no_copy_name_flag);
        }
        if (!length.empty()) {
            add_field("content-length", length, response_known_header(response_header_content_length), forwarded_length);
        }
        return true;
    }

    [[nodiscard]] bool prepare_websocket_response(const binary_websocket_response_preparation& preparation, std::uint64_t limit, std::optional<std::time_t> generated_date) {
        const auto subprotocol = preparation.subprotocol();
        const auto extensions = preparation.extensions();
        const auto headers = preparation.response_fields();
        binary_field_section_size section_size(limit);
        if (headers.size() > max_http_header_fields || !section_size.add(":status", "200") || (!subprotocol.empty() && !section_size.add("sec-websocket-protocol", subprotocol)) || (!extensions.empty() && !section_size.add("sec-websocket-extensions", extensions))) {
            return false;
        }
        http_unframed_response_sender_validator validator;
        binary_field_names names;
        for (const auto& field : headers) {
            const auto& classification = validate_websocket_response_header(field, validator);
            if (!section_size.add(field.name(), field.value())) {
                return false;
            }
            names.record(classification);
        }
        if (!validator.complete(headers)) {
            throw std::invalid_argument("invalid WebSocket handshake response headers");
        }
        const auto date = prepare_date(generated_date, validator.has_date());
        const auto field_count = headers.size() + static_cast<std::size_t>(!date.empty()) + static_cast<std::size_t>(!subprotocol.empty()) + static_cast<std::size_t>(!extensions.empty());
        if (field_count > max_http_header_fields || (!date.empty() && !section_size.add("date", date))) {
            return false;
        }

        fields_.reserve(field_count + 1);
        add(":status", "200", no_copy_name_flag);
        if (!date.empty()) {
            add("date", date, no_copy_name_flag);
        }
        if (!subprotocol.empty()) {
            add("sec-websocket-protocol", subprotocol, no_copy_name_flag);
        }
        if (!extensions.empty()) {
            add("sec-websocket-extensions", extensions, no_copy_name_flag);
        }
        add_response_fields(headers, names, validator, date);
        return true;
    }

    // Raw request trailers still need syntax and permission checks (RFC 9110
    // §6.5.1). The response section type already proves both.
    [[nodiscard]] bool prepare_trailers(std::span<const http_header_view> trailers, std::uint64_t limit, bool sent_etag) {
        request_trailer_state section{.has_etag_ = sent_etag};
        return prepare_trailer_fields(trailers, limit, &section);
    }

    [[nodiscard]] bool prepare_trailers(const http_response_trailer_section& trailers, std::uint64_t limit, bool sent_etag) {
        if (sent_etag && trailers.has_etag()) {
            return false;
        }
        return prepare_trailer_fields(trailers.fields(), limit, nullptr);
    }

private:
    [[nodiscard]] std::string_view prepare_date(std::optional<std::time_t> generated_date, bool has_date) & noexcept RUVIA_LIFETIMEBOUND {
        if (has_date || !generated_date) {
            return {};
        }
        date_ = format_http_date(*generated_date);
        return date_ ? std::string_view(date_->data(), date_->size()) : std::string_view{};
    }

    // nghttp2's C interface takes mutable pointers but reads the input only.
    [[nodiscard]] static std::uint8_t* native_bytes(std::string_view text) noexcept {
        return reinterpret_cast<std::uint8_t*>(const_cast<char*>(text.empty() ? "" : text.data()));
    }

    void add(std::string_view name, std::string_view value, std::uint8_t flags) {
        fields_.append(nv_type{
            .name = native_bytes(name),
            .value = native_bytes(value),
            .namelen = name.size(),
            .valuelen = value.size(),
            .flags = flags,
        });
    }

    void add_field(std::string_view name, std::string_view value, const http_field_classification& field, bool forwarded = false) {
        const auto indexing = forwarded || field.never_indexed() ? never_index_flag : std::uint8_t{0};
        if (field.name_.empty()) {
            add(name, value, indexing);
            return;
        }
        add(field.name_, value, static_cast<std::uint8_t>(no_copy_name_flag | indexing));
    }

    void add_response_fields(const http_header_range_view& fields, const binary_field_names& names, const http_unframed_response_sender_validator& validator, std::string_view date = {}) {
        std::size_t index = 0;
        for (const auto& field : fields) {
            add_field(field.name(), validator.wire_value(field, modified_, date), names.at(index++, field.name()), field.forwarded());
        }
    }

    [[nodiscard]] bool prepare_trailer_fields(std::span<const http_header_view> trailers, std::uint64_t limit, request_trailer_state* request) {
        binary_field_section_size section_size(limit);
        for (const auto& field : trailers) {
            if ((request && request->charge(field.name(), field.value()) != http_request_trailer_status::accepted) || !section_size.add(field.name(), field.value())) {
                return false;
            }
        }
        if (request && !request->dictionaries_.valid(trailers)) {
            return false;
        }
        fields_.reserve(trailers.size());
        for (const auto& field : trailers) {
            // Trailer views do not distinguish forwarded and local fields.
            add_field(field.name(), field.value(), classify_http_field_name(field.name()), true);
        }
        return true;
    }

    http_status_code_token_type status_;
    std::array<char, max_decimal_size> content_length_;
    std::optional<http_date_buffer> date_;
    http_date_buffer modified_;
    http_header_descriptor_storage<nv_type> fields_;
};

}  // namespace ruvia::detail
