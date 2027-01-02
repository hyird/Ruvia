#include "transport/tcp/client_tcp_transport.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <exception>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>

#include <asio/append.hpp>
#include <asio/associator.hpp>
#include <asio/bind_immediate_executor.hpp>
#include <asio/buffer.hpp>
#include <asio/error.hpp>
#include <asio/handler_continuation_hook.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/ssl/context.hpp>
#include <asio/ssl/error.hpp>
#if defined(_WIN32)
#include <asio/ssl/stream.hpp>
#endif
#include <asio/write.hpp>
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>

#include "capability/worker_capabilities.h"
#include "realtime/http_tunnel_session.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/connection_transport.h"
#include "ruvia/detail/worker_io_timer.h"
#include "ruvia/failure_report.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "transport/asio_ip_endpoint.h"
#include "transport/dns/dns_resolver.h"
#include "transport/tcp/transport_stream_end.h"
#include "transport/tls/client_tls.h"
#include "transport/tls/openssl_raii.h"
#if !defined(_WIN32)
#include "transport/tls/posix_tls_stream.h"
#endif
#include "transport/tls/tls.h"

namespace ruvia {

namespace {

[[nodiscard]] bool is_retryable_io_error(const std::error_code& error) noexcept {
    return error == asio::error::would_block || error == asio::error::try_again || error == asio::error::interrupted;
}

#if defined(_WIN32)
constexpr std::size_t max_plain_write_bytes = std::size_t{64} * 1024;
#endif

template <typename buffers_type, typename handler_type>
void async_write_plain(asio::ip::tcp::socket& socket, const buffers_type& buffers, handler_type&& handler) {
#if defined(_WIN32)
    const auto limit_next_write = [](const std::error_code& error, std::size_t) noexcept {
        return error ? std::size_t{} : max_plain_write_bytes;
    };
    asio::async_write(socket, buffers, limit_next_write, std::forward<handler_type>(handler));
#else
    asio::async_write(socket, buffers, std::forward<handler_type>(handler));
#endif
}

}  // namespace

#if defined(_WIN32)
class client_tls_socket;

template <typename handler_type>
class client_tls_write_handler final {
public:
    client_tls_write_handler(handler_type&& handler, client_tls_socket& socket, bool counted) :
        handler_(std::move(handler)),
        socket_(&socket),
        counted_(counted) {}

    void operator()(const std::error_code& error, std::size_t bytes);

    handler_type handler_;

private:
    client_tls_socket* socket_;
    bool counted_;
};

class client_tls_socket final {
public:
    using executor_type = asio::ip::tcp::socket::executor_type;
    using lowest_layer_type = client_tls_socket;

    explicit client_tls_socket(const executor_type& executor) :
        socket_(executor) {}

    [[nodiscard]] executor_type get_executor() noexcept {
        return socket_.get_executor();
    }
    [[nodiscard]] lowest_layer_type& lowest_layer() & noexcept RUVIA_LIFETIMEBOUND {
        return *this;
    }
    lowest_layer_type& lowest_layer() && = delete;
    [[nodiscard]] const lowest_layer_type& lowest_layer() const& noexcept RUVIA_LIFETIMEBOUND {
        return *this;
    }
    const lowest_layer_type& lowest_layer() const&& = delete;
    [[nodiscard]] asio::ip::tcp::socket& socket() & noexcept RUVIA_LIFETIMEBOUND {
        return socket_;
    }
    asio::ip::tcp::socket& socket() && = delete;
    void replace_socket(asio::ip::tcp::socket socket) noexcept {
        if (writes_ != 0) {
            std::terminate();
        }
        socket_ = std::move(socket);
        reset();
    }
    [[nodiscard]] bool is_open() const noexcept {
        return !cancelled_ && socket_.is_open();
    }
    [[nodiscard]] bool records_whole() const noexcept {
        return writes_ == 0 && !write_failed_;
    }
    void cancel(std::error_code& error) noexcept {
        cancelled_ = true;
        if (writes_ != 0) {
            write_failed_ = true;
        }
        (void)socket_.cancel(error);
    }
    void close(std::error_code& error) noexcept {
        cancelled_ = true;
        if (writes_ != 0) {
            write_failed_ = true;
        }
        std::error_code ignored;
        (void)socket_.cancel(ignored);
        (void)socket_.close(error);
    }
    void reset() noexcept {
        cancelled_ = false;
        write_failed_ = false;
    }

    template <typename buffers_type>
    std::size_t read_some(const buffers_type& buffers, std::error_code& error) {
        return socket_.read_some(buffers, error);
    }
    template <typename buffers_type>
    std::size_t write_some(const buffers_type& buffers, std::error_code& error) {
        return socket_.write_some(buffers, error);
    }
    template <typename buffers_type, typename handler_type>
    void async_read_some(const buffers_type& buffers, handler_type&& handler) {
        if (cancelled_) {
            asio::post(socket_.get_executor(), asio::append(std::forward<handler_type>(handler), asio::error::operation_aborted, std::size_t{0}));
            return;
        }
        socket_.async_read_some(buffers, std::forward<handler_type>(handler));
    }
    template <typename buffers_type, typename handler_type>
    void async_write_some(const buffers_type& buffers, handler_type&& handler) {
        using completion_type = client_tls_write_handler<std::decay_t<handler_type>>;
        if (cancelled_) {
            write_failed_ = true;
            asio::post(socket_.get_executor(), asio::append(std::forward<handler_type>(handler), asio::error::operation_aborted, std::size_t{0}));
            return;
        }
        if (writes_ == 0 && socket_.non_blocking()) {
            std::error_code error;
            const auto written = socket_.write_some(buffers, error);
            if (!is_retryable_io_error(error)) {
                if (error) {
                    write_failed_ = true;
                    asio::post(socket_.get_executor(), asio::append(std::forward<handler_type>(handler), error, written));
                    return;
                }
                const bool partial = written != asio::buffer_size(buffers);
                if (partial) {
                    ++writes_;
                }
                try {
                    asio::post(socket_.get_executor(), asio::append(completion_type(std::forward<handler_type>(handler), *this, partial), error, written));
                } catch (...) {
                    if (partial) {
                        --writes_;
                    }
                    write_failed_ = true;
                    throw;
                }
                return;
            }
        }
        ++writes_;
        try {
            socket_.async_write_some(buffers, completion_type(std::forward<handler_type>(handler), *this, true));
        } catch (...) {
            --writes_;
            write_failed_ = true;
            throw;
        }
    }

private:
    template <typename>
    friend class client_tls_write_handler;

    asio::ip::tcp::socket socket_;
    std::size_t writes_{0};
    bool write_failed_{false};
    bool cancelled_{false};
};

template <typename handler_type>
void client_tls_write_handler<handler_type>::operator()(const std::error_code& error, std::size_t bytes) {
    if (counted_) {
        --socket_->writes_;
    }
    if (socket_->cancelled_) {
        socket_->write_failed_ = true;
        std::move(handler_)(asio::error::operation_aborted, 0);
        return;
    }
    if (error) {
        socket_->write_failed_ = true;
    }
    std::move(handler_)(error, bytes);
}

template <typename handler_type>
[[nodiscard]] bool asio_handler_is_continuation(client_tls_write_handler<handler_type>* handler) {
    using asio::asio_handler_is_continuation;
    return asio_handler_is_continuation(std::addressof(handler->handler_));
}

}  // namespace ruvia

namespace asio {

template <template <typename, typename> class associator_type, typename handler_type, typename candidate_type>
struct associator<associator_type, ruvia::client_tls_write_handler<handler_type>, candidate_type> : associator_type<handler_type, candidate_type> {
    static typename associator_type<handler_type, candidate_type>::type get(const ruvia::client_tls_write_handler<handler_type>& handler) noexcept {
        return associator_type<handler_type, candidate_type>::get(handler.handler_);
    }
    static auto get(const ruvia::client_tls_write_handler<handler_type>& handler, const candidate_type& candidate) noexcept -> decltype(associator_type<handler_type, candidate_type>::get(handler.handler_, candidate)) {
        return associator_type<handler_type, candidate_type>::get(handler.handler_, candidate);
    }
};

}  // namespace asio

namespace ruvia {
#endif  // defined(_WIN32)

#if defined(_WIN32)
struct client_tcp_transport::stream_state final {
    stream_state(const asio::ip::tcp::socket::executor_type& executor, asio::ssl::context& context) try :
        tls_stream_(executor, context) {
    } catch (const std::system_error& error) {
        if (error.code().category() == asio::error::get_ssl_category()) {
            ::ERR_clear_error();
        }
        throw;
    }

    [[nodiscard]] asio::ip::tcp::socket& socket() noexcept {
        return tls_stream_.next_layer().socket();
    }
    [[nodiscard]] SSL* native_handle() noexcept {
        return tls_stream_.native_handle();
    }
    [[nodiscard]] constexpr bool ktls_send() const noexcept {
        return false;
    }
    [[nodiscard]] constexpr bool ktls_recv() const noexcept {
        return false;
    }
    void cancel(std::error_code& error) noexcept {
        tls_stream_.lowest_layer().cancel(error);
    }
    void close(std::error_code& error) noexcept {
        tls_stream_.lowest_layer().cancel(error);
        tls_stream_.lowest_layer().close(error);
    }

    asio::ssl::stream<client_tls_socket> tls_stream_;
};
#else
struct client_tcp_transport::stream_state final {
    stream_state(const asio::ip::tcp::socket::executor_type& executor, asio::ssl::context& context) :
        socket_(executor),
        tls_engine_(socket_, *context.native_handle()) {}

    [[nodiscard]] asio::ip::tcp::socket& socket() noexcept {
        return socket_;
    }
    [[nodiscard]] SSL* native_handle() noexcept {
        return tls_engine_.native_handle();
    }
    [[nodiscard]] bool ktls_send() const noexcept {
        return tls_engine_.ktls_send();
    }
    [[nodiscard]] bool ktls_recv() const noexcept {
        return tls_engine_.ktls_recv();
    }
    void replace_socket(asio::ip::tcp::socket next) noexcept {
        socket_ = std::move(next);
        tls_engine_.replace_socket(socket_);
    }
    void reset() noexcept {
        tls_engine_.reset_transport_state();
    }
    void cancel(std::error_code& error) noexcept {
        tls_engine_.mark_cancelled();
        (void)socket_.cancel(error);
    }
    void close(std::error_code& error) noexcept {
        tls_engine_.mark_cancelled();
        std::error_code ignored;
        (void)socket_.cancel(ignored);
        (void)socket_.close(error);
    }

    asio::ip::tcp::socket socket_;
    detail::posix_tls_engine tls_engine_;
};
#endif

detail::client_tcp_tunnel::client_tcp_tunnel(client_tcp_transport& transport) :
    transport_(transport) {
    transport_.tls_close_ready_ = false;
#if defined(_WIN32)
    if (transport_.secure()) {
        auto& stream = *transport_.stream_;
        tls_.emplace(*stream.tls_stream_.native_handle(), stream.socket(), transport_.worker_);
        tls_->start();
    }
#endif
}

task<std::error_code> detail::client_tcp_tunnel::write_bytes(std::string_view bytes, http_stream_end end, std::size_t& completed_bytes) {
#if defined(_WIN32)
    auto& stream = *transport_.stream_;
    if (tls_) {
        return http_socket_tunnel_transport<asio::ssl::stream<client_tls_socket>>::write_to(stream.tls_stream_, &*tls_, nullptr, bytes, end, &completed_bytes);
    }
    return http_socket_tunnel_transport<asio::ip::tcp::socket>::write_to(stream.socket(), nullptr, nullptr, bytes, end, &completed_bytes);
#else
    completed_bytes = 0;
    if (!bytes.empty()) {
        const auto written = co_await transport_.write(bytes, operation_deadline(std::nullopt));
        completed_bytes = written.bytes_;
        if (!written.ok()) {
            co_return written.error_ ? written.error_ : std::make_error_code(std::errc::io_error);
        }
    }
    if (end == http_stream_end::end_stream) {
        const auto finished = co_await transport_.finish_send(operation_deadline(std::nullopt));
        if (!finished.ok()) {
            co_return finished.error_ ? finished.error_ : std::make_error_code(std::errc::io_error);
        }
    }
    co_return std::error_code{};
#endif
}

bool is_tls_error(const std::error_code& error) noexcept {
    return error.category() == asio::error::get_ssl_category() || error == asio::ssl::error::stream_truncated;
}

client_tcp_transport::client_tcp_transport(asio::io_context& io, asio::ssl::context& tls, const worker_ref& worker_value, client_tcp_endpoint endpoint, client_wire_counters& counters) :
    io_(io),
    worker_(worker_value),
    tls_(tls),
    endpoint_(endpoint),
    literal_endpoint_([&]() -> std::optional<asio::ip::tcp::endpoint> {
        if (const auto address = try_parse_asio_ip_address(endpoint_.host_)) {
            return asio::ip::tcp::endpoint(*address, endpoint_.port_.value());
        }
        return std::nullopt;
    }()),
    counters_(counters),
    resolver_(worker_value),
    operations_(worker_value) {
    // Owners build their transports eagerly, before any member that must be
    // retired, so a host this worker cannot look up rejects the client itself.
    require_client_host_lookup(endpoint_.host_, worker_);
}

client_tcp_transport::~client_tcp_transport() = default;

void client_tcp_transport::abort(client_abort_reason reason) noexcept {
    // The latest owner decision wins: a pool shutdown reports closing even if
    // a request cancellation reached the transport first.
    if (reason != client_abort_reason::none) {
        abort_reason_ = reason;
    }
    if (writing_ || reason == client_abort_reason::timeout || reason == client_abort_reason::cancelled) {
        tls_close_ready_ = false;
    }
    resolver_.cancel();
    std::error_code ignored;
    if (connecting_ != nullptr) {
        connecting_->cancel();
    } else if (stream_ && stream_->socket().is_open()) {
        // cancel() cannot reach a composed write between a queued partial
        // completion and its next socket operation. Prevent resubmission.
        if (writing_) {
            stream_->close(ignored);
        } else {
            stream_->cancel(ignored);
        }
    }
}

void client_tcp_transport::close() noexcept {
    read_.timer_.cancel();
    read_.deadline_.reset();
    write_.timer_.cancel();
    write_.deadline_.reset();
    resolver_.cancel();
    if (connecting_ != nullptr) {
        connecting_->cancel();
    }
    if (!stream_ || !stream_->socket().is_open()) {
        return;
    }
    send_close_notify();
    std::error_code ignored;
    stream_->close(ignored);
}

void client_tcp_transport::send_close_notify() noexcept {
    if (!tls_close_ready_ || writing_) {
        return;
    }
    tls_close_ready_ = false;
#if defined(_WIN32)
    auto& layer = stream_->tls_stream_.next_layer();
    auto& socket = layer.socket();
    SSL* const native = stream_->tls_stream_.native_handle();
    if (!layer.records_whole() || !socket.is_open() || SSL_is_init_finished(native) != 1 || (SSL_get_shutdown(native) & SSL_SENT_SHUTDOWN) != 0) {
        return;
    }
    SSL_set_shutdown(native, SSL_get_shutdown(native) | SSL_RECEIVED_SHUTDOWN);
    std::error_code error;
    (void)stream_->tls_stream_.shutdown(error);
    if (error) {
        ::ERR_clear_error();
    }
#else
    std::error_code error;
    stream_->tls_engine_.best_effort_shutdown_send(error);
#endif
}

client_idle_transport_status client_tcp_transport::idle_status() noexcept {
    if (!stream_) {
        return client_idle_transport_status::closed;
    }
    auto& socket = stream_->socket();
    if (!socket.is_open()) {
        return client_idle_transport_status::closed;
    }
#if !defined(_WIN32)
    if (secure()) {
        switch (stream_->tls_engine_.probe_idle()) {
            case detail::posix_tls_idle_status::reusable:
                return client_idle_transport_status::reusable;
            case detail::posix_tls_idle_status::pending_input:
                return client_idle_transport_status::pending_input;
            case detail::posix_tls_idle_status::closed:
                return client_idle_transport_status::closed;
        }
    }
#else
    if (secure()) {
        SSL* const native = stream_->tls_stream_.native_handle();
        if (SSL_has_pending(native) != 0 || BIO_ctrl_pending(SSL_get_rbio(native)) != 0) {
            return client_idle_transport_status::pending_input;
        }
    }
#endif
    std::error_code error;
    char byte{};
    const auto bytes = socket.receive(asio::buffer(&byte, 1), asio::socket_base::message_peek, error);
    if (error == asio::error::would_block) {
        return client_idle_transport_status::reusable;
    }
    return !error && bytes != 0 ? client_idle_transport_status::pending_input : client_idle_transport_status::closed;
}

asio::ip::tcp::socket* client_tcp_transport::readiness_socket() noexcept {
    return stream_ ? &stream_->socket() : nullptr;
}

void client_tcp_transport::cancel_wait() noexcept {
    if (stream_) {
        std::error_code ignored;
        (void)stream_->socket().cancel(ignored);
    }
}

bool client_tcp_transport::arm(lane_deadline& lane, const operation_deadline& timeout) {
    lane.timer_.cancel();
    const auto remaining = timeout.remaining();
    if (!remaining) {
        lane.deadline_.reset();
        return true;
    }
    if (remaining->count() == 0) {
        lane.deadline_.reset();
        return false;
    }
    const auto deadline_value = *timeout.deadline();
    lane.deadline_.arm(deadline_value);
    auto on_timer = [this, &lane](worker_timer_status outcome) noexcept {
        if (outcome == worker_timer_status::expired && lane.deadline_.expire(std::chrono::steady_clock::now())) {
            abort(client_abort_reason::timeout);
        } else if (outcome == worker_timer_status::cancelled && lane.deadline_.engaged()) {
            lane.deadline_.reset();
            abort(client_abort_reason::closing);
        }
    };
    const bool scheduled = [&] {
        if (!worker_.accepting()) {
            if (const auto retained_io = detail::active_retained_io_token(io_, worker_)) {
                return detail::schedule_io_timer(lane.timer_, retained_io, deadline_value, std::move(on_timer));
            }
        }
        return detail::schedule_io_timer(lane.timer_, worker_, deadline_value, std::move(on_timer));
    }();
    if (!scheduled) {
        lane.deadline_.reset();
        abort(client_abort_reason::closing);
        return false;
    }
    return true;
}

bool client_tcp_transport::clear(lane_deadline& lane) noexcept {
    lane.timer_.cancel();
    return lane.deadline_.take_expired();
}

client_transport_result client_tcp_transport::aborted(std::size_t bytes) const noexcept {
    return {.status_ = client_transport_status::aborted, .abort_ = abort_reason_ == client_abort_reason::none ? client_abort_reason::timeout : abort_reason_, .bytes_ = bytes};
}

client_transport_result client_tcp_transport::finish(lane_deadline& lane, const operation_deadline& timeout, const std::error_code& error, std::size_t bytes, client_transport_status failure) noexcept {
    if ((clear(lane) || timeout.expired()) && abort_reason_ == client_abort_reason::none) {
        abort_reason_ = client_abort_reason::timeout;
    }
    if (!worker_.accepting() && error == asio::error::operation_aborted && abort_reason_ == client_abort_reason::none) {
        abort_reason_ = client_abort_reason::closing;
    }
    if (abort_reason_ != client_abort_reason::none) {
        tls_close_ready_ = false;
        return aborted(bytes);
    }
    if (error) {
        if (failure == client_transport_status::io_failed && detail::is_stream_read_end(error)) {
            return {.status_ = client_transport_status::eof, .bytes_ = bytes, .error_ = error};
        }
        const auto status = secure() && tls_started_ && is_tls_error(error) ? client_transport_status::tls_failed : failure;
        return {.status_ = status, .bytes_ = bytes, .error_ = error};
    }
    return {.bytes_ = bytes};
}

task<client_transport_result> client_tcp_transport::connect(operation_deadline timeout) & {
    return operations_.attach(connect_socket(timeout));
}

task<client_transport_result> client_tcp_transport::connect_socket(operation_deadline timeout) {
    const auto connect_started = std::chrono::steady_clock::now();
    connect_duration_ = {};
    tls_duration_ = {};
    local_endpoint_ = {};
    peer_endpoint_ = {};
    tls_close_ready_ = false;
    writing_ = false;
    remaining_inline_io_ = max_inline_io;
    if (!stream_) {
        stream_ = std::make_unique<stream_state>(io_.get_executor(), tls_);
    } else if (tls_started_) {
#if defined(_WIN32)
        // Closing a socket leaves Asio's encrypted input cursor and BIO pair
        // alive. Swap through a fresh stream so the retired SSL engine is
        // destroyed without overwriting its native owner, and the socket
        // layer's record accounting starts over.
        stream_state fresh(stream_->tls_stream_.get_executor(), tls_);
        std::swap(stream_->tls_stream_, fresh.tls_stream_);
#else
        stream_->tls_engine_.reset_ssl(*tls_.native_handle());
#endif
        tls_started_ = false;
    } else {
#if defined(_WIN32)
        stream_->tls_stream_.next_layer().reset();
#else
        stream_->reset();
#endif
    }
    if (!arm(read_, timeout)) {
        co_return aborted();
    }
    if (abort_reason_ != client_abort_reason::none || read_.deadline_.expired() || timeout.expired()) {
        co_return finish(read_, timeout, {}, 0, client_transport_status::resolve_failed);
    }
    dns_resolve_result resolved;
    if (endpoint_.resolve_) {
        resolved = co_await endpoint_.resolve_(endpoint_.resolve_context_, resolver_, timeout, endpoint_.host_, endpoint_.port_);
    } else if (literal_endpoint_) {
        resolved.literal_ = literal_endpoint_;
    } else {
        resolved = co_await resolver_.resolve_impl(endpoint_.host_, endpoint_.port_, timeout, {}, {}, retain_dns_io_);
    }
    if (abort_reason_ != client_abort_reason::none || read_.deadline_.expired() || timeout.expired()) {
        co_return finish(read_, timeout, {}, 0, client_transport_status::resolve_failed);
    }
    if (resolved.error_) {
        co_return finish(read_, timeout, resolved.error_, 0, client_transport_status::resolve_failed);
    }
    if (resolved.literal_) {
        // One numeric endpoint needs neither a resolver result allocation nor
        // the multi-address race. The same transport deadline and cancellation
        // own this socket as in the ordinary I/O paths.
#if defined(_WIN32)
        stream_->tls_stream_.next_layer().replace_socket(asio::ip::tcp::socket(stream_->tls_stream_.get_executor()));
#else
        stream_->replace_socket(asio::ip::tcp::socket(io_.get_executor()));
#endif
        const auto connected = co_await async_asio([this, endpoint = *resolved.literal_](auto handler) mutable {
            stream_->socket().async_connect(endpoint, std::move(handler));
        });
        if (connected.code() || abort_reason_ != client_abort_reason::none || read_.deadline_.expired() || timeout.expired()) {
            co_return finish(read_, timeout, connected.code(), 0, client_transport_status::connect_failed);
        }
    } else {
        happy_eyeballs_dialer connector(worker_, io_.get_executor(), resolved.addresses_);
        resolved = {};
        connecting_ = &connector;
        struct clear_connector final {
            happy_eyeballs_dialer*& value_;
            ~clear_connector() {
                value_ = nullptr;
            }
        } connector_guard{connecting_};
        auto connected = co_await connector.connect();
        connecting_ = nullptr;
        if (connected.error_ || abort_reason_ != client_abort_reason::none || read_.deadline_.expired() || timeout.expired()) {
            co_return finish(read_, timeout, connected.error_, 0, client_transport_status::connect_failed);
        }
        if (!connected.socket_) {
            std::terminate();
        }
#if defined(_WIN32)
        stream_->tls_stream_.next_layer().replace_socket(std::move(*connected.socket_));
#else
        stream_->replace_socket(std::move(*connected.socket_));
#endif
    }
    connect_duration_ = std::chrono::steady_clock::now() - connect_started;
    std::error_code peer_error;
    peer_endpoint_ = stream_->socket().remote_endpoint(peer_error);
    if (!peer_error) {
        local_endpoint_ = stream_->socket().local_endpoint(peer_error);
    }
    if (peer_error) {
        co_return finish(read_, timeout, peer_error, 0, client_transport_status::connect_failed);
    }
    auto mode_error = apply_tcp_socket_policies(stream_->socket(), endpoint_.tcp_);
    // Every socket operation is asynchronous or a bounded probe, and the TLS
    // socket layer writes records directly.
    if (!mode_error) {
        stream_->socket().non_blocking(true, mode_error);
    }
    if (mode_error || !secure()) {
        co_return finish(read_, timeout, mode_error, 0, client_transport_status::connect_failed);
    }
#if !defined(_WIN32)
    stream_->tls_engine_.replace_socket(stream_->socket());
#endif
    // Match inbound TLS: fill the existing bounded BIO before flushing.
    auto* const native = stream_->native_handle();
    SSL_clear_mode(native, SSL_MODE_ENABLE_PARTIAL_WRITE);
    tls_started_ = true;
    if (const auto prepared = prepare_client_tls_stream(*native, endpoint_.identity_host_.empty() ? endpoint_.tls_->tls_host(endpoint_.host_) : endpoint_.identity_host_, endpoint_.alpn_); prepared != client_tls_setup_error::none) {
        (void)clear(read_);
        co_return client_transport_result{.status_ = client_transport_status::tls_failed, .error_ = make_client_tls_setup_error_code(prepared)};
    }
    const auto tls_started = std::chrono::steady_clock::now();
    const auto handshake = co_await async_asio([this](auto handler) mutable {
#if defined(_WIN32)
        stream_->tls_stream_.async_handshake(asio::ssl::stream_base::client, std::move(handler));
#else
        detail::posix_tls_handshake_op<std::decay_t<decltype(handler)>>{&stream_->tls_engine_, asio::ssl::stream_base::client, std::move(handler)}.start();
#endif
    });
    tls_duration_ = std::chrono::steady_clock::now() - tls_started;
    auto result_value = finish(read_, timeout, handshake.code(), 0, client_transport_status::tls_failed);
    tls_close_ready_ = result_value.ok();
    co_return result_value;
}

bool client_tcp_transport::ktls_send() const noexcept {
    return secure() && tls_started_ && stream_ != nullptr && stream_->ktls_send();
}

bool client_tcp_transport::ktls_recv() const noexcept {
    return secure() && tls_started_ && stream_ != nullptr && stream_->ktls_recv();
}

std::string_view client_tcp_transport::alpn() & noexcept {
    return tls_started_ ? detail::tls_selected_alpn(*stream_->native_handle()) : std::string_view{};
}

task<client_transport_result> client_tcp_transport::read_some(std::span<char> bytes_value, operation_deadline timeout) & {
    return operations_.attach(read_bytes(bytes_value, timeout));
}

task<client_transport_result> client_tcp_transport::read_bytes(std::span<char> bytes_value, operation_deadline timeout) {
    if (abort_reason_ != client_abort_reason::none) {
        co_return aborted();
    }
    if (bytes_value.empty()) {
        co_return timeout.expired() ? aborted() : client_transport_result{};
    }
    if (!stream_) {
        co_return client_transport_result{.status_ = client_transport_status::io_failed, .error_ = std::make_error_code(std::errc::not_connected)};
    }
    const auto buffer = asio::buffer(bytes_value);
    if (!secure() && remaining_inline_io_ != 0) {
        auto& socket = stream_->socket();
        if (socket.non_blocking()) {
            if (timeout.expired()) {
                abort_reason_ = client_abort_reason::timeout;
                co_return aborted();
            }
            std::error_code sync_error;
            const auto sync_read = socket.read_some(buffer, sync_error);
            if (!sync_error) {
                --remaining_inline_io_;
                counters_.received_ += sync_read;
                if (timeout.expired()) {
                    abort_reason_ = client_abort_reason::timeout;
                    co_return aborted(sync_read);
                }
                co_return sync_read == 0 ? client_transport_result{.status_ = client_transport_status::eof} : client_transport_result{.bytes_ = sync_read};
            }
            if (!is_retryable_io_error(sync_error)) {
                co_return finish(read_, timeout, sync_error, 0, client_transport_status::io_failed);
            }
        }
    }
    if (!arm(read_, timeout)) {
        co_return aborted();
    }
    const auto completion = secure()
        ? co_await async_asio<std::size_t>([this, bytes_value, buffer](auto handler) mutable {
#if defined(_WIN32)
        static_cast<void>(bytes_value);
        stream_->tls_stream_.async_read_some(buffer, std::move(handler));
#else
        static_cast<void>(buffer);
        detail::posix_tls_read_op<std::decay_t<decltype(handler)>>{&stream_->tls_engine_, bytes_value, std::move(handler)}.start();
#endif
    })
        : co_await async_asio<std::size_t>([this, buffer](auto handler) mutable {
        auto& socket = stream_->socket();
        // await_suspend consumes an immediate completion without resuming a
        // coroutine that has not suspended yet. TLS composed reads stay deferred.
        socket.async_read_some(buffer, asio::bind_immediate_executor(socket.get_executor(), std::move(handler)));
    });
    remaining_inline_io_ = max_inline_io;
    // After a TLS failure the engine owes the peer no further records.
    if (is_tls_error(completion.code())) {
        tls_close_ready_ = false;
    }
    const auto transferred = completion.value();
    counters_.received_ += transferred;
    auto result_value = finish(read_, timeout, completion.code(), transferred, client_transport_status::io_failed);
    if (result_value.ok() && result_value.bytes_ == 0) {
        result_value.status_ = client_transport_status::eof;
    }
    co_return result_value;
}

template <typename buffers_type>
task<client_transport_result> client_tcp_transport::write_buffers(buffers_type buffers, operation_deadline timeout) {
    if (abort_reason_ != client_abort_reason::none) {
        co_return aborted();
    }
    const auto total_bytes = asio::buffer_size(buffers);
    if (total_bytes == 0) {
        co_return timeout.expired() ? aborted() : client_transport_result{};
    }
    if (!stream_) {
        co_return client_transport_result{.status_ = client_transport_status::io_failed, .error_ = std::make_error_code(std::errc::not_connected)};
    }
    std::size_t sync_written = 0;
    std::array<asio::const_buffer, 8> remaining_buffers{};
    std::size_t remaining_count = 0;
    std::size_t buffer_count = 0;
    for (auto it = asio::buffer_sequence_begin(buffers), end = asio::buffer_sequence_end(buffers); it != end && buffer_count <= remaining_buffers.size(); ++it) {
        ++buffer_count;
    }
#if defined(_WIN32)
    const bool allow_sync_write = !secure() && remaining_inline_io_ != 0 && buffer_count <= remaining_buffers.size() && total_bytes <= max_plain_write_bytes;
#else
    const bool allow_sync_write = (!secure() || ktls_send()) && remaining_inline_io_ != 0 && buffer_count <= remaining_buffers.size();
#endif
    if (allow_sync_write) {
        auto& socket = stream_->socket();
        if (socket.non_blocking()) {
            if (timeout.expired()) {
                abort_reason_ = client_abort_reason::timeout;
                co_return aborted();
            }
            std::error_code sync_error;
            bool would_block = false;
#if !defined(_WIN32)
            if (secure()) {
                for (auto it = asio::buffer_sequence_begin(buffers), end = asio::buffer_sequence_end(buffers); it != end; ++it) {
                    const asio::const_buffer piece(*it);
                    if (piece.size() != 0) {
                        remaining_buffers[remaining_count++] = piece;
                    }
                }
                const detail::posix_tls_engine::write_flight_scope flight(stream_->tls_engine_);
                const auto step = stream_->tls_engine_.try_write_buffers(std::span<const asio::const_buffer>(remaining_buffers.data(), remaining_count), 0, sync_written, sync_error);
                remaining_count = 0;
                would_block = (step == detail::posix_tls_step::want_write || step == detail::posix_tls_step::want_read);
            } else {
                sync_written = socket.write_some(buffers, sync_error);
                would_block = is_retryable_io_error(sync_error);
            }
#else
            sync_written = socket.write_some(buffers, sync_error);
            would_block = is_retryable_io_error(sync_error);
#endif
            if (!sync_error && !would_block) {
                counters_.sent_ += sync_written;
                if (sync_written == total_bytes) {
                    --remaining_inline_io_;
                    if (timeout.expired()) {
                        abort_reason_ = client_abort_reason::timeout;
                        co_return aborted(sync_written);
                    }
                    co_return client_transport_result{.bytes_ = sync_written};
                }
                std::size_t skip = sync_written;
                for (auto it = asio::buffer_sequence_begin(buffers), end = asio::buffer_sequence_end(buffers); it != end; ++it) {
                    asio::const_buffer piece(*it);
                    if (piece.size() <= skip) {
                        skip -= piece.size();
                        continue;
                    }
                    piece += skip;
                    skip = 0;
                    if (remaining_count == remaining_buffers.size()) {
                        std::terminate();
                    }
                    remaining_buffers[remaining_count++] = piece;
                }
            } else if (!would_block) {
                counters_.sent_ += sync_written;
                tls_close_ready_ = false;
                auto result_value = finish(write_, timeout, sync_error, sync_written, client_transport_status::io_failed);
                if (result_value.status_ == client_transport_status::eof) {
                    result_value.status_ = client_transport_status::io_failed;
                }
                co_return result_value;
            } else {
                sync_written = 0;
            }
        }
    }
    if (!arm(write_, timeout)) {
        tls_close_ready_ = false;
        co_return aborted(sync_written);
    }
    struct write_guard final {
        bool& writing_;
        explicit write_guard(bool& writing) noexcept :
            writing_(writing) {
            writing_ = true;
        }
        ~write_guard() noexcept {
            writing_ = false;
        }
    } guard(writing_);
    const auto tail = std::span<const asio::const_buffer>(remaining_buffers.data(), sync_written != 0 ? remaining_count : 0);
    const auto completion = co_await async_asio<std::size_t>([this, &buffers, tail](auto handler) {
        if (secure()) {
#if defined(_WIN32)
            static_cast<void>(tail);
            asio::async_write(stream_->tls_stream_, buffers, std::move(handler));
#else
            if (!tail.empty()) {
                detail::inline_or_heap_const_buffers owned(tail);
                const auto rem = owned.total_bytes();
                detail::posix_tls_write_all_op<detail::inline_or_heap_const_buffers, detail::no_write_progress, std::decay_t<decltype(handler)>>{&stream_->tls_engine_, std::move(owned), 0, rem, 0, false, detail::no_write_progress{}, std::move(handler)}.start();
            } else {
                detail::inline_or_heap_const_buffers owned(buffers);
                const auto rem = owned.total_bytes();
                detail::posix_tls_write_all_op<detail::inline_or_heap_const_buffers, detail::no_write_progress, std::decay_t<decltype(handler)>>{&stream_->tls_engine_, std::move(owned), 0, rem, 0, false, detail::no_write_progress{}, std::move(handler)}.start();
            }
#endif
        } else if (!tail.empty()) {
            async_write_plain(stream_->socket(), tail, std::move(handler));
        } else {
            async_write_plain(stream_->socket(), buffers, std::move(handler));
        }
    });
    remaining_inline_io_ = max_inline_io;
    if (completion.code()) {
        tls_close_ready_ = false;
    }
    const auto transferred = completion.value();
    counters_.sent_ += transferred;
    auto result_value = finish(write_, timeout, completion.code(), sync_written + transferred, client_transport_status::io_failed);
    if (result_value.status_ == client_transport_status::eof) {
        result_value.status_ = client_transport_status::io_failed;
    }
    co_return result_value;
}

task<client_transport_result> client_tcp_transport::write(std::string_view bytes_value, operation_deadline timeout) & {
    return operations_.attach(write_buffers(asio::buffer(bytes_value), timeout));
}

task<client_transport_result> client_tcp_transport::write(std::span<const asio::const_buffer> buffers, operation_deadline timeout) & {
    return operations_.attach(write_buffers(buffers, timeout));
}

task<client_transport_result> client_tcp_transport::finish_send(operation_deadline timeout) & {
    return operations_.attach(finish_send_owned(timeout));
}

task<client_transport_result> client_tcp_transport::finish_send_owned(operation_deadline timeout) {
    if (abort_reason_ != client_abort_reason::none || timeout.expired()) {
        co_return aborted();
    }
    if (!stream_) {
        co_return client_transport_result{.status_ = client_transport_status::io_failed, .error_ = std::make_error_code(std::errc::not_connected)};
    }
    if (!secure()) {
        std::error_code error;
        stream_->socket().shutdown(asio::ip::tcp::socket::shutdown_send, error);
        if (error) {
            co_return finish(write_, timeout, error, 0, client_transport_status::io_failed);
        }
        co_return client_transport_result{};
    }
#if !defined(_WIN32)
    auto& socket = stream_->socket();
    SSL* const native = stream_->native_handle();
    if (!stream_->tls_engine_.records_whole() || !socket.is_open() || SSL_is_init_finished(native) != 1) {
        tls_close_ready_ = false;
        co_return client_transport_result{.status_ = client_transport_status::tls_failed, .error_ = std::make_error_code(std::errc::io_error)};
    }
    if ((SSL_get_shutdown(native) & SSL_SENT_SHUTDOWN) != 0) {
        tls_close_ready_ = false;
        co_return client_transport_result{};
    }
    tls_close_ready_ = false;
    if (!arm(write_, timeout)) {
        co_return aborted();
    }
    struct posix_write_guard final {
        bool& writing_;
        explicit posix_write_guard(bool& writing) noexcept :
            writing_(writing) {
            writing_ = true;
        }
        ~posix_write_guard() noexcept {
            writing_ = false;
        }
    } posix_guard(writing_);
    const auto shutdown_completion = co_await async_asio([this](auto handler) mutable {
        detail::posix_tls_shutdown_op<std::decay_t<decltype(handler)>>{&stream_->tls_engine_, std::move(handler)}.start();
    });
    auto posix_result = finish(write_, timeout, shutdown_completion.code(), 0, client_transport_status::io_failed);
    if (posix_result.status_ == client_transport_status::eof) {
        posix_result.status_ = client_transport_status::io_failed;
    }
    co_return posix_result;
#else
    auto& layer = stream_->tls_stream_.next_layer();
    auto& socket = layer.socket();
    SSL* const native = stream_->tls_stream_.native_handle();
    if (!layer.records_whole() || !socket.is_open() || SSL_is_init_finished(native) != 1) {
        tls_close_ready_ = false;
        co_return client_transport_result{.status_ = client_transport_status::tls_failed, .error_ = std::make_error_code(std::errc::io_error)};
    }
    if ((SSL_get_shutdown(native) & SSL_SENT_SHUTDOWN) != 0) {
        tls_close_ready_ = false;
        co_return client_transport_result{};
    }
    BIO* const previous_wbio = SSL_get_wbio(native);
    if (previous_wbio == nullptr || BIO_up_ref(previous_wbio) != 1) {
        ::ERR_clear_error();
        tls_close_ready_ = false;
        throw std::bad_alloc();
    }
    detail::openssl_bio_ptr owned_previous(previous_wbio);
    detail::openssl_bio_ptr capture(BIO_new(BIO_s_mem()));
    if (!capture) {
        ::ERR_clear_error();
        tls_close_ready_ = false;
        throw std::bad_alloc();
    }
    std::array<char, 128> inline_alert{};
    std::size_t alert_size = 0;
    std::string heap_alert;
    int shutdown_rc = -1;
    unsigned long ssl_err = 0;
    {
        struct restore_wbio_guard final {
            SSL* native_;
            detail::openssl_bio_ptr previous_;
            bool& tls_close_ready_;
            ~restore_wbio_guard() noexcept {
                SSL_set0_wbio(native_, previous_.release());
                tls_close_ready_ = false;
            }
        };
        BIO* const capture_raw = capture.release();
        SSL_set0_wbio(native, capture_raw);
        const restore_wbio_guard restore{native, std::move(owned_previous), tls_close_ready_};

        ::ERR_clear_error();
        shutdown_rc = ::SSL_shutdown(native);
        if (shutdown_rc < 0) {
            ssl_err = ::ERR_get_error();
            ::ERR_clear_error();
        } else {
            char* alert_ptr = nullptr;
            const long len = BIO_get_mem_data(capture_raw, &alert_ptr);
            if (len < 0 || (len > 0 && alert_ptr == nullptr)) {
                ::ERR_clear_error();
                shutdown_rc = -1;
            } else if (len > 0) {
                alert_size = static_cast<std::size_t>(len);
                if (alert_size <= inline_alert.size()) {
                    std::copy_n(alert_ptr, alert_size, inline_alert.data());
                } else {
                    heap_alert.assign(alert_ptr, alert_size);
                }
            }
        }
    }
    if (shutdown_rc < 0) {
        const auto code = ssl_err == 0 ? std::make_error_code(std::errc::protocol_error) : std::error_code(static_cast<int>(ssl_err), asio::error::get_ssl_category());
        co_return client_transport_result{.status_ = client_transport_status::tls_failed, .error_ = code};
    }
    if (alert_size == 0) {
        co_return client_transport_result{};
    }
    if (!arm(write_, timeout)) {
        co_return aborted();
    }
    struct write_guard final {
        bool& writing_;
        explicit write_guard(bool& writing) noexcept :
            writing_(writing) {
            writing_ = true;
        }
        ~write_guard() noexcept {
            writing_ = false;
        }
    } guard(writing_);
    const auto buf = heap_alert.empty() ? asio::buffer(inline_alert.data(), alert_size) : asio::buffer(heap_alert.data(), heap_alert.size());
    const auto completion = co_await async_asio<std::size_t>([this, buf](auto handler) mutable {
        asio::async_write(stream_->tls_stream_.next_layer(), buf, std::move(handler));
    });
    auto result_value = finish(write_, timeout, completion.code(), completion.value(), client_transport_status::io_failed);
    if (result_value.status_ == client_transport_status::eof) {
        result_value.status_ = client_transport_status::io_failed;
    }
    co_return result_value;
#endif
}

bool is_peer_disconnect_error(const std::error_code& error) noexcept {
    if (!error) {
        return false;
    }
    if (error == asio::error::eof || error == asio::error::connection_reset || error == asio::error::broken_pipe || error == asio::error::connection_aborted || error == asio::error::shut_down || error == asio::error::not_connected) {
        return true;
    }
    if (error == std::errc::broken_pipe || error == std::errc::connection_reset || error == std::errc::connection_aborted || error == std::errc::not_connected) {
        return true;
    }
    return false;
}

bool is_peer_disconnect_or_cancellation(const std::error_code& error) noexcept {
    return is_peer_disconnect_error(error) || is_cancellation_error(error);
}

bool is_peer_disconnect_or_cancellation(const std::exception_ptr& exception) noexcept {
    if (exception == nullptr) {
        return false;
    }
    try {
        std::rethrow_exception(exception);
    } catch (const std::system_error& error) {
        return is_peer_disconnect_or_cancellation(error.code());
    } catch (const blocking_operation_rejected& rejected) {
        return rejected.status() == blocking_status::cancelled || rejected.status() == blocking_status::worker_stopping || rejected.status() == blocking_status::pool_stopped;
    } catch (...) {
        return false;
    }
}

}  // namespace ruvia
