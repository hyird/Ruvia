#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>

#include <asio/buffer.hpp>
#include <asio/fwd.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/socket_base.hpp>

#include "ruvia/asio_bridge.h"
#include "ruvia/capability_scope.h"
#include "ruvia/client_transport_config.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "transport/dns/dns_resolver.h"
#include "transport/tls/client_tls.h"

namespace ruvia {

namespace detail {
class client_tcp_tunnel;
struct client_transport_retained_io_access;
}  // namespace detail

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
    port_number port_{};
    const client_tls_config_storage* tls_;
    client_tcp_config tcp_;
    std::span<const unsigned char> alpn_{};
    std::string_view identity_host_{};
    void* resolve_context_{};
    task<dns_resolve_result> (*resolve_)(void*, dns_resolver&, const operation_deadline&, std::string_view, port_number){};
};

[[nodiscard]] bool is_tls_error(const std::error_code& error) noexcept;

// Outbound TCP/TLS byte transport shared by HTTP/1, WebSocket, raw TCP and
// Redis clients. One worker owns the socket; read and write lanes carry
// independent deadlines.
class client_tcp_transport final {
public:
    // TLS context is borrowed; only callers that create one need <asio/ssl/context.hpp>.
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
    [[nodiscard]] bool ktls_send() const noexcept;
    [[nodiscard]] bool ktls_recv() const noexcept;
    [[nodiscard]] std::string_view alpn() & noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] task<client_transport_result> read_some(std::span<char> bytes, operation_deadline timeout) &;
    [[nodiscard]] task<client_transport_result> write(std::string_view bytes, operation_deadline timeout) &;
    [[nodiscard]] task<client_transport_result> write(std::span<const asio::const_buffer> buffers, operation_deadline timeout) &;
    [[nodiscard]] task<client_transport_result> finish_send(operation_deadline timeout) &;

    [[nodiscard]] client_abort_reason abort_reason() const noexcept {
        return abort_reason_;
    }
    void reset_abort() noexcept {
        abort_reason_ = client_abort_reason::none;
    }
    void abort(client_abort_reason reason) noexcept;
    void close() noexcept;
    [[nodiscard]] client_idle_transport_status idle_status() noexcept;

private:
    friend class detail::client_tcp_tunnel;
    friend struct detail::client_transport_retained_io_access;

    void retain_dns_during_shutdown() noexcept {
        retain_dns_io_ = true;
    }

    struct stream_state;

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
            if (auto* socket = transport_->readiness_socket()) {
                socket->async_wait(asio::socket_base::wait_read, std::move(handler));
            } else {
                handler(std::make_error_code(std::errc::not_connected));
            }
        }

    private:
        void expire() noexcept {
            transport_ = nullptr;
        }
        client_tcp_transport* transport_;
        capability_registration<&read_wait::expire> registration_;
    };

public:
    using readable_wait_awaiter = decltype(async_asio(std::declval<read_wait>()));

    [[nodiscard]] readable_wait_awaiter wait_readable() & {
        return async_asio(read_wait(*this));
    }
    void cancel_wait() noexcept;

private:
    struct lane_deadline final {
        class deadline_lifecycle final {
        public:
            using clock_type = std::chrono::steady_clock;

            void arm(clock_type::time_point deadline_value) noexcept {
                state_.template emplace<active>(deadline_value);
            }

            void reset() noexcept {
                state_.template emplace<inactive>();
            }

            [[nodiscard]] bool expired() const noexcept {
                return std::holds_alternative<expired_state>(state_);
            }

            [[nodiscard]] bool engaged() const noexcept {
                return !std::holds_alternative<inactive>(state_);
            }

            [[nodiscard]] std::optional<std::monostate> expire(clock_type::time_point now) noexcept {
                const auto* armed = std::get_if<active>(&state_);
                if (armed == nullptr || armed->deadline_ > now) {
                    return std::nullopt;
                }
                state_.template emplace<expired_state>();
                return std::monostate{};
            }

            [[nodiscard]] bool take_expired() noexcept {
                const bool was_expired = expired();
                reset();
                return was_expired;
            }

        private:
            struct inactive final {};
            struct active final {
                explicit active(clock_type::time_point armed_deadline) noexcept :
                    deadline_(armed_deadline) {}
                clock_type::time_point deadline_;
            };
            struct expired_state final {};

            std::variant<inactive, active, expired_state> state_;
        };

        deadline_lifecycle deadline_;
        worker_timer_registration timer_;
    };

    [[nodiscard]] asio::ip::tcp::socket* readiness_socket() noexcept;
    [[nodiscard]] task<client_transport_result> connect_socket(operation_deadline timeout);
    [[nodiscard]] task<client_transport_result> read_bytes(std::span<char> bytes, operation_deadline timeout);
    [[nodiscard]] task<client_transport_result> finish_send_owned(operation_deadline timeout);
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
    std::unique_ptr<stream_state> stream_;
    lane_deadline read_;
    lane_deadline write_;
    client_abort_reason abort_reason_{client_abort_reason::none};
    bool tls_started_{false};
    happy_eyeballs_dialer* connecting_{nullptr};
    bool tls_close_ready_{false};
    bool writing_{false};
    bool retain_dns_io_{false};
    static constexpr std::uint8_t max_inline_io = 64;
    std::uint8_t remaining_inline_io_{max_inline_io};
    capability_scope operations_;
};

}  // namespace ruvia
