#pragma once

#include <cstdint>
#include <string_view>
#include <type_traits>

#include "fields/http_field_kind.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_field_syntax.h"

namespace ruvia::detail {

// Spellings of every generated Connection field line. A sender of Upgrade
// lists the "Upgrade" connection option (RFC 9110 section 7.8); an HTTP/1.0
// persistent connection lists "keep-alive" (RFC 9112 section 9.3).
inline constexpr std::string_view http_connection_field_name = "Connection";
inline constexpr std::string_view http_connection_upgrade_option = "Upgrade";
inline constexpr std::string_view http_connection_keep_alive_option = "keep-alive";

enum class http_connection_option : std::uint8_t { close = 1U << 0,
    keep_alive = 1U << 1,
    upgrade = 1U << 2,
    te = 1U << 3 };

// A sender must not send an option naming a field intended for all recipients
// of the content (RFC 9110 section 7.6.1), nor one naming a field that frames
// (Content-Length, Transfer-Encoding) or routes the message: Host and the
// request-origin metadata Forwarded (RFC 7239), X-Forwarded-For,
// X-Forwarded-Proto and X-Forwarded-Host. A next hop honouring such an option
// strips the field before routing or client-address decisions consume it, so
// the nomination is refused as Pingora refuses it. Pseudo-header-shaped names
// are not tokens and already fail the list grammar. The recipient list
// (http_connection_option_names_protected_field) rejects the framing and Host
// nominations.
[[nodiscard]] inline bool http_connection_option_conflicts_with_managed_field(std::string_view option) noexcept {
    const auto& field = classify_http_field_name(option);
    switch (field.kind_) {
        case http_field_kind::other:
            if (http_ascii_equals_ignore_case(option, "X-Forwarded-Host")) {
                return true;
            }
            break;
        case http_field_kind::connection:
        case http_field_kind::upgrade:
        case http_field_kind::sec_websocket_extensions:
        case http_field_kind::te:
        case http_field_kind::proxy_authorization:
            return false;
        case http_field_kind::forwarded:
        case http_field_kind::x_forwarded_for:
        case http_field_kind::x_forwarded_proto:
        case http_field_kind::accept:
        case http_field_kind::accept_encoding:
        case http_field_kind::access_control_request_headers:
        case http_field_kind::access_control_request_method:
        case http_field_kind::authorization:
        case http_field_kind::content_encoding:
        case http_field_kind::content_length:
        case http_field_kind::content_type:
        case http_field_kind::transfer_encoding:
        case http_field_kind::cookie:
        case http_field_kind::expect:
        case http_field_kind::host:
        case http_field_kind::if_match:
        case http_field_kind::if_modified_since:
        case http_field_kind::if_none_match:
        case http_field_kind::if_range:
        case http_field_kind::if_unmodified_since:
        case http_field_kind::origin:
        case http_field_kind::range:
        case http_field_kind::sec_websocket_key:
        case http_field_kind::sec_websocket_protocol:
        case http_field_kind::sec_websocket_version:
        case http_field_kind::user_agent:
        case http_field_kind::trailer:
            return true;
    }
    const auto known_bit = field.response_bit_;
    return (known_bit & ~(response_header_connection | response_header_upgrade | response_header_keep_alive | response_header_proxy_connection)) != 0;
}

// Who parses a Connection field: its sender, or the recipient of a request or
// of a response, whose protected lists differ.
enum class http_connection_field_role : std::uint8_t {
    sender,
    request_recipient,
    response_recipient,
};

// The received options a recipient refuses. RFC 9110 section 7.6.1 forbids
// sending an option that names an end-to-end field, while a recipient only
// rejects options that make message framing or request target routing
// ambiguous if stripped by an intermediary:
// - every message: Content-Length and Transfer-Encoding;
// - a request also: Host.
// End-to-end fields such as Authorization, Cookie, Origin, or Set-Cookie
// remain prohibited for senders, not 400-rejected on receipt.
[[nodiscard]] inline bool http_connection_option_names_protected_field(std::string_view option, http_connection_field_role recipient) noexcept {
    switch (classify_http_field_name(option).kind_) {
        case http_field_kind::content_length:
        case http_field_kind::transfer_encoding:
            return true;
        case http_field_kind::host:
            return recipient == http_connection_field_role::request_recipient;
        default:
            return false;
    }
}

// Incremental parser for the logical Connection field value. Repeated field
// lines extend the same state, so a caller cannot accidentally let a later
// occurrence erase an earlier close/Upgrade/TE signal. A sender's options must
// not name a field the protocol layer manages: a hop-by-hop declaration must
// not strip framing, routing or end-to-end metadata from the message. A recipient
// rejects only options naming a protected field (see
// http_connection_option_names_protected_field). Empty list members are
// malformed for a sender and ignored by a recipient (RFC 9110 section 5.6.1).
class http_connection_options final {
public:
    [[nodiscard]] http_field_list_parse_status parse_field(std::string_view field_value, http_connection_field_role role) noexcept {
        auto parsed_bits = state_;
        // An explicitly present but empty Connection field is useless and cannot
        // be safely extended by a later generated option; the strict writer
        // contract therefore rejects it as well as any empty member.
        const auto status = http_visit_token_list(field_value, role == http_connection_field_role::sender ? http_field_list_role::sender : http_field_list_role::recipient, [&parsed_bits, role](std::string_view option) noexcept {
            if (role == http_connection_field_role::sender ? http_connection_option_conflicts_with_managed_field(option) : http_connection_option_names_protected_field(option, role)) {
                return false;
            }
            if (http_ascii_equals_ignore_case(option, "close")) {
                parsed_bits |= bit(http_connection_option::close);
            } else if (http_ascii_equals_ignore_case(option, http_connection_keep_alive_option)) {
                parsed_bits |= bit(http_connection_option::keep_alive);
            } else if (http_ascii_equals_ignore_case(option, http_connection_upgrade_option)) {
                parsed_bits |= bit(http_connection_option::upgrade);
            } else if (http_ascii_equals_ignore_case(option, "TE")) {
                parsed_bits |= bit(http_connection_option::te);
            }
            return true;
        });
        if (status == http_field_list_parse_status::ok) {
            state_ = static_cast<std::uint8_t>(parsed_bits | field_present_bit);
        }
        return status;
    }

    [[nodiscard]] bool has_field() const noexcept {
        return (state_ & field_present_bit) != 0;
    }

    [[nodiscard]] bool contains(http_connection_option option) const noexcept {
        return (state_ & bit(option)) != 0;
    }

    [[nodiscard]] bool close() const noexcept {
        return contains(http_connection_option::close);
    }

    [[nodiscard]] bool keep_alive() const noexcept {
        return contains(http_connection_option::keep_alive);
    }

    [[nodiscard]] bool upgrade() const noexcept {
        return contains(http_connection_option::upgrade);
    }

    [[nodiscard]] bool te() const noexcept {
        return contains(http_connection_option::te);
    }

private:
    static constexpr std::uint8_t field_present_bit = 1U << 7;

    [[nodiscard]] static constexpr std::uint8_t bit(http_connection_option option) noexcept {
        return static_cast<std::uint8_t>(option);
    }

    // Connection owns four recognised-token bits plus one orthogonal field
    // presence bit. Keeping them in one committed byte makes absent, present
    // empty/unknown, and present with recognised options impossible to tear.
    std::uint8_t state_{0};
};

static_assert(std::is_trivially_copyable_v<http_connection_options>);
static_assert(sizeof(http_connection_options) == 1);

enum class http_response_control_field_status : std::uint8_t {
    ok,
    invalid_connection,
    invalid_upgrade,
    te_forbidden,
};

// Sender control-field grammar shared by insertion and final head analysis.
// Keep the parsed state across repeated lines, but do not check the Upgrade
// association until construction of all Connection fields has finished.
[[nodiscard]] inline http_response_control_field_status parse_http_response_control_field(http_field_kind kind, std::string_view value, http_connection_options& connection_options, http_upgrade_protocols& upgrade_protocols) noexcept {
    switch (kind) {
        case http_field_kind::connection:
            return connection_options.parse_field(value, http_connection_field_role::sender) == http_field_list_parse_status::ok ? http_response_control_field_status::ok : http_response_control_field_status::invalid_connection;
        case http_field_kind::upgrade:
            return upgrade_protocols.parse_field(value, http_field_list_role::sender) == http_field_list_parse_status::ok ? http_response_control_field_status::ok : http_response_control_field_status::invalid_upgrade;
        case http_field_kind::te:
            return http_response_control_field_status::te_forbidden;
        default:
            return http_response_control_field_status::ok;
    }
}

[[nodiscard]] inline bool http_response_upgrade_pair_valid(const http_connection_options& connection_options, const http_upgrade_protocols& upgrade_protocols) noexcept {
    return !upgrade_protocols.has_field() || connection_options.upgrade();
}

enum class http_upgrade_match_mode : std::uint8_t {
    // At least one offered member matches target; other members are allowed.
    any_member,
    // Every member matches target (repeated target occurrences allowed).
    only_target,
    // Exactly one member across all Upgrade fields, and it matches target.
    single_target,
};

// Incremental scanner for one or more Upgrade header values against a target
// protocol. Unifies recipient/sender Upgrade field scanning across HTTP/1,
// WebSocket, and CONNECT-UDP handshakes.
class http_upgrade_protocol_matcher final {
public:
    constexpr explicit http_upgrade_protocol_matcher(http_upgrade_protocol target, http_upgrade_match_mode mode = http_upgrade_match_mode::any_member) noexcept :
        target_(target),
        mode_(mode) {}

    [[nodiscard]] http_field_list_parse_status observe(std::string_view value, http_field_list_role role) noexcept {
        return protocols_.parse_field(value, role, [this](const http_upgrade_protocol& protocol) noexcept {
            const bool matches = http_upgrade_protocol_equals(protocol, target_);
            if (mode_ == http_upgrade_match_mode::any_member) {
                matched_ = matched_ || matches;
                return true;
            }
            if (!matches || (mode_ == http_upgrade_match_mode::single_target && matched_)) {
                return false;
            }
            matched_ = true;
            return true;
        });
    }

    [[nodiscard]] bool has_field() const noexcept {
        return protocols_.has_field();
    }

    [[nodiscard]] bool matched() const noexcept {
        return protocols_.has_protocol() && matched_;
    }

private:
    http_upgrade_protocol target_;
    http_upgrade_protocols protocols_{};
    http_upgrade_match_mode mode_;
    bool matched_{false};
};

[[nodiscard]] inline bool http_upgrade_field_offers_protocol(std::string_view field_value, const http_upgrade_protocol& target, http_field_list_role role = http_field_list_role::recipient) noexcept {
    http_upgrade_protocol_matcher matcher(target, http_upgrade_match_mode::any_member);
    return matcher.observe(field_value, role) == http_field_list_parse_status::ok && matcher.matched();
}

}  // namespace ruvia::detail
