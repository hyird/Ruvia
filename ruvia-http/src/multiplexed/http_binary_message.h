#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "fields/http_field_kind.h"
#include "fields/http_field_text.h"
#include "fields/http_field_validation.h"
#include "message/http_message_access.h"
#include "message/http_message_framing_fields.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_field_section_budget.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_proxy_forwarding.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_content_plan.h"
#include "ruvia/http_request_expectation.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/http_status.h"
#include "uri/http_uri_syntax.h"
#include "websocket/websocket_negotiation.h"

// Message semantics shared by HTTP/2 and HTTP/3: binary field-section sizing,
// request materialization from decoded fields, outbound request validation
// and content accounting. Only the submitters need native field descriptors.
namespace ruvia::detail {

[[nodiscard]] inline bool is_http_request_scheme(std::string_view scheme) noexcept {
    return http_ascii_equals_ignore_case(scheme, "http") || http_ascii_equals_ignore_case(scheme, "https");
}

// http(s) target URIs carry a mandatory, non-empty authority with Host
// syntax; other schemes may carry any RFC 3986 authority.
[[nodiscard]] inline bool is_valid_binary_request_authority(std::string_view scheme, std::string_view authority) noexcept {
    if (is_http_request_scheme(scheme)) {
        return !authority.empty() && is_valid_host_header(authority);
    }
    return is_valid_uri_authority(authority);
}

[[nodiscard]] inline bool binary_request_has_required_authority(std::string_view scheme, std::string_view path, bool has_authority_or_host) noexcept {
    return has_authority_or_host || path == "*" || !is_http_request_scheme(scheme);
}

// HTTP(S) already uses Host syntax; other schemes can contain URI userinfo.
[[nodiscard]] inline bool binary_authority_can_supply_host(std::string_view scheme, std::string_view authority) noexcept {
    return is_http_request_scheme(scheme) || is_valid_host_header(authority);
}

// RFC 8441 §4 / RFC 9220 §3: websocket extended CONNECT requires an HTTP(S) URI
// scheme; other extended protocols retain the full RFC 3986 space.
[[nodiscard]] inline bool is_valid_extended_connect_scheme(std::string_view protocol, std::string_view scheme) noexcept {
    return http_canonical_extended_connect_protocol(protocol) != "websocket" || is_http_request_scheme(scheme);
}

// RFC 9113 §6.5.2 / RFC 9114 §4.2.2: decoded fields, including
// pseudo-fields, cost their name and value lengths plus 32 bytes.
// Rejected additions leave the remaining budget unchanged.
class binary_field_section_size final {
public:
    explicit constexpr binary_field_section_size(std::uint64_t limit) noexcept :
        remaining_(limit) {}

    [[nodiscard]] bool add(std::string_view name, std::string_view value) noexcept {
        constexpr std::uint64_t field_metadata_bytes = 32;
        if (remaining_ < field_metadata_bytes || name.size() > remaining_ - field_metadata_bytes) {
            return false;
        }
        const auto after_name = remaining_ - field_metadata_bytes - name.size();
        if (value.size() > after_name) {
            return false;
        }
        remaining_ = after_name - value.size();
        return true;
    }

private:
    std::uint64_t remaining_;
};

struct binary_trailer_decoder final {
    http_header_block fields_;
    http_field_section_budget budget_{http_trailer_section_budget()};

    // Charge even discarded fields (RFC 9110 §6.5.1). Only wire syntax and
    // connection-specific violations make the message malformed.
    [[nodiscard]] bool accept_header(http_connection_role receiver, std::string_view name, std::string_view value) {
        if (!budget_.add_field(name, value)) {
            return false;
        }
        const auto field = parse_binary_field_name(name);
        if (!field || field->connection_specific() || !is_valid_http_header_value(value)) {
            return false;
        }
        if (field->kind_ == http_field_kind::te && (receiver == http_connection_role::client || !is_valid_binary_http_te_field_value(value, http_field_list_role::recipient))) {
            return false;
        }
        const bool discard = receiver == http_connection_role::server ? forbidden_request_trailer(name, *field) : forbidden_response_trailer(name, *field);
        if (!discard) {
            http_header_block_access::reserve_append(fields_, 1, name.size() + value.size());
            http_header_block_access::append_reserved(fields_, name, value);
        }
        return true;
    }
};

// RFC 9110 §10.1.1: only 100 (or the caller's timeout) releases pending
// content. A final response closes the gate only if the content still waits.
class http_request_continue_gate final {
public:
    void begin(http_client_request_expectation expectation) noexcept {
        state_ = expectation == http_client_request_expectation::continue_ ? state_type::awaiting_continue : state_type::open;
    }

    [[nodiscard]] bool open() const noexcept {
        return state_ == state_type::open;
    }

    [[nodiscard]] bool pending() const noexcept {
        return state_ == state_type::awaiting_continue;
    }

    [[nodiscard]] bool canceled() const noexcept {
        return state_ == state_type::canceled;
    }

    [[nodiscard]] http_request_content_release_status release() noexcept {
        if (!pending()) {
            return http_request_content_release_status::not_pending;
        }
        state_ = state_type::open;
        return http_request_content_release_status::released;
    }

    [[nodiscard]] std::optional<http_client_request_content_signal> on_informational(http_status_code status) noexcept {
        if (status == http_status::continue_ && release() == http_request_content_release_status::released) {
            return http_client_request_content_signal::continue_;
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<http_client_request_content_signal> on_final() noexcept {
        if (!pending()) {
            return std::nullopt;
        }
        state_ = state_type::canceled;
        return http_client_request_content_signal::exchange_complete;
    }

private:
    enum class state_type : std::uint8_t {
        open,
        awaiting_continue,
        canceled,
    };

    state_type state_{state_type::open};
};

// Stream phases decide whether DATA is allowed. This budget only tracks the
// length of an open send half. UINT64_MAX is also a valid exact length.
class http_local_content_state final {
public:
    explicit constexpr http_local_content_state(std::optional<std::uint64_t> length = std::nullopt) noexcept :
        remaining_(length.value_or((std::numeric_limits<std::uint64_t>::max)())),
        exact_(length.has_value()) {}

    // Validate the entire offer before flow control selects a prefix. Only
    // commit the bytes accepted by the transport; the suffix may be retried.
    [[nodiscard]] bool accepts(std::size_t bytes, http_stream_end end) const noexcept {
        return bytes <= remaining_ && (!exact_ || !http_stream_ends(end) || bytes == remaining_);
    }

    void commit(std::size_t bytes) noexcept {
        remaining_ -= bytes;
    }

    [[nodiscard]] bool length_complete() const noexcept {
        return !exact_ || remaining_ == 0;
    }

private:
    std::uint64_t remaining_;
    bool exact_;
};

// Cross-field constraints only. Decoded :path syntax is already checked;
// senders also check the origin-form grammar.
[[nodiscard]] inline bool http_binary_request_path_matches_method_and_scheme(http_known_method method, std::string_view scheme, std::string_view path) noexcept {
    if (path == "*") {
        return method == http_known_method::options;
    }
    return path.starts_with('/') || !is_http_request_scheme(scheme);
}

// Keep preflight allocation-free even for rejected sections. Cookie crumbs
// can outnumber the materialized field limit; only look up the overflow again.
class binary_field_names final {
public:
    void record(const http_field_classification& field) noexcept {
        if (size_ < names_.size()) {
            names_[size_++] = &field;
        }
    }

    [[nodiscard]] const http_field_classification& at(std::size_t index, std::string_view name) const noexcept {
        return index < size_ ? *names_[index] : classify_http_field_name(name);
    }

private:
    std::array<const http_field_classification*, 32> names_;
    std::size_t size_{0};
};

// One synchronous submission. The WebSocket offer precedes application
// fields on the wire, but each stays in its original owner's storage.
struct binary_request_plan final {
    explicit binary_request_plan(const http_request_head_view& request RUVIA_LIFETIMEBOUND, std::span<const http_header> offer = {}) noexcept :
        request_(request),
        offer_(offer),
        method_(classify_http_method(request.method_)),
        authority_(request.authority_ ? std::optional(request.authority_->view()) : std::nullopt) {}

    [[nodiscard]] http_submit_status prepare(std::uint64_t limit, http_request_target_policy target_policy, http_submit_status extended_connect) noexcept;
    [[nodiscard]] bool prepare_push(http_request_target_policy target_policy) noexcept;

    [[nodiscard]] std::string_view content_length() const& noexcept RUVIA_LIFETIMEBOUND {
        return {length_.data(), length_size_};
    }
    std::string_view content_length() const&& = delete;

    const http_request_head_view& request_;
    const std::span<const http_header> offer_;
    const http_known_method method_;
    std::optional<std::string_view> authority_;
    std::string_view protocol_;
    std::optional<std::uint64_t> declared_length_;
    bool ends_with_head_{true};
    binary_field_names names_;

private:
    [[nodiscard]] bool prepare_fields(binary_field_section_size& budget, http_request_content_indication content) noexcept;

    std::array<char, max_decimal_size> length_;
    std::size_t length_size_{0};
};

[[nodiscard]] inline std::optional<http_priority_fields> parse_http_binary_response_priority(const http_response_headers& headers) noexcept {
    const auto parsed = parse_http_priority(headers);
    if (!parsed || (!parsed->urgency_ && !parsed->incremental_)) {
        return std::nullopt;
    }
    return *parsed;
}

// RFC 9218: response parameters override only the corresponding request parameters.
template <typename native_priority_type>
void apply_http_binary_response_priority(native_priority_type& priority, const http_priority_fields& overrides) noexcept {
    if (overrides.urgency_) {
        priority.urgency = overrides.urgency_->value();
    }
    if (overrides.incremental_) {
        priority.inc = *overrides.incremental_;
    }
}

class binary_websocket_response_preparation final {
public:
    explicit binary_websocket_response_preparation(const http_request& request, const websocket_server_handshake_options& options) :
        subprotocol_(choose_websocket_subprotocol(request, options.supported_subprotocols_)),
        compression_(websocket_negotiate_permessage_deflate(request, options.deflate_)),
        extensions_(compression_),
        response_fields_(options.response_headers_) {}

    [[nodiscard]] std::string_view subprotocol() const noexcept {
        return subprotocol_;
    }
    [[nodiscard]] websocket_compression compression() const noexcept {
        return compression_;
    }
    [[nodiscard]] std::string_view extensions() const& noexcept RUVIA_LIFETIMEBOUND {
        return extensions_.view();
    }
    std::string_view extensions() const&& = delete;
    [[nodiscard]] std::span<const http_header_view> response_fields() const noexcept {
        return response_fields_;
    }

private:
    std::string_view subprotocol_;
    websocket_compression compression_;
    websocket_compression_extension extensions_;
    std::span<const http_header_view> response_fields_;
};

struct http_stream_request_head_access final {
    static void mark_content_complete(http_stream_request_head_event& event) noexcept {
        event.snapshot_.content_ = http_request_content_indication::no_content;
    }

    static void set_priority_update(http_stream_request_head_event& event, http_priority_fields fields) noexcept {
        event.snapshot_.priority_update_ = fields;
    }

    [[nodiscard]] static std::string_view raw_authority(const http_stream_request_head_event& event) noexcept {
        return event.has_authority_ ? std::string_view(event.authority_) : std::string_view{};
    }

    [[nodiscard]] static http_stream_request_head_event build_outbound_push(http_stream_id stream_id, const binary_request_plan& plan);
};

// Shared incremental decoder/validator for inbound HTTP/2 and HTTP/3 request heads.
// Validate each field before appending to the event's owned buffer.
class binary_request_head_decoder final {
public:
    struct completion_options final {
        bool stream_ended_;
        bool enable_connect_protocol_;
    };

    binary_request_head_decoder(http_stream_id stream_id, http_protocol_version version, bool early_data = false) noexcept;

    [[nodiscard]] bool accept_header(std::string_view name, std::string_view value, http_request_target_policy target_policy);
    [[nodiscard]] bool finalize(completion_options options);

    [[nodiscard]] http_known_method known_method() const noexcept {
        return event_.known_method_;
    }
    [[nodiscard]] bool has_content_length() const noexcept {
        return content_length_.value().has_value();
    }
    [[nodiscard]] const http_stream_request_head_event& head() const& noexcept RUVIA_LIFETIMEBOUND {
        return event_;
    }
    const http_stream_request_head_event& head() const&& = delete;
    [[nodiscard]] http_header_block extract_push_headers() const;
    [[nodiscard]] http_stream_request_head_event take_event() && noexcept {
        return std::move(event_);
    }

private:
    [[nodiscard]] bool append_cookie(std::string_view value);

    http_stream_request_head_event event_;
    request_field_state request_fields_{request_field_framing::binary, http_field_list_role::recipient};
    http_content_length_state content_length_;
    bool authority_is_host_{false};
    // Non-HTTP schemes can carry a present but empty :path.
    bool has_path_{false};
    bool regular_seen_{false};
};

enum class http_remote_content_accounting_result : std::uint8_t {
    deliver,
    discard,
    counter_overflow,
    invalid_message,
};

// The head owns representation metadata. Only a content-bearing message
// binds its DATA total to Content-Length (RFC 9113 §8.1.1 / RFC 9114 §4.1.2).
class http_remote_content_state final {
public:
    enum class delivery : std::uint8_t { content,
        discard,
        metadata_only };

    explicit constexpr http_remote_content_state(std::optional<std::uint64_t> length = std::nullopt, delivery mode = delivery::content) noexcept :
        limit_(mode == delivery::metadata_only ? 0 : length.value_or((std::numeric_limits<std::uint64_t>::max)())),
        mode_(mode),
        exact_(mode != delivery::metadata_only && length.has_value()) {}

    [[nodiscard]] http_remote_content_accounting_result account(std::size_t bytes) noexcept {
        if (bytes > limit_ - received_) {
            // HTTP/2 distinguishes counter overflow from a framing error.
            if (bytes > (std::numeric_limits<std::uint64_t>::max)() - received_) {
                return http_remote_content_accounting_result::counter_overflow;
            }
            return http_remote_content_accounting_result::invalid_message;
        }
        received_ += bytes;
        return mode_ == delivery::content ? http_remote_content_accounting_result::deliver : http_remote_content_accounting_result::discard;
    }

    [[nodiscard]] constexpr http_message_content_semantics message_content_semantics() const noexcept {
        return mode_ == delivery::metadata_only ? http_message_content_semantics::metadata_only : http_message_content_semantics::content;
    }

    [[nodiscard]] constexpr bool can_deliver_more() const noexcept {
        return mode_ == delivery::content && (!exact_ || received_ < limit_);
    }

    [[nodiscard]] constexpr bool terminal_length_valid() const noexcept {
        return !exact_ || received_ == limit_;
    }

private:
    std::uint64_t limit_;
    std::uint64_t received_{0};
    delivery mode_;
    bool exact_;
};

// Shared incremental decoder/validator for inbound HTTP/2 and HTTP/3 response heads.
class binary_response_head_decoder final {
public:
    binary_response_head_decoder(http_protocol_version version, http_known_method request_method) noexcept :
        version_(version),
        request_method_(request_method) {}

    [[nodiscard]] bool accept_header(std::string_view name, std::string_view value) {
        if (name.empty()) {
            return false;
        }
        if (name.front() == ':') {
            if (name != ":status" || status_.has_value()) {
                return false;
            }
            // RFC 9110 §15: a received 000..099 or 600..999 is processed as a 5xx response.
            const auto parsed = http_received_status::try_parse(value);
            if (!parsed || parsed->status() == http_status::switching_protocols) {
                return false;
            }
            status_ = *parsed;
            content_semantics_ = classify_http_response_content_semantics(request_method_, parsed->status());
            return true;
        }
        if (!status_) {
            return false;
        }
        const auto field = parse_binary_field_name(name);
        if (!field || field->forbidden_in_binary_response() || !is_valid_http_header_value(value)) {
            return false;
        }
        if (!status_->status().is_informational() && content_semantics_ != http_response_content_semantics::connect_tunnel && field->kind_ == http_field_kind::content_length) {
            if (content_length_.parse_field(value) != http_content_length_parse_status::ok) {
                return false;
            }
        }
        if (fields_.size() >= max_http_header_fields) {
            return false;
        }
        if (fields_.empty()) {
            fields_.reserve(16, (std::max)(std::size_t{256}, name.size() + value.size()));
        } else {
            http_header_block_access::reserve_append(fields_, 1, name.size() + value.size());
        }
        http_header_block_access::append_reserved(fields_, name, value);
        return true;
    }

    [[nodiscard]] std::optional<http_received_status> status() const noexcept {
        return status_;
    }
    [[nodiscard]] bool is_informational() const noexcept {
        return status_.has_value() && status_->status().is_informational();
    }
    [[nodiscard]] http_response_content_semantics content_semantics() const noexcept {
        return content_semantics_;
    }

    [[nodiscard]] std::optional<http_client_response_head> finalize_informational(bool stream_ended) {
        if (!is_informational() || stream_ended) {
            return std::nullopt;
        }
        auto head = http_client_response_head_access::make(*status_, version_);
        if (!fields_.empty()) {
            http_client_response_head_access::headers(head) = std::move(fields_);
        }
        return head;
    }

    struct final_response final {
        http_client_response_head head_;
        http_remote_content_state content_;
    };

    [[nodiscard]] std::optional<final_response> finalize_final(bool stream_ended) {
        if (!status_.has_value() || status_->status().is_informational()) {
            return std::nullopt;
        }
        // A 205 sender MUST NOT generate content (RFC 9110 §15.3.6), but
        // the receiver still accounts for framed bytes before discarding them.
        // HEAD metadata and successful CONNECT tunnels take precedence.
        using delivery = http_remote_content_state::delivery;
        auto mode = delivery::content;
        if (content_semantics_ == http_response_content_semantics::without_content) {
            mode = delivery::metadata_only;
        } else if (content_semantics_ == http_response_content_semantics::with_content && status_->status() == http_status::reset_content) {
            mode = delivery::discard;
        }
        const auto length = content_length_.value();
        const http_remote_content_state content(length, mode);
        if (stream_ended && !content.terminal_length_valid()) {
            return std::nullopt;
        }
        auto head = http_client_response_head_access::make(*status_, version_);
        if (length) {
            http_client_response_head_access::content_length(head, *length);
        }
        if (!fields_.empty()) {
            http_client_response_head_access::headers(head) = std::move(fields_);
        }
        return final_response{std::move(head), content};
    }

private:
    http_header_block fields_;
    http_content_length_state content_length_;
    std::optional<http_received_status> status_;
    http_protocol_version version_;
    http_known_method request_method_;
    http_response_content_semantics content_semantics_{http_response_content_semantics::with_content};
};

// Bound once at section start. HPACK and QPACK account for decoded bytes
// before dispatch because their overflow and aborted-stream rules differ.
using binary_header_decoder = std::variant<std::monostate, binary_request_head_decoder, binary_response_head_decoder, binary_trailer_decoder>;

[[nodiscard]] inline bool accept_binary_header(binary_header_decoder& decoder, http_connection_role receiver, std::string_view name, std::string_view value, http_request_target_policy target_policy) {
    if (auto* request = std::get_if<binary_request_head_decoder>(&decoder)) {
        return request->accept_header(name, value, target_policy);
    }
    if (auto* response = std::get_if<binary_response_head_decoder>(&decoder)) {
        return response->accept_header(name, value);
    }
    return std::get<binary_trailer_decoder>(decoder).accept_header(receiver, name, value);
}

[[nodiscard]] inline http_request_head_view make_websocket_connect_head_view(std::string_view scheme, std::string_view authority, std::string_view target, borrowed_http_headers headers, http_request_field_source source) noexcept {
    return {
        .method_ = "CONNECT",
        .protocol_ = "websocket",
        .scheme_ = scheme,
        .authority_ = authority,
        .target_ = target,
        .headers_ = headers,
        .field_source_ = source,
    };
}

}  // namespace ruvia::detail
