#pragma once

#if !defined(_WIN32)

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include <asio/associated_cancellation_slot.hpp>
#include <asio/associated_immediate_executor.hpp>
#include <asio/bind_cancellation_slot.hpp>
#include <asio/buffer.hpp>
#include <asio/cancellation_signal.hpp>
#include <asio/cancellation_state.hpp>
#include <asio/error.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/socket_base.hpp>
#include <asio/ssl/stream_base.hpp>
#include <openssl/bio.h>
#include <openssl/ssl.h>

#include "ruvia/function_ref.h"
#include "transport/tls/openssl_raii.h"

namespace ruvia::detail {

class adopted_prefix;
class connection_control_record;

enum class posix_tls_step : std::uint8_t {
    completed,
    progressed,
    want_read,
    want_write,
    failed,
};

enum class posix_tls_idle_status : std::uint8_t {
    reusable,
    closed,
    pending_input,
};

// Direct non-blocking socket TLS engine for POSIX (Linux epoll + kTLS, macOS
// kqueue). Eliminates Asio's 2x17 KiB BIO-pair copy pipeline, enables Linux
// kernel TLS (SOL_TLS TX/RX) automatically when negotiated, reads kTLS
// application data straight into the caller's buffer via recvmsg(2) without
// allocating OpenSSL's read buffer, and gathers kTLS writes via sendmsg(2)
// without user-space frame coalescing.
class posix_tls_engine final {
public:
    posix_tls_engine(asio::ip::tcp::socket& socket, SSL_CTX& context, adopted_prefix* prefix = nullptr, connection_control_record* record = nullptr, std::uint8_t* inline_writes = nullptr, std::uint8_t max_inline_writes = 0);
    ~posix_tls_engine();

    posix_tls_engine(const posix_tls_engine&) = delete;
    posix_tls_engine& operator=(const posix_tls_engine&) = delete;
    posix_tls_engine(posix_tls_engine&&) = delete;
    posix_tls_engine& operator=(posix_tls_engine&&) = delete;

    [[nodiscard]] SSL* native_handle() const noexcept {
        return ssl_.get();
    }
    [[nodiscard]] asio::ip::tcp::socket& socket() noexcept {
        return *socket_;
    }
    [[nodiscard]] const asio::ip::tcp::socket& socket() const noexcept {
        return *socket_;
    }

    void replace_socket(asio::ip::tcp::socket& target) noexcept;
    void reset_ssl(SSL_CTX& context);
    void reset_transport_state() noexcept;

    [[nodiscard]] bool ktls_send() const noexcept {
        return ktls_tx_;
    }
    [[nodiscard]] bool ktls_recv() const noexcept {
        return ktls_rx_;
    }
    [[nodiscard]] bool records_whole() const noexcept {
        return !write_in_flight_ && pending_tx_empty() && !write_failed_;
    }
    [[nodiscard]] bool inline_write_available() const noexcept {
        return inline_writes_ == nullptr || *inline_writes_ != 0;
    }

    void mark_cancelled() noexcept;
    [[nodiscard]] bool cancelled() const noexcept {
        return cancelled_;
    }

    [[nodiscard]] std::size_t pending_decrypted_bytes() const noexcept;
    [[nodiscard]] std::size_t read_pending_decrypted(std::span<char> buffer) noexcept;
    [[nodiscard]] posix_tls_idle_status probe_idle() const noexcept;

    // Non-blocking synchronous attempts used by async operations and fast paths.
    [[nodiscard]] posix_tls_step try_handshake(asio::ssl::stream_base::handshake_type type, std::error_code& ec) noexcept;
    [[nodiscard]] posix_tls_step try_read_some(std::span<char> buffer, std::size_t& transferred, std::error_code& ec);
    [[nodiscard]] posix_tls_step try_write_some(asio::const_buffer buffer, std::size_t& transferred, std::error_code& ec);
    [[nodiscard]] posix_tls_step try_write_buffers(std::span<const asio::const_buffer> buffers, std::size_t skip, std::size_t& transferred, std::error_code& ec);
    [[nodiscard]] posix_tls_step try_shutdown_send(std::error_code& ec) noexcept;
    void best_effort_shutdown_send(std::error_code& ec) noexcept;

    void refill_inline_writes_from_reactor() noexcept {
        if (inline_writes_ != nullptr) {
            *inline_writes_ = max_inline_writes_;
        }
    }

    void note_wait_error(const std::error_code& error) noexcept;

    class write_flight_scope final {
    public:
        explicit write_flight_scope(posix_tls_engine& engine) noexcept :
            engine_(engine) {
            engine_.write_in_flight_ = true;
        }
        ~write_flight_scope() {
            engine_.write_in_flight_ = false;
        }
        write_flight_scope(const write_flight_scope&) = delete;
        write_flight_scope& operator=(const write_flight_scope&) = delete;

    private:
        posix_tls_engine& engine_;
    };

private:
    static BIO_METHOD* bio_method();
    static int bio_create(BIO* bio) noexcept;
    static int bio_destroy(BIO* bio) noexcept;
    static int bio_read_ex(BIO* bio, char* data, std::size_t data_len, std::size_t* read_bytes) noexcept;
    static int bio_write_ex(BIO* bio, const char* data, std::size_t data_len, std::size_t* written) noexcept;
    static long bio_ctrl(BIO* bio, int cmd, long num, void* ptr) noexcept;

    void ensure_socket_non_blocking() noexcept;
    void sync_inner_fd() noexcept;
    [[nodiscard]] bool pending_tx_empty() const noexcept {
        return pending_tx_offset_ >= pending_tx_.size();
    }
    [[nodiscard]] std::size_t pending_tx_size() const noexcept {
        return pending_tx_empty() ? 0 : pending_tx_.size() - pending_tx_offset_;
    }
    void clear_pending_tx() noexcept;
    void clear_ctrl_rx() noexcept;
    [[nodiscard]] bool flush_pending_tx(std::error_code& ec) noexcept;
    [[nodiscard]] posix_tls_step map_ssl_outcome(int ret, std::error_code& ec) noexcept;
    void note_socket_read(std::size_t bytes) noexcept;
    void note_socket_write(std::size_t bytes, const std::error_code& error) noexcept;
    void note_socket_error(const std::error_code& error) noexcept;
#if defined(__linux__)
    [[nodiscard]] posix_tls_step try_ktls_read_direct(std::span<char> buffer, std::size_t& transferred, std::error_code& ec);
    [[nodiscard]] posix_tls_step try_ktls_write_gather(std::span<const asio::const_buffer> buffers, std::size_t skip, std::size_t& transferred, std::error_code& ec) noexcept;
#endif

    asio::ip::tcp::socket* socket_;
    adopted_prefix* prefix_;
    connection_control_record* record_;
    std::uint8_t* inline_writes_;
    std::uint8_t max_inline_writes_;
    openssl_bio_ptr inner_socket_bio_;
    openssl_ssl_ptr ssl_;
    // At most one unsent ciphertext record tail when a non-kTLS socket write
    // hits EAGAIN/short-write; empty with zero capacity in steady state.
    std::vector<char> pending_tx_;
    std::size_t pending_tx_offset_{0};
    // Rare kTLS post-handshake control record (Alert, NewSessionTicket,
    // KeyUpdate) intercepted by direct recvmsg and replayed into OpenSSL.
    std::vector<char> ctrl_rx_;
    std::size_t ctrl_rx_offset_{0};
    int last_socket_errno_{0};
    unsigned char ctrl_tx_record_type_{0};
    bool ctrl_tx_armed_{false};
    bool ctrl_rx_incomplete_{false};
    unsigned char ctrl_rx_type_{0};
    bool ktls_tx_{false};
    bool ktls_rx_{false};
    bool write_in_flight_{false};
    bool write_failed_{false};
    bool shutdown_sent_{false};
    bool cancelled_{false};
};

inline void complete_posix_tls_immediately(posix_tls_engine* engine, auto&& handler, std::error_code ec) {
    auto executor = asio::get_associated_immediate_executor(handler, engine->socket().get_executor());
    executor.execute([engine, fn = std::forward<decltype(handler)>(handler), ec]() mutable {
        if (engine->cancelled() && !ec) {
            ec = asio::error::operation_aborted;
        }
        std::move(fn)(ec);
    });
}

inline void complete_posix_tls_immediately(posix_tls_engine* engine, auto&& handler, std::error_code ec, std::size_t bytes) {
    auto executor = asio::get_associated_immediate_executor(handler, engine->socket().get_executor());
    executor.execute([engine, fn = std::forward<decltype(handler)>(handler), ec, bytes]() mutable {
        if (engine->cancelled() && !ec) {
            ec = asio::error::operation_aborted;
            bytes = 0;
        }
        std::move(fn)(ec, bytes);
    });
}

template <typename handler_type>
struct posix_tls_handshake_op final {
    posix_tls_engine* engine_;
    asio::ssl::stream_base::handshake_type type_;
    handler_type handler_;

    void start() {
        std::error_code ec;
        const auto step = engine_->try_handshake(type_, ec);
        if (step == posix_tls_step::want_read || step == posix_tls_step::want_write) {
            wait(step == posix_tls_step::want_write ? asio::socket_base::wait_write : asio::socket_base::wait_read);
            return;
        }
        complete_posix_tls_immediately(engine_, std::move(handler_), ec);
    }

    void wait(asio::socket_base::wait_type direction) {
        auto slot = asio::get_associated_cancellation_slot(handler_);
        engine_->socket().async_wait(direction, asio::bind_cancellation_slot(slot, std::move(*this)));
    }

    void operator()(std::error_code wait_ec) {
        engine_->refill_inline_writes_from_reactor();
        if (wait_ec) {
            engine_->note_wait_error(wait_ec);
            std::move(handler_)(wait_ec);
            return;
        }
        std::error_code ec;
        const auto step = engine_->try_handshake(type_, ec);
        if (step == posix_tls_step::want_read || step == posix_tls_step::want_write) {
            wait(step == posix_tls_step::want_write ? asio::socket_base::wait_write : asio::socket_base::wait_read);
            return;
        }
        std::move(handler_)(ec);
    }
};

template <typename handler_type>
struct posix_tls_shutdown_op final {
    posix_tls_engine* engine_;
    handler_type handler_;

    void start() {
        std::error_code ec;
        const auto step = engine_->try_shutdown_send(ec);
        if (step == posix_tls_step::want_write || step == posix_tls_step::want_read) {
            wait(step == posix_tls_step::want_read ? asio::socket_base::wait_read : asio::socket_base::wait_write);
            return;
        }
        complete_posix_tls_immediately(engine_, std::move(handler_), ec);
    }

    void wait(asio::socket_base::wait_type direction) {
        // Shield outbound close_notify record writes from read-only cancellation.
        engine_->socket().async_wait(direction, asio::bind_cancellation_slot(asio::cancellation_slot{}, std::move(*this)));
    }

    void operator()(std::error_code wait_ec) {
        engine_->refill_inline_writes_from_reactor();
        if (wait_ec) {
            engine_->note_wait_error(wait_ec);
            std::move(handler_)(wait_ec);
            return;
        }
        std::error_code ec;
        const auto step = engine_->try_shutdown_send(ec);
        if (step == posix_tls_step::want_write || step == posix_tls_step::want_read) {
            wait(step == posix_tls_step::want_read ? asio::socket_base::wait_read : asio::socket_base::wait_write);
            return;
        }
        std::move(handler_)(ec);
    }
};

template <typename handler_type>
struct posix_tls_read_op final {
    posix_tls_engine* engine_;
    std::span<char> buffer_;
    handler_type handler_;
    asio::cancellation_state cancellation_{};

    void start() {
        if (engine_->cancelled()) {
            complete_posix_tls_immediately(engine_, std::move(handler_), asio::error::operation_aborted, std::size_t{0});
            return;
        }
        if (buffer_.empty()) {
            complete_posix_tls_immediately(engine_, std::move(handler_), std::error_code{}, std::size_t{0});
            return;
        }
        std::error_code ec;
        std::size_t transferred = 0;
        const auto step = engine_->try_read_some(buffer_, transferred, ec);
        if (step == posix_tls_step::want_read || step == posix_tls_step::want_write) {
            // A readiness completion may already be queued when the reader
            // cancels. Keep cancellation latched across partial TLS records
            // instead of installing a fresh, uncancelled wait on each retry.
            cancellation_ = asio::cancellation_state(asio::get_associated_cancellation_slot(handler_));
            wait(step == posix_tls_step::want_write ? asio::socket_base::wait_write : asio::socket_base::wait_read);
            return;
        }
        complete_posix_tls_immediately(engine_, std::move(handler_), ec, transferred);
    }

    void wait(asio::socket_base::wait_type direction) {
        engine_->socket().async_wait(direction, asio::bind_cancellation_slot(cancellation_.slot(), std::move(*this)));
    }

    void operator()(std::error_code wait_ec) {
        engine_->refill_inline_writes_from_reactor();
        if (engine_->cancelled() || (!wait_ec && cancellation_.cancelled() != asio::cancellation_type::none)) {
            std::move(handler_)(asio::error::operation_aborted, std::size_t{0});
            return;
        }
        if (wait_ec) {
            engine_->note_wait_error(wait_ec);
            std::move(handler_)(wait_ec, std::size_t{0});
            return;
        }
        std::error_code ec;
        std::size_t transferred = 0;
        const auto step = engine_->try_read_some(buffer_, transferred, ec);
        if (step == posix_tls_step::want_read || step == posix_tls_step::want_write) {
            wait(step == posix_tls_step::want_write ? asio::socket_base::wait_write : asio::socket_base::wait_read);
            return;
        }
        std::move(handler_)(ec, transferred);
    }
};

template <typename handler_type>
struct posix_tls_write_some_op final {
    posix_tls_engine* engine_;
    asio::const_buffer buffer_;
    std::size_t written_{0};
    bool shield_cancellation_{false};
    handler_type handler_;

    void start() {
        if (engine_->cancelled()) {
            complete_posix_tls_immediately(engine_, std::move(handler_), asio::error::operation_aborted, std::size_t{0});
            return;
        }
        if (buffer_.size() == 0) {
            complete_posix_tls_immediately(engine_, std::move(handler_), std::error_code{}, std::size_t{0});
            return;
        }
        std::error_code ec;
        std::size_t step_bytes = 0;
        const auto step = step_once(step_bytes, ec);
        written_ += step_bytes;
        if (step == posix_tls_step::want_write || step == posix_tls_step::want_read) {
            wait(step == posix_tls_step::want_read ? asio::socket_base::wait_read : asio::socket_base::wait_write);
            return;
        }
        complete_posix_tls_immediately(engine_, std::move(handler_), ec, written_);
    }

    [[nodiscard]] posix_tls_step step_once(std::size_t& step_bytes, std::error_code& ec) {
        const posix_tls_engine::write_flight_scope flight(*engine_);
        if (written_ != 0) {
            // Finish flushing pending_tx_ captured during the initial SSL_write_ex.
            step_bytes = 0;
            const std::array<asio::const_buffer, 1> empty{};
            return engine_->try_write_buffers(empty, 0, step_bytes, ec);
        }
        return engine_->try_write_some(buffer_, step_bytes, ec);
    }

    void wait(asio::socket_base::wait_type direction) {
        if (shield_cancellation_) {
            engine_->socket().async_wait(direction, asio::bind_cancellation_slot(asio::cancellation_slot{}, std::move(*this)));
        } else {
            auto slot = asio::get_associated_cancellation_slot(handler_);
            engine_->socket().async_wait(direction, asio::bind_cancellation_slot(slot, std::move(*this)));
        }
    }

    void operator()(std::error_code wait_ec) {
        engine_->refill_inline_writes_from_reactor();
        if (engine_->cancelled()) {
            std::move(handler_)(asio::error::operation_aborted, std::size_t{0});
            return;
        }
        if (wait_ec) {
            engine_->note_wait_error(wait_ec);
            std::move(handler_)(wait_ec, written_);
            return;
        }
        std::error_code ec;
        std::size_t step_bytes = 0;
        const auto step = step_once(step_bytes, ec);
        written_ += step_bytes;
        if (step == posix_tls_step::want_write || step == posix_tls_step::want_read) {
            wait(step == posix_tls_step::want_read ? asio::socket_base::wait_read : asio::socket_base::wait_write);
            return;
        }
        std::move(handler_)(ec, written_);
    }
};

// Composed gather write of up to `max_inline_buffers` buffers (or a borrowed
// span owned by the caller across the await) without allocating a copy buffer.
template <typename buffers_holder_type, typename progress_type, typename handler_type>
struct posix_tls_write_all_op final {
    posix_tls_engine* engine_;
    buffers_holder_type buffers_;
    std::size_t initial_skip_{0};
    std::size_t total_remaining_{0};
    std::size_t written_{0};
    bool shield_cancellation_{false};
    progress_type progress_;
    handler_type handler_;

    [[nodiscard]] std::span<const asio::const_buffer> span() const noexcept {
        return buffers_.span();
    }

    void start() {
        if (engine_->cancelled()) {
            complete_posix_tls_immediately(engine_, std::move(handler_), asio::error::operation_aborted, std::size_t{0});
            return;
        }
        if (total_remaining_ == 0) {
            complete_posix_tls_immediately(engine_, std::move(handler_), std::error_code{}, std::size_t{0});
            return;
        }
        std::error_code ec;
        const auto step = pump(ec);
        if (step == posix_tls_step::want_write || step == posix_tls_step::want_read) {
            wait(step == posix_tls_step::want_read ? asio::socket_base::wait_read : asio::socket_base::wait_write);
            return;
        }
        complete_posix_tls_immediately(engine_, std::move(handler_), ec, written_);
    }

    [[nodiscard]] posix_tls_step pump(std::error_code& ec) {
        const posix_tls_engine::write_flight_scope flight(*engine_);
        for (;;) {
            std::size_t step_bytes = 0;
            const auto step = engine_->try_write_buffers(span(), initial_skip_ + written_, step_bytes, ec);
            if (step_bytes != 0) {
                written_ += step_bytes;
                progress_(written_);
            }
            if (step == posix_tls_step::want_write || step == posix_tls_step::want_read || step == posix_tls_step::failed) {
                return step;
            }
            if (written_ >= total_remaining_) {
                // Flush any buffered record tail before declaring the write complete.
                std::size_t tail_bytes = 0;
                const std::array<asio::const_buffer, 1> empty{};
                const auto flush_step = engine_->try_write_buffers(empty, 0, tail_bytes, ec);
                if (flush_step == posix_tls_step::want_write || flush_step == posix_tls_step::want_read || flush_step == posix_tls_step::failed) {
                    return flush_step;
                }
                return posix_tls_step::completed;
            }
        }
    }

    void wait(asio::socket_base::wait_type direction) {
        if (shield_cancellation_) {
            engine_->socket().async_wait(direction, asio::bind_cancellation_slot(asio::cancellation_slot{}, std::move(*this)));
        } else {
            auto slot = asio::get_associated_cancellation_slot(handler_);
            engine_->socket().async_wait(direction, asio::bind_cancellation_slot(slot, std::move(*this)));
        }
    }

    void operator()(std::error_code wait_ec) {
        engine_->refill_inline_writes_from_reactor();
        if (engine_->cancelled()) {
            std::move(handler_)(asio::error::operation_aborted, std::size_t{0});
            return;
        }
        if (wait_ec) {
            engine_->note_wait_error(wait_ec);
            std::move(handler_)(wait_ec, written_);
            return;
        }
        std::error_code ec;
        const auto step = pump(ec);
        if (step == posix_tls_step::want_write || step == posix_tls_step::want_read) {
            wait(step == posix_tls_step::want_read ? asio::socket_base::wait_read : asio::socket_base::wait_write);
            return;
        }
        std::move(handler_)(ec, written_);
    }
};

struct no_write_progress final {
    void operator()(std::size_t) const noexcept {}
};

template <std::size_t count>
struct owned_const_buffers final {
    std::array<asio::const_buffer, count> buffers_{};
    [[nodiscard]] std::span<const asio::const_buffer> span() const noexcept {
        return buffers_;
    }
};

struct borrowed_const_buffers final {
    std::span<const asio::const_buffer> buffers_{};
    [[nodiscard]] std::span<const asio::const_buffer> span() const noexcept {
        return buffers_;
    }
};

struct inline_or_heap_const_buffers final {
    std::array<asio::const_buffer, 8> inline_{};
    std::size_t inline_count_{0};
    std::vector<asio::const_buffer> heap_{};

    template <typename buffer_sequence_type>
    explicit inline_or_heap_const_buffers(const buffer_sequence_type& sequence) {
        for (auto it = asio::buffer_sequence_begin(sequence), end = asio::buffer_sequence_end(sequence); it != end; ++it) {
            const asio::const_buffer piece(*it);
            if (piece.size() == 0) {
                continue;
            }
            if (heap_.empty()) {
                if (inline_count_ < inline_.size()) {
                    inline_[inline_count_++] = piece;
                    continue;
                }
                heap_.reserve(inline_.size() * 2);
                heap_.assign(inline_.begin(), inline_.end());
            }
            heap_.push_back(piece);
        }
    }

    [[nodiscard]] std::span<const asio::const_buffer> span() const noexcept {
        return heap_.empty() ? std::span<const asio::const_buffer>(inline_.data(), inline_count_) : std::span<const asio::const_buffer>(heap_);
    }

    [[nodiscard]] std::size_t total_bytes() const noexcept {
        std::size_t total = 0;
        for (const auto& piece : span()) {
            total += piece.size();
        }
        return total;
    }
};

[[nodiscard]] inline std::size_t remaining_buffer_bytes(std::span<const asio::const_buffer> buffers, std::size_t skip = 0) noexcept {
    std::size_t total = 0;
    for (const auto& piece : buffers) {
        if (skip >= piece.size()) {
            skip -= piece.size();
            continue;
        }
        total += piece.size() - skip;
        skip = 0;
    }
    return total;
}

template <typename mutable_buffer_sequence_type>
[[nodiscard]] inline std::span<char> first_mutable_span(const mutable_buffer_sequence_type& buffers) noexcept {
    if constexpr (std::is_convertible_v<const mutable_buffer_sequence_type&, asio::mutable_buffer>) {
        const asio::mutable_buffer single(buffers);
        return {static_cast<char*>(single.data()), single.size()};
    } else {
        for (auto it = asio::buffer_sequence_begin(buffers), end = asio::buffer_sequence_end(buffers); it != end; ++it) {
            const asio::mutable_buffer piece(*it);
            if (piece.size() != 0) {
                return {static_cast<char*>(piece.data()), piece.size()};
            }
        }
        return {};
    }
}

template <typename const_buffer_sequence_type>
[[nodiscard]] inline asio::const_buffer first_const_buffer(const const_buffer_sequence_type& buffers) noexcept {
    if constexpr (std::is_convertible_v<const const_buffer_sequence_type&, asio::const_buffer>) {
        return asio::const_buffer(buffers);
    } else {
        for (auto it = asio::buffer_sequence_begin(buffers), end = asio::buffer_sequence_end(buffers); it != end; ++it) {
            const asio::const_buffer piece(*it);
            if (piece.size() != 0) {
                return piece;
            }
        }
        return {};
    }
}

}  // namespace ruvia::detail

namespace asio {

template <template <typename, typename> class associator_type, typename handler_type, typename candidate_type>
struct associator<associator_type, ruvia::detail::posix_tls_handshake_op<handler_type>, candidate_type> : associator_type<handler_type, candidate_type> {
    static typename associator_type<handler_type, candidate_type>::type get(const ruvia::detail::posix_tls_handshake_op<handler_type>& op) noexcept {
        return associator_type<handler_type, candidate_type>::get(op.handler_);
    }
    static auto get(const ruvia::detail::posix_tls_handshake_op<handler_type>& op, const candidate_type& candidate) noexcept -> decltype(associator_type<handler_type, candidate_type>::get(op.handler_, candidate)) {
        return associator_type<handler_type, candidate_type>::get(op.handler_, candidate);
    }
};

template <template <typename, typename> class associator_type, typename handler_type, typename candidate_type>
struct associator<associator_type, ruvia::detail::posix_tls_shutdown_op<handler_type>, candidate_type> : associator_type<handler_type, candidate_type> {
    static typename associator_type<handler_type, candidate_type>::type get(const ruvia::detail::posix_tls_shutdown_op<handler_type>& op) noexcept {
        return associator_type<handler_type, candidate_type>::get(op.handler_);
    }
    static auto get(const ruvia::detail::posix_tls_shutdown_op<handler_type>& op, const candidate_type& candidate) noexcept -> decltype(associator_type<handler_type, candidate_type>::get(op.handler_, candidate)) {
        return associator_type<handler_type, candidate_type>::get(op.handler_, candidate);
    }
};

template <template <typename, typename> class associator_type, typename handler_type, typename candidate_type>
struct associator<associator_type, ruvia::detail::posix_tls_read_op<handler_type>, candidate_type> : associator_type<handler_type, candidate_type> {
    static typename associator_type<handler_type, candidate_type>::type get(const ruvia::detail::posix_tls_read_op<handler_type>& op) noexcept {
        return associator_type<handler_type, candidate_type>::get(op.handler_);
    }
    static auto get(const ruvia::detail::posix_tls_read_op<handler_type>& op, const candidate_type& candidate) noexcept -> decltype(associator_type<handler_type, candidate_type>::get(op.handler_, candidate)) {
        return associator_type<handler_type, candidate_type>::get(op.handler_, candidate);
    }
};

template <template <typename, typename> class associator_type, typename handler_type, typename candidate_type>
struct associator<associator_type, ruvia::detail::posix_tls_write_some_op<handler_type>, candidate_type> : associator_type<handler_type, candidate_type> {
    static typename associator_type<handler_type, candidate_type>::type get(const ruvia::detail::posix_tls_write_some_op<handler_type>& op) noexcept {
        return associator_type<handler_type, candidate_type>::get(op.handler_);
    }
    static auto get(const ruvia::detail::posix_tls_write_some_op<handler_type>& op, const candidate_type& candidate) noexcept -> decltype(associator_type<handler_type, candidate_type>::get(op.handler_, candidate)) {
        return associator_type<handler_type, candidate_type>::get(op.handler_, candidate);
    }
};

template <template <typename, typename> class associator_type, typename buffers_holder_type, typename progress_type, typename handler_type, typename candidate_type>
struct associator<associator_type, ruvia::detail::posix_tls_write_all_op<buffers_holder_type, progress_type, handler_type>, candidate_type> : associator_type<handler_type, candidate_type> {
    static typename associator_type<handler_type, candidate_type>::type get(const ruvia::detail::posix_tls_write_all_op<buffers_holder_type, progress_type, handler_type>& op) noexcept {
        return associator_type<handler_type, candidate_type>::get(op.handler_);
    }
    static auto get(const ruvia::detail::posix_tls_write_all_op<buffers_holder_type, progress_type, handler_type>& op, const candidate_type& candidate) noexcept -> decltype(associator_type<handler_type, candidate_type>::get(op.handler_, candidate)) {
        return associator_type<handler_type, candidate_type>::get(op.handler_, candidate);
    }
};

}  // namespace asio

#endif  // !defined(_WIN32)
