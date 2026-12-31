#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <asio/ip/udp.hpp>
#include <asio/ssl/context.hpp>

#include "client/exchange/http_client_request_storage.h"
#include "client/pool/http_client_idle_lru.h"
#include "ruvia/http_priority.h"
#include "ruvia/ip_address.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"

#ifdef RUVIA_ENABLE_HTTP3
namespace ruvia::detail {

class client_exchange_deadline_tracker;
class http_client_pool;
class http_client_response_state;

// The QUIC endpoint and TLS identity of one HTTP/3 connection owner.
struct http3_client_route final {
    std::string host_;
    std::uint16_t port_;
    std::string server_name_;
};

// QUIC TLS shared by one pool's HTTP/3 connections: one SSL_CTX and resumption
// tickets isolated per route, so a ticket never resumes another server name or
// dial target. Least recently used routes give way beyond the idle bound.
class http3_client_tls final {
public:
    struct ticket;
    explicit http3_client_tls(http_client_pool& pool);
    ~http3_client_tls();
    http3_client_tls(const http3_client_tls&) = delete;
    http3_client_tls& operator=(const http3_client_tls&) = delete;
    [[nodiscard]] ticket* find(const http3_client_route& route) noexcept;
    [[nodiscard]] ticket& store(const http3_client_route& route);
    // A DNS change retires the endpoints remembered for 0-RTT.
    void forget_endpoints() noexcept;

    asio::ssl::context context_;
    bool ticket_cb_installed_{false};

private:
    std::vector<ticket> tickets_;
    std::size_t capacity_;
    std::uint64_t clock_{};
};

enum class http3_exchange_result : std::uint8_t {
    complete,
    alternative_failed,
    extended_connect_unavailable,
};

// Worker-affine UDP/TLS/QUIC session owner of one route. The pool keeps this
// owner alive until it is reclaimable, and through join() on shutdown,
// including cancellation completions of both UDP directions.
class http3_client_connection final {
public:
    http3_client_connection(http_client_pool& pool, http3_client_tls& tls, std::size_t index, std::uint64_t serial, std::string_view host, std::uint16_t port, std::string_view server_name);
    ~http3_client_connection();
    http3_client_connection(const http3_client_connection&) = delete;
    http3_client_connection& operator=(const http3_client_connection&) = delete;
    [[nodiscard]] task<http3_exchange_result> execute(const http_client_request_storage& request, bool fallback, std::string_view alt_used, client_exchange_deadline_tracker& deadlines, stop_token stop, http_client_response_state& response);
    void close() noexcept;
    void retire_addresses() noexcept;
    [[nodiscard]] std::uint64_t connection_id() const noexcept;
    void shutdown() noexcept;
    [[nodiscard]] task<void> join();
    void abandon(http_client_response_state& response, bool malformed) noexcept;
    void release_response_credit(http_client_response_state& response) noexcept;
    void reprioritize(http_client_response_state& response, http_priority priority);
    [[nodiscard]] std::size_t available() const noexcept;
    [[nodiscard]] bool active() const noexcept;
    [[nodiscard]] task<void> migrate(ip_address local_address, std::uint16_t port, const operation_deadline& timeout, stop_token stop);
    [[nodiscard]] task<bool> send_datagram(http_client_response_state& response, std::span<const std::byte> bytes);
    [[nodiscard]] std::size_t index() const noexcept {
        return index_;
    }
    [[nodiscard]] std::uint64_t serial() const noexcept {
        return serial_;
    }
    [[nodiscard]] const http3_client_route& route() const noexcept {
        return route_;
    }
    [[nodiscard]] std::optional<asio::ip::udp::endpoint> peer_endpoint() const noexcept;
    [[nodiscard]] bool serves(std::string_view host, std::uint16_t port, std::string_view server_name) const noexcept;
    [[nodiscard]] bool connecting() const noexcept;
    [[nodiscard]] bool admits_connecting_request() const noexcept;
    [[nodiscard]] bool idle() const noexcept;
    void on_idle_if_unused() noexcept;
    void unlink_idle() noexcept;
    [[nodiscard]] std::uint64_t idle_order() const noexcept {
        return idle_node_.order_;
    }
    [[nodiscard]] bool reclaimable() const noexcept;

    std::size_t users_{0};
    bool fresh_{false};
    http_client_idle_node idle_node_{};

private:
    class session;
    class address_race;
    static void evict_idle_callback(void* owner) noexcept;
    [[nodiscard]] task<void> select_endpoint(bool allow_early, client_exchange_deadline_tracker& deadlines, stop_token stop, http_client_response_state& response);

    http_client_pool& pool_;
    http3_client_tls& tls_;
    http3_client_route route_;
    std::size_t index_;
    std::uint64_t serial_;
    std::unique_ptr<session> session_;
    std::unique_ptr<address_race> race_;
};

}  // namespace ruvia::detail
#endif
