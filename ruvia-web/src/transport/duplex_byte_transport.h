#pragma once

#include <array>
#include <concepts>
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
#include <variant>

#include <asio/bind_cancellation_slot.hpp>
#include <asio/buffer.hpp>
#include <asio/cancellation_signal.hpp>
#include <asio/socket_base.hpp>
#include <asio/write.hpp>

#include "ruvia/http_io_buffer.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/task.h"
#include "transport/inbound_buffer.h"

namespace ruvia {

enum class duplex_abort_mode : std::uint8_t {
    normal,
    malformed_payload,
};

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
// abort(duplex_abort_mode), read_datagram() / write_datagram(),
// on_eof_before_close() const, and a static constexpr
// duplex_write_borrow_policy write_borrow_policy (default always).
template <typename transport_type>
concept task_duplex_transport = std::move_constructible<transport_type> && requires(transport_type& transport, http_io_buffer& buffer, duplex_read_check check, asio::cancellation_slot slot, inbound_buffer_reservation* reservation, std::string_view bytes, http_stream_end end) {
    { transport.write_bytes(bytes, end) } -> std::same_as<task<std::error_code>>;
    { transport.abort() } noexcept;
    requires requires { { transport.read_more(buffer, check, slot, reservation) } -> std::same_as<task<bool>>; } || requires { { transport.read_more(buffer, check, slot) } -> std::same_as<task<bool>>; };
};

template <asio_duplex_stream stream_type>
class native_duplex_byte_transport;

template <task_duplex_transport transport_type>
class task_duplex_byte_transport;

namespace detail {

struct duplex_native_ops final {
    void (*start_read_some_)(void*, std::span<char>, asio::cancellation_slot, duplex_io_completion);
    void (*start_write_buffers_)(void*, std::array<asio::const_buffer, 2>, duplex_io_completion);
    void (*abort_)(void*, duplex_abort_mode) noexcept;
};

struct duplex_task_ops final {
    task<bool> (*read_more_)(void*, http_io_buffer&, duplex_read_check, asio::cancellation_slot, inbound_buffer_reservation*);
    task<std::error_code> (*write_bytes_)(void*, std::string_view, http_stream_end);
    task<std::optional<http_tunnel_input>> (*read_datagram_)(void*, duplex_read_check, asio::cancellation_slot);
    task<bool> (*write_datagram_)(void*, std::string_view);
    void (*abort_)(void*, duplex_abort_mode) noexcept;
    std::error_code (*on_eof_before_close_)(const void*) noexcept;
};

struct duplex_native_transport_ref final {
    void* state_{nullptr};
    const duplex_native_ops* ops_{nullptr};
};

struct duplex_task_transport_ref final {
    void* state_{nullptr};
    const duplex_task_ops* ops_{nullptr};
};

}  // namespace detail

// Full-duplex byte transport value handle under a WebSocket or HTTP tunnel
// session. The session runs one read and one write at a time on the worker.
// Holds a closed std::variant over the native Asio stream and coroutine task
// transport ops without virtual dispatch; construct via
// native_duplex_byte_transport, task_duplex_byte_transport, or
// duplex_byte_transport_adapter.
class duplex_byte_transport final {
public:
    [[nodiscard]] duplex_byte_transport_traits traits() const noexcept {
        return traits_;
    }

    // Native boundary: one async_read_some into `buffer` bound to `slot`, and
    // one complete gather write of both buffers.
    void start_read_some(std::span<char> buffer, asio::cancellation_slot slot, duplex_io_completion completion) const {
        const auto* native = std::get_if<detail::duplex_native_transport_ref>(&backend_);
        if (native == nullptr) {
            std::terminate();
        }
        native->ops_->start_read_some_(native->state_, buffer, slot, completion);
    }

    void start_write_buffers(std::array<asio::const_buffer, 2> buffers, duplex_io_completion completion) const {
        const auto* native = std::get_if<detail::duplex_native_transport_ref>(&backend_);
        if (native == nullptr) {
            std::terminate();
        }
        native->ops_->start_write_buffers_(native->state_, buffers, completion);
    }

    // Coroutine boundary. read_more() appends at least one byte and returns
    // true, or returns false at end of input; it throws on failure. A
    // cancellation emitted on `slot` ends the wait, after which it calls
    // `check`. A non-null `reservation` is charged before `buffer` grows.
    [[nodiscard]] task<bool> read_more(http_io_buffer& buffer, duplex_read_check check, asio::cancellation_slot slot, inbound_buffer_reservation* reservation) const {
        const auto* task_ref = std::get_if<detail::duplex_task_transport_ref>(&backend_);
        if (task_ref == nullptr) {
            std::terminate();
        }
        return task_ref->ops_->read_more_(task_ref->state_, buffer, check, slot, reservation);
    }

    // Writes all of `bytes`, then ends the send direction when `end` says so.
    // `bytes` stays valid until the operation completes.
    [[nodiscard]] task<std::error_code> write_bytes(std::string_view bytes, http_stream_end end) const {
        const auto* task_ref = std::get_if<detail::duplex_task_transport_ref>(&backend_);
        if (task_ref == nullptr) {
            std::terminate();
        }
        return task_ref->ops_->write_bytes_(task_ref->state_, bytes, end);
    }

    // Native HTTP/3 datagram boundary; nullopt is end of input.
    [[nodiscard]] task<std::optional<http_tunnel_input>> read_datagram(duplex_read_check check, asio::cancellation_slot slot) const {
        const auto* task_ref = std::get_if<detail::duplex_task_transport_ref>(&backend_);
        if (task_ref == nullptr || task_ref->ops_->read_datagram_ == nullptr) {
            std::terminate();
        }
        return task_ref->ops_->read_datagram_(task_ref->state_, check, slot);
    }

    [[nodiscard]] task<bool> write_datagram(std::string_view bytes) const {
        const auto* task_ref = std::get_if<detail::duplex_task_transport_ref>(&backend_);
        if (task_ref == nullptr || task_ref->ops_->write_datagram_ == nullptr) {
            std::terminate();
        }
        return task_ref->ops_->write_datagram_(task_ref->state_, bytes);
    }

    // Wakes pending I/O and closes the transport. `malformed_payload`: the
    // received tunnel data is malformed (RFC 9297 section 3.3), which a
    // multiplexed stream reports with a stream error instead of a plain reset.
    void abort(duplex_abort_mode mode = duplex_abort_mode::normal) const noexcept {
        std::visit(
            [mode](const auto& ref) noexcept {
            ref.ops_->abort_(ref.state_, mode);
        },
            backend_);
    }

    // Called once input ended before the peer's WebSocket Close; may return a
    // transport-specific error instead of ending the read with nullopt.
    [[nodiscard]] std::error_code on_eof_before_close() const noexcept {
        if (const auto* task_ref = std::get_if<detail::duplex_task_transport_ref>(&backend_)) {
            if (task_ref->ops_->on_eof_before_close_ != nullptr) {
                return task_ref->ops_->on_eof_before_close_(task_ref->state_);
            }
        }
        return {};
    }

private:
    template <asio_duplex_stream>
    friend class native_duplex_byte_transport;
    template <task_duplex_transport>
    friend class task_duplex_byte_transport;

    using backend_variant = std::variant<detail::duplex_native_transport_ref, detail::duplex_task_transport_ref>;

    constexpr duplex_byte_transport(backend_variant backend, duplex_byte_transport_traits traits) noexcept :
        backend_(backend),
        traits_(traits) {}

    backend_variant backend_;
    duplex_byte_transport_traits traits_;
};

// Borrows an Asio stream, which must outlive the adapter and any derived handle;
// no coroutine frame or protocol state of its own. abort() cancels, shuts down
// and closes the lowest layer without a TLS close_notify.
template <asio_duplex_stream stream_type>
class native_duplex_byte_transport final {
public:
    explicit native_duplex_byte_transport(stream_type& stream RUVIA_LIFETIMEBOUND) noexcept :
        stream_(stream) {}

    native_duplex_byte_transport(const native_duplex_byte_transport&) = delete;
    native_duplex_byte_transport& operator=(const native_duplex_byte_transport&) = delete;

    [[nodiscard]] static constexpr duplex_byte_transport_traits traits() noexcept {
        return make_traits();
    }

    void start_read_some(std::span<char> buffer, asio::cancellation_slot slot, duplex_io_completion completion) {
        start_read_some_thunk(std::addressof(stream_), buffer, slot, completion);
    }

    void start_write_buffers(std::array<asio::const_buffer, 2> buffers, duplex_io_completion completion) {
        start_write_buffers_thunk(std::addressof(stream_), buffers, completion);
    }

    void abort(duplex_abort_mode /*mode*/ = duplex_abort_mode::normal) noexcept {
        abort_thunk(std::addressof(stream_), duplex_abort_mode::normal);
    }

    [[nodiscard]] duplex_byte_transport transport() & noexcept RUVIA_LIFETIMEBOUND {
        auto resolved_traits = make_traits();
        if constexpr (requires(const stream_type& value) {
                          { value.ktls_send() } -> std::convertible_to<bool>;
                      }) {
            if (stream_.ktls_send()) {
                resolved_traits.write_borrow_policy_ = duplex_write_borrow_policy::always;
            }
        }
        return duplex_byte_transport(detail::duplex_native_transport_ref{std::addressof(stream_), &ops_}, resolved_traits);
    }

    [[nodiscard]] explicit operator duplex_byte_transport() & noexcept RUVIA_LIFETIMEBOUND {
        return transport();
    }

    [[nodiscard]] stream_type& underlying() & noexcept RUVIA_LIFETIMEBOUND {
        return stream_;
    }

private:
    static void start_read_some_thunk(void* raw, std::span<char> buffer, asio::cancellation_slot slot, duplex_io_completion completion) {
        static_cast<stream_type*>(raw)->async_read_some(asio::buffer(buffer), asio::bind_cancellation_slot(slot, std::move(completion)));
    }

    static void start_write_buffers_thunk(void* raw, std::array<asio::const_buffer, 2> buffers, duplex_io_completion completion) {
        auto& stream = *static_cast<stream_type*>(raw);
        if constexpr (requires { stream.async_write_all(buffers, std::size_t{0}, std::move(completion)); }) {
            stream.async_write_all(buffers, std::size_t{0}, std::move(completion));
        } else {
            asio::async_write(stream, buffers, std::move(completion));
        }
    }

    static void abort_thunk(void* raw, duplex_abort_mode /*mode*/) noexcept {
        auto& stream = *static_cast<stream_type*>(raw);
        if constexpr (requires { stream.engine().mark_cancelled(); }) {
            stream.engine().mark_cancelled();
        }
        auto& socket = stream.lowest_layer();
        std::error_code ignored;
        socket.cancel(ignored);
        socket.shutdown(asio::socket_base::shutdown_both, ignored);
        socket.close(ignored);
    }

    static constexpr detail::duplex_native_ops ops_{
        .start_read_some_ = &start_read_some_thunk,
        .start_write_buffers_ = &start_write_buffers_thunk,
        .abort_ = &abort_thunk,
    };

    static constexpr duplex_byte_transport_traits make_traits() noexcept {
        return {
            .native_stream_ = true,
            .write_borrow_policy_ = requires(stream_type& value) { value.next_layer(); } ? duplex_write_borrow_policy::above_retained_threshold : duplex_write_borrow_policy::always,
            .supports_datagrams_ = false,
        };
    }

    stream_type& stream_;
};

// Owns a coroutine transport at a stable address and forwards each call without
// a wrapper frame.
template <task_duplex_transport transport_type>
class task_duplex_byte_transport final {
public:
    explicit task_duplex_byte_transport(transport_type transport) noexcept(std::is_nothrow_move_constructible_v<transport_type>) :
        transport_(std::move(transport)) {}

    task_duplex_byte_transport(const task_duplex_byte_transport&) = delete;
    task_duplex_byte_transport& operator=(const task_duplex_byte_transport&) = delete;

    [[nodiscard]] static constexpr duplex_byte_transport_traits traits() noexcept {
        return make_traits();
    }

    [[nodiscard]] task<bool> read_more(http_io_buffer& buffer, duplex_read_check check, asio::cancellation_slot slot, inbound_buffer_reservation* reservation) {
        return read_more_thunk(std::addressof(transport_), buffer, check, slot, reservation);
    }

    [[nodiscard]] task<std::error_code> write_bytes(std::string_view bytes, http_stream_end end) {
        return write_bytes_thunk(std::addressof(transport_), bytes, end);
    }

    [[nodiscard]] task<std::optional<http_tunnel_input>> read_datagram(duplex_read_check check, asio::cancellation_slot slot) {
        if constexpr (requires { transport_.read_datagram(check, slot); }) {
            return transport_.read_datagram(check, slot);
        } else {
            std::terminate();
        }
    }

    [[nodiscard]] task<bool> write_datagram(std::string_view bytes) {
        if constexpr (requires { transport_.write_datagram(bytes); }) {
            return transport_.write_datagram(bytes);
        } else {
            std::terminate();
        }
    }

    void abort(duplex_abort_mode mode = duplex_abort_mode::normal) noexcept {
        abort_thunk(std::addressof(transport_), mode);
    }

    [[nodiscard]] std::error_code on_eof_before_close() const noexcept {
        if constexpr (requires(const transport_type& value) { value.on_eof_before_close(); }) {
            return transport_.on_eof_before_close();
        }
        return {};
    }

    [[nodiscard]] duplex_byte_transport transport() & noexcept RUVIA_LIFETIMEBOUND {
        return duplex_byte_transport(detail::duplex_task_transport_ref{std::addressof(transport_), &ops_}, make_traits());
    }

    [[nodiscard]] explicit operator duplex_byte_transport() & noexcept RUVIA_LIFETIMEBOUND {
        return transport();
    }

    [[nodiscard]] transport_type& underlying() & noexcept RUVIA_LIFETIMEBOUND {
        return transport_;
    }

private:
    static task<bool> read_more_thunk(void* raw, http_io_buffer& buffer, duplex_read_check check, asio::cancellation_slot slot, inbound_buffer_reservation* reservation) {
        auto& transport = *static_cast<transport_type*>(raw);
        if constexpr (requires { transport.read_more(buffer, check, slot, reservation); }) {
            return transport.read_more(buffer, check, slot, reservation);
        } else {
            return transport.read_more(buffer, check, slot);
        }
    }

    static task<std::error_code> write_bytes_thunk(void* raw, std::string_view bytes, http_stream_end end) {
        return static_cast<transport_type*>(raw)->write_bytes(bytes, end);
    }

    static task<std::optional<http_tunnel_input>> read_datagram_thunk(void* raw, duplex_read_check check, asio::cancellation_slot slot) {
        return static_cast<transport_type*>(raw)->read_datagram(check, slot);
    }

    static task<bool> write_datagram_thunk(void* raw, std::string_view bytes) {
        return static_cast<transport_type*>(raw)->write_datagram(bytes);
    }

    static void abort_thunk(void* raw, duplex_abort_mode mode) noexcept {
        auto& transport = *static_cast<transport_type*>(raw);
        if constexpr (requires { transport.abort(mode); }) {
            transport.abort(mode);
        } else {
            transport.abort();
        }
    }

    static std::error_code on_eof_before_close_thunk(const void* raw) noexcept {
        return static_cast<const transport_type*>(raw)->on_eof_before_close();
    }

    static constexpr bool has_datagrams = requires(transport_type& value, std::string_view bytes, duplex_read_check check, asio::cancellation_slot slot) {
        value.read_datagram(check, slot);
        value.write_datagram(bytes);
    };

    static constexpr bool has_eof_before_close = requires(const transport_type& value) {
        value.on_eof_before_close();
    };

    static constexpr detail::duplex_task_ops make_ops() noexcept {
        detail::duplex_task_ops ops{
            .read_more_ = &read_more_thunk,
            .write_bytes_ = &write_bytes_thunk,
            .read_datagram_ = nullptr,
            .write_datagram_ = nullptr,
            .abort_ = &abort_thunk,
            .on_eof_before_close_ = nullptr,
        };
        if constexpr (has_datagrams) {
            ops.read_datagram_ = &read_datagram_thunk;
            ops.write_datagram_ = &write_datagram_thunk;
        }
        if constexpr (has_eof_before_close) {
            ops.on_eof_before_close_ = &on_eof_before_close_thunk;
        }
        return ops;
    }

    static constexpr detail::duplex_task_ops ops_{make_ops()};

    static constexpr duplex_byte_transport_traits make_traits() noexcept {
        duplex_byte_transport_traits traits{
            .native_stream_ = false,
            .write_borrow_policy_ = duplex_write_borrow_policy::always,
            .supports_datagrams_ = has_datagrams,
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
