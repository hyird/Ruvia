#pragma once

#ifdef RUVIA_ENABLE_HTTP3

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ruvia/http_header_views.h"

namespace ruvia::detail {

struct http_client_route;

struct http_client_alt_svc_selection final {
    [[nodiscard]] std::string_view host(std::string_view origin_host) const noexcept {
        return advertised_host_.empty() ? origin_host : std::string_view(advertised_host_);
    }

    std::string advertised_host_{};
    std::uint16_t port_{0};
};

[[nodiscard]] std::string_view http_client_alt_svc_dial_host(std::string_view advertised_host, std::string_view origin_dial_host) noexcept;

// Bounded per-pool Alt-Svc cache for HTTP/3 discovery, freshness accounting,
// LRU eviction across routes, and temporary broken-alternative cooldowns.
class http_client_alt_svc_cache final {
public:
    [[nodiscard]] bool empty() const noexcept {
        return entries_.empty();
    }

    void observe(const http_client_route& route, const http_header_range_view& fields, std::size_t max_entries, std::optional<std::time_t> request_time = std::nullopt);

    [[nodiscard]] std::optional<http_client_alt_svc_selection> select(const http_client_route& route, std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());

    void mark_broken(const http_client_route& route, std::string_view dial_host, std::uint16_t port) noexcept;
    void remove(const http_client_route& route, const http_client_alt_svc_selection& alternative) noexcept;

    void clear() noexcept;

private:
    struct entry final {
        [[nodiscard]] bool names_route(const http_client_route& route) const noexcept;
        [[nodiscard]] bool dials(std::string_view host, std::uint16_t port) const noexcept;

        std::string origin_host_;
        std::string route_host_;
        std::string server_name_;
        std::uint16_t origin_port_;
        std::uint16_t route_port_;
        http_client_alt_svc_selection service_;
        std::chrono::steady_clock::time_point expires_;
        std::chrono::steady_clock::time_point broken_until_{(std::chrono::steady_clock::time_point::min)()};
        std::uint64_t used_;
    };

    std::vector<entry> entries_{};
    std::uint64_t clock_{0};
};

}  // namespace ruvia::detail

#endif
