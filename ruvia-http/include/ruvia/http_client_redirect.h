#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

#include <tl/expected.hpp>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_message.h"
#include "ruvia/http_status.h"
#include "ruvia/http_uri.h"

namespace ruvia {
// Outbound HTTP redirect protocol helpers.
//
// These values contain no transport policy: redirect limits, cross-origin
// authorization, connection selection, and retries remain owned by the external
// I/O runtime. The helpers only classify HTTP response fields, apply the RFC
// method/content rewrite rules, and resolve one HTTP(S) URI-reference.
// A dropped representation also requires omitting its content-specific fields
// when constructing the redirected request (RFC 9110 Section 15.4).
enum class http_client_redirect_request_action : std::uint8_t {
    preserve,
    drop_content,
    get_without_content,
};

[[nodiscard]] http_client_redirect_request_action plan_http_client_redirect_request(std::string_view method, http_status_code status) noexcept;

// This classification has no alternative-specific payload, so an enum is the
// complete result rather than a status coupled to unrelated fields.
enum class http_client_origin_authority_status : std::uint8_t {
    same_origin,
    different_origin,
    invalid_authority,
};

// Compares effective ports and URI hosts. IPv6 literals compare by address,
// independent of zero compression, leading zeros or an embedded IPv4 tail.
// Other hosts retain URI case/percent-encoding equivalence; no DNS lookup.
[[nodiscard]] http_client_origin_authority_status classify_http_client_origin_authority(const http_origin_view& origin, std::string_view authority) noexcept;

enum class http_client_redirect_resolution_error : std::uint8_t {
    invalid_current_target,
    invalid_location,
    // The Location names a scheme this client cannot follow (anything other
    // than http/https). The response itself is well-formed; the I/O owner
    // decides whether to surface the response or fail the exchange.
    unsupported_scheme,
};

struct http_client_redirect_target_options final {
    borrowed_text current_target_{};
    borrowed_text location_{};
    http_request_target_policy request_target_policy_{http_request_target_policy::strict_rfc3986};
};

// A followable redirect destination: the resolved origin plus the origin-form
// target on that origin. `cross_origin()` is true whenever the destination
// scheme/host/port triple differs from the request origin; RFC 9110 Section
// 15.4 and the fetch specification require the I/O owner to drop credentials
// (Authorization, Proxy-Authorization, cookie material not scoped to the new
// origin) before following a cross-origin redirect.
class http_client_resolved_redirect final {
public:
    http_client_resolved_redirect(const http_client_resolved_redirect&) = delete;
    http_client_resolved_redirect& operator=(const http_client_resolved_redirect&) = delete;
    http_client_resolved_redirect(http_client_resolved_redirect&&) noexcept = default;
    http_client_resolved_redirect& operator=(http_client_resolved_redirect&&) = delete;

    [[nodiscard]] std::string_view target() const& noexcept RUVIA_LIFETIMEBOUND {
        return target_;
    }
    std::string_view target() const&& = delete;

    // The resolved URI before projecting an empty path to "/" in target().
    // OPTIONS distinguishes these two cases (RFC 9110 §4.2.3).
    [[nodiscard]] bool has_path() const noexcept {
        return has_path_;
    }

    // Transfers the target, leaving the origin and its classification unchanged.
    [[nodiscard]] std::string take_target() && noexcept {
        return std::exchange(target_, {});
    }

    [[nodiscard]] http_scheme scheme() const noexcept {
        return scheme_;
    }

    // RFC 3986 uri-host of the destination; IP literals keep their brackets,
    // matching the http_origin_view factory contract.
    [[nodiscard]] std::string_view host() const& noexcept RUVIA_LIFETIMEBOUND {
        return host_;
    }
    std::string_view host() const&& = delete;
    // Transfers the host string, leaving the stored host empty.
    [[nodiscard]] std::string take_host() && noexcept {
        return std::exchange(host_, {});
    }

    [[nodiscard]] port_number port() const noexcept {
        return port_;
    }

    [[nodiscard]] bool cross_origin() const noexcept {
        return cross_origin_;
    }

    // Borrows host() storage: the returned origin is valid only while this
    // resolved redirect is alive.
    [[nodiscard]] http_origin_view origin() const& RUVIA_LIFETIMEBOUND;
    http_origin_view origin() const&& = delete;

private:
    friend tl::expected<http_client_resolved_redirect, http_client_redirect_resolution_error> resolve_http_client_redirect_target(const http_origin_view&, http_client_redirect_target_options);

    http_client_resolved_redirect(http_scheme scheme, std::string host, port_number port, std::string target, bool cross_origin, bool has_path) noexcept :
        scheme_(scheme),
        host_(std::move(host)),
        port_(port),
        target_(std::move(target)),
        cross_origin_(cross_origin),
        has_path_(has_path) {}

    http_scheme scheme_;
    std::string host_;
    port_number port_;
    std::string target_;
    bool cross_origin_;
    bool has_path_;
};

// Cross-origin-capable resolution: either one owned followable destination or
// one typed failure. A different http/https origin is a success alternative
// classified by cross_origin(); the I/O owner applies its own cross-origin
// policy (credential strip, TLS-downgrade refusal) on top of the classified
// destination.
[[nodiscard]] tl::expected<http_client_resolved_redirect, http_client_redirect_resolution_error> resolve_http_client_redirect_target(const http_origin_view& origin, http_client_redirect_target_options options);
}  // namespace ruvia
