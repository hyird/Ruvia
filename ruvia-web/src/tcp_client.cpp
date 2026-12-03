#include "ruvia/tcp_client.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <asio/ssl/context.hpp>

#include "client_host_resolver.h"
#include "client_lifecycle.h"
#include "client_tcp_transport.h"
#include "client_tls.h"
#include "io_operation.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/asio_ip_endpoint.h"
#include "ruvia/byte_view.h"
#include "ruvia/event_loop.h"
#include "ruvia/http_client_types.h"
#include "ruvia/operation_options.h"
#include "ruvia/operation_scope.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_ref.h"
#include "tcp_socket_policy.h"

namespace ruvia::detail {

namespace {

[[nodiscard]] std::string owned_host(const tcp_client_config& config) {
    validate_client_origin_host(config.host_, "TCP host must not be empty", "TCP host is invalid");
    if (config.port_.value() == 0) {
        throw std::invalid_argument("TCP port must not be zero");
    }
    validate_client_tls_config(config.tls_);
    validate_client_tcp_config(config.tcp_);
    for (const auto& timeout : {config.connect_timeout_, config.read_timeout_, config.write_timeout_}) {
        if (timeout.has_value()) {
            // Each configured bound becomes an operation_deadline, which rejects non-positive values.
            static_cast<void>(operation_timeout(*timeout));
        }
    }
    return std::string(config.host_);
}

[[nodiscard]] std::vector<unsigned char> owned_alpn(const tcp_client_config& config) {
    if (!config.alpn_.empty() && config.tls_.mode_ == client_tls_mode::disabled) {
        throw std::invalid_argument("TCP ALPN requires TLS");
    }
    std::size_t size = 0;
    for (const auto& protocol : config.alpn_) {
        if (protocol.empty() || protocol.size() > 255) {
            throw std::invalid_argument("TLS ALPN names must contain 1..255 bytes");
        }
        if (65535 - size < protocol.size() + 1) {
            throw std::invalid_argument("TLS ALPN offer exceeds 65535 bytes");
        }
        size += protocol.size() + 1;
    }
    std::vector<unsigned char> wire;
    wire.reserve(size);
    for (const auto& protocol : config.alpn_) {
        wire.push_back(static_cast<unsigned char>(protocol.size()));
        const auto* bytes = reinterpret_cast<const unsigned char*>(protocol.data());
        wire.insert(wire.end(), bytes, bytes + protocol.size());
    }
    return wire;
}

[[noreturn]] void throw_transport_error(const client_transport_result& result) {
    std::error_code error = result.error_;
    if (result.status_ == client_transport_status::aborted) {
        error = std::make_error_code(result.abort_ == client_abort_reason::timeout ? std::errc::timed_out : std::errc::operation_canceled);
    }
    if (!error) {
        error = std::make_error_code(std::errc::io_error);
    }
    throw std::system_error(error, "TCP client operation failed");
}
}  // namespace

class tcp_client_backend final {
public:
    tcp_client_backend(event_loop& loop, const worker_ref& worker, const tcp_client_config& config) :
        host_(owned_host(config)),
        alpn_(owned_alpn(config)),
        tls_config_(config.tls_),
        tls_context_(asio::ssl::context::tls_client),
        transport_(asio_context(loop), tls_context_, worker, {host_, config.port_.value(), tls_config_.mode_ == client_tls_mode::disabled ? nullptr : &tls_config_, config.tcp_, alpn_}, counters_),
        cancellation_(make_worker_cancellation_target(*this, worker)),
        worker_(worker),
        connect_timeout_(config.connect_timeout_),
        read_timeout_(config.read_timeout_),
        write_timeout_(config.write_timeout_) {}

    ~tcp_client_backend() {
        cancellation_->detach(*this);
    }

    [[nodiscard]] task<void> connect(operation_options options) {
        return connect_transport(std::move(options));
    }

    [[nodiscard]] std::string_view alpn() noexcept {
        return transport_.alpn();
    }

    void close_now() noexcept {
        transport_.abort(client_abort_reason::closing);
        preparation_stop_.request_stop();
        transport_.close();
    }

    void cancel_operation_by_id(std::uint64_t id) noexcept {
        if (id != 0 && (id == connect_id_ || id == read_id_ || id == write_id_)) {
            transport_.abort(client_abort_reason::cancelled);
            // A composed plaintext write may have a successful completion
            // queued but no socket wait for cancel() to interrupt. Cancellation
            // retires this connection, so close it before that completion can
            // initiate another write, and cancel both lane deadlines as well.
            transport_.close();
        }
    }

private:
    friend class tcp_client_state;
    [[nodiscard]] task<void> connect_transport(operation_options options) {
        operation_deadline timeout(override_operation_options({.timeout_ = connect_timeout_}, options).timeout_);
        worker_cancellation_registration cancellation(cancellation_, connect_id_);
        cancellation.arm(options.stop_token_);
        const linked_operation_options linked({.timeout_ = timeout.timeout(), .stop_token_ = options.stop_token_}, preparation_stop_.token());
        if (tls_config_.mode_ != client_tls_mode::disabled) {
            auto prepared = co_await prepare_client_tls_config(worker_, tls_config_, linked.options());
            if (transport_.abort_reason() != client_abort_reason::none) {
                throw_transport_error({.status_ = client_transport_status::aborted, .abort_ = transport_.abort_reason()});
            }
            configure_client_tls_context(*tls_context_.native_handle(), prepared);
            tls_config_ = std::move(prepared);
        }
        const auto result = co_await transport_.connect(timeout);
        if (!result.ok()) {
            throw_transport_error(result);
        }
    }

    std::string host_;
    std::vector<unsigned char> alpn_;
    client_tls_config_storage tls_config_;
    asio::ssl::context tls_context_;
    client_wire_counters counters_;
    client_tcp_transport transport_;
    std::shared_ptr<worker_cancellation_target<tcp_client_backend>> cancellation_;
    worker_ref worker_;
    stop_source preparation_stop_;
    std::optional<timeout_duration> connect_timeout_;
    std::optional<timeout_duration> read_timeout_;
    std::optional<timeout_duration> write_timeout_;
    std::array<char, 4096> buffer_{};
    std::uint64_t connect_id_{};
    std::uint64_t read_id_{};
    std::uint64_t write_id_{};
    bool read_active_{};
    bool write_active_{};
    bool send_ended_{};
    bool eof_{};
};

class tcp_client_state final : public std::enable_shared_from_this<tcp_client_state> {
public:
    tcp_client_state(event_loop loop, const tcp_client_config& config) :
        loop_(client_lifecycle<tcp_client_state>::require_loop(std::move(loop))),
        worker_(loop_.worker()),
        backend_(loop_, worker_, config),
        lifecycle_(*this, loop_, worker_) {}

    void bind_stop() {
        lifecycle_.bind_stop();
    }
    [[nodiscard]] task<void> connect(operation_options options) {
        return lifecycle_.connect(std::move(options));
    }
    [[nodiscard]] std::string_view alpn() {
        lifecycle_.require_ready();
        return backend_.alpn();
    }
    [[nodiscard]] ip_endpoint local_endpoint() {
        lifecycle_.require_ready();
        return to_ip_endpoint(backend_.transport_.local_endpoint());
    }
    [[nodiscard]] ip_endpoint peer_endpoint() {
        lifecycle_.require_ready();
        return to_ip_endpoint(backend_.transport_.peer_endpoint());
    }
    [[nodiscard]] scoped_task<std::optional<std::span<const std::byte>>> read(operation_options options) {
        lifecycle_.require_ready();
        return lifecycle_.operation_scope().attach(read_owned(shared_from_this(), std::move(options)));
    }
    [[nodiscard]] scoped_task<void> write(std::string bytes, operation_options options) {
        lifecycle_.require_ready();
        return lifecycle_.operation_scope().attach(write_owned(shared_from_this(), std::move(bytes), std::move(options)));
    }
    [[nodiscard]] scoped_task<void> finish(operation_options options) {
        lifecycle_.require_ready();
        return lifecycle_.operation_scope().attach(finish_owned(shared_from_this(), std::move(options)));
    }
    void request_close() noexcept {
        lifecycle_.request_close();
    }
    [[nodiscard]] task<void> shutdown() {
        return lifecycle_.shutdown();
    }
    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }

private:
    friend class client_lifecycle<tcp_client_state>;
    static constexpr std::string_view client_name{"TCP"};
    [[noreturn]] static void throw_not_ready() {
        throw std::system_error(std::make_error_code(std::errc::not_connected), "TCP client is not connected");
    }
    [[nodiscard]] tcp_client_backend& backend() noexcept {
        return backend_;
    }
    [[nodiscard]] static task<std::optional<std::span<const std::byte>>> read_owned(std::shared_ptr<tcp_client_state> state, operation_options options) {
        state->lifecycle_.require_ready();
        // Lane admission errors are caller errors, not transport failures.
        auto& backend = state->backend_;
        auto lease = claim_operation_lane(backend.read_active_, "TCP client read already in progress");
        try {
            operation_deadline timeout(override_operation_options({.timeout_ = backend.read_timeout_}, options).timeout_);
            worker_cancellation_registration cancellation(backend.cancellation_, backend.read_id_);
            cancellation.arm(options.stop_token_);
            if (backend.transport_.abort_reason() != client_abort_reason::none) {
                throw_transport_error({.status_ = client_transport_status::aborted, .abort_ = backend.transport_.abort_reason()});
            }
            if (backend.eof_) {
                co_return std::nullopt;
            }
            const auto result = co_await backend.transport_.read_some(backend.buffer_, timeout);
            if (result.status_ == client_transport_status::eof) {
                backend.eof_ = true;
                co_return std::nullopt;
            }
            if (!result.ok()) {
                throw_transport_error(result);
            }
            co_return as_bytes(std::string_view(backend.buffer_.data(), result.bytes_));
        } catch (const std::system_error&) {
            state->request_close();
            throw;
        }
    }
    [[nodiscard]] static task<void> write_owned(std::shared_ptr<tcp_client_state> state, std::string bytes, operation_options options) {
        state->lifecycle_.require_ready();
        auto& backend = state->backend_;
        auto lease = claim_operation_lane(backend.write_active_, "TCP client write already in progress");
        if (backend.send_ended_) {
            throw std::logic_error("TCP client send direction has ended");
        }
        try {
            operation_deadline timeout(override_operation_options({.timeout_ = backend.write_timeout_}, options).timeout_);
            worker_cancellation_registration cancellation(backend.cancellation_, backend.write_id_);
            cancellation.arm(options.stop_token_);
            const auto result = co_await backend.transport_.write(bytes, timeout);
            if (!result.ok()) {
                throw_transport_error(result);
            }
        } catch (const std::system_error&) {
            state->request_close();
            throw;
        }
    }
    [[nodiscard]] static task<void> finish_owned(std::shared_ptr<tcp_client_state> state, operation_options options) {
        state->lifecycle_.require_ready();
        auto& backend = state->backend_;
        auto lease = claim_operation_lane(backend.write_active_, "TCP client write already in progress");
        if (backend.send_ended_) {
            co_return;
        }
        try {
            operation_deadline timeout(override_operation_options({.timeout_ = backend.write_timeout_}, options).timeout_);
            worker_cancellation_registration cancellation(backend.cancellation_, backend.write_id_);
            cancellation.arm(options.stop_token_);
            const auto result = co_await backend.transport_.shutdown_send(timeout);
            if (!result.ok()) {
                throw_transport_error(result);
            }
            backend.send_ended_ = true;
        } catch (const std::system_error&) {
            state->request_close();
            throw;
        }
    }

    event_loop loop_;
    worker_ref worker_;
    tcp_client_backend backend_;
    client_lifecycle<tcp_client_state> lifecycle_;
};

}  // namespace ruvia::detail

namespace ruvia {

tcp_client::tcp_client(event_loop loop, const tcp_client_config& config) :
    state_(std::make_shared<detail::tcp_client_state>(std::move(loop), config)) {
    state_->bind_stop();
}

tcp_client::~tcp_client() {
    state_->request_close();
}

task<void> tcp_client::connect(operation_options operation) & {
    return state_->connect(std::move(operation));
}

std::string_view tcp_client::alpn() const& {
    return state_->alpn();
}

ip_endpoint tcp_client::local_endpoint() const& {
    return state_->local_endpoint();
}

ip_endpoint tcp_client::peer_endpoint() const& {
    return state_->peer_endpoint();
}

scoped_task<std::optional<std::span<const std::byte>>> tcp_client::read(operation_options operation) & {
    return state_->read(std::move(operation));
}

task<std::optional<std::string_view>> tcp_client::read_text(operation_options operation) & {
    const auto chunk = co_await read(std::move(operation));
    if (!chunk) {
        co_return std::nullopt;
    }
    co_return as_chars(*chunk);
}

scoped_task<void> tcp_client::write(outbound_bytes bytes, operation_options operation) & {
    return state_->write(std::move(bytes).take_string(), std::move(operation));
}

scoped_task<void> tcp_client::write(std::span<const byte_view> chunks, operation_options operation) & {
    std::size_t total = 0;
    for (const auto chunk : chunks) {
        if (std::numeric_limits<std::size_t>::max() - total < chunk.size()) {
            throw std::length_error("TCP client write chunks exceed size_t range");
        }
        total += chunk.size();
    }
    std::string owned;
    owned.resize(total);
    std::size_t offset = 0;
    for (const auto chunk : chunks) {
        if (!chunk.empty()) {
            std::memcpy(owned.data() + offset, chunk.data(), chunk.size());
            offset += chunk.size();
        }
    }
    return state_->write(std::move(owned), std::move(operation));
}

scoped_task<void> tcp_client::finish(operation_options operation) & {
    return state_->finish(std::move(operation));
}

void tcp_client::request_stop() & noexcept {
    state_->request_close();
}

task<void> tcp_client::shutdown() & {
    return state_->shutdown();
}

const worker_ref& tcp_client::worker() const& noexcept {
    return state_->worker();
}

}  // namespace ruvia
