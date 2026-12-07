#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>

#include <asio/append.hpp>
#include <asio/associator.hpp>
#include <asio/buffer.hpp>
#include <asio/error.hpp>
#include <asio/handler_continuation_hook.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/socket_base.hpp>
#include <asio/ssl/context.hpp>
#include <asio/ssl/stream.hpp>

#include "ruvia/asio_bridge.h"
#include "ruvia/client_tls.h"
#include "ruvia/client_transport_config.h"
#include "ruvia/dns_resolver.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/operation_scope.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

namespace ruvia {

// Returns the error of the first enabled policy that cannot be applied.
[[nodiscard]] inline std::error_code apply_tcp_socket_policies(asio::ip::tcp::socket& socket, const client_tcp_config& config) noexcept {
    std::error_code error;
    if (config.no_delay_ == tcp_no_delay_policy::enable) {
        socket.set_option(asio::ip::tcp::no_delay(true), error);
        if (error) {
            return error;
        }
    }
    if (config.keep_alive_ == tcp_keep_alive_policy::enable) {
        socket.set_option(asio::socket_base::keep_alive(true), error);
    }
    return error;
}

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
    using native_handle_type = asio::ip::tcp::socket::native_handle_type;
    using protocol_type = asio::ip::tcp;
    using endpoint_type = asio::ip::tcp::endpoint;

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
    [[nodiscard]] bool records_whole() const noexcept {
        return writes_ == 0 && !write_failed_;
    }
    [[nodiscard]] bool is_open() const noexcept {
        return socket_.is_open();
    }
    [[nodiscard]] native_handle_type native_handle() {
        return socket_.native_handle();
    }
    void open(const protocol_type& protocol = asio::ip::tcp::v4()) {
        reset();
        socket_.open(protocol);
    }
    void open(const protocol_type& protocol, std::error_code& error) noexcept {
        reset();
        (void)socket_.open(protocol, error);
    }
    void connect(const endpoint_type& endpoint) {
        reset();
        socket_.connect(endpoint);
    }
    void connect(const endpoint_type& endpoint, std::error_code& error) noexcept {
        reset();
        (void)socket_.connect(endpoint, error);
    }
    void cancel() {
        std::error_code error;
        cancel(error);
        if (error) {
            throw std::system_error(error);
        }
    }
    void cancel(std::error_code& error) noexcept {
        cancelled_ = true;
        if (writes_ != 0) {
            write_failed_ = true;
        }
        (void)socket_.cancel(error);
    }
    void close() {
        std::error_code error;
        close(error);
        if (error) {
            throw std::system_error(error);
        }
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
            if (error != asio::error::would_block && error != asio::error::try_again && error != asio::error::interrupted) {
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

enum class client_abort_reason : std::uint8_t {
    none,
    timeout,
    cancelled,
    closing,
};

enum class client_transport_status : std::uint8_t {
    ok,
    eof,
    aborted,
    resolve_failed,
    connect_failed,
    tls_failed,
    io_failed,
};

struct client_transport_result final {
    client_transport_status status_{client_transport_status::ok};
    client_abort_reason abort_{client_abort_reason::none};
    std::size_t bytes_{0};
    std::error_code error_{};

    [[nodiscard]] bool ok() const noexcept {
        return status_ == client_transport_status::ok;
    }
};

struct client_wire_counters final {
    std::size_t sent_{};
    std::size_t received_{};
};

enum class client_idle_transport_status : std::uint8_t {
    reusable,
    closed,
    pending_input,
};

struct client_tcp_endpoint final {
    std::string_view host_;
    std::uint16_t port_;
    const client_tls_config_storage* tls_;
    client_tcp_config tcp_;
    std::span<const unsigned char> alpn_{};
    std::string_view identity_host_{};
    void* resolve_context_{};
    task<dns_resolve_result> (*resolve_)(void*, dns_resolver&, const operation_deadline&, std::string_view, std::uint16_t){};
};

[[nodiscard]] bool is_tls_error(const std::error_code& error) noexcept;

// Outbound TCP/TLS byte transport shared by HTTP/1, WebSocket, raw TCP and
// Redis clients. One worker owns the socket; read and write lanes carry
// independent deadlines.
class client_tcp_transport final {
public:
    client_tcp_transport(asio::io_context& io, asio::ssl::context& tls, const worker_ref& worker_value, client_tcp_endpoint endpoint, client_wire_counters& counters);
    client_tcp_transport(asio::io_context&, asio::ssl::context&, worker_ref&&, client_tcp_endpoint, client_wire_counters&) = delete;
    client_tcp_transport(asio::io_context&, asio::ssl::context&, const worker_ref&&, client_tcp_endpoint, client_wire_counters&) = delete;
    ~client_tcp_transport();
    client_tcp_transport(const client_tcp_transport&) = delete;
    client_tcp_transport& operator=(const client_tcp_transport&) = delete;

    [[nodiscard]] bool secure() const noexcept {
        return endpoint_.tls_ != nullptr;
    }
    [[nodiscard]] const client_tcp_endpoint& endpoint() const& noexcept RUVIA_LIFETIMEBOUND {
        return endpoint_;
    }
    const client_tcp_endpoint& endpoint() const&& = delete;
    [[nodiscard]] task<client_transport_result> connect(operation_deadline timeout) &;
    task<client_transport_result> connect(operation_deadline) && = delete;
    void offer_alpn(client_alpn alpn) noexcept {
        endpoint_.alpn_ = client_alpn_bytes(alpn);
    }
    [[nodiscard]] const asio::ip::tcp::endpoint& local_endpoint() const& noexcept RUVIA_LIFETIMEBOUND {
        return local_endpoint_;
    }
    const asio::ip::tcp::endpoint& local_endpoint() const&& = delete;
    [[nodiscard]] const asio::ip::tcp::endpoint& peer_endpoint() const& noexcept RUVIA_LIFETIMEBOUND {
        return peer_endpoint_;
    }
    const asio::ip::tcp::endpoint& peer_endpoint() const&& = delete;
    [[nodiscard]] std::chrono::steady_clock::duration connect_duration() const noexcept {
        return connect_duration_;
    }
    [[nodiscard]] std::chrono::steady_clock::duration tls_duration() const noexcept {
        return tls_duration_;
    }
    [[nodiscard]] std::string_view alpn() & noexcept RUVIA_LIFETIMEBOUND;
    std::string_view alpn() && = delete;
    [[nodiscard]] task<client_transport_result> read_some(std::span<char> bytes, operation_deadline timeout) &;
    task<client_transport_result> read_some(std::span<char>, operation_deadline) && = delete;
    [[nodiscard]] task<client_transport_result> write(std::string_view bytes, operation_deadline timeout) &;
    task<client_transport_result> write(std::string_view, operation_deadline) && = delete;
    [[nodiscard]] task<client_transport_result> write(std::span<const asio::const_buffer> buffers, operation_deadline timeout) &;
    task<client_transport_result> write(std::span<const asio::const_buffer>, operation_deadline) && = delete;
    [[nodiscard]] task<client_transport_result> shutdown_send(operation_deadline timeout) &;
    task<client_transport_result> shutdown_send(operation_deadline) && = delete;

    [[nodiscard]] client_abort_reason abort_reason() const noexcept {
        return abort_reason_;
    }
    void reset_abort() noexcept {
        abort_reason_ = client_abort_reason::none;
    }
    void abort(client_abort_reason reason) noexcept;
    void close() noexcept;
    [[nodiscard]] client_idle_transport_status idle_status() noexcept;
    [[nodiscard]] auto wait_readable() & {
        return async_asio(read_wait(*this));
    }
    auto wait_readable() && = delete;
    void cancel_wait() noexcept;

    [[nodiscard]] asio::ssl::stream<client_tls_socket>& stream() & noexcept RUVIA_LIFETIMEBOUND {
        tls_close_ready_ = false;
        return *stream_;
    }
    asio::ssl::stream<client_tls_socket>& stream() && = delete;

private:
    // The socket owns an initiated Asio wait; a not-yet-initiated wait must
    // lose access to the socket when the transport retires.
    class read_wait final {
    public:
        explicit read_wait(client_tcp_transport& transport) noexcept :
            transport_(&transport),
            registration_(transport.operations_, *this) {}
        read_wait(read_wait&& other) noexcept :
            transport_(std::exchange(other.transport_, nullptr)),
            registration_(std::move(other.registration_), *this) {}

        template <typename handler_type>
        void operator()(handler_type handler) {
            registration_.require_active();
            if (!transport_->stream_) {
                handler(std::make_error_code(std::errc::not_connected));
                return;
            }
            transport_->stream_->next_layer().socket().async_wait(asio::socket_base::wait_read, std::move(handler));
        }

    private:
        void expire() noexcept {
            transport_ = nullptr;
        }
        client_tcp_transport* transport_;
        capability_registration<&read_wait::expire> registration_;
    };

    struct lane_deadline final {
        deadline_lifecycle<> deadline_;
        worker_timer_registration timer_;
    };

    [[nodiscard]] task<client_transport_result> connect_socket(operation_deadline timeout);
    [[nodiscard]] task<client_transport_result> read_bytes(std::span<char> bytes, operation_deadline timeout);
    [[nodiscard]] task<client_transport_result> finish_send(operation_deadline timeout);
    template <typename buffers_type>
    [[nodiscard]] task<client_transport_result> write_buffers(buffers_type buffers, operation_deadline timeout);
    void send_close_notify() noexcept;
    [[nodiscard]] bool arm(lane_deadline& lane, const operation_deadline& timeout);
    [[nodiscard]] bool clear(lane_deadline& lane) noexcept;
    [[nodiscard]] client_transport_result finish(lane_deadline& lane, const operation_deadline& timeout, const std::error_code& error, std::size_t bytes, client_transport_status failure) noexcept;
    [[nodiscard]] client_transport_result aborted(std::size_t bytes = 0) const noexcept;

    asio::io_context& io_;
    const worker_ref& worker_;
    asio::ssl::context& tls_;
    client_tcp_endpoint endpoint_;
    std::optional<asio::ip::tcp::endpoint> literal_endpoint_{};
    client_wire_counters& counters_;
    asio::ip::tcp::endpoint local_endpoint_;
    asio::ip::tcp::endpoint peer_endpoint_;
    std::chrono::steady_clock::duration connect_duration_{};
    std::chrono::steady_clock::duration tls_duration_{};
    dns_resolver resolver_;
    std::optional<asio::ssl::stream<client_tls_socket>> stream_;
    lane_deadline read_;
    lane_deadline write_;
    client_abort_reason abort_reason_{client_abort_reason::none};
    bool tls_started_{false};
    happy_eyeballs_dialer* connecting_{nullptr};
    bool tls_close_ready_{false};
    bool writing_{false};
    static constexpr std::uint8_t max_inline_io = 64;
    std::uint8_t remaining_inline_io_{max_inline_io};
    operation_scope operations_;
};

}  // namespace ruvia
