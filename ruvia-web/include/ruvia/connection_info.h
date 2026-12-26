#pragma once

#include <cstdint>
#include <optional>
#include <string_view>
#include <type_traits>
#include <variant>

#include "ruvia/connection_transport.h"
#include "ruvia/http_message.h"
#include "ruvia/ip_address.h"
#include "ruvia/lifetimebound.h"

namespace ruvia {

namespace detail {
class connection_context_services;
class context_services;
}  // namespace detail

// Runtime connection metadata associated with a Web request. This information
// comes from the server adapter rather than from the HTTP message bytes, so it
// intentionally lives outside http_request and context_request.
class connection_info final {
public:
    [[nodiscard]] constexpr std::uint64_t connection_id() const noexcept {
        return endpoints_.connection_id();
    }
    [[nodiscard]] constexpr ip_endpoint local() const noexcept {
        return endpoints_.local();
    }
    [[nodiscard]] constexpr ip_endpoint remote() const noexcept {
        return endpoints_.remote();
    }
    [[nodiscard]] constexpr connection_endpoints endpoint_snapshot() const noexcept {
        return endpoints_;
    }

    // Who the request is from. Equal to remote() unless the peer is a configured
    // trusted proxy AND it sent a forwarding header, in which case it is what
    // that header names. Never derived from an untrusted peer's headers: those
    // are attacker-controlled, so with no trusted proxy configured this is
    // always the direct peer.
    //
    // This, not remote(), is what rate limiting keys on and what an access log
    // should record.
    [[nodiscard]] constexpr ip_endpoint client() const noexcept {
        return client_;
    }

    // Whether client()/scheme() came from a forwarding header rather than from
    // the transport. False for every request whose peer is not trusted.
    [[nodiscard]] constexpr bool via_trusted_proxy() const noexcept {
        return via_trusted_proxy_;
    }

    // https when the request reached the client over TLS -- including TLS the
    // proxy terminated and reported with X-Forwarded-Proto -- and http
    // otherwise. tls() describes only THIS hop, so a Secure cookie or an HSTS
    // header must be decided from this instead: behind a TLS-terminating proxy
    // the server's own transport is plaintext while the client's is not.
    [[nodiscard]] constexpr http_scheme scheme() const noexcept {
        return scheme_;
    }

    [[nodiscard]] constexpr const plain_connection_transport* plain() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<plain_connection_transport>(&transport_);
    }
    const plain_connection_transport* plain() const&& = delete;

    [[nodiscard]] constexpr const tls_connection_transport* tls() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<tls_connection_transport>(&transport_);
    }
    const tls_connection_transport* tls() const&& = delete;

private:
    friend class detail::connection_context_services;
    friend class detail::context_services;

    using transport_type = std::variant<plain_connection_transport, tls_connection_transport>;

    connection_info(const connection_endpoints& endpoints, std::string_view remote_text, transport_type transport, http_scheme scheme) noexcept :
        endpoints_(endpoints),
        remote_text_(remote_text),
        client_(endpoints.remote()),
        transport_(transport),
        scheme_(scheme) {}

    [[nodiscard]] static connection_info plain(const connection_endpoints& endpoints, std::string_view remote_text, http_scheme scheme = http_scheme::http) noexcept {
        return connection_info(endpoints, remote_text, plain_connection_transport{}, scheme);
    }

    [[nodiscard]] static connection_info tls(const connection_endpoints& endpoints, std::string_view remote_text, const tls_connection_transport& transport) noexcept {
        return connection_info(endpoints, remote_text, transport, http_scheme::https);
    }

    // Applied only after the peer has been matched against the configured
    // trusted set. An empty scheme leaves the transport-derived value.
    constexpr void apply_forwarded(const ip_address& client_address, std::optional<http_scheme> forwarded_scheme) noexcept {
        client_ = ip_endpoint(client_address, 0);
        via_trusted_proxy_ = true;
        if (forwarded_scheme.has_value()) {
            scheme_ = *forwarded_scheme;
        }
    }

    // The transport's own facts replace the provisional ones; a forwarded
    // client stays.
    constexpr void assign_endpoints(const connection_endpoints& endpoints) noexcept {
        endpoints_ = endpoints;
        if (!via_trusted_proxy_) {
            client_ = remote();
        }
    }

    connection_endpoints endpoints_;
    std::string_view remote_text_;
    ip_endpoint client_;
    transport_type transport_;
    http_scheme scheme_;
    bool via_trusted_proxy_{false};
};

static_assert(std::is_nothrow_copy_constructible_v<connection_info>);
static_assert(std::is_nothrow_move_constructible_v<connection_info>);
static_assert(std::is_nothrow_copy_assignable_v<connection_info>);
static_assert(std::is_nothrow_move_assignable_v<connection_info>);

}  // namespace ruvia
