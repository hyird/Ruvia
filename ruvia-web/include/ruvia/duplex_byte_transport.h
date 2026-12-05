#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>

#include <asio/bind_cancellation_slot.hpp>
#include <asio/buffer.hpp>
#include <asio/cancellation_signal.hpp>
#include <asio/socket_base.hpp>
#include <asio/write.hpp>

#include "ruvia/http_io_buffer.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/task.h"

namespace ruvia {

// Whether a write also ends the send direction: TCP FIN, TLS close_notify, or
// END_STREAM on an HTTP/2 or HTTP/3 stream.
enum class http_stream_end : std::uint8_t { keep_open,
    end };

// Whether WebSocket frame serialization gathers an uncompressed application
// payload in place or copies it into the protocol output buffer first.
enum class duplex_write_borrow_policy : std::uint8_t {
    always,
    // Copy payloads that fit the session's retained output buffer (a TLS
    // stream encrypts them with the frame header in one record).
    above_retained_threshold,
    never,
};

struct duplex_byte_transport_traits final {
    // Selects the boundary the sessions drive: start_read_some() /
    // start_write_buffers() when true, read_more() / write_bytes() otherwise.
    bool native_stream_{false};
    duplex_write_borrow_policy write_borrow_policy_{duplex_write_borrow_policy::always};
    // read_datagram() / write_datagram() carry native HTTP/3 datagrams.
    bool supports_datagrams_{false};
};

// Non-owning Asio completion handler for the native boundary; it allocates no
// wrapper frame. Invoke it exactly once.
struct duplex_io_completion final {
    void* state_{nullptr};
    void (*complete_)(void*, std::error_code, std::size_t){nullptr};

    void operator()(std::error_code error, std::size_t bytes) const {
        complete_(state_, error, bytes);
    }
};

// Interruption probe of one pending read. A transport calls it after its read
// was cancelled through the slot, and before each wait it starts; it throws
// when the session abandons the read. A default value never throws.
struct duplex_read_check final {
    void* context_{nullptr};
    void (*check_)(void*){nullptr};

    void operator()() const {
        if (check_ != nullptr) {
            check_(context_);
        }
    }
};

// Full-duplex byte transport under a WebSocket or HTTP tunnel session. The
// session runs one read and one write at a time, on the transport's worker.
// Only the boundary traits() selects is called; the others terminate.
// Implement it directly, or adapt a stream with duplex_byte_transport_adapter.
class duplex_byte_transport {
public:
    virtual ~duplex_byte_transport() = default;

    [[nodiscard]] duplex_byte_transport_traits traits() const noexcept {
        return traits_;
    }

    // Native boundary: one async_read_some into `buffer` bound to `slot`, and
    // one complete gather write of both buffers.
    virtual void start_read_some(std::span<char> /*buffer*/, asio::cancellation_slot /*slot*/, duplex_io_completion /*completion*/) {
        std::terminate();
    }

    virtual void start_write_buffers(std::array<asio::const_buffer, 2> /*buffers*/, duplex_io_completion /*completion*/) {
        std::terminate();
    }

    // Coroutine boundary. read_more() appends at least one byte and returns
    // true, or returns false at end of input; it throws on failure. A
    // cancellation emitted on `slot` ends the wait, after which it calls
    // `check`. A non-null `reservation` is charged before `buffer` grows.
    [[nodiscard]] virtual task<bool> read_more(http_io_buffer& /*buffer*/, duplex_read_check /*check*/, asio::cancellation_slot /*slot*/, inbound_buffer_reservation* /*reservation*/) {
        std::terminate();
    }

    // Writes all of `bytes`, then ends the send direction when `end` says so.
    // `bytes` stays valid until the operation completes.
    [[nodiscard]] virtual task<std::error_code> write_bytes(std::string_view /*bytes*/, http_stream_end /*end*/) {
        std::terminate();
    }

    // Native HTTP/3 datagram boundary; nullopt is end of input.
    [[nodiscard]] virtual task<std::optional<http_tunnel_input>> read_datagram(duplex_read_check /*check*/, asio::cancellation_slot /*slot*/) {
        std::terminate();
    }

    [[nodiscard]] virtual task<bool> write_datagram(std::string_view /*bytes*/) {
        std::terminate();
    }

    // Wakes pending I/O and closes the transport. `malformed`: the received
    // tunnel data is malformed (RFC 9297 section 3.3), which a multiplexed
    // stream reports with a stream error instead of a plain reset.
    virtual void abort(bool malformed = false) noexcept = 0;

    // Called once input ended before the peer's WebSocket Close; may throw a
    // transport-specific error instead of ending the read with nullopt.
    virtual void on_eof_before_close() const {}

protected:
    explicit constexpr duplex_byte_transport(duplex_byte_transport_traits traits) noexcept :
        traits_(traits) {}
    duplex_byte_transport(const duplex_byte_transport&) = delete;
    duplex_byte_transport& operator=(const duplex_byte_transport&) = delete;

private:
    duplex_byte_transport_traits traits_;
};

// An Asio AsyncReadStream / AsyncWriteStream whose lowest layer is a socket,
// such as asio::ip::tcp::socket or asio::ssl::stream<asio::ip::tcp::socket>.
template <typename stream_type>
concept asio_duplex_stream = requires(stream_type& stream, std::error_code& error) {
    stream.get_executor();
    stream.lowest_layer().cancel(error);
    stream.lowest_layer().shutdown(asio::socket_base::shutdown_both, error);
    stream.lowest_layer().close(error);
};

// A coroutine byte transport: read_more() and write_bytes() follow the
// duplex_byte_transport coroutine boundary (read_more() may omit the
// reservation parameter) and abort() is noexcept. Optional members:
// abort(bool malformed), read_datagram() / write_datagram(),
// on_eof_before_close() const, and a static constexpr
// duplex_write_borrow_policy write_borrow_policy (default always).
template <typename transport_type>
concept task_duplex_transport = std::move_constructible<transport_type> && requires(transport_type& transport, http_io_buffer& buffer, duplex_read_check check, asio::cancellation_slot slot, inbound_buffer_reservation* reservation, std::string_view bytes, http_stream_end end) {
    { transport.write_bytes(bytes, end) } -> std::same_as<task<std::error_code>>;
    { transport.abort() } noexcept;
    requires requires { { transport.read_more(buffer, check, slot, reservation) } -> std::same_as<task<bool>>; } || requires { { transport.read_more(buffer, check, slot) } -> std::same_as<task<bool>>; };
};

// Borrows an Asio stream, which must outlive the adapter; no coroutine frame
// or protocol state of its own. abort() cancels, shuts down and closes the
// lowest layer without a TLS close_notify.
template <asio_duplex_stream stream_type>
class native_duplex_byte_transport final : public duplex_byte_transport {
public:
    explicit native_duplex_byte_transport(stream_type& stream RUVIA_LIFETIMEBOUND) noexcept :
        duplex_byte_transport(make_traits()),
        stream_(stream) {}

    void start_read_some(std::span<char> buffer, asio::cancellation_slot slot, duplex_io_completion completion) override {
        stream_.async_read_some(asio::buffer(buffer), asio::bind_cancellation_slot(slot, std::move(completion)));
    }

    void start_write_buffers(std::array<asio::const_buffer, 2> buffers, duplex_io_completion completion) override {
        asio::async_write(stream_, buffers, std::move(completion));
    }

    void abort(bool /*malformed*/ = false) noexcept override {
        auto& socket = stream_.lowest_layer();
        std::error_code ignored;
        socket.cancel(ignored);
        socket.shutdown(asio::socket_base::shutdown_both, ignored);
        socket.close(ignored);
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

// Owns a coroutine transport and forwards each call without a wrapper frame.
template <task_duplex_transport transport_type>
class task_duplex_byte_transport final : public duplex_byte_transport {
public:
    explicit task_duplex_byte_transport(transport_type transport) noexcept(std::is_nothrow_move_constructible_v<transport_type>) :
        duplex_byte_transport(make_traits()),
        transport_(std::move(transport)) {}

    [[nodiscard]] task<bool> read_more(http_io_buffer& buffer, duplex_read_check check, asio::cancellation_slot slot, inbound_buffer_reservation* reservation) override {
        if constexpr (requires { transport_.read_more(buffer, check, slot, reservation); }) {
            return transport_.read_more(buffer, check, slot, reservation);
        } else {
            return transport_.read_more(buffer, check, slot);
        }
    }

    [[nodiscard]] task<std::error_code> write_bytes(std::string_view bytes, http_stream_end end) override {
        return transport_.write_bytes(bytes, end);
    }

    [[nodiscard]] task<std::optional<http_tunnel_input>> read_datagram([[maybe_unused]] duplex_read_check check, [[maybe_unused]] asio::cancellation_slot slot) override {
        if constexpr (requires { transport_.read_datagram(check, slot); }) {
            return transport_.read_datagram(check, slot);
        } else {
            std::terminate();
        }
    }

    [[nodiscard]] task<bool> write_datagram([[maybe_unused]] std::string_view bytes) override {
        if constexpr (requires { transport_.write_datagram(bytes); }) {
            return transport_.write_datagram(bytes);
        } else {
            std::terminate();
        }
    }

    void abort([[maybe_unused]] bool malformed = false) noexcept override {
        if constexpr (requires { transport_.abort(malformed); }) {
            transport_.abort(malformed);
        } else {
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
        duplex_byte_transport_traits traits{
            .native_stream_ = false,
            .write_borrow_policy_ = duplex_write_borrow_policy::always,
            .supports_datagrams_ = requires(transport_type& value, std::string_view bytes, duplex_read_check check, asio::cancellation_slot slot) {
                value.read_datagram(check, slot);
                value.write_datagram(bytes);
            },
        };
        if constexpr (requires { transport_type::write_borrow_policy; }) {
            traits.write_borrow_policy_ = transport_type::write_borrow_policy;
        }
        return traits;
    }

    transport_type transport_;
};

namespace detail {
template <typename stream_type>
struct duplex_byte_transport_adapter_selection;

template <asio_duplex_stream stream_type>
struct duplex_byte_transport_adapter_selection<stream_type> final {
    using type = native_duplex_byte_transport<stream_type>;
};

template <task_duplex_transport transport_type>
    requires(!asio_duplex_stream<transport_type>)
struct duplex_byte_transport_adapter_selection<transport_type> final {
    using type = task_duplex_byte_transport<transport_type>;
};
}  // namespace detail

// The adapter for `stream_type`: a borrowed Asio stream or an owned coroutine
// transport.
template <typename stream_type>
using duplex_byte_transport_adapter = typename detail::duplex_byte_transport_adapter_selection<stream_type>::type;

}  // namespace ruvia
