#include "http_client_connection.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>

#include "http2_client_session.h"
#include "http_client_deadlines.h"
#include "http_client_idle_lru.h"
#include "http_client_pool.h"
#include "http_client_response_state.h"
#include "ruvia/asio_ip_endpoint.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/client_tcp_transport.h"
#include "ruvia/client_tls.h"
#include "ruvia/dns_resolver.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_message.h"
#include "ruvia/operation_options.h"
#include "ruvia/pool_lease.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_timer.h"

namespace ruvia::detail {
namespace {

constexpr std::size_t connection_read_buffer_retained_bytes = std::size_t{16} * 1024;

[[nodiscard]] bool alpn_allows_http1(client_alpn alpn) noexcept {
    return alpn == client_alpn::http11 || alpn == client_alpn::negotiate;
}

[[nodiscard]] bool alpn_allows_http2(client_alpn alpn) noexcept {
    return alpn == client_alpn::http2 || alpn == client_alpn::negotiate;
}

[[nodiscard]] task<dns_resolve_result> resolve_pool_addresses(void* context, dns_resolver& resolver, const operation_deadline& timeout, std::string_view host, port_number port) {
    return static_cast<http_client_pool*>(context)->resolve_addresses(host, port, resolver, timeout);
}

[[nodiscard]] client_tcp_endpoint http_client_endpoint(http_client_pool& pool, std::string_view dial_host, std::uint16_t dial_port, std::string_view server_name, client_alpn alpn) noexcept {
    const auto& config = pool.config();
    const bool https = config.scheme_ == http_scheme::https;
    return {
        .host_ = dial_host,
        .port_ = port_number(dial_port),
        .tls_ = https ? &config.tls_ : nullptr,
        .tcp_ = config.tcp_,
        .alpn_ = https ? client_alpn_bytes(alpn) : std::span<const unsigned char>{},
        .identity_host_ = server_name,
        .resolve_context_ = &pool,
        .resolve_ = &resolve_pool_addresses,
    };
}

}  // namespace

http_client_connection::http_client_connection(http_client_pool& pool, std::size_t index, std::uint64_t serial, std::string_view dial_host, std::uint16_t dial_port, std::string_view server_name, bool alias_route, client_alpn alpn) :
    dial_host_(dial_host),
    server_name_(server_name),
    transport_(pool.io_context(), pool.tls_context(), pool.worker(), http_client_endpoint(pool, dial_host_, dial_port, server_name_, alpn), pool.wire_counters()),
    read_buffer_(),
    write_buffer_(),
#ifdef RUVIA_ENABLE_HTTP2
    http2_(*this, transport_, pool.tasks(), pool.worker(), pool.config().http2_ping_interval_),
#endif
    connect_scheduler_(1, pool.worker()),
    http1_scheduler_(1, pool.worker()),
    alpn_(alpn),
    idle_node_{.pool_ = &pool, .owner_ = this, .evict_ = &evict_idle_callback},
    pool_(pool),
    index_(index),
    serial_(serial),
    alias_route_(alias_route),
#ifdef RUVIA_ENABLE_HTTP2
    http2_streams_(),
    http2_active_streams_(),
#endif
    idle_watch_signal_(pool.worker()) {
}

http_client_connection::~http_client_connection() {
    pool_.unlink_idle(idle_node_);
}

void http_client_connection::evict_idle_callback(void* owner) noexcept {
    static_cast<http_client_connection*>(owner)->close_idle();
}

bool http_client_connection::serves(std::string_view dial_host, std::uint16_t dial_port, std::string_view server_name, client_alpn alpn) const noexcept {
    if (retired_ || address_retired_ || transport_.endpoint().port_ != dial_port) {
        return false;
    }
    if (alpn_ != alpn && !(protocol_ == protocol_type::http1 && alpn_allows_http1(alpn)) && !(protocol_ == protocol_type::http2 && alpn_allows_http2(alpn))) {
        return false;
    }
    return http_ascii_equals_ignore_case(dial_host_, dial_host) && http_ascii_equals_ignore_case(server_name_, server_name);
}

bool http_client_connection::idle() const noexcept {
    if (!connected_ || retired_) {
        return false;
    }
#ifdef RUVIA_ENABLE_HTTP2
    if (protocol_ == protocol_type::http2) {
        return http2_.usable() && http2_streams_.empty();
    }
#endif
    return protocol_ == protocol_type::http1 && http1_operations_ == 0 && idle_watch_wanted_;
}

bool http_client_connection::reclaimable() const noexcept {
#ifdef RUVIA_ENABLE_HTTP2
    if (http2_.running() || !http2_streams_.empty() || state_waiter_count_ != 0 || borrowed_operations_ != 0) {
        return false;
    }
#endif
    return users_ == 0 && !connected_ && http1_operations_ == 0 && !idle_watcher_started_;
}

#ifdef RUVIA_ENABLE_HTTP2
void http_client_connection::on_http2_draining() noexcept {
    if (http2_streams_.empty()) {
        end_idle();
    }
}

void http_client_connection::on_http2_capacity() noexcept {
    pool_.admission_changed();
}

void http_client_connection::on_http2_stopped() noexcept {
    pool_.connection_retired();
}
#endif

void http_client_connection::capture_connection_info(http_client_response_state& response, bool reused) const {
    if (response.connection_info_.id_ != connection_id_) {
        response.connection_info_.remote_ = ip_endpoint(peer_ip_, transport_.peer_endpoint().port());
        response.connection_info_.id_ = connection_id_;
    }
    response.connection_info_.reused_ = reused;
    response.connection_info_.connect_duration_ = reused ? std::chrono::steady_clock::duration{} : transport_.connect_duration();
    response.connection_info_.tls_duration_ = reused ? std::chrono::steady_clock::duration{} : transport_.tls_duration();
}

void http_client_connection::retire_addresses() noexcept {
    address_retired_ = true;
#ifdef RUVIA_ENABLE_HTTP2
    if (http2_.running()) {
        http2_.mark_draining();
        for (auto* stream : http2_streams_) {
            if (stream->state_->tunnel()) {
                cancel_http2_stream(*stream, client_abort_reason::closing);
            }
        }
        if (http2_streams_.empty()) {
            close_idle();
        }
        return;
    }
#endif
    if ((users_ == 0 && http1_operations_ == 0 && http1_response_ == nullptr) || (http1_response_ != nullptr && http1_response_->tunnel())) {
        close();
    }
}

#ifdef RUVIA_ENABLE_HTTP2
std::size_t http_client_connection::available_http2_request_streams() const noexcept {
    return protocol_ == protocol_type::http2 ? http2_.available_request_streams(pool_.config().max_concurrent_http2_streams_per_connection_) : 0;
}
#endif

void http_client_connection::throw_if_aborted() const {
    if (const auto reason = transport_.abort_reason(); reason != client_abort_reason::none) {
        throw_http_client_abort(reason);
    }
}

void http_client_connection::abort_http1_response() noexcept {
    if (http1_response_ == nullptr) {
        return;
    }
    http1_response_->request_informational_stop();
    if (auto* output = http1_response_->output()) {
        output->stop();
    }
    http1_response_->space_signal_.notify();
}

void http_client_connection::close() noexcept {
    end_idle();
    abort_http1_response();
#ifdef RUVIA_ENABLE_HTTP2
    if (http2_.running()) {
        http2_.fail({.status_ = client_transport_status::io_failed, .error_ = std::make_error_code(std::errc::operation_canceled)});
        return;
    }
#endif
    transport_.close();
    connected_ = false;
    protocol_ = protocol_type::unknown;
#ifdef RUVIA_ENABLE_HTTP2
    if (http2_streams_.empty()) {
        http2_.reset();
    }
#endif
    read_buffer_.clear();
    write_buffer_.clear();
    idle_watch_signal_.notify();
    pool_.connection_retired();
}

void http_client_connection::begin_idle() noexcept {
    if (!connected_) {
        return;
    }
    if (address_retired_ || fresh_) {
        close_idle();
        return;
    }
    if (protocol_ == protocol_type::http1 && !idle_watch_wanted_) {
        idle_watch_wanted_ = true;
        if (idle_watcher_started_) {
            idle_watch_signal_.notify();
        } else {
            try {
                pool_.tasks().spawn(watch_idle_http1());
                idle_watcher_started_ = true;
            } catch (...) {
                close();
                return;
            }
        }
    }
    const auto link_if_unused = [this]() noexcept {
        if (users_ == 0 && idle() && !idle_node_.linked_) {
            const auto kind = protocol_ == protocol_type::http2 ? http_client_idle_kind::multiplexed : http_client_idle_kind::http1;
            pool_.link_idle(idle_node_, kind);
        }
    };
    const auto& idle_timeout = pool_.config().idle_timeout_;
    if (!idle_timeout || idle_timer_.registered()) {
        link_if_unused();
        return;
    }
    try {
        (void)idle_timer_.schedule(pool_.worker(), deadline_after(idle_timeout->value()), [this](worker_timer_status outcome) noexcept {
            if (outcome == worker_timer_status::expired) {
                close_idle();
            }
        });
    } catch (...) {
        close();
        return;
    }
    link_if_unused();
}

void http_client_connection::on_idle_if_unused() noexcept {
    if (users_ != 0 || !connected_ || retired_) {
        return;
    }
#ifdef RUVIA_ENABLE_HTTP2
    if (protocol_ == protocol_type::http2) {
        if (http2_.usable() && http2_streams_.empty()) {
            begin_idle();
        }
        return;
    }
#endif
    if (protocol_ == protocol_type::http1 && http1_operations_ == 0) {
        begin_idle();
    }
}

void http_client_connection::end_idle() noexcept {
    pool_.unlink_idle(idle_node_);
    idle_timer_.cancel();
    if (std::exchange(idle_watch_wanted_, false)) {
        ++idle_period_;
        if (std::exchange(idle_wait_pending_, false)) {
            transport_.cancel_wait();
        }
    }
}

void http_client_connection::close_idle() noexcept {
    if (!connected_ || http1_response_ != nullptr) {
        return;
    }
#ifdef RUVIA_ENABLE_HTTP2
    if (!http2_streams_.empty()) {
        return;
    }
    if (protocol_ == protocol_type::http2 && http2_.running()) {
        end_idle();
        close_http2_session();
        return;
    }
#endif
    close();
}

#ifdef RUVIA_ENABLE_HTTP2
void http_client_connection::close_http2_session() noexcept {
    const client_transport_result closed{.status_ = client_transport_status::io_failed, .error_ = std::make_error_code(std::errc::operation_canceled)};
    (void)http2_.begin_close(closed);
}
#endif

task<void> http_client_connection::watch_idle_http1() {
    while (!retired_ && connected_) {
        if (!idle_watch_wanted_) {
            co_await idle_watch_signal_.wait();
            continue;
        }
        const auto period = idle_period_;
        idle_wait_pending_ = true;
        (void)co_await transport_.wait_readable();
        if (period != idle_period_ || retired_) {
            continue;
        }
        idle_wait_pending_ = false;
        const auto status = transport_.idle_status();
        if (status == client_idle_transport_status::reusable) {
            continue;
        }
        if (status == client_idle_transport_status::pending_input) {
            pool_.record_idle_connection_with_pending_input();
        }
        close();
    }
    idle_watcher_started_ = false;
    pool_.connection_retired();
}

void http_client_connection::retain_idle_buffers() noexcept {
    if (read_buffer_.empty()) {
        read_buffer_.clear_retaining_small(connection_read_buffer_retained_bytes);
    }
    write_buffer_.clear_retaining_small();
}

void http_client_connection::shutdown() noexcept {
    retired_ = true;
    end_idle();
    (void)connect_scheduler_.close();
    (void)http1_scheduler_.close();
    idle_watch_signal_.notify();
#ifdef RUVIA_ENABLE_HTTP2
    if (http2_.running() && !http2_.failed() && http2_streams_.empty()) {
        close_http2_session();
        return;
    }
#endif
    transport_.abort(client_abort_reason::closing);
    abort_http1_response();
    close();
}

void http_client_connection::cancel(std::uint64_t generation, client_abort_reason reason) noexcept {
    if (generation_ != generation) {
        return;
    }
    end_idle();
    transport_.abort(reason);
    abort_http1_response();
    transport_.close();
    connected_ = false;
    protocol_ = protocol_type::unknown;
#ifdef RUVIA_ENABLE_HTTP2
    http2_.wake_writer();
    http2_.state_signal().notify();
#endif
}

task<bool> http_client_connection::ensure_connected(client_exchange_deadline_tracker& deadlines, const operation_deadline& acquire_timeout, stop_token stop_token_value, http_client_response_state& response) {
    const auto acquired = co_await connect_scheduler_.acquire({.timeout_ = acquire_timeout.timeout(), .stop_token_ = stop_token_value});
    if (!acquired.has_value()) {
        throw_http_client_wait_failure(acquired.status(), "HTTP client connect wait");
    }
    struct admission_publication final {
        http_client_pool& pool_;
        ~admission_publication() {
            pool_.admission_changed();
        }
    } publication{pool_};
    const auto connect_slot = acquired.value();
    struct connect_lease final {
        pool_lease_scheduler& scheduler_;
        std::size_t slot_;
        ~connect_lease() {
            scheduler_.release(slot_);
        }
    } connect_lease_value{connect_scheduler_, connect_slot};
    if (response.abandoned_) {
        throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP response was abandoned");
    }
    end_idle();
    if (address_retired_ && protocol_ != protocol_type::http2) {
        close();
    }
    if (retired_) {
        throw http_client_error(make_error_code(http_client_errc::closing), "HTTP client connection is retired");
    }
    if (connected_) {
#ifdef RUVIA_ENABLE_HTTP2
        if (protocol_ == protocol_type::http2) {
            if (http2_.usable()) {
                co_return true;
            }
        } else
#endif
        {
            const auto idle_status = transport_.idle_status();
            if (idle_status == client_idle_transport_status::reusable) {
                co_return true;
            }
            if (idle_status == client_idle_transport_status::pending_input) {
                pool_.record_idle_connection_with_pending_input();
            }
            close();
        }
    }
    if (stop_token_value.stop_requested()) {
        throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP client connect cancelled");
    }
#ifdef RUVIA_ENABLE_HTTP2
    if (http2_.running() || !http2_streams_.empty()) {
        if (http2_streams_.empty()) {
            close_http2_session();
        }
        co_await wait_for_http2_session_stop(acquire_timeout, stop_token_value, response);
        if (retired_) {
            throw http_client_error(make_error_code(http_client_errc::closing), "HTTP client connection is retired");
        }
    }
#endif
    transport_.reset_abort();
    next_nonzero_id(generation_);
    struct connect_generation final {
        http_client_connection& connection_;
        ~connect_generation() {
            next_nonzero_id(connection_.generation_);
        }
    } connect_generation_value{*this};
    struct connect_cancel_context final {
        http_client_connection& connection_;
        std::uint64_t generation_;
        static void cancel(void* target) noexcept {
            auto& ctx = *static_cast<connect_cancel_context*>(target);
            ctx.connection_.cancel(ctx.generation_, client_abort_reason::cancelled);
        }
    } cancel_context{*this, generation_};
    http_client_response_cancellation cancellation(pool_, response, &cancel_context, &connect_cancel_context::cancel);
    cancellation.arm(stop_token_value);
    throw_if_aborted();
#ifdef RUVIA_ENABLE_HTTP2
    http2_.reset();
#endif
    if (pool_.prefers_http11() && alpn_ == client_alpn::negotiate) {
        transport_.offer_alpn(client_alpn::http11);
    }
    const auto& timeout = deadlines.begin_connect();
    struct connect_attempt final {
        http_client_connection& connection_;
        bool committed_{false};
        ~connect_attempt() {
            if (!committed_) {
                connection_.close();
            }
        }
    } attempt{*this};
    const auto connected = co_await transport_.connect(timeout);
    if (transport_.peer_endpoint().port() != 0) {
        connection_id_ = pool_.next_connection_id();
        peer_ip_ = to_ip_address(transport_.peer_endpoint().address()).normalized_ipv4();
        capture_connection_info(response, false);
    }
    if (!connected.ok()) {
        throw_http_client_transport_error(connected, "upstream closed while connecting");
    }
#ifdef RUVIA_ENABLE_HTTP2
    const auto& config = pool_.config();
    if (transport_.secure()) {
        const auto alpn = transport_.alpn();
        if (alpn_ == client_alpn::http2 && alpn != "h2") {
            throw http_client_error(make_error_code(http_client_errc::protocol_unavailable), "upstream did not negotiate HTTP/2");
        }
        protocol_ = alpn == "h2" ? protocol_type::http2 : protocol_type::http1;
    } else {
        protocol_ = alpn_ == client_alpn::http2 ? protocol_type::http2 : protocol_type::http1;
    }
#else
    protocol_ = protocol_type::http1;
#endif
    connected_ = true;
    address_retired_ = false;
#ifdef RUVIA_ENABLE_HTTP2
    if (protocol_ != protocol_type::http2) {
        attempt.committed_ = true;
        co_return false;
    }
    const auto started = co_await http2_.start({.enable_push_ = config.push_.enabled_, .receive_origin_advertisements_ = config.advertisements_.receive_origins_, .request_target_policy_ = config.request_target_policy_}, timeout);
    switch (started.status_) {
        case http2_client_session_start_status::started:
            http2_session_requests_ = 0;
            attempt.committed_ = true;
            co_return false;
        case http2_client_session_start_status::transport_failed:
            throw_http_client_transport_error(started.transport_, "upstream closed during HTTP/2 preface");
        case http2_client_session_start_status::protocol_failed:
            throw http_client_error(make_error_code(http_client_errc::protocol_error), "invalid HTTP/2 connection preface");
    }
    std::terminate();
#else
    attempt.committed_ = true;
    co_return false;
#endif
}

}  // namespace ruvia::detail
