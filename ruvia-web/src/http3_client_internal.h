#pragma once

#ifdef RUVIA_ENABLE_HTTP3

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <asio/ip/udp.hpp>
#include <ngtcp2/ngtcp2.h>
#include <openssl/ssl.h>

#include "client_happy_eyeballs.h"
#include "http3_client_connection.h"
#include "http_client_deadlines.h"
#include "http_client_idle_lru.h"
#include "indexed_stream_table.h"
#include "ruvia/dns_resolver.h"
#include "ruvia/http3_connection.h"
#include "ruvia/http3_quic_connection.h"
#include "ruvia/http3_quic_tls.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/ip_address.h"
#include "ruvia/operation_options.h"
#include "ruvia/pool_lease.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"

namespace ruvia::detail {

struct http_client_exchange_control_state;
struct http_client_websocket_handshake;

struct free_http3_tls_ticket final {
    void operator()(SSL_SESSION* value) const noexcept;
};

struct http3_client_tls::ticket final {
    explicit ticket(const http3_client_route& route) :
        host_(route.host_),
        port_(route.port_),
        server_name_(route.server_name_) {}
    [[nodiscard]] bool names(const http3_client_route& route) const noexcept {
        return port_ == route.port_ && host_ == route.host_ && server_name_ == route.server_name_;
    }

    std::string host_;
    std::uint16_t port_;
    std::string server_name_;
    std::array<std::uint8_t, 4096> params_{};
    std::size_t params_size_{};
    http3_peer_settings settings_{};
    bool settings_valid_{};
    std::unique_ptr<SSL_SESSION, free_http3_tls_ticket> session_;
    std::optional<asio::ip::udp::endpoint> endpoint_;
    std::uint64_t last_used_{};
};

void require_http3_accepted(http_submit_status status);
void require_http3_accepted(http_finish_status status);

class http3_client_connection::session final {
public:
    struct operation_lease final {
        explicit operation_lease(session& owner) noexcept :
            owner_(owner) {
            ++owner_.borrowed_operations_;
        }
        ~operation_lease() {
            owner_.release_work(owner_.borrowed_operations_);
        }
        operation_lease(const operation_lease&) = delete;
        operation_lease& operator=(const operation_lease&) = delete;

        session& owner_;
    };

    struct stream final {
        stream(session& owner, http_client_response_state& response, client_exchange_deadline_tracker deadlines);

        [[nodiscard]] bool failed() const noexcept {
            return error_.has_value() || failure_ != nullptr;
        }
        void reset_for_retry() noexcept;

        session& owner_;
        http_client_response_state& response_;
        client_exchange_deadline_tracker deadlines_;
        worker_signal signal_;
        std::uint64_t input_mark_{0};
        std::optional<http_stream_id> id_;
        std::optional<std::error_code> error_;
        std::exception_ptr failure_;
        http_client_stream_timer timer_;
        std::string_view target_;
        http_client_websocket_handshake* websocket_{};
        intrusive_list_link<stream> unassigned_link_{};
        intrusive_list_link<stream> fin_flush_link_{};
        bool origin_{true};
        bool done_{};
        bool early_{};
        bool retry_{};
        bool retry_425_{};
        bool rejected_{};
        bool reset_requested_{};
        bool write_stopped_{};
        bool request_end_submitted_{};
        bool request_end_flushed_{};
        std::optional<http3_error_code> stop_sending_error_;
    };

    session(http_client_pool& pool, http3_client_connection* owner_connection, http3_client_tls& shared_tls, const http3_client_route& route, std::size_t index);
    ~session();
    session(const session&) = delete;
    session& operator=(const session&) = delete;

    [[nodiscard]] bool has_no_streams() const noexcept {
        return active_streams_.empty() && unassigned_.empty();
    }
    [[nodiscard]] std::size_t total_stream_count() const noexcept {
        return active_streams_.size() + unassigned_.size();
    }
    [[nodiscard]] bool usable() const noexcept {
        return open_ && quic_ && !quic_->closed() && !draining_;
    }

    void unlink_owner_idle() noexcept;
    void link_unassigned(stream& item) noexcept;
    void unlink_unassigned(stream& item) noexcept;
    void wake_unassigned() noexcept;
    void link_fin_flush(stream& item) noexcept;
    void unlink_fin_flush(stream& item) noexcept;
    void bind_stream_id(stream& item, http_stream_id id);
    void release_stream_id(stream& item) noexcept;
    void unregister_stream(stream& item) noexcept;
    void wake_all_streams() noexcept;

    [[nodiscard]] static int save_ticket(SSL* tls, SSL_SESSION* ticket) noexcept;
    [[nodiscard]] http3_quic_path path(const asio::ip::udp::endpoint& local, const asio::ip::udp::endpoint& remote) const noexcept;
    void capture_connection_info(http_client_response_state& response, bool reused) const;
    void wake() noexcept;
    void close(std::error_code code = make_error_code(http_client_errc::io_error)) noexcept;
    void release_work(std::size_t& count) noexcept;
    void begin_idle() noexcept;
    void check(stream& item);
    void check_connect_state(const operation_deadline& bound, const stop_token& stop, const bool* abandoned);
    void handle_stream_timeout(stream& item) noexcept;
    void schedule(stream& item);
    static void fail_closed_stream(stream& item, http3_error_code error) noexcept;
    void reset_transport() noexcept;
    void read_progress(stream& item);
    void reset_stream(stream& item, http3_error_code code = http3_error_code::request_cancelled) noexcept;
    void cancel(stream& item, std::error_code code, http3_error_code reset_code = http3_error_code::request_cancelled) noexcept;
    void fail_stream(stream& item, std::exception_ptr failure, http3_error_code reset_code) noexcept;
    void release(http_client_response_state& response) noexcept;
    [[nodiscard]] task<void> prepare_stream_attempt(stream& item, const http_client_request_storage& request, bool may_send_early, unsigned attempt, const operation_deadline& attempt_acquire);
    [[nodiscard]] task<void> run_stream_exchange(stream& item, const http_client_request_storage& request, std::string_view alt_used, http_client_response_state& response);
    void validate_retry_eligibility(const stream& item, const http_client_response_state& response, bool may_send_early, bool reused_retry, unsigned attempt) const;
    [[nodiscard]] task<void> reconnect_for_retry(std::string_view host, const client_exchange_deadline_tracker& initial_deadlines, stop_token stop, http_client_response_state& response, http_client_exchange_control_state& ex);
    void submit_request_head(stream& item, const http_client_request_storage& request, std::string_view alt_used);

    void check_pending_fin_flushes() noexcept;
    void dispatch_http3_progress() noexcept;
    void consume_events();
    void check_quic(http3_quic_status status);
    void step_quic(http3_quic_status status);
    void send_close_packet() noexcept;
    [[nodiscard]] task<void> receive(asio::ip::udp::socket& socket, asio::ip::udp::endpoint local, std::vector<std::byte>& bytes);
    void arm_expiry();
    [[nodiscard]] task<void> write_packets();

    // Stream-free QUIC + TLS + HTTP/3 session establishment shared by Happy
    // Eyeballs handshake candidates and direct/0-RTT connects.
    [[nodiscard]] task<void> connect_handshake(std::string_view host, bool allow_early, const operation_deadline& connect_bound, const operation_deadline& acquire_bound, stop_token stop, const bool* abandoned = nullptr);
    [[nodiscard]] task<void> flush_stream(stream& item);
    [[nodiscard]] task<bool> send_body(stream& item, std::string_view bytes);
    [[nodiscard]] task<bool> finish_upload(stream& item);

    http_client_pool& pool_;
    http3_client_connection* owner_connection_{nullptr};
    http3_client_tls& shared_tls_;
    const http3_client_route& route_;
    std::size_t index_;
    pool_lease_scheduler connect_slots_;
    worker_signal changed_;
    worker_signal writer_;
    indexed_stream_table<http_stream_id, stream&> active_streams_;
    intrusive_list<stream, &stream::unassigned_link_> unassigned_;
    intrusive_list<stream, &stream::fin_flush_link_> fin_flush_;
    std::string endpoint_host_;
    std::array<std::vector<std::byte>, 2> receive_buffers_;
    std::size_t active_receive_buffer_{0};
    std::optional<http3_quic_tls_session> tls_;
    std::optional<http3_quic_connection> quic_;
    std::unique_ptr<asio::ip::udp::socket> socket_;
    std::unique_ptr<asio::ip::udp::socket> old_socket_;
    asio::ip::udp::socket* sending_socket_{};
    asio::ip::udp::endpoint local_;
    asio::ip::udp::endpoint old_local_;
    asio::ip::udp::endpoint remote_;
    std::optional<asio::ip::udp::endpoint> connect_endpoint_;
    worker_signal* race_signal_{};
    std::vector<std::byte> packet_bytes_;
    std::vector<std::byte> close_packet_bytes_;
    std::exception_ptr failure_;
    std::optional<std::error_code> connect_error_;
    std::uint64_t generation_{};
    std::uint64_t connection_id_{};
    std::uint64_t input_packets_{0};
    ip_address peer_ip_{};
    std::size_t requests_{};
    std::chrono::steady_clock::time_point tls_started_at_{};
    std::chrono::steady_clock::duration connect_duration_{};
    std::chrono::steady_clock::duration tls_duration_{};
    bool packet_pending_{false};
    std::size_t io_tasks_{};
    std::size_t borrowed_operations_{};
    bool connecting_{false};
    bool open_{false};
    bool retired_{false};
    bool draining_{false};
    bool early_started_{false};
    bool early_rejected_{false};
    bool handshake_confirmed_{false};
    bool migrating_{false};
    bool migration_cancelled_{false};
    ngtcp2_tstamp armed_expiry_{UINT64_MAX};
    worker_timer_registration expiry_;
    worker_timer_registration idle_timer_;

private:
    [[nodiscard]] task<void> drain_and_reset_previous(const operation_deadline& connect_bound, const operation_deadline& acquire_bound, stop_token stop, const bool* abandoned);
    void build_quic_and_tls_session(std::string_view host, bool allow_early, const operation_deadline& connect_bound);
    [[nodiscard]] task<void> start_io_and_await_ready(const operation_deadline& connect_bound, stop_token stop, const bool* abandoned);

    template <typename event_type>
    void consume_event(event_type& value);
    void consume_stream_event(stream& item, http_stream_informational_head_event& value);
    void consume_stream_event(stream& item, http_stream_response_head_event& value);
    void consume_stream_event(stream& item, http_stream_data_event& value);
    void consume_stream_event(stream& item, http_stream_message_end_event& value);
    void consume_stream_event(stream& item, const http_stream_tunnel_end_event& value);
    void consume_stream_event(stream& item, const http3_transport_action_event& value);
    void consume_stream_event(stream& item, const http_stream_request_unprocessed_event& value);
    void consume_stream_event(stream& item, const http_stream_closed_event& value);
    void consume_stream_event(stream& item, http3_datagram_event& value);
};

class http3_client_connection::address_race final {
public:
    struct candidate final {
        std::unique_ptr<session> connection_{};
        bool running_{false};
    };

    address_race(http_client_pool& pool, http3_client_tls& shared_tls, const http3_client_route& route, std::size_t index);

    void cancel(std::error_code reason) noexcept;
    void close_losers(std::optional<std::size_t> keep) noexcept;
    [[nodiscard]] bool pending(std::optional<std::size_t> keep = std::nullopt) const noexcept;
    // Decoupled from application stream registration: dials QUIC/TLS directly.
    [[nodiscard]] task<void> run_candidate(std::size_t index, std::string_view host, operation_deadline bound, const bool* abandoned);
    struct adapter;
    [[nodiscard]] task<std::unique_ptr<session>> retire_session(std::unique_ptr<session>& active_session, stop_token stop, const http_client_response_state& response);
    [[nodiscard]] task<void> resolve_and_run(std::string_view host, std::uint16_t port, std::unique_ptr<session>& retained, const operation_deadline& bound, stop_token stop, http_client_response_state& response);
    void finalize_selection(http3_client_connection& owner, std::unique_ptr<session>& active_session, std::unique_ptr<session>& retained, std::chrono::steady_clock::time_point selection_started, std::exception_ptr failure, stop_token stop, const http_client_response_state& response);

    http_client_pool& pool_;
    http3_client_tls& shared_tls_;
    const http3_client_route& route_;
    std::size_t index_;
    dns_resolver resolver_;
    pool_lease_scheduler selection_;
    std::array<candidate, 2> candidates_;
    session* retained_{};
    std::optional<std::error_code> reason_;
    std::exception_ptr last_failure_;
    bool selecting_{false};
    bool retired_{false};
    happy_eyeballs_race_scheduler scheduler_;
};

}  // namespace ruvia::detail

#endif
