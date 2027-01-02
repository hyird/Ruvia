#include "client/pool/http_client_connection.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>

#include "client/exchange/http_client_execution.h"
#include "client/http2/http2_client_session.h"
#include "client/pool/http_client_idle_lru.h"
#include "client/pool/http_client_pool.h"
#include "client/response/http_client_response_state.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_message.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "transport/asio_ip_endpoint.h"
#include "transport/dns/dns_resolver.h"
#include "transport/tcp/client_tcp_transport.h"
#include "transport/tls/client_tls.h"

namespace ruvia::detail {
namespace {

constexpr std::size_t connection_read_buffer_retained_bytes = std::size_t{16} * 1024;

[[nodiscard]] bool alpn_allows_http1(client_alpn alpn) noexcept {
    return alpn == client_alpn::http11 || alpn == client_alpn::negotiate;
}

[[nodiscard]] bool alpn_allows_http2(client_alpn alpn) noexcept {
    return alpn == client_alpn::http2 || alpn == client_alpn::negotiate;
}

}  // namespace

client_tcp_endpoint http_client_connection::endpoint(http_client_pool& pool, std::uint16_t dial_port, client_alpn alpn) noexcept {
    const auto& config = pool.config();
    const bool https = config.scheme_ == http_scheme::https;
    return {
        .host_ = dial_host_,
        .port_ = port_number(dial_port),
        .tls_ = https ? &config.tls_ : nullptr,
        .tcp_ = config.tcp_,
        .alpn_ = https ? client_alpn_bytes(alpn) : std::span<const unsigned char>{},
        .identity_host_ = server_name_,
        .resolve_context_ = this,
        .resolve_ = [](void* context, dns_resolver& resolver, const operation_deadline& timeout, std::string_view host, port_number port) {
        auto& connection = *static_cast<http_client_connection*>(context);
        return connection.pool_.resolve_addresses(host, port, resolver, timeout, *connection.dialing_);
    },
    };
}

http_client_connection::http_client_connection(http_client_pool& pool, std::size_t index, std::uint64_t serial, std::string_view dial_host, std::uint16_t dial_port, std::string_view server_name, bool alias_route, client_alpn alpn) :
    dial_host_(dial_host),
    server_name_(server_name),
    transport_(pool.io_context(), pool.tls_context(), pool.worker(), endpoint(pool, dial_port, alpn), pool.wire_counters()),
    read_buffer_(),
    write_buffer_(),
#ifdef RUVIA_ENABLE_HTTP2
    http2_(*this, transport_, pool.tasks(), pool.worker(), pool.config().http2_ping_interval_),
#endif
    alpn_(alpn),
    idle_node_{.pool_ = &pool, .owner_ = this, .evict_ = &evict_idle_callback},
    pool_(pool),
    index_(index),
    serial_(serial),
    alias_route_(alias_route),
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
    if (!connected_ || retired_ || fresh_) {
        return false;
    }
#ifdef RUVIA_ENABLE_HTTP2
    if (protocol_ == protocol_type::http2) {
        return http2_.usable() && http2_streams_.empty();
    }
#endif
    return protocol_ == protocol_type::http1 && users_ == 0 && idle_watch_wanted_;
}

bool http_client_connection::reclaimable() const noexcept {
#ifdef RUVIA_ENABLE_HTTP2
    if (http2_.running() || !http2_streams_.empty()) {
        return false;
    }
#endif
    return users_ == 0 && !connected_ && !idle_watcher_started_;
}

#ifdef RUVIA_ENABLE_HTTP2
void http_client_connection::on_http2_draining() noexcept {
    if (http2_streams_.empty()) {
        end_idle();
        if (!http2_.closing()) {
            close_http2_session();
        }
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
    capture_http_client_connection_info(response, connection_id_, peer_ip_, transport_.peer_endpoint().port(), transport_.connect_duration(), transport_.tls_duration(), reused, transport_.ktls_send(), transport_.ktls_recv());
}

void http_client_connection::retire_addresses() noexcept {
    address_retired_ = true;
#ifdef RUVIA_ENABLE_HTTP2
    if (http2_.running()) {
        http2_.mark_draining();
        http2_streams_.for_each([](http2_client_stream& stream) noexcept {
            if (stream.response_.tunnel()) {
                stream.cancel(client_abort_reason::closing);
            }
        });
        if (http2_streams_.empty()) {
            close_idle();
        }
        return;
    }
#endif
    if (users_ == 0) {
        close();
    } else if (connected_ && http1_response_ != nullptr && http1_response_->tunnel()) {
        // After peer FIN only the output queue may still be waiting. Record
        // retirement before waking it so the exchange cannot report success.
        shutdown();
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
        // A gated writer can resume before the failed read has unwound.
        output->stop(transport_.abort_reason());
    }
    http1_response_->notify_producer_space();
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
    // The preface borrows session buffers before the reader and writer
    // tasks exist. Its connect_attempt closes again after the I/O retires.
    if (dialing_ == nullptr && http2_streams_.empty()) {
        http2_.reset();
    }
#endif
    read_buffer_.clear();
    write_buffer_.clear();
    idle_watch_signal_.notify();
    pool_.connection_retired();
}

void http_client_connection::on_idle_if_unused() noexcept {
    if (users_ != 0 || !connected_ || retired_ || fresh_) {
        return;
    }
    if (address_retired_) {
        close_idle();
        return;
    }
#ifdef RUVIA_ENABLE_HTTP2
    if (protocol_ == protocol_type::http2) {
        if (http2_.usable() && http2_streams_.empty()) {
            pool_.link_idle(idle_node_, http_client_idle_kind::multiplexed);
        }
        return;
    }
#endif
    if (!idle_watch_wanted_) {
        idle_watch_wanted_ = true;
        if (idle_watcher_started_) {
            idle_watch_signal_.notify();
        } else {
            idle_watcher_started_ = true;
            try {
                pool_.tasks().spawn(watch_idle_http1());
            } catch (...) {
                idle_watcher_started_ = false;
                close();
                return;
            }
            // spawn starts the watcher inline; even its first wait can fail.
            if (!connected_) {
                return;
            }
        }
    }
    pool_.link_idle(idle_node_, http_client_idle_kind::http1);
}

void http_client_connection::end_idle() noexcept {
    pool_.unlink_idle(idle_node_);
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
    struct watcher_guard final {
        http_client_connection& owner_;
        ~watcher_guard() {
            owner_.idle_watcher_started_ = false;
            // A throwing wait must not leave an unwatched idle socket or
            // pin its pool slot. A reclaimed lease has already ended idle.
            if (owner_.idle_watch_wanted_) {
                owner_.close();
            } else {
                owner_.pool_.connection_retired();
            }
        }
    } guard{*this};
    while (!retired_ && connected_) {
        if (!idle_watch_wanted_) {
            co_await idle_watch_signal_.wait();
            continue;
        }
        const auto period = idle_period_;
        idle_wait_pending_ = true;
        const auto ready = co_await transport_.wait_readable();
        if (period != idle_period_ || retired_) {
            continue;
        }
        idle_wait_pending_ = false;
        // A failed wait is not a readiness event. A successful peek cannot
        // make a broken readiness registration safe to rearm.
        if (ready.code()) {
            close();
            break;
        }
        const auto status = transport_.idle_status();
        if (status == client_idle_transport_status::reusable) {
            continue;
        }
        if (status == client_idle_transport_status::pending_input) {
            pool_.record_idle_connection_with_pending_input();
        }
        close();
    }
}

void http_client_connection::retain_idle_buffers() noexcept {
    if (read_buffer_.empty()) {
        read_buffer_.clear_retaining_small(connection_read_buffer_retained_bytes);
    }
    write_buffer_.clear_retaining_small();
}

void http_client_connection::shutdown() noexcept {
    if (std::exchange(retired_, true)) {
        return;
    }
    end_idle();
    idle_watch_signal_.notify();
#ifdef RUVIA_ENABLE_HTTP2
    if (http2_.running() && !http2_.failed() && http2_streams_.empty()) {
        close_http2_session();
        return;
    }
#endif
    transport_.abort(client_abort_reason::closing);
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

task<bool> http_client_connection::ensure_connected(client_request_execution& execution) {
    end_idle();
    if (connected_) {
#ifdef RUVIA_ENABLE_HTTP2
        if (protocol_ == protocol_type::http2) {
            co_return true;
        }
#endif
        const auto idle_status = transport_.idle_status();
        if (idle_status == client_idle_transport_status::reusable) {
            co_return true;
        }
        if (idle_status == client_idle_transport_status::pending_input) {
            pool_.record_idle_connection_with_pending_input();
        }
        close();
        if (auto* websocket = execution.request_.websocket()) {
            pool_.release_websocket_opening(websocket->opening_);
        }
    }
    // A stale HTTP/1 socket may have been negotiated with a different offer.
    // Only an exclusive owner can dial, always for the current request.
    if (alpn_ != execution.tcp_offer()) {
        alpn_ = execution.tcp_offer();
        transport_.offer_alpn(alpn_);
    }
    auto& response = execution.response_;
    auto& deadlines = execution.deadlines_;
    transport_.reset_abort();
    next_nonzero_id(generation_);
    struct connect_generation final {
        http_client_connection& connection_;
        ~connect_generation() {
            next_nonzero_id(connection_.generation_);
        }
    } connect_generation_value{*this};
    const auto cancel_connect = [this, generation = generation_]() noexcept {
        cancel(generation, client_abort_reason::cancelled);
    };
    http_client_response_cancellation cancellation(response, cancel_connect);
    cancellation.arm(execution.stop_);
    throw_if_aborted();
#ifdef RUVIA_ENABLE_HTTP2
    http2_.reset();
    http2_unprocessed_ = client_attempt_status::unprocessed;
#endif
    const auto& timeout = deadlines.begin_connect();
    struct connect_attempt final {
        http_client_connection& connection_;
        bool committed_{false};
        ~connect_attempt() {
            connection_.dialing_ = nullptr;
            if (!committed_) {
                connection_.close();
            }
        }
    } attempt{*this};
    dialing_ = &execution;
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
            throw client_failure_exception(make_error_code(http_client_errc::protocol_unavailable), "upstream did not negotiate HTTP/2");
        }
        protocol_ = alpn == "h2" ? protocol_type::http2 : protocol_type::http1;
    } else {
        protocol_ = alpn_ == client_alpn::http2 ? protocol_type::http2 : protocol_type::http1;
    }
#else
    protocol_ = protocol_type::http1;
#endif
    // A DNS replacement during connect retires this owner even if the
    // in-flight dial succeeds. Only its current request may use the socket.
    connected_ = true;
#ifdef RUVIA_ENABLE_HTTP2
    if (protocol_ == protocol_type::http2) {
        const auto started = co_await http2_.start({.settings_ = {.request_target_policy_ = config.request_target_policy_}, .enable_push_ = config.push_.enabled_, .receive_origin_advertisements_ = config.advertisements_.receive_origins_}, timeout);
        switch (started.status_) {
            case http2_client_session_start_status::started:
                http2_session_requests_ = 0;
                break;
            case http2_client_session_start_status::transport_failed:
                throw_http_client_transport_error(started.transport_, "upstream closed during HTTP/2 preface");
            case http2_client_session_start_status::protocol_failed:
                throw client_failure_exception(make_error_code(http_client_errc::protocol_error), "invalid HTTP/2 connection preface");
        }
    }
    deadlines.begin_acquire();
#endif
    attempt.committed_ = true;
    pool_.admission_changed();
    co_return false;
}

}  // namespace ruvia::detail
