#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <optional>
#include <span>
#include <string_view>

#include "http_binary_message.h"
#include "http_field_kind.h"
#include "http_field_text.h"
#include "http_field_validation.h"
#include "http_message_access.h"
#include "http_message_framing_fields.h"
#include "http_response_framing.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_date.h"
#include "ruvia/http_field_section_budget.h"
#include "ruvia/http_header.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "websocket_negotiation.h"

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

    // Request validation, including the decoded section budget, is complete.
    void prepare_regular_request(const http_request_head_view& request, std::optional<std::string_view> authority, std::string_view content_length) {
        const bool expect_continue = request.expectation_ == http_client_request_expectation::continue_;
        fields_.reserve(request.headers_.size() + 3U + static_cast<std::size_t>(authority.has_value()) + static_cast<std::size_t>(expect_continue) + static_cast<std::size_t>(!content_length.empty()));
        add(":method", request.method_, no_copy_name_flag);
        add(":scheme", request.scheme_, no_copy_name_flag);
        if (authority.has_value()) {
            add(":authority", *authority, no_copy_name_flag);
        }
        add(":path", request.target_, no_copy_name_flag);
        add_fields(request.headers_);
        if (expect_continue) {
            add("expect", http_continue_expectation_token, no_copy_name_flag);
        }
        if (!content_length.empty()) {
            add("content-length", content_length, no_copy_name_flag);
        }
    }

    void prepare_connect_request(std::string_view authority, std::span<const http_header_view> headers) {
        fields_.reserve(headers.size() + 2);
        add(":method", "CONNECT", no_copy_name_flag);
        add(":authority", authority, no_copy_name_flag);
        add_fields(headers);
    }

    void prepare_extended_connect_request(const http_request_head_view& request, std::string_view authority, std::string_view protocol) {
        fields_.reserve(request.headers_.size() + 5);
        add(":method", "CONNECT", no_copy_name_flag);
        add(":protocol", protocol, no_copy_name_flag);
        add(":scheme", request.scheme_, no_copy_name_flag);
        add(":authority", authority, no_copy_name_flag);
        add(":path", request.target_, no_copy_name_flag);
        add_fields(request.headers_);
    }

    [[nodiscard]] bool prepare_interim_response(const http_interim_response_head& response, std::uint64_t limit) {
        const auto headers = response.headers();
        status_ = http_status_code_token(response.status());
        const auto status = http_status_code_token_view(status_);
        binary_field_section_size section_size(limit);
        if (headers.size() > max_http_header_fields || !section_size.add(":status", status)) {
            return false;
        }
        http_interim_response_sender_validator validator;
        for (const auto& field : headers) {
            if (validator.validate(field.name(), field.value()) != http_interim_response_header_validation_status::ok || is_forbidden_http_binary_response_field(field.name()) || !section_size.add(field.name(), field.value())) {
                return false;
            }
        }
        fields_.reserve(headers.size() + 1);
        add(":status", status, no_copy_name_flag);
        add_fields(headers);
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
        for (const auto& header : headers) {
            if ((http_response_header_access::known_bit(header) & writer_framed_bits) != 0) {
                continue;
            }
            if (!section_size.add(header.name(), header.value())) {
                return false;
            }
            ++field_count;
        }
        const auto date = prepare_date(response_has_known_header(headers, response_header_date) ? std::nullopt : generated_date);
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
            if (bit == 0) {
                add_field(header.name(), header.value());
            } else {
                const auto flags = bit == response_header_set_cookie ? static_cast<std::uint8_t>(no_copy_name_flag | never_index_flag) : no_copy_name_flag;
                add(response_known_header_lowercase_name(bit), header.value(), flags);
            }
        }
        if (!date.empty()) {
            add("date", date, no_copy_name_flag);
        }
        if (!length.empty()) {
            add("content-length", length, no_copy_name_flag);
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
        for (const auto& field : headers) {
            validate_websocket_response_header(field);
            if (!section_size.add(field.name(), field.value())) {
                return false;
            }
            if (generated_date && http_ascii_equals_ignore_case(field.name(), "date")) {
                generated_date.reset();
            }
        }
        const auto date = prepare_date(generated_date);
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
        add_fields(headers);
        return true;
    }

    // Raw request trailers still need syntax and permission checks (RFC 9110
    // §6.5.1). The response section type already proves both.
    [[nodiscard]] bool prepare_trailers(std::span<const http_header_view> trailers, std::uint64_t limit) {
        auto budget = http_trailer_section_budget();
        return prepare_trailer_fields(trailers, limit, [&budget](const http_header_view& field) noexcept {
            return charge_http_request_trailer_field(budget, field.name(), field.value()) == http_request_trailer_status::accepted;
        });
    }

    [[nodiscard]] bool prepare_trailers(const http_response_trailer_section& trailers, std::uint64_t limit) {
        return prepare_trailer_fields(trailers.fields(), limit, [](const http_header_view&) noexcept {
            return true;
        });
    }

private:
    [[nodiscard]] std::string_view prepare_date(std::optional<std::time_t> generated_date) & noexcept RUVIA_LIFETIMEBOUND {
        if (!generated_date) {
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

    void add_field(std::string_view name, std::string_view value) {
        add(name, value, http_field_never_indexed(name) ? never_index_flag : 0);
    }

    void add_fields(std::span<const http_header_view> fields) {
        for (const auto& field : fields) {
            add_field(field.name(), field.value());
        }
    }

    template <typename validator_type>
    [[nodiscard]] bool prepare_trailer_fields(std::span<const http_header_view> trailers, std::uint64_t limit, const validator_type& valid) {
        binary_field_section_size section_size(limit);
        for (const auto& field : trailers) {
            if (!valid(field) || !section_size.add(field.name(), field.value())) {
                return false;
            }
        }
        fields_.reserve(trailers.size());
        add_fields(trailers);
        return true;
    }

    http_status_code_token_type status_;
    std::array<char, max_decimal_size> content_length_;
    std::optional<std::array<char, http_imf_fixdate_size>> date_;
    http_header_descriptor_storage<nv_type> fields_;
};

}  // namespace ruvia::detail
