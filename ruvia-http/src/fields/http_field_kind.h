#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_message.h"

namespace ruvia::detail {

// One identity for wire classification, cached lookup and descriptor tags.
// Other has no cache slot; the remaining identities map to compact slots.
enum class http_field_kind : std::uint8_t { other,
    accept,
    accept_charset,
    accept_encoding,
    accept_language,
    accept_patch,
    accept_query,
    access_control_request_headers,
    access_control_request_method,
    authorization,
    cache_control,
    capsule_protocol,
    cdn_cache_control,
    connection,
    content_digest,
    content_encoding,
    content_language,
    content_length,
    content_location,
    content_range,
    content_type,
    cookie,
    date,
    early_data,
    etag,
    expect,
    from,
    host,
    if_match,
    if_modified_since,
    if_none_match,
    if_range,
    if_unmodified_since,
    last_modified,
    link,
    max_forwards,
    origin,
    priority,
    range,
    referer,
    repr_digest,
    sec_websocket_key,
    sec_websocket_protocol,
    sec_websocket_version,
    transfer_encoding,
    upgrade,
    user_agent,
    want_content_digest,
    want_repr_digest,
    forwarded,
    x_forwarded_for,
    x_forwarded_proto,
    sec_websocket_extensions,
    te,
    trailer,
    via,
    authentication_info,
    proxy_authentication_info,
    proxy_authorization,
    alt_svc,
    alt_used };

inline constexpr std::size_t http_field_kind_count = static_cast<std::uint8_t>(http_field_kind::alt_used) + 1;

[[nodiscard]] inline constexpr std::size_t http_field_kind_known_slot(http_field_kind kind) noexcept {
    const auto index = static_cast<std::size_t>(kind);
    return index == 0 ? http_field_kind_count : index - 1;
}

// Only known kinds have a bit, shared by the request index and field validator.
[[nodiscard]] inline constexpr std::uint64_t http_field_kind_known_bit(http_field_kind kind) noexcept {
    static_assert(http_field_kind_count - 1 <= std::numeric_limits<std::uint64_t>::digits);
    return std::uint64_t{1} << http_field_kind_known_slot(kind);
}

[[nodiscard]] inline constexpr std::uint64_t singleton_request_header_bit(http_field_kind kind) noexcept {
    switch (kind) {
        case http_field_kind::access_control_request_method:
        case http_field_kind::alt_used:
        case http_field_kind::authorization:
        case http_field_kind::proxy_authorization:
        case http_field_kind::capsule_protocol:
        case http_field_kind::content_location:
        case http_field_kind::content_range:
        case http_field_kind::content_type:
        case http_field_kind::referer:
        case http_field_kind::date:
        case http_field_kind::early_data:
        case http_field_kind::etag:
        case http_field_kind::from:
        case http_field_kind::last_modified:
        case http_field_kind::if_modified_since:
        case http_field_kind::if_range:
        case http_field_kind::if_unmodified_since:
        case http_field_kind::max_forwards:
        case http_field_kind::origin:
        case http_field_kind::range:
        case http_field_kind::sec_websocket_key:
        case http_field_kind::sec_websocket_version:
        case http_field_kind::user_agent:
            return http_field_kind_known_bit(kind);
        case http_field_kind::other:
        case http_field_kind::accept:
        case http_field_kind::accept_charset:
        case http_field_kind::accept_encoding:
        case http_field_kind::accept_language:
        case http_field_kind::accept_patch:
        case http_field_kind::accept_query:
        case http_field_kind::access_control_request_headers:
        case http_field_kind::alt_svc:
        case http_field_kind::cache_control:
        case http_field_kind::cdn_cache_control:
        case http_field_kind::content_digest:
        case http_field_kind::priority:
        case http_field_kind::repr_digest:
        case http_field_kind::want_content_digest:
        case http_field_kind::want_repr_digest:
        case http_field_kind::connection:
        case http_field_kind::content_encoding:
        case http_field_kind::content_language:
        case http_field_kind::content_length:
        case http_field_kind::cookie:
        case http_field_kind::expect:
        case http_field_kind::host:
        case http_field_kind::if_match:
        case http_field_kind::if_none_match:
        case http_field_kind::link:
        case http_field_kind::sec_websocket_protocol:
        case http_field_kind::transfer_encoding:
        case http_field_kind::upgrade:
        case http_field_kind::forwarded:
        case http_field_kind::x_forwarded_for:
        case http_field_kind::x_forwarded_proto:
        case http_field_kind::sec_websocket_extensions:
        case http_field_kind::te:
        case http_field_kind::trailer:
        case http_field_kind::via:
        case http_field_kind::authentication_info:
        case http_field_kind::proxy_authentication_info:
            return 0;
    }
    return 0;
}

inline constexpr std::uint32_t response_header_content_length = 1U << 0;
inline constexpr std::uint32_t response_header_content_encoding = 1U << 1;
inline constexpr std::uint32_t response_header_content_type = 1U << 2;
inline constexpr std::uint32_t response_header_connection = 1U << 3;
inline constexpr std::uint32_t response_header_vary = 1U << 4;
inline constexpr std::uint32_t response_header_date = 1U << 5;
inline constexpr std::uint32_t response_header_server = 1U << 6;
inline constexpr std::uint32_t response_header_cache_control = 1U << 7;
inline constexpr std::uint32_t response_header_transfer_encoding = 1U << 8;
inline constexpr std::uint32_t response_header_allow = 1U << 9;
inline constexpr std::uint32_t response_header_access_control_allow_origin = 1U << 10;
inline constexpr std::uint32_t response_header_access_control_allow_credentials = 1U << 11;
inline constexpr std::uint32_t response_header_access_control_allow_methods = 1U << 12;
inline constexpr std::uint32_t response_header_access_control_allow_headers = 1U << 13;
inline constexpr std::uint32_t response_header_access_control_max_age = 1U << 14;
inline constexpr std::uint32_t response_header_access_control_expose_headers = 1U << 15;
inline constexpr std::uint32_t response_header_accept_ranges = 1U << 16;
inline constexpr std::uint32_t response_header_content_range = 1U << 17;
inline constexpr std::uint32_t response_header_etag = 1U << 18;
inline constexpr std::uint32_t response_header_last_modified = 1U << 19;
inline constexpr std::uint32_t response_header_location = 1U << 20;
inline constexpr std::uint32_t response_header_set_cookie = 1U << 21;
inline constexpr std::size_t response_known_header_count = 22;
inline constexpr std::uint32_t response_header_upgrade = 1U << 22;
inline constexpr std::uint32_t response_header_trailer = 1U << 23;
inline constexpr std::uint32_t response_header_keep_alive = 1U << 24;
inline constexpr std::uint32_t response_header_proxy_connection = 1U << 25;
inline constexpr std::uint32_t response_header_accept = 1U << 26;
inline constexpr std::uint32_t response_header_accept_encoding = 1U << 27;
inline constexpr std::uint32_t response_header_age = 1U << 28;
inline constexpr std::uint32_t response_header_expires = 1U << 29;
inline constexpr std::uint32_t response_header_retry_after = 1U << 30;
inline constexpr std::uint32_t response_header_capsule_protocol = 1U << 31;
inline constexpr std::uint32_t last_response_header_bit = response_header_capsule_protocol;
inline constexpr auto response_cors_lists = response_header_access_control_allow_methods | response_header_access_control_allow_headers | response_header_access_control_expose_headers;

[[nodiscard]] inline constexpr std::size_t response_known_header_slot(std::uint32_t bit) noexcept {
    constexpr std::uint32_t known_mask = (1U << response_known_header_count) - 1U;
    if (bit == 0 || (bit & ~known_mask) != 0 || (bit & (bit - 1U)) != 0) {
        return response_known_header_count;
    }
    return static_cast<std::size_t>(std::countr_zero(bit));
}

[[nodiscard]] inline bool response_header_append_forbidden(std::uint32_t bit) noexcept {
    constexpr auto singletons = response_header_content_length | response_header_content_type | response_header_date | response_header_server | response_header_transfer_encoding |
        response_header_access_control_allow_origin | response_header_access_control_allow_credentials | response_header_access_control_max_age | response_header_content_range |
        response_header_etag | response_header_last_modified | response_header_location | response_header_age | response_header_expires | response_header_retry_after | response_header_capsule_protocol;
    return (bit & singletons) != 0;
}

// RFC 9530 §§2–4: only the integrity fields, not preferences, can be trailers.
[[nodiscard]] constexpr bool is_integrity_field(http_field_kind kind) noexcept {
    return kind == http_field_kind::content_digest || kind == http_field_kind::repr_digest;
}

[[nodiscard]] constexpr bool is_dictionary_field(http_field_kind kind) noexcept {
    return is_integrity_field(kind) || kind == http_field_kind::want_content_digest || kind == http_field_kind::want_repr_digest ||
        kind == http_field_kind::priority || kind == http_field_kind::cdn_cache_control;
}

[[nodiscard]] constexpr bool is_request_credential_field(http_field_kind kind) noexcept {
    return kind == http_field_kind::authorization || kind == http_field_kind::proxy_authorization || kind == http_field_kind::cookie;
}

// RFC 9110 §2.2 restricts generation, not receipt or forwarding. A field's
// direction is independent of its lookup slots and its trailer semantics.
enum class http_header_use : std::uint8_t { both,
    request,
    response };

// Registry entries have static storage. An empty name denotes an extension;
// only registered names can outlive the input without a backend copy.
struct http_field_classification final {
    std::string_view name_{};
    http_field_kind kind_{http_field_kind::other};
    http_header_use use_{http_header_use::both};
    std::uint32_t response_bit_{0};

    // A match already proves token syntax, including for mixed case.
    [[nodiscard]] bool valid_name(std::string_view input) const noexcept {
        return !name_.empty() || is_valid_http_header_name(input);
    }

    // Section-local identity, not a response lookup slot. The two unindexed
    // singletons must obey the same rules on append, emission and refresh.
    [[nodiscard]] std::uint64_t response_singleton_bit() const noexcept {
        if (response_bit_ != 0) {
            return response_header_append_forbidden(response_bit_) ? response_bit_ : 0;
        }
        if (kind_ == http_field_kind::content_location) {
            return std::uint64_t{1} << 32;
        }
        return name_ == "content-disposition" ? std::uint64_t{1} << 33 : 0;
    }

    // RFC 7541 §7.1.3 / RFC 9204 §4.2.1.
    [[nodiscard]] constexpr bool never_indexed() const noexcept {
        return is_request_credential_field(kind_) || response_bit_ == response_header_set_cookie;
    }

    // RFC 9113 §8.2.2 / RFC 9114 §4.2. The response bit also identifies
    // Keep-Alive and Proxy-Connection, which have no request cache slot.
    [[nodiscard]] constexpr bool connection_specific() const noexcept {
        constexpr auto mask = response_header_connection | response_header_keep_alive | response_header_proxy_connection | response_header_transfer_encoding | response_header_upgrade;
        return (response_bit_ & mask) != 0;
    }

    [[nodiscard]] constexpr bool forbidden_in_binary_response() const noexcept {
        return connection_specific() || kind_ == http_field_kind::te;
    }

    [[nodiscard]] constexpr bool managed_by_request_writer() const noexcept {
        return connection_specific() || kind_ == http_field_kind::te || kind_ == http_field_kind::host || kind_ == http_field_kind::content_length || kind_ == http_field_kind::trailer || kind_ == http_field_kind::expect;
    }
};

[[nodiscard]] const http_field_classification& classify_http_field_name(std::string_view name) noexcept;
// Null denotes invalid wire syntax, not an unregistered lowercase token.
[[nodiscard]] const http_field_classification* parse_binary_field_name(std::string_view name) noexcept;
[[nodiscard]] const http_field_classification& response_known_header(std::uint32_t known_bit) noexcept;

[[nodiscard]] constexpr bool is_valid_http_protocol_version(http_protocol_version version) noexcept {
    switch (version) {
        case http_protocol_version::http10:
        case http_protocol_version::http11:
        case http_protocol_version::http2:
        case http_protocol_version::http3:
            return true;
    }
    return false;
}

}  // namespace ruvia::detail
