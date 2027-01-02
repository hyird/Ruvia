#include "ruvia/http1_client_response.h"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "fields/http_field_kind.h"
#include "fields/http_field_text.h"
#include "http1/http1_head.h"
#include "http1/http1_upgrade.h"
#include "message/http_connection_fields.h"
#include "message/http_message_access.h"
#include "message/http_message_framing_fields.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http1_client_request.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_request.h"

namespace ruvia::detail {

struct http1_client_response_parse_result_access final {
    [[nodiscard]] static http1_client_response_parse_result parsed(http_client_response_head head, http1_client_response_plan plan, std::size_t consumed_bytes) noexcept {
        return http1_client_response_parse_result(consumed_bytes, http1_parsed_client_response_head(std::move(head), std::move(plan)));
    }
};

// The two steps between an HTTP/1 client response head on the wire and the plan
// the parser acts on: reading the status line and header fields into borrowed
// values, then deciding from them (and the request that produced them) how the
// body is framed and whether the connection survives.

struct http1_client_exchange_state_access final {
    [[nodiscard]] static constexpr http_known_method method(const http1_client_exchange_state& state_value) noexcept {
        return state_value.method_;
    }

    [[nodiscard]] static constexpr http1_close_policy close_policy(const http1_client_exchange_state& state_value) noexcept {
        return state_value.close_policy_;
    }

    static void require_close(http1_client_exchange_state& state_value) noexcept {
        state_value.close_policy_ = http1_close_policy::close_after_response;
    }

    [[nodiscard]] static constexpr http1_client_initial_content_state content_state(const http1_client_exchange_state& state_value) noexcept {
        return state_value.content_state_;
    }

    [[nodiscard]] static constexpr bool connect_udp(const http1_client_exchange_state& state_value) noexcept {
        return state_value.connect_udp_;
    }

    [[nodiscard]] static constexpr http1_upgrade_request_fields upgrade_fields(const http1_client_exchange_state& state_value) noexcept {
        return state_value.upgrade_fields_;
    }

    [[nodiscard]] static std::string_view offered_upgrade_protocols(const http1_client_exchange_state& state_value) noexcept {
        return state_value.offered_upgrade_protocols_;
    }
};

namespace {

struct parsed_response_field final {
    http1_field_slice name_;
    http1_field_slice value_;
    bool unfolded_;
};

struct http1_client_parsed_response_head final {
    http1_client_parsed_response_head(const http1_client_parsed_status_line& status_line, http_known_method method) noexcept;

    [[nodiscard]] std::optional<http1_client_response_parse_error> parse_fields(std::string_view section, const http1_client_exchange_state& exchange_state);
    void copy_fields(std::string_view section, http_header_block& headers) const;

    [[nodiscard]] auto fields(std::string_view section) const noexcept {
        return std::views::transform(headers_.view(), [this, section](const parsed_response_field& field) noexcept {
            return http_header_view{field.name_.bind(section), field.value_.bind(field.unfolded_ ? std::string_view(*unfolded_) : section)};
        });
    }

    // RFC 9112 §§6.1, 9.6: both rules take effect after this message,
    // even when it is informational and ends at the header section.
    [[nodiscard]] bool requires_close() const noexcept {
        return connection_options_.close() || (protocol_version_ == http_protocol_version::http10 && saw_transfer_encoding_);
    }

    http_received_status received_status_;
    // The status the response is processed as (received_status_.status()).
    http_status_code status_code_;
    http_protocol_version protocol_version_;
    http_response_content_semantics content_semantics_;
    bool saw_transfer_encoding_{false};
    bool all_upgrade_protocols_offered_{true};
    http_connection_options connection_options_;
    http_upgrade_protocols upgrade_protocols_;
    http_content_length_state content_length_;
    http1_transfer_encoding_fields transfer_encoding_;

    // Two compact slices and the unfolding tag keep 64 inline slots within 640 bytes.
    http_header_descriptor_storage<parsed_response_field, 64> headers_;
    std::optional<std::string> unfolded_;
    std::size_t total_field_bytes_{0};
};

using http1_client_status_line_parse_result_type = tl::expected<http1_client_parsed_status_line, http1_client_response_parse_error>;
using http1_client_response_planning_result_type = tl::expected<http1_client_response_plan, http1_client_response_parse_error>;

// Parse a status line, excluding its CRLF.
[[nodiscard]] http1_client_status_line_parse_result_type parse_http1_client_status_line(std::string_view status_line) noexcept;

// Decide the response plan a parsed head implies for this request.
[[nodiscard]] http1_client_response_planning_result_type plan_http1_client_response(const http1_client_exchange_state& exchange_state, const http1_client_parsed_response_head& response, http1_client_request_content_phase request_content_phase);

}  // namespace
}  // namespace ruvia::detail

namespace ruvia {

namespace {

[[nodiscard]] constexpr detail::http1_client_request_content_phase receive_continue(detail::http1_client_request_content_phase phase) noexcept {
    switch (phase) {
        case detail::http1_client_request_content_phase::awaiting_continue:
        case detail::http1_client_request_content_phase::content_released_awaiting_continue:
            return detail::http1_client_request_content_phase::continue_received;
        case detail::http1_client_request_content_phase::content_complete_awaiting_continue:
            return detail::http1_client_request_content_phase::continue_received_content_complete;
        case detail::http1_client_request_content_phase::content_complete:
        case detail::http1_client_request_content_phase::content_pending:
        case detail::http1_client_request_content_phase::continue_received:
        case detail::http1_client_request_content_phase::continue_received_content_complete:
            return phase;
    }
    return phase;
}

}  // namespace

std::string_view http1_client_response_parse_error_message(http1_client_response_parse_error error) noexcept {
    switch (error) {
        case http1_client_response_parse_error::header_too_large:
            return "response header is too large";
        case http1_client_response_parse_error::invalid_status_line:
            return "invalid response status line";
        case http1_client_response_parse_error::unsupported_http_version:
            return "unsupported response HTTP version";
        case http1_client_response_parse_error::invalid_status_code:
            return "invalid response status code";
        case http1_client_response_parse_error::invalid_reason_phrase:
            return "invalid response reason phrase";
        case http1_client_response_parse_error::invalid_header:
            return "invalid response header";
        case http1_client_response_parse_error::invalid_connection:
            return "invalid response Connection header";
        case http1_client_response_parse_error::invalid_upgrade:
            return "invalid response Upgrade header";
        case http1_client_response_parse_error::invalid_content_length:
            return "invalid response Content-Length";
        case http1_client_response_parse_error::conflicting_content_length:
            return "conflicting response Content-Length";
        case http1_client_response_parse_error::invalid_transfer_encoding:
            return "invalid response Transfer-Encoding";
        case http1_client_response_parse_error::unsupported_transfer_encoding:
            return "unsupported response transfer coding";
        case http1_client_response_parse_error::content_length_and_transfer_encoding:
            return "response has both Content-Length and Transfer-Encoding";
        case http1_client_response_parse_error::invalid_protocol_switch:
            return "invalid Switching Protocols response";
    }
    return "invalid HTTP/1 response";
}

detail::http1_client_request_content_phase http1_client_response_parser::initial_request_content_phase(const http1_client_exchange_state& state_value) noexcept {
    switch (detail::http1_client_exchange_state_access::content_state(state_value)) {
        case detail::http1_client_initial_content_state::complete:
            return detail::http1_client_request_content_phase::content_complete;
        case detail::http1_client_initial_content_state::pending:
            return detail::http1_client_request_content_phase::content_pending;
        case detail::http1_client_initial_content_state::awaiting_continue:
            return detail::http1_client_request_content_phase::awaiting_continue;
    }
    return detail::http1_client_request_content_phase::content_complete;
}

http1_client_response_parser::http1_client_response_parser(http1_client_exchange_state exchange_state) noexcept :
    exchange_state_(std::move(exchange_state)),
    request_content_phase_(initial_request_content_phase(exchange_state_)) {}

void http1_client_response_parser::reset(http1_client_exchange_state exchange_state) noexcept {
    // The exchange state is move-constructible only; both steps are noexcept.
    std::destroy_at(&exchange_state_);
    std::construct_at(&exchange_state_, std::move(exchange_state));
    state_ = codec_state::active;
    request_content_phase_ = initial_request_content_phase(exchange_state_);
    header_scan_offset_ = 0;
    status_line_.reset();
    status_line_end_ = 0;
}

http1_client_response_parse_result http1_client_response_parser::parse(std::string_view buffer) & {
    if (state_ != codec_state::active) {
        throw std::logic_error("HTTP/1 client response parser is already terminal");
    }
    if (buffer.size() < header_scan_offset_) {
        throw std::logic_error("HTTP/1 client response input does not extend the previous prefix");
    }
    const auto fail = [this](http1_client_response_parse_error error) noexcept {
        state_ = codec_state::failed;
        return http1_client_response_parse_result(0, http1_client_response_parse_failure(error));
    };

    // Validate a broken line ending without waiting for the rest of the
    // head. A bare CR remains in the line for the usual error classification.
    if (!status_line_) {
        const auto prefix = buffer.substr(0, max_http_header_bytes);
        const auto line_feed = prefix.find('\n', header_scan_offset_);
        if (line_feed != std::string_view::npos && (line_feed == 0 || buffer[line_feed - 1] != '\r')) {
            return fail(http1_client_response_parse_error::invalid_status_line);
        }
        if (line_feed != std::string_view::npos || detail::http1_has_bare_cr(prefix, header_scan_offset_)) {
            const auto line = line_feed == std::string_view::npos ? prefix : prefix.substr(0, line_feed - 1);
            const auto status_line = detail::parse_http1_client_status_line(line);
            if (!status_line) {
                return fail(status_line.error());
            }
            status_line_ = *status_line;
            status_line_end_ = line.size();
        }
    }

    const auto fields_begin = status_line_end_ + 2;
    const auto scan = status_line_ ? detail::scan_http1_field_section(buffer, (std::max)(fields_begin, header_scan_offset_)) : detail::http1_field_section_scan{};
    const auto header_bytes = scan.head_bytes_;
    if (header_bytes == std::string_view::npos) {
        if (scan.invalid_line_ending_) {
            return fail(http1_client_response_parse_error::invalid_header);
        }
        if (!detail::http1_section_can_finish(buffer)) {
            return fail(http1_client_response_parse_error::header_too_large);
        }
        header_scan_offset_ = buffer.size();
        return http1_client_response_parse_result(0, decode_need_input{});
    }
    // A retry after an allocation failure rescans from the start.
    const auto status_line = *status_line_;
    header_scan_offset_ = 0;
    status_line_.reset();
    status_line_end_ = 0;

    // Exclude only the final empty line: every field keeps its CRLF, matching
    // the request scanner even when the head contains no fields.
    const auto field_section = buffer.substr(fields_begin, header_bytes - 2 - fields_begin);
    detail::http1_client_parsed_response_head parsed_value(status_line, detail::http1_client_exchange_state_access::method(exchange_state_));
    if (const auto error = parsed_value.parse_fields(field_section, exchange_state_)) {
        return fail(*error);
    }

    auto planning = detail::plan_http1_client_response(exchange_state_, parsed_value, request_content_phase_);
    if (!planning) {
        return fail(planning.error());
    }
    auto plan = std::move(*planning);

    // Allocate the owning head only after framing succeeds. An allocation
    // failure must not advance the exchange, even for an interim response.
    auto head = detail::http_client_response_head_access::make(parsed_value.received_status_, parsed_value.protocol_version_);
    detail::http_client_response_head_access::content_length(head, parsed_value.content_length_.value());
    parsed_value.copy_fields(field_section, detail::http_client_response_head_access::headers(head));

    if (!plan.informational() || plan.close_policy() == http1_close_policy::close_after_response) {
        state_ = codec_state::finished;
    } else {
        // RFC 9112 §9.3: receipt of any HTTP/1.0 response without keep-alive
        // precludes another request, but does not end this exchange (§9.2).
        if (parsed_value.protocol_version_ == http_protocol_version::http10 && !parsed_value.connection_options_.keep_alive()) {
            detail::http1_client_exchange_state_access::require_close(exchange_state_);
        }
        if (parsed_value.status_code_ == http_status::continue_) {
            request_content_phase_ = receive_continue(request_content_phase_);
        }
    }
    return detail::http1_client_response_parse_result_access::parsed(std::move(head), std::move(plan), header_bytes);
}

void http1_client_response_parser::release_request_content() noexcept {
    if (state_ == codec_state::active && request_content_phase_ == detail::http1_client_request_content_phase::awaiting_continue) {
        request_content_phase_ = detail::http1_client_request_content_phase::content_released_awaiting_continue;
    }
}

http1_client_request_content_completion_status http1_client_response_parser::complete_request_content() noexcept {
    if (state_ != codec_state::active) {
        return http1_client_request_content_completion_status::exchange_terminal;
    }
    switch (request_content_phase_) {
        case detail::http1_client_request_content_phase::content_pending:
            request_content_phase_ = detail::http1_client_request_content_phase::content_complete;
            return http1_client_request_content_completion_status::completed;
        case detail::http1_client_request_content_phase::awaiting_continue:
        case detail::http1_client_request_content_phase::content_released_awaiting_continue:
            request_content_phase_ = detail::http1_client_request_content_phase::content_complete_awaiting_continue;
            return http1_client_request_content_completion_status::completed;
        case detail::http1_client_request_content_phase::continue_received:
            request_content_phase_ = detail::http1_client_request_content_phase::continue_received_content_complete;
            return http1_client_request_content_completion_status::completed;
        case detail::http1_client_request_content_phase::content_complete:
        case detail::http1_client_request_content_phase::content_complete_awaiting_continue:
        case detail::http1_client_request_content_phase::continue_received_content_complete:
            return http1_client_request_content_completion_status::already_complete;
    }
    return http1_client_request_content_completion_status::already_complete;
}

}  // namespace ruvia

namespace ruvia::detail {

namespace {

[[nodiscard]] bool request_offers_protocol(const http1_client_exchange_state& exchange_state, const http_upgrade_protocol& selected) noexcept {
    const auto offered_protocols = http1_client_exchange_state_access::offered_upgrade_protocols(exchange_state);
    if (offered_protocols.empty()) {
        return false;
    }
    // The writer already validated this offer. Forwarded Upgrade fields may
    // retain empty members (RFC 9110 sections 2.2 and 5.6.1); selecting a
    // response protocol must not reapply generation grammar to those bytes.
    return http_upgrade_field_offers_protocol(offered_protocols, selected, http_field_list_role::recipient);
}

http1_client_status_line_parse_result_type parse_http1_client_status_line(std::string_view status_line) noexcept {
    // RFC 9112 §4 permits preceding whitespace and word separators.
    // Tolerate SP padding, not control bytes, at both boundaries.
    const auto skip_spaces = [&status_line]() noexcept {
        while (status_line.starts_with(' ')) {
            status_line.remove_prefix(1);
        }
    };
    skip_spaces();
    constexpr auto separator = std::string_view("HTTP/1.1").size();
    if (status_line.size() <= separator || status_line[separator] != ' ') {
        return tl::unexpected(http1_client_response_parse_error::invalid_status_line);
    }

    const auto version = parse_http1_version(status_line.substr(0, separator));
    if (version == http1_version_parse_result::invalid) {
        return tl::unexpected(http1_client_response_parse_error::invalid_status_line);
    }
    if (version == http1_version_parse_result::unsupported) {
        return tl::unexpected(http1_client_response_parse_error::unsupported_http_version);
    }

    status_line.remove_prefix(separator + 1);
    skip_spaces();
    const auto parsed_status = http_received_status::try_parse(status_line.substr(0, 3));
    if (!parsed_status) {
        return tl::unexpected(http1_client_response_parse_error::invalid_status_code);
    }

    // Some peers omit the final SP when the reason is absent.
    status_line.remove_prefix(3);
    if (!status_line.empty()) {
        if (status_line.front() != ' ') {
            return tl::unexpected(http1_client_response_parse_error::invalid_status_code);
        }
        if (!is_valid_http_field_value_bytes(status_line.substr(1))) {
            return tl::unexpected(http1_client_response_parse_error::invalid_reason_phrase);
        }
    }

    return http1_client_parsed_status_line{.received_status_ = *parsed_status, .protocol_version_ = version == http1_version_parse_result::http10 ? http_protocol_version::http10 : http_protocol_version::http11};
}

http1_client_parsed_response_head::http1_client_parsed_response_head(const http1_client_parsed_status_line& status_line, http_known_method method) noexcept :
    received_status_(status_line.received_status_),
    status_code_(status_line.received_status_.status()),
    protocol_version_(status_line.protocol_version_),
    content_semantics_(classify_http_response_content_semantics(method, status_code_)) {}

void http1_client_parsed_response_head::copy_fields(std::string_view section, http_header_block& headers) const {
    const auto lines = fields(section);
    if (lines.empty()) {
        return;
    }
    // The fresh block cannot alias either source. The validated slices give
    // both reservations exactly, so no per-field rebasing or growth is needed.
    headers.reserve(lines.size(), total_field_bytes_);
    for (const auto field : lines) {
        http_header_block_access::append_reserved(headers, field.name(), field.value());
    }
}

std::optional<http1_client_response_parse_error> http1_client_parsed_response_head::parse_fields(std::string_view field_section, const http1_client_exchange_state& exchange_state) {
    // RFC 9112 section 6.3 rule 1 ends 1xx, 204, 304 and HEAD responses at the
    // header section whatever framing fields they carry, and rule 1 precedes
    // the rule 5 Content-Length check. A recipient therefore ignores their
    // framing fields, even invalid ones, rather than rejecting a message it can
    // still delimit exactly; HEAD and 304 Content-Length remains a retained
    // field describing the selected representation.
    const bool framing_fields_apply = content_semantics_ == http_response_content_semantics::with_content;
    const bool typed_udp_switch = content_semantics_ == http_response_content_semantics::protocol_switch && http1_client_exchange_state_access::connect_udp(exchange_state);
    http1_upgrade_kinds selection;
    bool parse_length_metadata = content_semantics_ == http_response_content_semantics::without_content && status_code_ != http_status::no_content && (http1_client_exchange_state_access::method(exchange_state) == http_known_method::head || status_code_ == http_status::not_modified);

    std::size_t cursor_value = 0;
    while (cursor_value < field_section.size()) {
        // The field-count rule of http_field_section_budget.
        if (headers_.size() == max_http_header_fields) {
            return http1_client_response_parse_error::header_too_large;
        }
        const auto field = scan_http1_field_line(field_section, cursor_value);
        if (!field) {
            return http1_client_response_parse_error::invalid_header;
        }
        const auto name = field->name();
        auto value = field->value();
        auto value_source = field_section;
        const bool folded = cursor_value < field_section.size() && is_http_ows_char(field_section[cursor_value]);
        if (folded) {
            if (!unfolded_) {
                unfolded_.emplace();
            }
            // Earlier values keep offsets, not pointers into growing storage.
            const auto start = unfolded_->size();
            const auto size = unfold_http1_field_value(field_section, cursor_value, value, &*unfolded_);
            if (!size) {
                return http1_client_response_parse_error::invalid_header;
            }
            value_source = *unfolded_;
            value = value_source.substr(start, *size);
        }
        headers_.append({http1_field_slice::from(field_section, name), http1_field_slice::from(value_source, value), folded});
        total_field_bytes_ += name.size() + value.size();

        if (typed_udp_switch) {
            // The UDP handshake validator below owns the entire field set,
            // including Connection, Upgrade and Capsule Protocol restrictions.
            continue;
        }
        switch (classify_http_field_name(name).kind_) {
            case http_field_kind::content_length:
                // RFC 9112 section 6.3 rule 1: 1xx (including 101), 204, 304,
                // and HEAD responses end at the first empty line regardless of
                // framing fields; successful CONNECT becomes a tunnel.
                if (framing_fields_apply || parse_length_metadata) {
                    if (const auto error = parse_http1_content_length_field<http1_client_response_parse_error>(value, content_length_)) {
                        if (framing_fields_apply) {
                            return error;
                        }
                        // 无正文优先级不变；不一致的表示元数据只是不再提供已知长度。
                        content_length_ = {};
                        parse_length_metadata = false;
                    }
                }
                break;
            case http_field_kind::connection:
                if (connection_options_.parse_field(value, http_connection_field_role::response_recipient) != http_field_list_parse_status::ok) {
                    return http1_client_response_parse_error::invalid_connection;
                }
                break;
            case http_field_kind::transfer_encoding:
                saw_transfer_encoding_ = true;
                // Only a response with content is framed by Transfer-Encoding;
                // successful CONNECT is ignored by client-side rule.
                if (framing_fields_apply && protocol_version_ == http_protocol_version::http11 && !transfer_encoding_.parse_field(value)) {
                    return http1_client_response_parse_error::invalid_transfer_encoding;
                }
                break;
            case http_field_kind::upgrade:
                if (upgrade_protocols_.parse_field(value, http_field_list_role::recipient, [this, &exchange_state, &selection](const http_upgrade_protocol& selected) noexcept {
                    if (content_semantics_ == http_response_content_semantics::protocol_switch) {
                        selection.observe(selected);
                        all_upgrade_protocols_offered_ = all_upgrade_protocols_offered_ && request_offers_protocol(exchange_state, selected);
                    }
                    return true;
                }) != http_field_list_parse_status::ok) {
                    return http1_client_response_parse_error::invalid_upgrade;
                }
                break;
            default:
                break;
        }
    }

    if (!transfer_encoding_.pending_.empty()) {
        return http1_client_response_parse_error::invalid_transfer_encoding;
    }
    // A typed request cannot switch to a different MASQUE protocol.
    if (typed_udp_switch) {
        selection.masque_ = "connect-udp";
    }
    if (!selection.masque_.empty() && (protocol_version_ != http_protocol_version::http11 || !valid_http1_masque_switch_fields(fields(field_section), selection.masque_, http_field_list_role::recipient))) {
        return http1_client_response_parse_error::invalid_protocol_switch;
    }
    if (selection.custom_ && !selection.valid_capsule_switch(http1_client_exchange_state_access::upgrade_fields(exchange_state), fields(field_section))) {
        return http1_client_response_parse_error::invalid_protocol_switch;
    }
    return std::nullopt;
}

}  // namespace
}  // namespace ruvia::detail

// Whether a parsed response head lets the exchange continue: may this 101 switch
// protocols given what the request offered, does the body have a length, and
// does the connection survive the response.

namespace ruvia::detail {

namespace {

[[nodiscard]] bool request_allows_protocol_switch(const http1_client_exchange_state& exchange_state, const http1_client_parsed_response_head& response, http1_client_request_content_phase request_content_phase) noexcept {
    // RFC 9110 §7.8: releasing the Expect gate permits sending content,
    // but does not replace the server's required 100 before a 101.
    const bool request_content_allows_switch = request_content_phase == http1_client_request_content_phase::content_complete || request_content_phase == http1_client_request_content_phase::continue_received_content_complete;
    if (http1_client_exchange_state_access::close_policy(exchange_state) == http1_close_policy::close_after_response || !request_content_allows_switch) {
        return false;
    }
    if (http1_client_exchange_state_access::connect_udp(exchange_state)) {
        // parse_fields already required the single connect-udp selection.
        return true;
    }
    if (detail::http1_client_exchange_state_access::offered_upgrade_protocols(exchange_state).empty() || response.connection_options_.close() || !response.connection_options_.upgrade() || !response.upgrade_protocols_.has_protocol()) {
        return false;
    }
    return response.all_upgrade_protocols_offered_;
}

[[nodiscard]] std::optional<http_client_request_content_signal> resolve_request_content_signal(http1_client_request_content_phase phase, http_status_code status_code, bool response_will_close) noexcept {
    if (response_will_close && (phase == http1_client_request_content_phase::awaiting_continue || phase == http1_client_request_content_phase::content_pending || phase == http1_client_request_content_phase::content_released_awaiting_continue || phase == http1_client_request_content_phase::continue_received)) {
        return http_client_request_content_signal::exchange_complete;
    }
    if (status_code == http_status::continue_) {
        return phase == http1_client_request_content_phase::awaiting_continue ? std::optional<http_client_request_content_signal>(http_client_request_content_signal::continue_) : std::nullopt;
    }
    if (status_code.is_final() && phase == http1_client_request_content_phase::awaiting_continue) {
        // A final response cancels content only while Expect still gates it.
        // After 100 Continue or a finite wait releases the writer, RFC 9110
        // section 7.5 says to keep sending unless the server explicitly stops
        // it. Closing responses provide that signal and are handled above.
        return http_client_request_content_signal::exchange_complete;
    }
    return std::nullopt;
}

[[nodiscard]] http1_close_policy response_persistence(const http1_client_parsed_response_head& response) noexcept {
    if (response.requires_close()) {
        return http1_close_policy::close_after_response;
    }
    if (response.protocol_version_ == http_protocol_version::http11 || response.connection_options_.keep_alive()) {
        return http1_close_policy::allow_reuse;
    }
    return http1_close_policy::close_after_response;
}

[[nodiscard]] http1_close_policy final_response_persistence(const http1_client_exchange_state& exchange_state, http1_close_policy peer_policy, http1_client_request_content_phase request_content_phase) noexcept {
    // A final response while Expect still gates the content cancels content
    // whose framing the request head already committed. The server may keep
    // reading it (RFC 9110 section 10.1.1), so the next request on this
    // connection would be consumed as that content.
    // Rejected CONNECT and MASQUE attempts cannot return to the pool
    // (RFC 9931 §8, RFC 9298 §3.3, RFC 9484 §4.3).
    if (http1_client_exchange_state_access::method(exchange_state) == http_known_method::connect || http1_client_exchange_state_access::connect_udp(exchange_state) || http1_client_exchange_state_access::close_policy(exchange_state) == http1_close_policy::close_after_response || request_content_phase == http1_client_request_content_phase::awaiting_continue) {
        return http1_close_policy::close_after_response;
    }
    const auto offers = http1_client_exchange_state_access::offered_upgrade_protocols(exchange_state);
    if (!offers.empty() && http_upgrade_protocols{}.parse_field(offers, http_field_list_role::recipient, [](const http_upgrade_protocol& protocol) noexcept {
        return !is_http1_masque_upgrade(protocol);
    }) == http_field_list_parse_status::rejected) {
        return http1_close_policy::close_after_response;
    }
    return peer_policy;
}

}  // namespace

struct http1_client_response_plan_access final {
    using request_content_signal_type = std::optional<http_client_request_content_signal>;

    [[nodiscard]] static http1_client_response_plan informational(http1_close_policy close_policy, request_content_signal_type request_content_signal) noexcept {
        return http1_client_response_plan(http1_client_response_plan::informational_type{}, close_policy, request_content_signal);
    }

    [[nodiscard]] static http1_client_response_plan framed(http1_message_framing framing, http1_close_policy close_policy, request_content_signal_type request_content_signal, bool discards_content) noexcept {
        return http1_client_response_plan(framing, close_policy, request_content_signal, discards_content);
    }

    [[nodiscard]] static http1_client_response_plan connect_tunnel() noexcept {
        return http1_client_response_plan(http1_client_response_plan::connect_tunnel_type{}, http1_close_policy::close_after_response, std::nullopt);
    }

    [[nodiscard]] static http1_client_response_plan protocol_upgrade() noexcept {
        return http1_client_response_plan(http1_client_response_plan::protocol_upgrade_type{}, http1_close_policy::close_after_response, std::nullopt);
    }
};

namespace {

http1_client_response_planning_result_type plan_http1_client_response(const http1_client_exchange_state& exchange_state, const http1_client_parsed_response_head& response, http1_client_request_content_phase request_content_phase) {
    const auto content_semantics = response.content_semantics_;

    if (content_semantics == http_response_content_semantics::protocol_switch) {
        if (response.protocol_version_ != http_protocol_version::http11 || !request_allows_protocol_switch(exchange_state, response, request_content_phase)) {
            return tl::unexpected(http1_client_response_parse_error::invalid_protocol_switch);
        }
        return http1_client_response_plan_access::protocol_upgrade();
    }
    if (content_semantics == http_response_content_semantics::informational) {
        // RFC 9112 §9.6: a close sent in the request takes effect after the
        // final response, but a received close takes effect after this message.
        const bool close = response.requires_close();
        return http1_client_response_plan_access::informational(close ? http1_close_policy::close_after_response : http1_close_policy::allow_reuse, resolve_request_content_signal(request_content_phase, response.status_code_, close));
    }
    if (content_semantics == http_response_content_semantics::connect_tunnel) {
        // Framing fields never delimit a 2xx CONNECT (§6.3), but a mandatory
        // shutdown at the end of this head precludes handing off the transport
        // (RFC 9112 §§6.1, 9.6). A request-side close is distinct (RFC 9931 §8).
        if (response.requires_close()) {
            return tl::unexpected(response.connection_options_.close() ? http1_client_response_parse_error::invalid_connection : http1_client_response_parse_error::invalid_transfer_encoding);
        }
        return http1_client_response_plan_access::connect_tunnel();
    }

    // RFC 9110 section 15.3.6 forbids only generating 205 content. Its framing
    // is still authoritative, so delimited content is consumed and discarded
    // and the connection stays reusable.
    const bool discards_content = response.status_code_ == http_status::reset_content && content_semantics == http_response_content_semantics::with_content;
    const auto content_length = response.content_length_.value();

    // Our own no-reuse policy is not a peer instruction to stop an upload
    // while reading a self-delimited response (RFC 9110 §7.5).
    const auto peer_policy = response_persistence(response);
    const auto persistence = final_response_persistence(exchange_state, peer_policy, request_content_phase);
    const auto persistent_content_signal = resolve_request_content_signal(request_content_phase, response.status_code_, peer_policy == http1_close_policy::close_after_response);
    if (content_semantics == http_response_content_semantics::without_content) {
        return http1_client_response_plan_access::framed(http1_message_framing::no_content(), persistence, persistent_content_signal, false);
    }

    // RFC 9112 §6.3: resolve conflicting framing before considering
    // whether the transfer codings can be decoded, as for requests.
    if (response.saw_transfer_encoding_) {
        if (content_length.has_value()) {
            return tl::unexpected(http1_client_response_parse_error::content_length_and_transfer_encoding);
        }
        // RFC 9112 §6.1: HTTP/1.0 transfer coding is faulty framing. Falling
        // back to EOF would deliver the wire coding as content (RFC 9110 §6.4).
        if (response.protocol_version_ == http_protocol_version::http10) {
            return tl::unexpected(http1_client_response_parse_error::invalid_transfer_encoding);
        }
    }
    if (const auto& transfer_encoding = response.transfer_encoding_.parsed_.value()) {
        if (response.transfer_encoding_.parsed_.unsupported()) {
            return tl::unexpected(http1_client_response_parse_error::unsupported_transfer_encoding);
        }
        if (const auto* final_chunked = transfer_encoding->final_chunked()) {
            return http1_client_response_plan_access::framed(http1_message_framing::chunked(final_chunked->transfer_codings()), persistence, persistent_content_signal, discards_content);
        }
        return http1_client_response_plan_access::framed(http1_message_framing::close_delimited(transfer_encoding->non_chunked()->transfer_codings()), http1_close_policy::close_after_response, resolve_request_content_signal(request_content_phase, response.status_code_, true), discards_content);
    }

    if (content_length.has_value()) {
        if (*content_length > (std::numeric_limits<std::size_t>::max)()) {
            return tl::unexpected(http1_client_response_parse_error::invalid_content_length);
        }
        return http1_client_response_plan_access::framed(http1_message_framing::known_length(*content_length), persistence, persistent_content_signal, discards_content);
    }

    // RFC 9112 section 6.3: a body-allowed response with no declared
    // length is delimited by server close and cannot return to a pool.
    return http1_client_response_plan_access::framed(http1_message_framing::close_delimited(), http1_close_policy::close_after_response, resolve_request_content_signal(request_content_phase, response.status_code_, true), discards_content);
}

}  // namespace

}  // namespace ruvia::detail
