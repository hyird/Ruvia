#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <deque>
#include <memory>
#include <optional>
#include <string_view>

#include "client/pool/http_client_alt_svc.h"
#include "client/pool/http_client_config_storage.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_connection_advertisement.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_message.h"
#include "ruvia/worker_ref.h"

namespace ruvia::detail {

class http_client_advertisement_memory;
struct http_client_route;

// Bounded per-pool queue of retained HTTP/2 / HTTP/3 ORIGIN and ALTSVC
// connection advertisements, accounting for retained bytes on the owning worker.
class http_client_advertisement_queue final {
public:
    http_client_advertisement_queue(const worker_ref& worker_value, http_client_advertisement_config config);
    http_client_advertisement_queue(worker_ref&&, http_client_advertisement_config) = delete;
    ~http_client_advertisement_queue();
    http_client_advertisement_queue(const http_client_advertisement_queue&) = delete;
    http_client_advertisement_queue& operator=(const http_client_advertisement_queue&) = delete;

    void retain(std::size_t slot, http_protocol_version protocol, http_origin_advertisement&& origins);
    void retain(std::size_t slot, const http_alternative_service_advertisement& service);
    [[nodiscard]] std::optional<http_client_advertisement> next();
    void retire() noexcept;
    [[nodiscard]] std::size_t dropped() const noexcept {
        return dropped_;
    }

private:
    struct retire_memory final {
        void operator()(http_client_advertisement_memory* memory) const noexcept;
    };

    void require_current() const noexcept;
    [[nodiscard]] bool admit(std::size_t bytes) noexcept;
    const worker_ref& worker_;
    http_client_advertisement_config config_;
    std::unique_ptr<http_client_advertisement_memory, retire_memory> memory_;
    std::deque<http_client_advertisement> pending_;
    std::size_t dropped_{};
};

// Value-composed advertisement inbox owned by http_client_pool: combines the
// application-visible ORIGIN/ALTSVC advertisement queue with the HTTP/3
// Alt-Svc discovery cache when HTTP/3 is compiled in.
class client_advertisement_inbox final {
public:
    client_advertisement_inbox(const worker_ref& worker_value, http_client_advertisement_config config) :
        queue_(worker_value, config) {}
    client_advertisement_inbox(worker_ref&&, http_client_advertisement_config) = delete;
    client_advertisement_inbox(const client_advertisement_inbox&) = delete;
    client_advertisement_inbox& operator=(const client_advertisement_inbox&) = delete;

    [[nodiscard]] std::optional<http_client_advertisement> next() {
        return queue_.next();
    }

    [[nodiscard]] http_client_advertisement_queue& queue() noexcept {
        return queue_;
    }

    [[nodiscard]] std::size_t dropped() const noexcept {
        return queue_.dropped();
    }

    void retire() noexcept {
        queue_.retire();
#ifdef RUVIA_ENABLE_HTTP3
        alt_svc_cache_.clear();
#endif
    }

    void observe_alt_svc(const http_client_config_storage& config, const http_client_route& route, const http_header_range_view& fields, std::optional<std::time_t> request_time = std::nullopt);

#ifdef RUVIA_ENABLE_HTTP3
    [[nodiscard]] bool can_observe_alt_svc(const http_client_config_storage& config, const http_client_route& route) const noexcept;
    [[nodiscard]] bool has_alt_svc() const noexcept {
        return !alt_svc_cache_.empty();
    }
    [[nodiscard]] std::optional<http_client_alt_svc_selection> select_alt_svc(const http_client_route& route) {
        return alt_svc_cache_.select(route);
    }
    void mark_alt_svc_broken(const http_client_route& route, std::string_view dial_host, std::uint16_t port) noexcept {
        alt_svc_cache_.mark_broken(route, dial_host, port);
    }
#endif

private:
    http_client_advertisement_queue queue_;
#ifdef RUVIA_ENABLE_HTTP3
    http_client_alt_svc_cache alt_svc_cache_{};
#endif
};

}  // namespace ruvia::detail
