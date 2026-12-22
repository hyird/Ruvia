#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <asio/error.hpp>
#include <asio/ip/address.hpp>
#include <asio/ssl/error.hpp>

#include "indexed_stream_table.h"
#include "ruvia/asio_ip_endpoint.h"
#include "ruvia/connection_transport.h"
#include "ruvia/decimal_text.h"
#include "ruvia/failure_report.h"
#include "ruvia/http_error.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_server.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/ip_address.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/server_observation.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_wait.h"
#include "server/connection/connection_scanner.h"
#include "server/server_options.h"
#include "transport/tcp/transport_stream_end.h"

#if defined(_WIN32)
#include <winerror.h>
#endif

namespace ruvia::detail {

inline constexpr std::size_t http_body_buffer_bytes = std::size_t{8} * 1024;
// The smallest capacity a buffered known-length body grows to while it is read
// straight into its own storage. It matches the WebSocket read window: a peer
// that sends only headers can make the declared length allocate at most this
// much before any body bytes arrive; beyond it capacity doubles from arrivals.
inline constexpr std::size_t known_length_min_read_bytes = std::size_t{64} * 1024;

[[nodiscard]] inline std::optional<std::time_t> current_http_date_seconds() noexcept {
    const auto now = std::time(nullptr);
    return now != std::time_t{-1} ? std::optional<std::time_t>(now) : std::nullopt;
}

// A view of `error`'s own fields: it borrows, it does not copy. The caller's
// http_protocol_error lvalue must outlive every read of the view, including
// one by an error handler across a suspension; a rejection that leaves its
// scope owns its error instead (http_request_rejection).
[[nodiscard]] inline http_error_view borrow_http_protocol_error_info(const http_protocol_error& error RUVIA_LIFETIMEBOUND) noexcept {
    return http_error_view{.status_ = error.status(), .code_ = error.code(), .message_ = std::string_view(error.what())};
}
http_error_view borrow_http_protocol_error_info(const http_protocol_error&&) = delete;

// Owner-thread phase of one server worker:
// - running: admits connections and requests;
// - stopped: the core runtime stopped; every connection is closed now.
enum class http_server_worker_state : std::uint8_t {
    fresh,
    running,
    stopped,
};

// True only while the worker admits new connections and requests.
[[nodiscard]] inline bool http_server_worker_running(http_server_worker_state state_value) noexcept {
    return state_value == http_server_worker_state::running;
}

// One worker's admitted-connection gauge. Only the owning worker counts; any
// thread reads it relaxed (stats(), and the Windows acceptor choosing the
// least-loaded worker).
class connection_count final {
public:
    explicit connection_count(connection_count* parent = nullptr) noexcept :
        parent_(parent) {}
    connection_count(const connection_count&) = delete;
    connection_count& operator=(const connection_count&) = delete;

    [[nodiscard]] std::size_t active() const noexcept {
        return active_.load(std::memory_order_acquire);
    }

    // Worker thread: one admitted connection.
    void acquire() noexcept {
        active_.fetch_add(1, std::memory_order_acq_rel);
        if (parent_) {
            parent_->acquire();
        }
    }

    // Intrusive, allocation-free bounded wait for active() to reach zero.
    // Lives in the waiting coroutine frame; release() may run on another worker
    // and wakes this waiter on caller_ via bounded_wait_node.
    class idle_waiter final {
    public:
        idle_waiter(connection_count& count RUVIA_LIFETIMEBOUND, worker_ref caller, operation_options options) noexcept :
            count_(&count),
            caller_(std::move(caller)),
            wait_(std::move(options)) {}
        idle_waiter(const idle_waiter&) = delete;
        idle_waiter& operator=(const idle_waiter&) = delete;
        idle_waiter(idle_waiter&&) = delete;
        idle_waiter& operator=(idle_waiter&&) = delete;
        void operator&() const = delete;
        ~idle_waiter() {
            wait_.reset_stop();
            const std::lock_guard lock(count_->mutex_);
            if (wait_.completion().unconsumed_after_suspend()) {
                std::terminate();
            }
            if (previous_ != nullptr) {
                unlink();
            }
        }

        [[nodiscard]] bool await_ready() {
            wait_.bounds().start(caller_, "connection wait must run on its caller worker");
            const std::lock_guard lock(count_->mutex_);
            if (count_->active() == 0) {
                (void)wait_.completion().complete(wait_result<void>::from_value());
                return true;
            }
            if (const auto ended = wait_.bounds().ended()) {
                (void)wait_.completion().complete(wait_result<void>::from_status(*ended));
                return true;
            }
            if (!caller_.accepting()) {
                (void)wait_.completion().complete(wait_result<void>::from_status(wait_status::worker_stopping));
                return true;
            }
            previous_ = &count_->waiters_;
            next_ = count_->waiters_;
            if (next_ != nullptr) {
                next_->previous_ = &next_;
            }
            count_->waiters_ = this;
            return false;
        }

        [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) {
            return suspend_bounded_wait<idle_waiter, &idle_waiter::on_end>(
                wait_,
                *this,
                continuation,
                bounded_wait_arm_mode::regular,
                [this](std::coroutine_handle<>) -> bool {
                const std::lock_guard lock(count_->mutex_);
                if (previous_ != nullptr) {
                    unlink();
                    throw;
                }
                return false;
            },
                [this](bool armed, auto&& suspend_here) noexcept -> bool {
                const std::lock_guard lock(count_->mutex_);
                if (!armed && previous_ != nullptr) {
                    unlink();
                    (void)wait_.completion().complete(wait_result<void>::from_status(wait_status::worker_stopping));
                }
                const bool still_bounded = previous_ != nullptr;
                suspend_here();
                return still_bounded;
            });
        }

        [[nodiscard]] wait_result<void> await_resume() noexcept {
            wait_.reset_stop();
            return wait_.completion().take_value();
        }

    private:
        friend class connection_count;
        void unlink() noexcept {
            *previous_ = next_;
            if (next_ != nullptr) {
                next_->previous_ = previous_;
            }
            previous_ = nullptr;
            next_ = nullptr;
        }
        void on_end(wait_status status) noexcept {
            bool should_wake = false;
            {
                const std::lock_guard lock(count_->mutex_);
                if (previous_ != nullptr) {
                    unlink();
                    should_wake = wait_.completion().complete(wait_result<void>::from_status(status));
                }
            }
            if (should_wake) {
                wait_.wake(caller_);
            }
        }
        connection_count* count_;
        worker_ref caller_;
        idle_waiter** previous_{nullptr};
        idle_waiter* next_{nullptr};
        // Last so stop callback teardown completes before any state it touches.
        bounded_wait_node<wait_result<void>> wait_;
    };

    [[nodiscard]] idle_waiter wait_idle(worker_ref caller, operation_options options) & noexcept RUVIA_LIFETIMEBOUND {
        return idle_waiter(*this, std::move(caller), std::move(options));
    }
    idle_waiter wait_idle(worker_ref, operation_options) && = delete;

    // Only the owning worker changes the count. Serialize its last release
    // with idle snapshots and registration, not every admission or departure.
    void release() noexcept {
        if (parent_ != nullptr) {
            parent_->release();
        }
        if (parent_ == nullptr || active() != 1) {
            if (active_.fetch_sub(1, std::memory_order_acq_rel) == 0) {
                std::terminate();
            }
            return;
        }
        idle_waiter* wake_head = nullptr;
        {
            const std::lock_guard lock(mutex_);
            active_.store(0, std::memory_order_release);
            while (waiters_ != nullptr) {
                auto* const waiter = waiters_;
                waiter->unlink();
                if (waiter->wait_.completion().complete(wait_result<void>::from_value())) {
                    waiter->next_ = wake_head;
                    wake_head = waiter;
                }
            }
        }
        while (wake_head != nullptr) {
            auto* const waiter = wake_head;
            wake_head = std::exchange(waiter->next_, nullptr);
            const auto caller = waiter->caller_;
            waiter->wait_.wake(caller);
        }
    }

    [[nodiscard]] static connection_count* first_active(std::span<const std::shared_ptr<connection_count>> counts) {
        const auto busy = [&counts]() -> connection_count* {
            for (const auto& count : counts) {
                if (count->active() != 0) {
                    return count.get();
                }
            }
            return nullptr;
        };
        if (auto* count = busy(); count != nullptr || counts.size() == 1) {
            return count;
        }
        // Lock in worker order. No gauge can become idle while all locks
        // are held, so observing all zeros proves a common idle instant.
        std::vector<std::unique_lock<std::mutex>> locks;
        locks.reserve(counts.size());
        for (const auto& count : counts) {
            locks.emplace_back(count->mutex_);
        }
        return busy();
    }

private:
    std::atomic<std::size_t> active_{};
    connection_count* parent_;
    std::mutex mutex_;
    idle_waiter* waiters_{};
};

// One admitted connection's place in its worker's connection_count, as a
// linear value. Every transport's connection owns exactly one: a TCP session
// through accepted_connection_lease, a QUIC connection directly.
class connection_slot final {
public:
    explicit connection_slot(connection_count& count) noexcept :
        count_(&count) {
        count_->acquire();
    }

    connection_slot(const connection_slot&) = delete;
    connection_slot& operator=(const connection_slot&) = delete;

    connection_slot(connection_slot&& other) noexcept :
        count_(std::exchange(other.count_, nullptr)) {}

    connection_slot& operator=(connection_slot&&) = delete;

    ~connection_slot() {
        if (count_ != nullptr) {
            count_->release();
        }
    }

private:
    connection_count* count_;
};

// Merge endpoint gauges across workers and successive listener instances.
inline void append_listener_stats(http_server_stats& total, const http_server_stats& worker) {
    for (const auto& listener : worker.listeners_) {
        auto found = std::find_if(total.listeners_.begin(), total.listeners_.end(), [&](const auto& existing) {
            return existing.address_ == listener.address_ && existing.port_ == listener.port_;
        });
        if (found == total.listeners_.end()) {
            total.listeners_.push_back(listener);
        } else {
            found->active_connections_ += listener.active_connections_;
        }
    }
}

// Process-wide monotonically increasing IDs cannot alias across workers,
// hosts, or restarts. Exhaustion terminates rather than recycling a stale ID.
class connection_id_sequence final {
public:
    explicit connection_id_sequence(worker_id owner_worker_id = 0) noexcept :
        prefix_(static_cast<std::uint64_t>(owner_worker_id) << 40U) {}

    connection_id_sequence(const connection_id_sequence&) = delete;
    connection_id_sequence& operator=(const connection_id_sequence&) = delete;

    [[nodiscard]] std::uint64_t next() noexcept {
        const auto seq = ++local_seq_;
        if ((seq >> 40U) != 0) {
            std::terminate();
        }
        return prefix_ | seq;
    }

private:
    std::uint64_t prefix_{0};
    std::uint64_t local_seq_{0};
};

enum class accept_error_action : std::uint8_t { retry,
    report_and_retry,
    fail };

// Peer disappearance and readiness races are normal accept outcomes. Resource
// and network failures leave the listener usable but must remain observable.
[[nodiscard]] inline accept_error_action classify_accept_error(const std::error_code& error) noexcept {
    if (error == asio::error::connection_aborted || error == asio::error::connection_reset || error == asio::error::eof || error == asio::error::try_again || error == asio::error::would_block || error == asio::error::interrupted
#if defined(_WIN32)
        || (error.category() == asio::system_category() && error.value() == ERROR_NETNAME_DELETED)
#endif
    ) {
        return accept_error_action::retry;
    }
    if (error == asio::error::no_descriptors || error == asio::error::no_buffer_space || error == asio::error::no_memory || error == std::errc::too_many_files_open_in_system || error == std::errc::protocol_error || error == asio::error::network_down || error == asio::error::network_unreachable || error == asio::error::host_unreachable || error == asio::error::no_protocol_option || error == asio::error::operation_not_supported || error == asio::error::no_permission || error == asio::error::timed_out) {
        return accept_error_action::report_and_retry;
    }
#if defined(EHOSTDOWN) && defined(ENONET)
    if (error.category() == asio::system_category() && (error.value() == EHOSTDOWN || error.value() == ENONET)) {
        return accept_error_action::report_and_retry;
    }
#endif
    return accept_error_action::fail;
}

inline void report_recoverable_accept_error(std::atomic<std::size_t>& failures, std::error_code error, const char* message) noexcept {
    failures.fetch_add(1, std::memory_order_relaxed);
    std::exception_ptr failure;
    try {
        failure = std::make_exception_ptr(std::system_error(error, message));
    } catch (...) {
        // Failure to construct the diagnostic must not stop the listener.
        failure = std::current_exception();
    }
    ruvia::report_unhandled_failure("web accept", std::move(failure));
}

class connection_control_record;

// Worker-affine. The same index serves ID lookups and listener-wide walks.
// Retire the ID before invoking a close callback that may reenter.
class connection_registry final {
public:
    connection_registry() noexcept = default;
    connection_registry(const connection_registry&) = delete;
    connection_registry& operator=(const connection_registry&) = delete;
    ~connection_registry() noexcept;

    [[nodiscard]] bool close_connection(std::uint64_t id) noexcept;
    void close_listener(const void* listener) noexcept;

private:
    friend class connection_control_record;
    indexed_stream_table<std::uint64_t, connection_control_record&> by_id_;
};

// Address-stable physical connection control record: anchors connection
// identity, registry membership, optional TCP socket & count slot, scanner
// entry / write-progress binding, and the connection-level inbound buffer
// account across handshake -> HTTP/1 -> prior-knowledge HTTP/2 transitions.
class connection_control_record final {
public:
    connection_control_record(
        connection_lifecycle* owner_value,
        connection_registry& registry,
        const void* listener,
        connection_event event,
        connection_open_callback_ref opened,
        connection_close_callback_ref closed,
        std::uint32_t interface_index,
        connection_transport transport,
        inbound_buffer_budget* inbound_budget = nullptr,
        std::size_t max_inbound_bytes = 0) :
        owner_(owner_value),
        listener_(listener),
        event_(std::move(event)),
        closed_(closed),
        transport_(transport),
        interface_index_(interface_index) {
        format_local();
        if (inbound_budget != nullptr && max_inbound_bytes != 0) {
            inbound_buffers_.emplace(*inbound_budget, max_inbound_bytes);
        }
        scanner_entry_.bind_control_record(this);
        if (!registry.by_id_.try_emplace(event_.connection_id(), *this).second) {
            std::terminate();
        }
        registry_ = &registry;
        try {
            if (opened) {
                state_ = opened(event_);
            }
        } catch (...) {
            info_.reason_ = connection_close_reason::handler_error;
            retire(transport_);
            throw;
        }
    }

    connection_control_record(const connection_control_record&) = delete;
    connection_control_record& operator=(const connection_control_record&) = delete;
    connection_control_record(connection_control_record&&) = delete;
    connection_control_record& operator=(connection_control_record&&) = delete;

    ~connection_control_record() noexcept {
        owner_ = nullptr;
        detach_write_progress();
        if (tcp_socket_.has_value() && tcp_socket_->is_open()) {
            std::error_code ignored;
            tcp_socket_->close(ignored);
        }
        if (registry_ != nullptr) {
            retire();
        }
    }

    void attach_tcp_socket(asio::ip::tcp::socket&& socket, connection_count& count, inbound_buffer_budget* inbound_budget = nullptr, std::size_t max_inbound_bytes = 0) noexcept {
        slot_.emplace(count);
        tcp_socket_.emplace(std::move(socket));
        if (!inbound_buffers_.has_value() && inbound_budget != nullptr && max_inbound_bytes != 0) {
            inbound_buffers_.emplace(*inbound_budget, max_inbound_bytes);
        }
        bind_transport(connection_transport::tcp(*tcp_socket_));
    }

    [[nodiscard]] asio::ip::tcp::socket& tcp_socket() noexcept {
        if (!tcp_socket_.has_value()) {
            std::terminate();
        }
        return *tcp_socket_;
    }

    [[nodiscard]] connection_scanner::entry& scanner_entry() noexcept {
        scanner_entry_.bind_control_record(this);
        return scanner_entry_;
    }

    [[nodiscard]] inbound_buffer_account* inbound_buffers() noexcept {
        return inbound_buffers_.has_value() ? &*inbound_buffers_ : nullptr;
    }

    [[nodiscard]] connection_lifecycle* owner() const noexcept {
        return owner_;
    }
    void set_owner(connection_lifecycle* owner_value) noexcept {
        owner_ = owner_value;
    }

    [[nodiscard]] std::uint64_t connection_id() const noexcept {
        return event_.connection_id();
    }
    [[nodiscard]] const std::shared_ptr<void>& state() const noexcept {
        return state_;
    }
    [[nodiscard]] std::string_view local_address() const noexcept {
        return std::string_view(local_text_.data(), local_text_size_);
    }
    [[nodiscard]] ip_endpoint local() const noexcept {
        return event_.local();
    }
    [[nodiscard]] connection_endpoints endpoint_snapshot() const noexcept {
        return event_.endpoint_snapshot();
    }
    void restrict_forwarding_trust(std::optional<ip_address> nearest_hop) noexcept {
        nearest_hop_ = nearest_hop;
        hop_restricted_ = true;
    }
    [[nodiscard]] bool forwarding_trust_restricted() const noexcept {
        return hop_restricted_;
    }
    [[nodiscard]] const std::optional<ip_address>& nearest_hop() const noexcept {
        return nearest_hop_;
    }
    void set_reason(connection_close_reason reason) noexcept {
        // Keep the initiating cause when teardown subsequently cancels I/O.
        if (info_.reason_ == connection_close_reason::normal || (info_.reason_ == connection_close_reason::peer_eof && reason != connection_close_reason::normal)) {
            info_.reason_ = reason;
        }
    }
    void note_read(std::size_t bytes) noexcept {
        add_bytes(info_.bytes_in_, bytes);
    }
    void note_write(std::size_t bytes) noexcept {
        add_bytes(info_.bytes_out_, bytes);
    }
    void note_transport_write(std::size_t bytes, const std::error_code& error) noexcept {
        note_write(bytes);
        if (bytes != 0 && !error && write_progress_ != nullptr) {
            write_progress_->note_transport_write();
        }
    }
    void note_request() noexcept {
        add_bytes(info_.requests_, 1);
    }
    void note_error(const std::error_code& error) noexcept {
        if (!error || error == asio::error::would_block || error == asio::error::try_again || error == asio::error::interrupted) {
            return;
        }
        if (is_stream_read_end(error)) {
            set_reason(connection_close_reason::peer_eof);
        } else if (error == asio::error::timed_out || error == std::errc::timed_out) {
            set_reason(connection_close_reason::timeout);
        } else if (error == asio::error::operation_aborted || error == std::errc::operation_canceled || error == asio::error::bad_descriptor) {
            set_reason(connection_close_reason::cancelled);
        } else if (error == std::errc::protocol_error || error.category() == asio::error::get_ssl_category()) {
            set_reason(connection_close_reason::protocol_error);
        } else {
            set_reason(connection_close_reason::transport_error);
        }
    }
    void note_exception(const std::exception_ptr& failure) noexcept {
        if (failure == nullptr) {
            return;
        }
        try {
            std::rethrow_exception(failure);
        } catch (const inbound_transport_error& error) {
            note_error(error.code());
        } catch (...) {
            set_reason(connection_close_reason::handler_error);
        }
    }
    [[nodiscard]] std::uint32_t interface_index() const noexcept {
        return interface_index_;
    }
    [[nodiscard]] connection_transport transport() const noexcept {
        return transport_;
    }
    void bind_transport(connection_transport transport_value) noexcept {
        transport_ = transport_value;
        if (aborted_ && transport_.valid()) {
            transport_.close();
        }
    }
    void abort() noexcept {
        set_reason(connection_close_reason::aborted);
        aborted_ = true;
        if (transport_.valid()) {
            transport_.close();
        }
    }
    [[nodiscard]] bool aborted() const noexcept {
        return aborted_;
    }

    void bind_write_progress(connection_scanner::entry* entry_value) noexcept {
        if (write_progress_ != nullptr && write_progress_ != entry_value) {
            write_progress_->record_ = nullptr;
        }
        write_progress_ = entry_value;
    }
    void release_write_progress(connection_scanner::entry* entry_value) noexcept {
        if (write_progress_ == entry_value) {
            write_progress_ = nullptr;
        }
    }

private:
    friend class connection_registry;

    void detach_write_progress() noexcept {
        if (write_progress_ != nullptr) {
            write_progress_->record_ = nullptr;
            write_progress_ = nullptr;
        }
    }

    void retire(connection_transport failed_transport = {}) noexcept {
        auto* const registry = std::exchange(registry_, nullptr);
        (void)registry->by_id_.erase(event_.connection_id());
        const auto closed = closed_;
        const auto event = event_;
        const auto info = info_;
        const auto state = std::move(state_);
        if (failed_transport.valid()) {
            failed_transport.close();
        }
        if (closed) {
            closed(event, state, info);
        }
    }

    static void add_bytes(std::uint64_t& value, std::size_t bytes) noexcept {
        value = saturating_add(value, static_cast<std::uint64_t>(bytes));
    }

    void format_local() noexcept {
        local_text_size_ = static_cast<std::uint8_t>(event_.local().address().format_to(local_text_).size());
    }

    // Declared first: released last, after the socket closes and the close
    // callback completes.
    std::optional<connection_slot> slot_{};
    std::optional<asio::ip::tcp::socket> tcp_socket_{};
    connection_lifecycle* owner_{nullptr};
    connection_registry* registry_{nullptr};
    const void* listener_{nullptr};
    connection_event event_;
    connection_close_callback_ref closed_{};
    std::shared_ptr<void> state_{};
    connection_close_info info_{};
    std::optional<ip_address> nearest_hop_{};
    bool hop_restricted_{false};
    connection_transport transport_{};
    connection_scanner::entry* write_progress_{nullptr};
    bool aborted_{false};
    std::uint32_t interface_index_{0};
    std::array<char, ip_address::max_text_size> local_text_{};
    std::uint8_t local_text_size_{0};
    std::optional<inbound_buffer_account> inbound_buffers_{};
    connection_scanner::entry scanner_entry_{};
};

// Lightweight movable lease over an address-stable `connection_control_record`.
// Moving the lease never relocates the registered record, bound transport,
// scanner link, or connection inbound buffer account.
class connection_lifecycle final {
public:
    connection_lifecycle(
        connection_registry& registry,
        const void* listener,
        connection_event event,
        connection_open_callback_ref opened,
        connection_close_callback_ref closed,
        std::uint32_t interface_index = 0,
        connection_transport transport = {},
        inbound_buffer_budget* inbound_budget = nullptr,
        std::size_t max_inbound_bytes = 0) :
        record_(std::make_unique<connection_control_record>(this, registry, listener, std::move(event), opened, closed, interface_index, transport, inbound_budget, max_inbound_bytes)) {}

    connection_lifecycle(const connection_lifecycle&) = delete;
    connection_lifecycle& operator=(const connection_lifecycle&) = delete;
    connection_lifecycle& operator=(connection_lifecycle&&) = delete;

    connection_lifecycle(connection_lifecycle&& other) noexcept :
        record_(std::move(other.record_)) {
        if (record_ != nullptr) {
            record_->set_owner(this);
        }
    }

    ~connection_lifecycle() = default;

    [[nodiscard]] connection_control_record* control_record() const noexcept {
        return record_.get();
    }
    [[nodiscard]] connection_scanner::entry& scanner_entry() noexcept {
        return record_->scanner_entry();
    }
    [[nodiscard]] inbound_buffer_account* inbound_buffers() noexcept {
        return record_->inbound_buffers();
    }
    [[nodiscard]] connection_transport transport() const noexcept {
        return record_->transport();
    }

    [[nodiscard]] std::uint64_t connection_id() const noexcept {
        return record_->connection_id();
    }
    [[nodiscard]] const std::shared_ptr<void>& state() const noexcept {
        return record_->state();
    }
    [[nodiscard]] std::string_view local_address() const noexcept {
        return record_->local_address();
    }
    [[nodiscard]] ip_endpoint local() const noexcept {
        return record_->local();
    }
    [[nodiscard]] connection_endpoints endpoint_snapshot() const noexcept {
        return record_->endpoint_snapshot();
    }
    void restrict_forwarding_trust(std::optional<ip_address> nearest_hop) noexcept {
        record_->restrict_forwarding_trust(nearest_hop);
    }
    [[nodiscard]] bool forwarding_trust_restricted() const noexcept {
        return record_->forwarding_trust_restricted();
    }
    [[nodiscard]] const std::optional<ip_address>& nearest_hop() const noexcept {
        return record_->nearest_hop();
    }
    void set_reason(connection_close_reason reason) noexcept {
        record_->set_reason(reason);
    }
    void note_read(std::size_t bytes) noexcept {
        record_->note_read(bytes);
    }
    void note_write(std::size_t bytes) noexcept {
        record_->note_write(bytes);
    }
    void note_transport_write(std::size_t bytes, const std::error_code& error) noexcept {
        record_->note_transport_write(bytes, error);
    }
    void note_request() noexcept {
        record_->note_request();
    }
    void note_error(const std::error_code& error) noexcept {
        record_->note_error(error);
    }
    void note_exception(const std::exception_ptr& failure) noexcept {
        record_->note_exception(failure);
    }
    [[nodiscard]] std::uint32_t interface_index() const noexcept {
        return record_->interface_index();
    }
    void bind_transport(connection_transport transport_value) noexcept {
        record_->bind_transport(transport_value);
    }
    void abort() noexcept {
        record_->abort();
    }
    [[nodiscard]] bool aborted() const noexcept {
        return record_->aborted();
    }

private:
    std::unique_ptr<connection_control_record> record_;
};

inline connection_registry::~connection_registry() noexcept {
    by_id_.for_each([](connection_control_record& record) noexcept {
        record.registry_ = nullptr;
    });
}

inline bool connection_registry::close_connection(std::uint64_t id) noexcept {
    if (id == 0) {
        return false;
    }
    if (auto* found = by_id_.find(id)) {
        found->abort();
        return true;
    }
    return false;
}

inline void connection_registry::close_listener(const void* listener) noexcept {
    by_id_.for_each([listener](connection_control_record& record) noexcept {
        if (record.listener_ == listener) {
            record.abort();
        }
    });
}

// The peer address a connection's services name, shared by TCP and QUIC
// sessions: dotted IPv4, also for an IPv4-mapped IPv6 peer, otherwise the
// RFC 5952 IPv6 text.
inline void assign_peer_address(std::string& output, const asio::ip::address& address) {
    std::array<char, ip_address::max_text_size> buffer;
    output.assign(to_ip_address(address).normalized_ipv4().format_to(buffer));
}

}  // namespace ruvia::detail
