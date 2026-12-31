#include "client/pool/http_client_alt_svc.h"

#ifdef RUVIA_ENABLE_HTTP3

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "client/exchange/http_client_request_storage.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/detail/http_uri_host.h"
#include "ruvia/http_alt_svc.h"
#include "ruvia/http_cache.h"
#include "ruvia/timeout_duration.h"

namespace ruvia::detail {
namespace {

constexpr std::chrono::minutes alternative_service_retry_delay{5};

}  // namespace

std::string_view http_client_alt_svc_dial_host(std::string_view advertised_host, std::string_view origin_dial_host) noexcept {
    if (advertised_host.empty()) {
        return origin_dial_host;
    }
    return advertised_host.starts_with('[') ? advertised_host.substr(1, advertised_host.size() - 2) : advertised_host;
}

bool http_client_alt_svc_cache::entry::names_route(const http_client_route& route) const noexcept {
    // The pool fixes the scheme. A shared dial target and SNI do not imply a shared origin.
    return origin_port_ == route.origin_.port().value() && route_port_ == route.dial_port_ && http_uri_host_equals(origin_host_, route.origin_.host()) && http_ascii_equals_ignore_case(route_host_, route.dial_host_) && http_ascii_equals_ignore_case(server_name_, route.server_name_);
}

bool http_client_alt_svc_cache::entry::dials(std::string_view host, std::uint16_t port) const noexcept {
    return service_.port_ == port && http_ascii_equals_ignore_case(http_client_alt_svc_dial_host(service_.advertised_host_, route_host_), host);
}

void http_client_alt_svc_cache::observe(const http_client_route& route, const http_header_range_view& fields, std::size_t max_entries, std::optional<std::time_t> request_time) {
    const auto parsed = parse_http_alt_svc(fields);
    if (!parsed.present_) {
        return;
    }
    const auto names_route = [&route](const entry& service) noexcept {
        return service.names_route(route);
    };
    if (parsed.clear_) {
        std::erase_if(entries_, names_route);
        return;
    }
    std::vector<entry> previous;
    previous.reserve(static_cast<std::size_t>(std::ranges::count_if(entries_, names_route)));
    auto retained = entries_.begin();
    for (auto position = entries_.begin(); position != entries_.end(); ++position) {
        if (names_route(*position)) {
            previous.push_back(std::move(*position));
        } else {
            if (retained != position) {
                *retained = std::move(*position);
            }
            ++retained;
        }
    }
    entries_.erase(retained, entries_.end());
    std::size_t unrelated = entries_.size();
    std::optional<std::uint64_t> response_age;
    std::chrono::steady_clock::time_point observed_at;
    for (const auto& candidate : parsed.entries_) {
        if (unrelated == 0 && entries_.size() == max_entries) {
            break;
        }
        if (candidate.protocol_id_ != "h3" || candidate.max_age_ == 0) {
            continue;
        }
        const auto dial_host = http_client_alt_svc_dial_host(candidate.host_, route.dial_host_);
        if (dial_host.size() > 253) {
            continue;
        }
        if (!response_age) {
            observed_at = std::chrono::steady_clock::now();
            response_age = 0;
            if (request_time) {
                const auto received = std::time(nullptr);
                response_age = compute_http_cache_age(fields, *request_time, received, received);
            }
        }
        if (candidate.max_age_ <= *response_age) {
            continue;
        }
        const auto expires = deadline_after(observed_at, std::chrono::duration<std::uint64_t, std::chrono::seconds::period>(candidate.max_age_ - *response_age));
        if (entries_.size() == max_entries) {
            const auto unrelated_end = entries_.begin() + static_cast<std::ptrdiff_t>(unrelated);
            entries_.erase(std::ranges::min_element(entries_.begin(), unrelated_end, {}, &entry::used_));
            --unrelated;
        }
        const auto port = candidate.port_.value();
        entry item{
            .origin_host_ = std::string(route.origin_.host()),
            .route_host_ = std::string(route.dial_host_),
            .server_name_ = std::string(route.server_name_),
            .origin_port_ = route.origin_.port().value(),
            .route_port_ = route.dial_port_,
            .service_ = {.advertised_host_ = candidate.host_, .port_ = port},
            .expires_ = expires,
            .used_ = ++clock_,
        };
        for (const auto& failed : previous) {
            if (failed.dials(dial_host, port)) {
                item.broken_until_ = failed.broken_until_;
            }
        }
        entries_.push_back(std::move(item));
    }
}

std::optional<http_client_alt_svc_selection> http_client_alt_svc_cache::select(const http_client_route& route, std::chrono::steady_clock::time_point now) {
    std::erase_if(entries_, [now](const entry& service) noexcept {
        return service.expires_ <= now;
    });
    for (auto& service : entries_) {
        if (service.broken_until_ <= now && service.names_route(route)) {
            service.used_ = ++clock_;
            return service.service_;
        }
    }
    return std::nullopt;
}

void http_client_alt_svc_cache::mark_broken(const http_client_route& route, std::string_view dial_host, std::uint16_t port) noexcept {
    const auto broken_until = deadline_after(alternative_service_retry_delay);
    for (auto& service : entries_) {
        if (service.dials(dial_host, port) && service.names_route(route)) {
            service.broken_until_ = broken_until;
        }
    }
}

void http_client_alt_svc_cache::remove(const http_client_route& route, const http_client_alt_svc_selection& alternative) noexcept {
    const auto host = alternative.host(route.origin_.host());
    std::erase_if(entries_, [&route, &alternative, host](const entry& item) noexcept {
        return item.service_.port_ == alternative.port_ && item.names_route(route) && http_uri_host_equals(item.service_.host(item.origin_host_), host);
    });
}

void http_client_alt_svc_cache::clear() noexcept {
    std::vector<entry>{}.swap(entries_);
}

}  // namespace ruvia::detail

#endif
