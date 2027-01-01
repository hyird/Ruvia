#include "ruvia/http1_server_response.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "fields/http_capsule_fields.h"
#include "fields/http_date_parts.h"
#include "fields/http_field_kind.h"
#include "fields/http_field_text.h"
#include "fields/http_field_validation.h"
#include "http1/http1_upgrade.h"
#include "message/http_connection_fields.h"
#include "message/http_message_access.h"
#include "message/http_response_framing.h"
#include "message/http_wire_writer.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http1_chunked_body.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http_content_length.h"
#include "ruvia/http_field_section_budget.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "ruvia/http_status.h"

namespace ruvia::detail {

namespace {

inline constexpr std::string_view chunked_transfer_encoding_header = "Transfer-Encoding: chunked\r\n";

inline constexpr std::string_view content_length_name = "Content-Length";

// RFC 9112 §6.3: neither a 101 nor a successful CONNECT carries HTTP
// content. Recheck at emission because the response remains mutable.
[[nodiscard]] bool valid_http1_handoff_body(const http_response& response) noexcept {
    return !response.has_body() && !response_has_known_header(response, response_header_content_length | response_header_transfer_encoding | response_header_trailer);
}

// RFC 9110 §7.8: a 101 selects an ordered stack. Compare protocols rather
// than field lines, so regrouping, OWS and protocol-name case do not matter.
struct emitted_upgrade final {
    http_upgrade_protocols protocols_;
    http1_upgrade_kinds selection_;
    // A match must exhaust the prepared list. Disengaged means no
    // negotiated stack or a mismatch, not a successful empty remainder.
    std::optional<std::string_view> remaining_;

    [[nodiscard]] bool accept(std::string_view value) noexcept {
        return protocols_.parse_field(value, http_field_list_role::sender, [this](const http_upgrade_protocol& protocol) noexcept {
            selection_.observe(protocol);
            if (remaining_) {
                const auto comma = remaining_->find(',');
                http_upgrade_protocol expected;
                if (!http_parse_upgrade_protocol(http_trim_ows(remaining_->substr(0, comma)), expected) || !http_upgrade_protocol_equals(protocol, expected)) {
                    remaining_.reset();
                } else {
                    remaining_->remove_prefix(comma == std::string_view::npos ? remaining_->size() : comma + 1);
                }
            }
            return true;
        }) == http_field_list_parse_status::ok;
    }
};

// Every field line was validated when it was inserted into the response
// (name, value, per-field grammar, forbidden fields, singletons). Only the
// rules that span several lines or depend on this head's framing remain.
[[nodiscard]] bool is_valid_http1_emitted_response_header(std::uint32_t known_bit, std::string_view value, bool trailer_header_allowed, http_connection_options& connection_options, emitted_upgrade& upgrade) noexcept {
    switch (known_bit) {
        case response_header_trailer:
            return trailer_header_allowed || http_trim_ows(value).empty();
        case response_header_connection:
            return connection_options.parse_field(value, http_connection_field_role::sender) == http_field_list_parse_status::ok;
        case response_header_upgrade:
            return upgrade.accept(value);
        default:
            return true;
    }
}

void emit_response_head(const http_response_headers& headers, http_raw_wire_sink& sink_value, http_status_code response_status, std::string_view reason_phrase, std::string_view date_header, std::string_view persistence_option, bool emit_chunked_transfer_encoding, std::string_view content_length_value) noexcept {
    emit_http1_status_line(sink_value, response_status, reason_phrase);

    for (const auto& header : headers) {
        const auto known_bit = http_response_header_access::known_bit(header);
        // HTTP/1 framing belongs exclusively to http1_response_head_plan: the
        // handler's Content-Length and Transfer-Encoding (only ever the
        // replaceable chunked hint) yield to the plan's own framing fields.
        if (known_bit == response_header_transfer_encoding || known_bit == response_header_content_length) {
            continue;
        }
        auto value = header.value();
        if (known_bit == response_header_last_modified) {
            const auto generated = date_header.empty() ? std::string_view{} : date_header.substr(std::string_view("Date: ").size(), http_imf_fixdate_size);
            value = response_last_modified_value(headers, header, generated);
        }
        emit_http1_field_line(sink_value, header.name(), value);
    }

    const auto known_bits = http_response_header_state_access::known_bits(headers);
    if ((known_bits & response_header_date) == 0 && !date_header.empty()) {
        sink_value.append(date_header);
    }
    if (!persistence_option.empty()) {
        emit_http1_field_line(sink_value, http_connection_field_name, persistence_option);
    }
    if (emit_chunked_transfer_encoding) {
        sink_value.append(chunked_transfer_encoding_header);
    }
    if (!content_length_value.empty()) {
        sink_value.append(content_length_name);
        sink_value.append(std::string_view(": "));
        sink_value.append(content_length_value);
        sink_value.append(std::string_view("\r\n"));
    }
    sink_value.append(std::string_view("\r\n"));
}

template <typename sink_type>
void emit_response_trailer_fields(sink_type& sink, std::span<const http_header_view> fields) {
    for (const auto& field : fields) {
        emit_http1_field_line(sink, field.name(), field.value());
    }
}

// Consume aliased names, values and descriptors into caller-owned scratch
// before mutating output can reallocate them.
[[nodiscard]] std::string_view serialize_trailers_to_scratch(std::array<char, max_http_header_bytes>& scratch, std::span<const http_header_view> fields, std::size_t bytes) noexcept {
    http_raw_wire_sink sink(scratch.data());
    emit_response_trailer_fields(sink, fields);
    check_http_wire_end(sink.position(), scratch.data() + bytes);
    return {scratch.data(), bytes};
}

}  // namespace

}  // namespace ruvia::detail

namespace ruvia {

tl::expected<void, http_response_head_error> append_http1_response_head(const http_response& response, http_response_head_buffer& head, const http1_response_head_plan& plan, std::optional<std::time_t> generated_date) {
    const auto body_plan = plan.body_plan();
    const auto& framing = plan.framing();
    const bool buffered = plan.content_source() == http1_response_content_source::buffered;
    if (body_plan.response_status() != response.status() || (buffered && framing.content_length() != body_plan.buffered_representation_length(response))) {
        return tl::unexpected(http_response_head_error::response_plan_mismatch);
    }
    // Directly assembled plans must honor the same CONNECT boundary as
    // commit_http1_response: either switch at the empty line or close after
    // the rejection, never resume HTTP (RFC 9112 §6.3, RFC 9931 §8).
    const bool reuse = plan.connection_plan_.close_policy() == http1_close_policy::allow_reuse;
    if (!plan.connection_plan_.matches_request_method(body_plan.request_method()) || (reuse && body_plan.request_method() == http_known_method::connect)) {
        return tl::unexpected(http_response_head_error::response_plan_mismatch);
    }
    const auto framed = buffered ? detail::plan_framed_buffered_response_fields(body_plan, framing.content_length(), response) : detail::plan_framed_streaming_response_fields(body_plan, response);
    if (!framed) {
        return tl::unexpected(framed.error());
    }
    if (!buffered && !body_plan.body_suppressed()) {
        // An ordinary response without a delimiter ends at EOF, not at its
        // head (RFC 9112 §6.3). An empty stream still needs a framing plan.
        if (framing.kind() == http1_framing_kind::no_content || (framing.kind() == http1_framing_kind::known_length && framed->streaming_content_length() != framing.content_length())) {
            return tl::unexpected(http_response_head_error::response_plan_mismatch);
        }
    }
    // The writer can generate chunk framing but no additional transfer
    // codings. Never silently drop a coding from a supplied stream plan.
    if (!framing.transfer_codings().empty() || !detail::response_transfer_encoding_replaceable(response)) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    const auto response_status = body_plan.response_status();
    const bool emit_chunked_transfer_encoding = framing.kind() == http1_framing_kind::chunked && body_plan.transfer_encoding_allowed() && !body_plan.body_suppressed();
    if (emit_chunked_transfer_encoding && plan.protocol_version() == http_protocol_version::http10) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    // HTTP/1 alone can frame a stream with chunked coding or connection close.
    // Those delimiters replace Content-Length except suppressed HEAD metadata.
    const bool close_delimited = framing.kind() == http1_framing_kind::close_delimited && !body_plan.body_suppressed();
    const auto content_length = emit_chunked_transfer_encoding || close_delimited ? std::nullopt : framed->content_length();
    if (!detail::has_required_response_fields(response, content_length, body_plan.request_method())) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    const auto known_bits = detail::response_known_header_bits(response);

    const auto reason_phrase = http_reason_phrase(response_status);
    std::array<char, detail::http_date_header_line_size> date_storage{};
    const auto date_header = (known_bits & detail::response_header_date) == 0 ? detail::format_http_date_header_line(date_storage, generated_date) : std::string_view{};
    // Reuse the formatted token for exact measurement and emission instead of
    // separately dividing the length to count its digits.
    // Buffered HEAD metadata retains the selected representation length.
    // A status-level no-content policy that still owns framing (205) is
    // canonicalized to zero for both buffered and streaming heads.
    std::array<char, max_decimal_size> content_length_buffer;
    const auto content_length_value = content_length.has_value() ? format_decimal(content_length_buffer, *content_length) : std::string_view{};

    // Measure the exact emitted head before touching reusable output storage.
    // This both bounds the unchecked raw stack sink and enforces the shared
    // field-section rule used by request parsing.
    http_field_section_budget head_budget;
    if (!head_budget.add(detail::http1_status_line_size(reason_phrase))) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    detail::http_connection_options connection_options;
    detail::emitted_upgrade upgrade;
    const bool check_control_headers = (known_bits & (detail::response_header_trailer | detail::response_header_connection | detail::response_header_upgrade)) != 0;
    for (const auto& header : response.headers()) {
        const auto known_bit = detail::http_response_header_access::known_bit(header);
        if (known_bit == detail::response_header_transfer_encoding || known_bit == detail::response_header_content_length) {
            continue;
        }
        if (check_control_headers && !detail::is_valid_http1_emitted_response_header(known_bit, header.value(), emit_chunked_transfer_encoding, connection_options, upgrade)) {
            return tl::unexpected(http_response_head_error::invalid_message);
        }
        if (!head_budget.add_field(header.name(), header.value())) {
            return tl::unexpected(http_response_head_error::invalid_message);
        }
    }
    // This API also accepts directly planned heads and responses whose
    // control fields changed after preparation (RFC 9110 §§7.6.1, 7.8).
    if (!detail::http_response_upgrade_pair_valid(connection_options, upgrade.protocols_) || !connection_options.covers_persistence_fields(known_bits)) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    if (response_status == http_status::upgrade_required && !upgrade.protocols_.has_protocol()) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    // RFC 9112 §9.6: a sender of close must initiate shutdown after
    // this response. A tunnel handoff cannot make that promise.
    const bool tunnel = body_plan.content_semantics() == http_response_content_semantics::connect_tunnel;
    if (tunnel && (connection_options.close() || !detail::valid_http1_handoff_body(response))) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    // RFC 9112 §§9.3, 9.6: EOF framing and an explicit close both end
    // persistence.
    if (reuse && (close_delimited || connection_options.close())) {
        return tl::unexpected(http_response_head_error::response_plan_mismatch);
    }
    // Direct plans and heads edited after commit must still signal the
    // planned lifetime to the peer (RFC 9112 §§9.3, 9.6). A handoff ends
    // HTTP reuse without closing the transport.
    std::string_view persistence_option;
    if (response_status.is_final() && !tunnel) {
        if (!reuse && !connection_options.close()) {
            persistence_option = "close";
        } else if (reuse && plan.protocol_version() == http_protocol_version::http10 && !connection_options.keep_alive()) {
            persistence_option = detail::http_connection_keep_alive_option;
        }
    }
    if (!persistence_option.empty() && !head_budget.add_field(detail::http_connection_field_name, persistence_option)) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    if (!date_header.empty() && !detail::charge_http1_wire_field(head_budget, date_header.size())) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    if (emit_chunked_transfer_encoding && !detail::charge_http1_wire_field(head_budget, detail::chunked_transfer_encoding_header.size())) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    if (!content_length_value.empty()) {
        if (!head_budget.add_field(detail::content_length_name.size(), content_length_value.size())) {
            return tl::unexpected(http_response_head_error::invalid_message);
        }
    }
    if (!head_budget.add(2)) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }

    head.append_generated(head_budget.bytes(), [&](char* cursor_value) noexcept {
        detail::http_raw_wire_sink sink_value(cursor_value);
        detail::emit_response_head(response.headers(), sink_value, response_status, reason_phrase, date_header, persistence_option, emit_chunked_transfer_encoding, content_length_value);
        detail::check_http_wire_end(sink_value.position(), cursor_value + head_budget.bytes());
    });
    return {};
}

tl::expected<void, http_response_head_error> append_http1_response_head(const http1_upgrade_response_head& response, http_response_head_buffer& head, std::optional<std::time_t> generated_date) {
    const auto& headers = response.headers();
    const auto known_bits = detail::http_response_header_state_access::known_bits(headers);
    if ((known_bits & (detail::response_header_content_length | detail::response_header_transfer_encoding)) != 0) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    const auto reason_phrase = http_reason_phrase(http_status::switching_protocols);
    std::array<char, detail::http_date_header_line_size> date_storage{};
    const auto date_header = (known_bits & detail::response_header_date) == 0 ? detail::format_http_date_header_line(date_storage, generated_date) : std::string_view{};

    http_field_section_budget head_budget;
    if (!head_budget.add(detail::http1_status_line_size(reason_phrase))) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    detail::http_connection_options connection_options;
    detail::emitted_upgrade upgrade;
    for (const auto& header : headers) {
        const auto known_bit = detail::http_response_header_access::known_bit(header);
        if (!detail::is_valid_http1_emitted_response_header(known_bit, header.value(), false, connection_options, upgrade)) {
            return tl::unexpected(http_response_head_error::invalid_message);
        }
        if (!head_budget.add_field(header.name(), header.value())) {
            return tl::unexpected(http_response_head_error::invalid_message);
        }
    }
    if (connection_options.close() || !connection_options.upgrade() || !upgrade.protocols_.has_protocol() || !detail::http_response_upgrade_pair_valid(connection_options, upgrade.protocols_) || !connection_options.covers_persistence_fields(known_bits)) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    if (!upgrade.selection_.masque_.empty() && !detail::valid_http1_masque_switch_fields(headers, upgrade.selection_.masque_, http_field_list_role::sender)) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    if (!date_header.empty() && !detail::charge_http1_wire_field(head_budget, date_header.size())) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    if (!head_budget.add(2)) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }

    head.append_generated(head_budget.bytes(), [&](char* cursor_value) noexcept {
        detail::http_raw_wire_sink sink_value(cursor_value);
        detail::emit_response_head(headers, sink_value, http_status::switching_protocols, reason_phrase, date_header, {}, false, {});
        detail::check_http_wire_end(sink_value.position(), cursor_value + head_budget.bytes());
    });
    return {};
}

void append_http1_response_trailers(std::string& output, const http_response_trailer_section& trailers) {
    const auto fields = trailers.fields();
    if (fields.empty()) {
        return;
    }
    const auto bytes = trailers.http1_field_bytes_;
    if (bytes > output.max_size() - output.size()) {
        throw std::length_error("HTTP response trailers are too large");
    }
    if (detail::http_wire_inputs_overlap(output, fields)) {
        std::array<char, max_http_header_bytes> scratch;
        output.append(detail::serialize_trailers_to_scratch(scratch, fields, bytes));
        return;
    }
    if (output.empty()) {
        output.reserve(bytes);
    } else {
        detail::reserve_geometric(output, output.size() + bytes);
    }
    detail::http_string_wire_sink sink(output);
    detail::emit_response_trailer_fields(sink, fields);
}

void append_http1_chunk(std::string& output, std::string_view payload) {
    if (payload.empty()) {
        return;
    }
    const auto payload_size = payload.size();
    const http1_chunk_header header(payload_size);
    const auto prefix = header.view();
    const auto overhead = prefix.size() + http1_chunk_data_terminator.size();
    const auto start = output.size();
    if (payload_size > output.max_size() - overhead || overhead + payload_size > output.max_size() - start) {
        throw std::length_error("HTTP/1 chunk exceeds string capacity");
    }
    const detail::http_append_text_source source(payload, output);
    detail::reserve_geometric(output, start + overhead + payload_size);
    output.append(prefix);
    source.append(output);
    output.append(http1_chunk_data_terminator);
}

void append_http1_chunk(std::string& output, byte_view payload) {
    append_http1_chunk(output, as_chars(payload));
}

void append_http1_final_chunk(std::string& output, const http_response_trailer_section& trailers) {
    const auto fields = trailers.fields();
    if (fields.empty()) {
        constexpr std::string_view empty_final_chunk = "0\r\n\r\n";
        if (empty_final_chunk.size() > output.max_size() - output.size()) {
            throw std::length_error("HTTP/1 final chunk exceeds string capacity");
        }
        detail::reserve_geometric(output, output.size() + empty_final_chunk.size());
        output.append(empty_final_chunk);
        return;
    }
    const auto trailer_field_bytes = trailers.http1_field_bytes_;
    const auto total_bytes = http1_last_chunk_prefix.size() + trailer_field_bytes + http1_trailer_section_terminator.size();
    if (total_bytes > output.max_size() - output.size()) {
        throw std::length_error("HTTP/1 final chunk exceeds string capacity");
    }
    if (detail::http_wire_inputs_overlap(output, fields)) {
        std::array<char, max_http_header_bytes> scratch;
        const auto serialized = detail::serialize_trailers_to_scratch(scratch, fields, trailer_field_bytes);
        detail::reserve_geometric(output, output.size() + total_bytes);
        output.append(http1_last_chunk_prefix);
        output.append(serialized);
        output.append(http1_trailer_section_terminator);
        return;
    }
    detail::reserve_geometric(output, output.size() + total_bytes);
    output.append(http1_last_chunk_prefix);
    detail::http_string_wire_sink sink(output);
    detail::emit_response_trailer_fields(sink, fields);
    output.append(http1_trailer_section_terminator);
}

namespace {

// Lists one generated option; an application Connection line is extended
// rather than replaced, so its own options survive.
void add_http1_connection_option(http_response& response, std::string_view option, bool field_present) {
    if (field_present) {
        response.header(detail::http_connection_field_name, option, http_response_header_mode::append);
    } else {
        response.header(detail::http_connection_field_name, option);
    }
}

// Visits each protocol the Upgrade fields of `request` offer, in field order,
// until `visitor` returns false. Malformed members end the visit.
template <typename visitor_type>
void visit_offered_upgrade_protocols(const http_request& request, visitor_type&& visitor) noexcept {
    const auto headers = request.headers();
    bool visiting = true;
    for (std::size_t index = 0; visiting && index < headers.size(); ++index) {
        if (detail::http_request_access::header_kind(request, index) != detail::http_field_kind::upgrade) {
            continue;
        }
        (void)http_upgrade_protocols{}.parse_field(headers[index].value(), http_field_list_role::recipient, [&visiting, &visitor](const http_upgrade_protocol& protocol) noexcept {
            visiting = visitor(protocol);
            return visiting;
        });
    }
}

[[nodiscard]] bool request_offers_upgrade_protocol(const http_request& request, const http_upgrade_protocol& selected) noexcept {
    detail::http_upgrade_protocol_matcher matcher(selected, detail::http_upgrade_match_mode::any_member);
    const auto headers = request.headers();
    for (std::size_t index = 0; index < headers.size(); ++index) {
        if (detail::http_request_access::header_kind(request, index) != detail::http_field_kind::upgrade) {
            continue;
        }
        if (matcher.observe(headers[index].value(), http_field_list_role::recipient) != http_field_list_parse_status::ok) {
            break;
        }
        if (matcher.matched()) {
            return true;
        }
    }
    return false;
}

}  // namespace

void mark_http1_connection_close(http_response& response, http1_connection_close_field_policy field_policy) {
    const std::string_view base = field_policy == http1_connection_close_field_policy::preserve_upgrade ? "close, Upgrade" : "close";
    if (!detail::response_has_known_header(response, detail::response_header_connection | detail::response_header_keep_alive)) {
        response.header("Connection", base);
        return;
    }
    detail::http_field_list_text options;
    for (const auto& header : response.headers()) {
        if (detail::http_response_header_access::known_bit(header) != detail::response_header_connection) {
            continue;
        }
        detail::http_visit_comma_separated_quoted(header.value(), [&options, base](std::string_view option) {
            if (!http_ascii_equals_ignore_case(option, "close") && !http_ascii_equals_ignore_case(option, "keep-alive") && !http_ascii_equals_ignore_case(option, "Upgrade")) {
                if (options.empty()) {
                    options.append_member(base);
                }
                options.append_member(option);
            }
            return true;
        });
    }
    response.header("Connection", options.empty() ? base : options.view());
    if (detail::response_has_known_header(response, detail::response_header_keep_alive)) {
        response.remove_header("Keep-Alive");
    }
}

namespace {

[[nodiscard]] tl::expected<http1_request_connection_plan, http_response_head_error> commit_http1_response(http_response& response, http1_request_connection_plan plan, http_known_method method, std::optional<std::uint64_t> content_length) {
    // RFC 9112 §6.3: a 2xx CONNECT switches to tunnel bytes at the end of
    // the head. Only prepare_http1_connect_response_head handles that handoff.
    if (!response.status().is_final() || (plan.tunnel_request() && response.status().is_successful())) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    if (!detail::has_required_response_fields(response, content_length, method)) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    const auto http1_control_result = detail::http1_final_response_control_plan(response);
    if (!http1_control_result) {
        return tl::unexpected(http1_control_result.error());
    }
    const auto response_options = http1_control_result->connection_options();
    const auto upgrade_protocols = http1_control_result->upgrade_protocols();
    const bool preserve_upgrade = upgrade_protocols.has_field();
    // A failed CONNECT never becomes a tunnel. RFC 9931 section 8 requires
    // closing instead of interpreting optimistic tunnel data as more requests.
    if (response_options.close() || plan.tunnel_request()) {
        plan = plan.require_close();
    }
    if (plan.close_policy() == http1_close_policy::close_after_response) {
        mark_http1_connection_close(response, preserve_upgrade ? http1_connection_close_field_policy::preserve_upgrade : http1_connection_close_field_policy::close_only);
    } else {
        const bool generate_upgrade_option = preserve_upgrade && !response_options.upgrade();
        if (generate_upgrade_option) {
            add_http1_connection_option(response, detail::http_connection_upgrade_option, response_options.has_field());
        }
        if (!response_options.keep_alive() && (plan.protocol_version() == http_protocol_version::http10 || detail::response_has_known_header(response, detail::response_header_keep_alive))) {
            add_http1_connection_option(response, detail::http_connection_keep_alive_option, response_options.has_field() || generate_upgrade_option);
        }
    }
    return plan;
}

// The length a body-carrying stream declares for itself: a valid
// Content-Length without a Transfer-Encoding, which overrides it (RFC 9112
// §6.3). Body-suppressed and no-content responses keep their planned framing.
[[nodiscard]] http1_message_framing stream_framing(const http_response& response, const http1_response_stream_plan& plan) noexcept {
    constexpr auto framing_fields = detail::response_header_content_length | detail::response_header_transfer_encoding;
    if ((detail::response_known_header_bits(response) & framing_fields) == detail::response_header_content_length && !plan_http_response_body(plan.request_method(), response.status()).body_suppressed()) {
        const auto value = detail::http_response_header_state_access::known_header_value(response.headers(), detail::response_header_content_length);
        if (const auto length = parse_http_content_length(value)) {
            return http1_message_framing::known_length(*length);
        }
    }
    return plan.framing() == http1_framing_kind::chunked ? http1_message_framing::chunked() : http1_message_framing::close_delimited();
}

}  // namespace

tl::expected<http1_request_connection_plan, http_response_head_error> commit_http1_final_response(http_response& response, http1_request_connection_plan plan) {
    // A buffered 206 without a body has a known length of zero, not a
    // pending stream. Check it before changing Connection (RFC 9110 §15.3.7).
    const auto length = response.status() == http_status::partial_content ? std::optional{response.body_size()} : std::nullopt;
    return commit_http1_response(response, plan, plan.request_method(), length);
}

http1_response_stream_plan plan_http1_response_stream(const http_request& request, http1_request_connection_plan connection_plan, http1_close_policy close_policy, http1_request_body_consumption consumption) noexcept {
    const auto version = request.protocol_version();
    const auto framing = version == http_protocol_version::http11 ? http1_framing_kind::chunked : http1_framing_kind::close_delimited;
    connection_plan = apply_request_body_consumption(connection_plan, consumption);
    if (connection_plan.close_policy() == http1_close_policy::allow_reuse) {
        // A separately supplied plan might not reflect this request's Connection lines.
        detail::http_connection_options options;
        const bool valid = detail::http_request_access::visit_known_headers(request, detail::http_field_kind::connection, [&options](std::string_view value) noexcept {
            return options.parse_field(value, detail::http_connection_field_role::request_recipient) == http_field_list_parse_status::ok;
        });
        if (!valid || plan_http1_request_connection(version, {.close_ = options.close(), .keep_alive_ = options.keep_alive()}).close_policy() == http1_close_policy::close_after_response) {
            connection_plan = connection_plan.require_close();
        }
    }
    const auto method = request.known_method();
    return http1_response_stream_plan(framing, connection_plan.bind_request_method(method), close_policy, method);
}

tl::expected<prepared_http1_response_stream, http_response_head_error> prepare_http1_response_stream_head(http_response response, const http1_response_stream_plan& plan, http_response_trailer_intent trailer_intent) {
    // The request selects the default delimiter, while a separately supplied
    // connection plan controls persistence. Check their versions before a
    // declared length can mask a mismatch (RFC 9112 §§6.1, 9.3).
    auto planned_connection = plan.request_connection_plan();
    const auto request_version = plan.framing() == http1_framing_kind::chunked ? http_protocol_version::http11 : http_protocol_version::http10;
    if (planned_connection.protocol_version() != request_version) {
        return tl::unexpected(http_response_head_error::response_plan_mismatch);
    }
    const auto framing = stream_framing(response, plan);
    const auto commit_plan = plan_http_response_stream_commit(framing.kind(), plan.request_method(), response.status(), trailer_intent);
    const auto body_plan = commit_plan.body_plan();
    if (!commit_plan.trailer_intent_allowed()) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    // HTTP/1.0 cannot delimit an open-ended response stream without closing the
    // connection, but a declared length or a response whose method/status forbids
    // payload is already self-delimited. Make this decision at head commit, when
    // the response is finally known, instead of pessimistically baking close into
    // the pre-commit plan.
    if (!planned_connection.matches_request_method(body_plan.request_method())) {
        return tl::unexpected(http_response_head_error::response_plan_mismatch);
    }
    if (plan.close_policy() == http1_close_policy::close_after_response || (framing.kind() == http1_framing_kind::close_delimited && !body_plan.body_suppressed())) {
        planned_connection = planned_connection.require_close();
    }
    const auto length = framing.kind() == http1_framing_kind::known_length ? std::optional{framing.content_length()} : std::nullopt;
    const auto committed = commit_http1_response(response, planned_connection, plan.request_method(), length);
    if (!committed) {
        return tl::unexpected(committed.error());
    }
    detail::normalize_stream_response_headers(response, commit_plan);
    return prepared_http1_response_stream(std::move(response), commit_plan, plan_http1_response_stream_head(body_plan, *committed, framing), *committed);
}

bool http1_request_offers_upgrade(const http_request& request) noexcept {
    if (request.protocol_version() != http_protocol_version::http11 || request.known_method() == http_known_method::connect) {
        return false;
    }
    detail::http_connection_options connection_options;
    http_upgrade_protocols upgrade_protocols;
    const auto headers = request.headers();
    for (std::size_t index = 0; index < headers.size(); ++index) {
        const auto kind = detail::http_request_access::header_kind(request, index);
        if (kind == detail::http_field_kind::connection) {
            if (connection_options.parse_field(headers[index].value(), detail::http_connection_field_role::request_recipient) != http_field_list_parse_status::ok) {
                return false;
            }
        } else if (kind == detail::http_field_kind::upgrade) {
            if (upgrade_protocols.parse_field(headers[index].value(), http_field_list_role::recipient) != http_field_list_parse_status::ok) {
                return false;
            }
        }
    }
    return connection_options.upgrade() && upgrade_protocols.has_protocol();
}

tl::expected<http1_upgrade_response_head, http_response_head_error> prepare_http1_upgrade_response_head(const http_response& response, const http_request& request) {
    if (!http1_request_offers_upgrade(request)) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    // A 101 ends at the head (RFC 9112 §6.3). Reject a trailer declaration
    // before adding Upgrade fields or changing the response status.
    if (!detail::valid_http1_handoff_body(response) || !detail::valid_http_response_metadata(response.headers())) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    const auto http1_control_result = detail::http1_final_response_control_plan(response);
    if (!http1_control_result) {
        return tl::unexpected(http1_control_result.error());
    }
    const auto& http1_control = *http1_control_result;
    // RFC 9110 §§7.8 and 15.2.2: a 101 Switching Protocols response cannot
    // simultaneously close the connection.
    if (http1_control.connection_options().close() || (detail::response_has_known_header(response, detail::response_header_keep_alive) && !http1_control.connection_options().keep_alive())) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    // RFC 9110 §7.8: the server switches only to protocols the client offered.
    std::string selected_protocols;
    detail::http1_upgrade_kinds selection;
    const bool needs_upgrade_header = !http1_control.upgrade_protocols().has_field();
    if (!needs_upgrade_header) {
        http_field_section_budget budget;
        for (const auto& header : response.headers()) {
            if (detail::http_response_header_access::known_bit(header) != detail::response_header_upgrade) {
                continue;
            }
            const auto offered = [&request, &selection](const http_upgrade_protocol& selected) noexcept {
                selection.observe(selected);
                return request_offers_upgrade_protocol(request, selected);
            };
            if (!budget.add_field(header.name(), header.value()) || http_upgrade_protocols{}.parse_field(header.value(), http_field_list_role::sender, offered) != http_field_list_parse_status::ok) {
                return tl::unexpected(http_response_head_error::invalid_message);
            }
            if (!selected_protocols.empty()) {
                selected_protocols.push_back(',');
            }
            selected_protocols.append(header.value());
        }
    } else {
        std::string_view offered_protocol;
        visit_offered_upgrade_protocols(request, [&offered_protocol, &selection](const http_upgrade_protocol& protocol) noexcept {
            selection.observe(protocol);
            const auto end = protocol.version_.empty() ? protocol.name_.data() + protocol.name_.size() : protocol.version_.data() + protocol.version_.size();
            offered_protocol = std::string_view(protocol.name_.data(), static_cast<std::size_t>(end - protocol.name_.data()));
            return false;
        });
        selected_protocols = offered_protocol;
    }
    const auto masque_protocol = selection.masque_;
    if (!masque_protocol.empty() && !detail::valid_http1_masque_request(request, masque_protocol)) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    detail::http1_upgrade_request_fields upgrade_fields;
    if (selection.custom_) {
        upgrade_fields = {detail::indicates_capsules(request.headers()), detail::has_capsule_content_fields(request.headers())};
        if (!selection.valid_capsule_switch(upgrade_fields, response.headers())) {
            return tl::unexpected(http_response_head_error::invalid_message);
        }
    }
    const bool needs_connection_upgrade = !http1_control.connection_options().upgrade();
    const bool needs_capsule = !masque_protocol.empty() && !response.header("Capsule-Protocol");
    auto staged = response.headers().clone(static_cast<std::size_t>(needs_upgrade_header) + static_cast<std::size_t>(needs_connection_upgrade) + static_cast<std::size_t>(needs_capsule));
    if (needs_upgrade_header) {
        staged.header("Upgrade", selected_protocols);
    }
    if (needs_connection_upgrade) {
        if (http1_control.connection_options().has_field()) {
            staged.header(detail::http_connection_field_name, detail::http_connection_upgrade_option, http_response_header_mode::append);
        } else {
            staged.header(detail::http_connection_field_name, detail::http_connection_upgrade_option);
        }
    }
    if (needs_capsule) {
        staged.header("Capsule-Protocol", "?1");
    }
    if (!masque_protocol.empty() && !detail::valid_http1_masque_switch_fields(staged, masque_protocol, http_field_list_role::sender)) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    return http1_upgrade_response_head(std::move(staged));
}

namespace {

constexpr std::string_view crlf = "\r\n";

struct http1_interim_header_facts final {
    [[nodiscard]] http1_interim_connection_disposition disposition() const noexcept {
        return connection_options_.close() ? http1_interim_connection_disposition::close_after_interim_response : http1_interim_connection_disposition::unchanged;
    }

    std::string_view reason_phrase_;
    http_field_section_budget section_;
    detail::http_unframed_response_sender_validator validator_;
    detail::http_connection_options connection_options_;
    http_upgrade_protocols upgrade_protocols_;
};

[[nodiscard]] bool analyze_http1_fields(const http_interim_response_head& response, http1_interim_header_facts& facts) {
    facts.reason_phrase_ = http_reason_phrase(response.status());
    if (!facts.section_.add(detail::http1_status_line_size(facts.reason_phrase_) + crlf.size())) {
        return false;
    }
    std::uint32_t known_bits = 0;
    for (const auto& header : response.headers()) {
        const auto name = header.name();
        const auto value = header.value();
        const auto field = facts.validator_.validate_interim(header);
        if (!field || detail::parse_http_response_control_field(field->kind_, value, facts.connection_options_, facts.upgrade_protocols_) != detail::http_response_control_field_status::ok) {
            return false;
        }
        known_bits |= field->response_bit_;
        if (!facts.section_.add_field(name, value)) {
            return false;
        }
    }
    return facts.connection_options_.covers_persistence_fields(known_bits) && detail::http_response_upgrade_pair_valid(facts.connection_options_, facts.upgrade_protocols_) && facts.validator_.complete(response.headers());
}

[[nodiscard]] char* write_interim_response_head(char* output, const http_interim_response_head& response, const http1_interim_header_facts& facts) noexcept {
    detail::http_raw_wire_sink sink(output);
    detail::emit_http1_status_line(sink, response.status(), facts.reason_phrase_);
    for (const auto& header : response.headers()) {
        detail::emit_http1_field_line(sink, header.name(), facts.validator_.wire_value(header));
    }
    sink.append(crlf);
    return sink.position();
}

}  // namespace

std::variant<prepared_http1_interim_response, http1_interim_response_buffer_too_small, http_response_head_error> prepare_http1_interim_response_head(const http_interim_response_head& response, std::span<char> head_buffer) {
    http1_interim_header_facts facts;
    if (!analyze_http1_fields(response, facts)) {
        return http_response_head_error::invalid_message;
    }
    const auto head_bytes = facts.section_.bytes();
    if (head_buffer.size() < head_bytes) {
        return http1_interim_response_buffer_too_small(head_bytes);
    }

    const auto output = head_buffer.first(head_bytes);
    detail::write_http_wire(output, response.overlaps(std::string_view(output.data(), output.size())), [&](char* destination) noexcept {
        return write_interim_response_head(destination, response, facts);
    });

    return prepared_http1_interim_response(std::string_view(head_buffer.data(), head_bytes), facts.disposition());
}

tl::expected<http1_interim_connection_disposition, http_response_head_error> append_http1_interim_response_head(const http_interim_response_head& response, http_response_head_buffer& head) {
    http1_interim_header_facts facts;
    if (!analyze_http1_fields(response, facts)) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    const auto bytes = facts.section_.bytes();
    const auto write = [&](char* destination) noexcept {
        return write_interim_response_head(destination, response, facts);
    };
    if (auto* cursor = head.stack_cursor(bytes)) {
        detail::write_http_wire(std::span(cursor, bytes), response.overlaps(std::string_view(cursor, bytes)), write);
        head.commit_stack(cursor + bytes);
    } else if (response.overlaps(head.view())) {
        // Growing the buffer could invalidate borrowed field text.
        std::array<char, max_http_header_bytes> scratch;
        detail::check_http_wire_end(write(scratch.data()), scratch.data() + bytes);
        head.append(std::string_view(scratch.data(), bytes));
    } else {
        head.append_generated(bytes, [&](char* destination) noexcept {
            detail::check_http_wire_end(write(destination), destination + bytes);
        });
    }
    return facts.disposition();
}

tl::expected<http1_response_head_plan, http_response_head_error> prepare_http1_connect_response_head(const http_response& response, http_protocol_version version) {
    if ((version != http_protocol_version::http10 && version != http_protocol_version::http11) || !response.status().is_successful() || !detail::valid_http1_handoff_body(response) || !detail::has_required_response_fields(response, std::nullopt, http_known_method::connect)) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    const auto control = detail::http1_final_response_control_plan(response);
    if (!control || control->connection_options().close() || !detail::http_response_upgrade_pair_valid(control->connection_options(), control->upgrade_protocols()) || (detail::response_has_known_header(response, detail::response_header_keep_alive) && !control->connection_options().keep_alive())) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    const auto body = plan_http_response_body(http_known_method::connect, response.status());
    const auto connection = version == http_protocol_version::http10 ? plan_http1_request_connection(http_protocol_version::http10, {.close_ = true}) : http1_request_connection_plan::http11_close();
    return plan_http1_response_stream_head(body, connection, http1_message_framing::close_delimited());
}

}  // namespace ruvia
