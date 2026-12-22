#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <deque>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <asio/io_context.hpp>
#include <asio/ssl/context.hpp>
#include <tl/expected.hpp>

#include "client/exchange/http_client_deadlines.h"
#include "client/exchange/http_client_request_storage.h"
#include "client/http2/http2_push_inbox.h"
#include "client/http3/http3_client_connection.h"
#include "client/pool/http_client_advertisement_inbox.h"
#include "client/pool/http_client_config_storage.h"
#include "client/pool/http_client_connection.h"
#include "client/pool/http_client_connection_registry.h"
#include "client/pool/http_client_idle_lru.h"
#include "client/response/http_client_response_state.h"
#include "indexed_waiter_directory.h"
#include "ruvia/client_tcp_transport.h"
#include "ruvia/client_tls.h"
#include "ruvia/dns_resolver.h"
#include "ruvia/failure_report.h"
#ifdef RUVIA_ENABLE_HTTP2
#include "ruvia/http2_push.h"
#endif
#include "ruvia/http_authority.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_connection_advertisement.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_message.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/ip_address.h"
#include "ruvia/operation_options.h"
#include "ruvia/pool_lease.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"

namespace ruvia::detail {

[[nodiscard]] inline std::error_code http_client_abort_error(client_abort_reason reason) noexcept {
    switch (reason) {
        case client_abort_reason::timeout:
            return std::make_error_code(std::errc::timed_out);
        case client_abort_reason::cancelled:
            return std::make_error_code(std::errc::operation_canceled);
        case client_abort_reason::none:
        case client_abort_reason::closing:
            break;
    }
    return make_error_code(http_client_errc::closing);
}

[[nodiscard]] inline std::error_code http_client_transport_error(const client_transport_result& result) noexcept {
    switch (result.status_) {
        case client_transport_status::aborted:
            return http_client_abort_error(result.abort_);
        case client_transport_status::resolve_failed:
            return result.error_ == asio::error::no_buffer_space ? make_error_code(http_client_errc::queue_full) : make_error_code(http_client_errc::resolve_failed);
        case client_transport_status::connect_failed:
            return make_error_code(http_client_errc::connect_failed);
        case client_transport_status::tls_failed:
            return make_error_code(http_client_errc::tls_failed);
        case client_transport_status::ok:
        case client_transport_status::eof:
        case client_transport_status::io_failed:
            break;
    }
    return result.error_ == std::errc::protocol_error ? make_error_code(http_client_errc::protocol_error) : make_error_code(http_client_errc::io_error);
}

[[nodiscard]] inline std::string_view http_client_error_message(std::error_code code) noexcept {
    if (code == std::make_error_code(std::errc::timed_out)) {
        return "HTTP client request timed out";
    }
    if (code == std::make_error_code(std::errc::operation_canceled)) {
        return "HTTP client request cancelled";
    }
    if (code == make_error_code(http_client_errc::closing)) {
        return "HTTP client pool is closing";
    }
    if (code == make_error_code(http_client_errc::response_too_large)) {
        return "HTTP response exceeds configured byte limit";
    }
    if (code == make_error_code(http_client_errc::tls_failed)) {
        return "HTTP client TLS connection failed";
    }
    if (code == make_error_code(http_client_errc::io_error)) {
        return "HTTP client connection failed";
    }
    if (code == make_error_code(http_client_errc::protocol_error)) {
        return "HTTP protocol failed";
    }
    if (code == make_error_code(http_client_errc::handshake_rejected)) {
        return "WebSocket handshake was rejected";
    }
    if (code == make_error_code(http_client_errc::message_too_large)) {
        return "WebSocket message exceeds configured byte limit";
    }
    return "HTTP request failed";
}

[[noreturn]] inline void throw_http_client_abort(client_abort_reason reason) {
    const auto code = http_client_abort_error(reason);
    throw http_client_error(code, http_client_error_message(code));
}

[[noreturn]] inline void throw_http_client_wait_failure(wait_status status, std::string_view operation) {
    switch (status) {
        case wait_status::timed_out:
            throw http_client_error(std::make_error_code(std::errc::timed_out), std::string(operation).append(" timed out"));
        case wait_status::cancelled:
            throw http_client_error(std::make_error_code(std::errc::operation_canceled), std::string(operation).append(" cancelled"));
        case wait_status::closed:
        case wait_status::worker_stopping:
            throw http_client_error(make_error_code(http_client_errc::closing), http_client_error_message(make_error_code(http_client_errc::closing)));
        case wait_status::value:
            break;
    }
    std::terminate();
}

[[nodiscard]] inline std::optional<std::error_code> http_client_failure_code(const std::exception_ptr& failure) noexcept {
    try {
        std::rethrow_exception(failure);
    } catch (const http_client_error& error) {
        return error.code();
    } catch (...) {
        return std::nullopt;
    }
}

[[noreturn]] inline void throw_http_client_transport_error(const client_transport_result& result, std::string_view eof_message) {
    if (result.status_ == client_transport_status::aborted) {
        throw_http_client_abort(result.abort_);
    }
    if (result.status_ == client_transport_status::eof) {
        throw http_client_error(make_error_code(http_client_errc::io_error), eof_message);
    }
    throw http_client_error(http_client_transport_error(result), error_code_text(result.error_));
}

// Worker-affine bounds shared by every HTTP client alias of one owner:
// intrusive O(1) LRU lists partitioned by HTTP/1 vs multiplexed idle
// connections across aliases, and concurrent background DNS refreshes.
class http_client_worker_limits final {
public:
    explicit http_client_worker_limits(const http_client_worker_config& config);
    http_client_worker_limits(const http_client_worker_limits&) = delete;
    http_client_worker_limits& operator=(const http_client_worker_limits&) = delete;

    [[nodiscard]] std::uint64_t next_idle_order() noexcept {
        return ++idle_clock_;
    }
    [[nodiscard]] std::uint64_t next_connection_id() noexcept {
        return ++connection_id_clock_;
    }
    void link_idle(http_client_idle_node& node) noexcept {
        idle_lists_[static_cast<std::size_t>(node.kind_)].push_back(node);
    }
    void unlink_idle(http_client_idle_node& node) noexcept {
        idle_lists_[static_cast<std::size_t>(node.kind_)].erase(node);
    }
    // Closes the least recently used idle connections of any alias in O(1)
    // while the worker keeps more than its bound; alias bounds apply first.
    void enforce_idle_limits() noexcept;
    [[nodiscard]] bool try_begin_dns_refresh() noexcept;
    void end_dns_refresh() noexcept;

private:
    using worker_idle_list = http_client_idle_lru_list<&http_client_idle_node::worker_link_>;

    void enforce_idle_limit(http_client_idle_kind kind, std::size_t maximum) noexcept;

    std::size_t max_idle_http1_;
    std::size_t max_idle_multiplexed_;
    std::size_t max_dns_refreshes_;
    std::size_t dns_refreshes_{0};
    std::uint64_t idle_clock_{0};
    std::uint64_t connection_id_clock_{0};
    std::array<worker_idle_list, 2> idle_lists_{};
};

// The per-worker state every pool of one owner shares.
struct http_client_worker_services final {
    std::shared_ptr<http_client_result_budget_domain> result_budget_;
    std::shared_ptr<http_client_worker_limits> limits_;
};

// Validates `config`; throws std::invalid_argument.
[[nodiscard]] http_client_worker_services make_http_client_worker_services(const http_client_worker_config& config);

using http_client_cancellation_target = worker_cancellation_target<http_client_pool>;

[[nodiscard]] bool can_retry_reused_connection_request(std::optional<std::error_code> failure, const http_client_request_storage& request, const http_client_response_state& response) noexcept;

class pool_lease_guard final {
public:
    pool_lease_guard(pool_lease_scheduler& scheduler, std::size_t slot) noexcept :
        scheduler_(scheduler),
        slot_(slot) {}
    pool_lease_guard(const pool_lease_guard&) = delete;
    pool_lease_guard& operator=(const pool_lease_guard&) = delete;
    pool_lease_guard(pool_lease_guard&&) = delete;
    pool_lease_guard& operator=(pool_lease_guard&&) = delete;
    ~pool_lease_guard() noexcept {
        scheduler_.release(slot_);
    }

private:
    pool_lease_scheduler& scheduler_;
    std::size_t slot_;
};

inline void capture_http_client_connection_info(http_client_response_state& response, std::uint64_t connection_id, ip_address peer_ip, std::uint16_t peer_port, std::chrono::steady_clock::duration connect_duration, std::chrono::steady_clock::duration tls_duration, bool reused) noexcept {
    auto& info = response.head_.connection_info_;
    if (info.id_ != connection_id) {
        info.remote_ = ip_endpoint(peer_ip, peer_port);
        info.id_ = connection_id;
    }
    info.reused_ = reused;
    info.connect_duration_ = reused ? std::chrono::steady_clock::duration{} : connect_duration;
    info.tls_duration_ = reused ? std::chrono::steady_clock::duration{} : tls_duration;
}

class http_client_pool final {
public:
    http_client_pool(asio::io_context& io_context, const worker_ref& worker_value, http_client_config_storage config, const http_client_worker_services& services);
    http_client_pool(asio::io_context&, worker_ref&&, http_client_config_storage, const http_client_worker_services&) = delete;
    ~http_client_pool();
    http_client_pool(const http_client_pool&) = delete;
    http_client_pool& operator=(const http_client_pool&) = delete;

    [[nodiscard]] task<tl::expected<http_client_response, http_client_failure>> execute(http_client_request_storage request, operation_options options);
    [[nodiscard]] http_client_exchange open_request(http_client_request_storage request, http_client_upload_config upload, operation_options options, std::unique_ptr<http_client_request> redirect);
    [[nodiscard]] task<tl::expected<http_client_tunnel_result, http_client_failure>> open_tunnel(http_client_request_storage request, http_client_tunnel_config config, operation_options options);
    void close_now() noexcept;
    [[nodiscard]] task<void> join();
    [[nodiscard]] http_client_stats stats() const noexcept;
    [[nodiscard]] std::vector<http_client_endpoint_address> dns_snapshot() const;
    void update_dns(std::span<const http_client_endpoint_address> addresses);
    [[nodiscard]] static task<tl::expected<void, http_client_failure>> refresh_dns(std::shared_ptr<http_client_pool> self, operation_options options, stop_token host_stop);
    [[nodiscard]] bool close_connection(std::uint64_t id) noexcept;
    [[nodiscard]] std::uint64_t next_connection_id() noexcept;
    [[nodiscard]] task<dns_resolve_result> resolve_addresses(std::string_view host, port_number port, dns_resolver& resolver, const operation_deadline& timeout);
    [[nodiscard]] task<void> prepare_tls(const operation_deadline& timeout, stop_token stop);
    [[nodiscard]] std::optional<http_client_advertisement> next_advertisement() {
        return advertisement_inbox_.next();
    }
#ifdef RUVIA_ENABLE_HTTP2
    [[nodiscard]] std::optional<http_client_push> next_push() {
        return push_inbox_.next(worker_);
    }
#endif
    [[nodiscard]] std::string_view host() const noexcept {
        return config_.host_;
    }
    [[nodiscard]] std::uint16_t port() const noexcept {
        return config_.port_;
    }
    [[nodiscard]] http_scheme scheme() const noexcept {
        return config_.scheme_;
    }

    void abandon_response(http_client_response_state& state_value, bool malformed = false) noexcept;
    void reprioritize(http_client_response_state& state_value, http_priority priority);
    void release_response_data(http_client_response_state& state_value) noexcept;
    void observe_alt_svc(const http_client_route& route, const http_header_range_view& fields, std::optional<std::time_t> request_time = std::nullopt);
#ifdef RUVIA_ENABLE_HTTP3
    [[nodiscard]] bool can_observe_alt_svc(const http_client_route& route) const noexcept;
    [[nodiscard]] static task<tl::expected<void, http_client_failure>> migrate_http3(std::shared_ptr<http_client_pool> self, ip_address local_address, std::uint16_t port, operation_options options, stop_token host_stop);
    [[nodiscard]] static task<std::optional<http_tunnel_input>> read_http3_tunnel_input(http_client_response pin, operation_options operation);
    [[nodiscard]] static task<bool> send_http3_datagram(http_client_response pin, std::string_view payload, operation_options operation);
#endif
    [[nodiscard]] http_client_response_memory_domain& response_memory() noexcept {
        return *response_memory_;
    }
    // O(1) generation-indexed cancellation directory hooks.
    [[nodiscard]] std::uint64_t register_cancellation(http_client_cancel_entry& entry);
    void unregister_cancellation(std::uint64_t ticket) noexcept;
    void cancel_operation_by_id(std::uint64_t cancellation_id) noexcept;

    [[nodiscard]] asio::io_context& io_context() noexcept {
        return io_context_;
    }
    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }
    [[nodiscard]] const http_client_config_storage& config() const noexcept {
        return config_;
    }
    [[nodiscard]] const http_origin_view& origin() const {
        if (!origin_) {
            throw std::logic_error("HTTP client alias has no fixed origin");
        }
        return *origin_;
    }
    [[nodiscard]] client_request_policy& policy() noexcept {
        return config_.policy_;
    }
    [[nodiscard]] http_client_advertisement_queue& advertisements() noexcept {
        return advertisement_inbox_.queue();
    }
    [[nodiscard]] task_group& tasks() noexcept {
        return background_tasks_;
    }
    [[nodiscard]] stop_token pool_stop_token() const {
        return dns_stop_.token();
    }
    [[nodiscard]] const std::shared_ptr<http_client_cancellation_target>& cancellation_target() const noexcept {
        return cancellation_target_;
    }
    [[nodiscard]] asio::ssl::context& tls_context() noexcept {
        return tls_context_;
    }
    [[nodiscard]] client_wire_counters& wire_counters() noexcept {
        return wire_counters_;
    }
    void record_idle_connection_with_pending_input() noexcept {
        ++idle_connections_with_pending_input_;
    }

    // Intrusive O(1) two-level idle LRU hooks.
    void link_idle(http_client_idle_node& node, http_client_idle_kind kind) noexcept;
    void unlink_idle(http_client_idle_node& node) noexcept;
    void evict_idle_node(http_client_idle_node& node) noexcept;
    void unlink_all_idle() noexcept;
    [[nodiscard]] bool close_least_recent_idle(std::optional<http_client_idle_kind> kind) noexcept;

    void admission_changed() noexcept;
    void connection_retired() noexcept;
    [[nodiscard]] bool prefers_http11() const noexcept {
        return prefers_http11_;
    }
    void require_http11() noexcept {
        prefers_http11_ = true;
    }
#ifdef RUVIA_ENABLE_HTTP2
    void accept_http2_push(http_client_connection& connection, http2_push_promise_event&& promise) {
        push_inbox_.accept(*this, connection, std::move(promise));
    }
#endif

private:
    struct request_admission;
    void require_accepting() const;
    void require_open() const;
    void require_fixed_dial() const;
    void validate_addresses(const dns_resolve_result& result) const;
    enum class dns_update_policy : std::uint8_t {
        replace,
        retire_missing,
    };
    void install_addresses(dns_resolve_result result, dns_update_policy policy = dns_update_policy::replace);
    void schedule_dns_refresh();
    [[nodiscard]] task<void> background_refresh_dns();
    void retire_unresolved(std::string_view host, std::uint16_t port, const dns_resolve_result& result) noexcept;
    [[nodiscard]] task<void> execute_into(http_client_request_storage request, operation_options options, http_client_response pin, http_client_in_flight_reservation charge);
    [[nodiscard]] task<http_client_connection*> acquire_tcp_connection(const http_client_request_storage& request, const operation_deadline& acquire_timeout, stop_token stop, http_client_response_state& state, request_admission& admission);
    [[nodiscard]] task<void> execute_tcp_request(const http_client_request_storage& request, const client_exchange_deadline_tracker& deadlines, const operation_deadline& acquire_timeout, stop_token stop, http_client_response_state& state, request_admission& admission);
    template <typename connection_type>
    class connection_use_guard final {
    public:
        connection_use_guard(http_client_pool& pool, connection_type& connection, bool fresh) noexcept :
            pool_(pool),
            connection_(connection),
            fresh_(fresh) {}
        connection_use_guard(const connection_use_guard&) = delete;
        connection_use_guard& operator=(const connection_use_guard&) = delete;
        connection_use_guard(connection_use_guard&&) = delete;
        connection_use_guard& operator=(connection_use_guard&&) = delete;
        ~connection_use_guard() noexcept {
            if (fresh_) {
                connection_.close();
            }
            pool_.release_connection(connection_);
        }

    private:
        http_client_pool& pool_;
        connection_type& connection_;
        bool fresh_;
    };

    template <typename callback_type>
    void for_each_connection(callback_type&& callback) const {
        connections_.for_each(callback);
#ifdef RUVIA_ENABLE_HTTP3
        http3_connections_.for_each(callback);
#endif
    }
    template <typename predicate_type>
    [[nodiscard]] bool any_connection(predicate_type&& predicate) noexcept;
    template <typename connection_type>
    void claim_connection(connection_type& connection, request_admission& admission) noexcept;
    template <typename connection_type>
    void release_connection(connection_type& connection) noexcept;
    [[nodiscard]] task<void> wait_for_admission(const operation_deadline& acquire_timeout);
    [[nodiscard]] client_alpn tcp_offer(const http_client_request_storage& request) const noexcept;
    void throw_if_admission_ended(const stop_token& stop, const http_client_response_state& state) const;
    [[nodiscard]] bool admits_new_connection() noexcept;
    void start_reclaimer();
    [[nodiscard]] task<void> run_reclaimer();
    void reclaim_connections() noexcept;
    [[nodiscard]] http_client_connection* find_connection(const http_client_response_state& state) noexcept;
    [[nodiscard]] task<bool> execute_http1(http_client_connection& connection, const http_client_request_storage& request, const client_exchange_deadline_tracker& deadlines, const operation_deadline& acquire_timeout, stop_token stop_token_value, http_client_response_state& state_value, std::optional<std::uint64_t> connected_http1_generation);
    void spawn_request(http_client_request_storage&& request, operation_options&& options, http_client_response_state& state_value);

#ifdef RUVIA_ENABLE_HTTP3
    [[nodiscard]] task<http3_client_connection*> acquire_http3_connection(std::string_view host, std::uint16_t port, std::string_view server_name, bool fresh, const operation_deadline& acquire_timeout, const stop_token& stop, http_client_response_state& state);
    [[nodiscard]] task<bool> execute_http3(const http_client_request_storage& request, const client_exchange_deadline_tracker& deadlines, const operation_deadline& acquire_timeout, stop_token stop, http_client_response_state& state, request_admission& admission);
    [[nodiscard]] http3_client_connection* find_http3_connection(const http_client_response_state& state) noexcept;
#endif
    asio::io_context& io_context_;
    worker_ref worker_;
    http_client_config_storage config_;
    std::optional<http_origin_view> origin_;
    client_advertisement_inbox advertisement_inbox_;
#ifdef RUVIA_ENABLE_HTTP2
    http2_push_inbox push_inbox_{};
#endif
    std::shared_ptr<http_client_result_budget_domain> result_budget_domain_;
    std::shared_ptr<http_client_worker_limits> worker_limits_;
    http_client_response_memory_domain::owner response_memory_{};
    client_wire_counters wire_counters_;
    asio::ssl::context tls_context_;
    bool tls_ready_{};
    std::shared_ptr<http_client_cancellation_target> cancellation_target_;
    indexed_waiter_directory<http_client_cancel_entry*> cancellation_directory_{};
    task_group background_tasks_;
    client_connection_registry<http_client_connection> connections_{};
#ifdef RUVIA_ENABLE_HTTP3
    std::unique_ptr<http3_client_tls> http3_tls_{};
    client_connection_registry<http3_client_connection> http3_connections_{};
#endif
    client_idle_lru_registry idle_lru_;
    worker_signal admission_signal_;
    worker_signal reclaim_signal_;
    std::size_t open_connections_{0};
    std::size_t dns_refreshes_{0};
    std::uint64_t next_connection_serial_{0};
    std::uint64_t next_connection_id_{0};
    bool closing_{false};
    bool reclaimer_started_{false};
    std::size_t requests_buffered_{0};
    std::size_t requests_in_flight_{0};
    std::size_t completed_requests_{0};
    std::size_t failed_requests_{0};
    std::size_t idle_connections_with_pending_input_{0};
    bool prefers_http11_{false};
    bool background_joined_{false};
    dns_resolve_result dns_addresses_;
    std::uint64_t dns_revision_{};
    std::size_t dns_active_{};
    worker_signal dns_changed_;
    worker_timer_registration dns_refresh_timer_;
    stop_source dns_stop_;
};

// Shared idle-timer registration and two-level pool/worker LRU linking for
// both TCP (HTTP/1 + HTTP/2) and HTTP/3 connections.
template <typename on_expired_fn, typename on_schedule_error_fn>
void arm_http_client_idle(http_client_pool& pool, worker_timer_registration& idle_timer, http_client_idle_node* idle_node, bool can_link_idle, http_client_idle_kind kind, on_expired_fn&& on_expired, on_schedule_error_fn&& on_schedule_error) noexcept {
    const auto link_if_unused = [&pool, idle_node, can_link_idle, kind]() noexcept {
        if (idle_node != nullptr && can_link_idle && !idle_node->linked_) {
            pool.link_idle(*idle_node, kind);
        }
    };
    const auto& idle_timeout = pool.config().idle_timeout_;
    if (!idle_timeout || idle_timer.registered()) {
        link_if_unused();
        return;
    }
    try {
        (void)idle_timer.schedule(pool.worker(), deadline_after(idle_timeout->value()), [expired = std::forward<on_expired_fn>(on_expired)](worker_timer_status outcome) noexcept {
            if (outcome == worker_timer_status::expired) {
                expired();
            }
        });
    } catch (...) {
        on_schedule_error();
        return;
    }
    link_if_unused();
}

}  // namespace ruvia::detail
