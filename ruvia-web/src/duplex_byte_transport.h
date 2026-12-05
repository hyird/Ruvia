#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>

#include <asio/bind_cancellation_slot.hpp>
#include <asio/buffer.hpp>
#include <asio/cancellation_signal.hpp>
#include <asio/write.hpp>

#include "ruvia/asio_bridge.h"
#include "ruvia/asio_ip_endpoint.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/task.h"
#include "transport_stream_end.h"

namespace ruvia::detail {

// Controls whether WebSocket frame serialization borrows application payload
// bytes directly or copies them into the protocol output buffer first.
enum class duplex_write_borrow_policy : std::uint8_t {
    always,
    above_retained_threshold,
    never,
};

struct duplex_byte_transport_traits final {
    bool native_stream_{false};
    duplex_write_borrow_policy write_borrow_policy_{duplex_write_borrow_policy::always};
    bool supports_datagrams_{false};
};

// Lightweight non-owning Asio completion handler passed across the native
// stream boundary without allocating a wrapper coroutine frame.
struct duplex_io_completion final {
    void* state_{nullptr};
    void (*complete_)(void*, std::error_code, std::size_t){nullptr};

    void operator()(std::error_code error, std::size_t bytes) const {
        complete_(state_, error, bytes);
    }
};

// Trivially copyable interruption probe passed into tunnel read loops so every
// transport instantiates read_more() / read_datagram() with one check type.
struct duplex_read_check final {
    void* context_{nullptr};
    void (*check_)(void*){nullptr};

    void operator()() const {
        if (check_ != nullptr) {
            check_(context_);
        }
    }
};

// Non-template full-duplex byte transport boundary consumed by the compiled
// WebSocket and HTTP tunnel session state machines. Concrete adapters own or
// borrow one stream and forward only I/O boundary calls.
class duplex_byte_transport {
public:
    virtual ~duplex_byte_transport() = default;

    [[nodiscard]] duplex_byte_transport_traits traits() const noexcept {
        return traits_;
    }

    // Native Asio stream boundary (valid when traits().native_stream_ is true).
    virtual void start_read_some(std::span<char>, asio::cancellation_slot, duplex_io_completion) {
        std::terminate();
    }

    virtual void start_write_buffers(std::array<asio::const_buffer, 2>, duplex_io_completion) {
        std::terminate();
    }

    // Tunnel / multiplexed / client stream boundary (valid when !native_stream_).
    // A transport that can charge `reservation` does so before growing `buffer`.
    [[nodiscard]] virtual task<bool> read_more_io_buffer(http_io_buffer&, duplex_read_check, asio::cancellation_slot, inbound_buffer_reservation*) {
        std::terminate();
    }

    [[nodiscard]] virtual task<bool> read_more_string(std::string&, duplex_read_check, asio::cancellation_slot, inbound_buffer_reservation*) {
        std::terminate();
    }

    [[nodiscard]] virtual task<std::error_code> write_bytes(std::string_view, http_stream_end) {
        std::terminate();
    }

    // Optional native HTTP/3 datagram boundary (valid when supports_datagrams_).
    [[nodiscard]] virtual task<std::optional<http_tunnel_input>> read_datagram(duplex_read_check, asio::cancellation_slot) {
        std::terminate();
    }

    [[nodiscard]] virtual task<bool> write_datagram(std::string_view) {
        std::terminate();
    }

    virtual void abort(bool malformed = false) noexcept = 0;

    // Hook for transports (client WebSocket) that report peer EOF before Close
    // as a transport-specific exception.
    virtual void on_eof_before_close() const {}

protected:
    explicit constexpr duplex_byte_transport(duplex_byte_transport_traits traits) noexcept :
        traits_(traits) {}
    duplex_byte_transport(const duplex_byte_transport&) = delete;
    duplex_byte_transport& operator=(const duplex_byte_transport&) = delete;

private:
    duplex_byte_transport_traits traits_;
};

template <typename stream_type>
inline constexpr bool is_native_duplex_stream = requires(stream_type& stream) { stream.get_executor(); };

// Thin adapter over a borrowed native Asio stream (inbound_socket_stream or
// server_tls_stream). Contains no coroutine frames or protocol state.
template <typename stream_type>
class native_duplex_byte_transport final : public duplex_byte_transport {
public:
    explicit native_duplex_byte_transport(stream_type& stream) noexcept :
        duplex_byte_transport(make_traits()),
        stream_(stream) {}

    void start_read_some(std::span<char> buffer, asio::cancellation_slot slot, duplex_io_completion completion) override {
        stream_.async_read_some(asio::buffer(buffer), asio::bind_cancellation_slot(slot, std::move(completion)));
    }

    void start_write_buffers(std::array<asio::const_buffer, 2> buffers, duplex_io_completion completion) override {
        asio::async_write(stream_, buffers, std::move(completion));
    }

    void abort(bool /*malformed*/ = false) noexcept override {
        ruvia::close_socket(stream_.lowest_layer());
    }

    [[nodiscard]] stream_type& underlying() & noexcept RUVIA_LIFETIMEBOUND {
        return stream_;
    }
    stream_type& underlying() && = delete;

private:
    static constexpr duplex_byte_transport_traits make_traits() noexcept {
        return {
            .native_stream_ = true,
            .write_borrow_policy_ = requires(stream_type& value) { value.next_layer(); } ? duplex_write_borrow_policy::above_retained_threshold : duplex_write_borrow_policy::always,
            .supports_datagrams_ = false,
        };
    }

    stream_type& stream_;
};

// Thin adapter over an owned tunnel / multiplexed / client stream transport.
// Every method forwards directly without adding wrapper coroutine frames.
template <typename transport_type>
class tunnel_duplex_byte_transport final : public duplex_byte_transport {
public:
    explicit tunnel_duplex_byte_transport(transport_type transport) noexcept(std::is_nothrow_move_constructible_v<transport_type>) :
        duplex_byte_transport(make_traits()),
        transport_(std::move(transport)) {}

    [[nodiscard]] task<bool> read_more_io_buffer(http_io_buffer& buffer, duplex_read_check check, asio::cancellation_slot slot, inbound_buffer_reservation* reservation) override {
        if constexpr (requires { transport_.read_more(buffer, check, slot, reservation); }) {
            return transport_.read_more(buffer, check, slot, reservation);
        } else if constexpr (requires { transport_.read_more(buffer, check, slot); }) {
            static_cast<void>(reservation);
            return transport_.read_more(buffer, check, slot);
        } else {
            static_cast<void>(buffer);
            static_cast<void>(check);
            static_cast<void>(slot);
            static_cast<void>(reservation);
            std::terminate();
        }
    }

    [[nodiscard]] task<bool> read_more_string(std::string& buffer, duplex_read_check check, asio::cancellation_slot slot, inbound_buffer_reservation* reservation) override {
        if constexpr (requires { transport_.read_more(buffer, check, slot, reservation); }) {
            return transport_.read_more(buffer, check, slot, reservation);
        } else if constexpr (requires { transport_.read_more(buffer, check, slot); }) {
            static_cast<void>(reservation);
            return transport_.read_more(buffer, check, slot);
        } else {
            static_cast<void>(buffer);
            static_cast<void>(check);
            static_cast<void>(slot);
            static_cast<void>(reservation);
            std::terminate();
        }
    }

    [[nodiscard]] task<std::error_code> write_bytes(std::string_view bytes, http_stream_end end) override {
        return transport_.write_bytes(bytes, end);
    }

    [[nodiscard]] task<std::optional<http_tunnel_input>> read_datagram(duplex_read_check check, asio::cancellation_slot slot) override {
        if constexpr (requires { transport_.read_datagram(check, slot); }) {
            return transport_.read_datagram(check, slot);
        } else {
            static_cast<void>(check);
            static_cast<void>(slot);
            std::terminate();
        }
    }

    [[nodiscard]] task<bool> write_datagram(std::string_view bytes) override {
        if constexpr (requires { transport_.write_datagram(bytes); }) {
            return transport_.write_datagram(bytes);
        } else {
            static_cast<void>(bytes);
            std::terminate();
        }
    }

    void abort(bool malformed = false) noexcept override {
        if constexpr (requires { transport_.abort(malformed); }) {
            transport_.abort(malformed);
        } else {
            static_cast<void>(malformed);
            transport_.abort();
        }
    }

    void on_eof_before_close() const override {
        if constexpr (requires(const transport_type& value) { value.on_eof_before_close(); }) {
            transport_.on_eof_before_close();
        }
    }

    [[nodiscard]] transport_type& underlying() & noexcept RUVIA_LIFETIMEBOUND {
        return transport_;
    }
    transport_type& underlying() && = delete;

private:
    static constexpr duplex_byte_transport_traits make_traits() noexcept {
        return {
            .native_stream_ = false,
            .write_borrow_policy_ = requires(const transport_type& value) { value.on_eof_before_close(); } ? duplex_write_borrow_policy::never : duplex_write_borrow_policy::always,
            .supports_datagrams_ = requires(transport_type& value, std::string_view bytes, duplex_read_check check, asio::cancellation_slot slot) {
                value.read_datagram(check, slot);
                value.write_datagram(bytes);
            },
        };
    }

    transport_type transport_;
};

template <typename stream_type>
using duplex_byte_transport_adapter = std::conditional_t<is_native_duplex_stream<stream_type>, native_duplex_byte_transport<stream_type>, tunnel_duplex_byte_transport<stream_type>>;

}  // namespace ruvia::detail
