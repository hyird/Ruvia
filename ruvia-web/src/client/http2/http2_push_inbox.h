#pragma once

#ifdef RUVIA_ENABLE_HTTP2

#include <cstddef>
#include <deque>
#include <memory>
#include <optional>

#include "ruvia/http2_push.h"
#include "ruvia/http_client.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"

namespace ruvia::detail {

class http_client_connection;
class http_client_pool;

// Value-composed HTTP/2 server-push inbox owned by http_client_pool: enforces
// queued/concurrent push limits, drives accepted push streams to completion,
// and exposes received/rejected counters and consumer dequeue.
class http2_push_inbox final {
public:
    http2_push_inbox() noexcept = default;
    http2_push_inbox(const http2_push_inbox&) = delete;
    http2_push_inbox& operator=(const http2_push_inbox&) = delete;

    void accept(http_client_pool& pool, http_client_connection& connection, http2_push_promise_event&& promise);
    [[nodiscard]] std::optional<http_client_push> next(const worker_ref& worker);
    void clear() noexcept {
        pushes_.clear();
    }

    [[nodiscard]] std::size_t received() const noexcept {
        return received_;
    }

    [[nodiscard]] std::size_t rejected() const noexcept {
        return rejected_;
    }

private:
    struct driver;

    [[nodiscard]] task<void> run(std::unique_ptr<driver> driver_value);

    std::deque<http_client_push> pushes_{};
    std::size_t active_{0};
    std::size_t received_{0};
    std::size_t rejected_{0};
};

}  // namespace ruvia::detail

#endif
