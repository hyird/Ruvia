#pragma once

#include <cstddef>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include <asio/cancellation_signal.hpp>

#include "ruvia/duplex_byte_transport.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_interrupt.h"
#include "ruvia/operation_options.h"
#include "ruvia/operation_scope.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"

// Shared single-reader / single-writer full-duplex operation lane controller
// for server connections, HTTP tunnels, capsule adapters, WebSockets, and
// streaming response writers.
namespace ruvia::detail {

class duplex_byte_lane final {
public:
    using abort_callback_type = void (*)(void*) noexcept;

    explicit duplex_byte_lane(const worker_ref& worker_value RUVIA_LIFETIMEBOUND) :
        worker_(worker_value),
        operations_(worker_value) {}
    duplex_byte_lane(worker_ref&&) = delete;
    duplex_byte_lane(const worker_ref&&) = delete;
    duplex_byte_lane(const duplex_byte_lane&) = delete;
    duplex_byte_lane& operator=(const duplex_byte_lane&) = delete;
    duplex_byte_lane(duplex_byte_lane&&) = delete;
    duplex_byte_lane& operator=(duplex_byte_lane&&) = delete;

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND {
        return worker_;
    }
    const worker_ref& worker() const&& = delete;

    void require_current_worker() const noexcept {
        if (!worker_.is_current()) {
            std::terminate();
        }
    }

    [[nodiscard]] bool active() const noexcept {
        return operations_.active();
    }

    void require_active(const char* expired_message) const {
        require_current_worker();
        if (!operations_.active()) {
            throw std::logic_error(expired_message);
        }
    }

    [[nodiscard]] operation_scope& scope() & noexcept RUVIA_LIFETIMEBOUND {
        return operations_;
    }
    operation_scope& scope() && = delete;

    template <typename value_type>
    [[nodiscard]] task<value_type> attach(task<value_type> operation) & RUVIA_LIFETIMEBOUND {
        return operations_.attach(std::move(operation));
    }
    template <typename value_type>
    task<value_type> attach(task<value_type>) && = delete;

    [[nodiscard]] bool read_active() const noexcept {
        return read_active_;
    }
    [[nodiscard]] bool write_active() const noexcept {
        return write_active_;
    }
    [[nodiscard]] bool any_active() const noexcept {
        return read_active_ || write_active_;
    }

    [[nodiscard]] operation_lane_lease claim_read(const char* in_progress_message) & RUVIA_LIFETIMEBOUND {
        return acquire_operation_lane(read_active_, in_progress_message);
    }
    [[nodiscard]] operation_lane_lease try_claim_read() & noexcept RUVIA_LIFETIMEBOUND {
        return operation_lane_lease(read_active_);
    }
    [[nodiscard]] operation_lane_lease claim_write(const char* in_progress_message) & RUVIA_LIFETIMEBOUND {
        return acquire_operation_lane(write_active_, in_progress_message);
    }

    [[nodiscard]] bool receive_ended() const noexcept {
        return receive_ended_;
    }
    void mark_receive_ended() noexcept {
        receive_ended_ = true;
    }

    [[nodiscard]] bool send_ended() const noexcept {
        return send_ended_;
    }
    void mark_send_ended() noexcept {
        send_ended_ = true;
    }
    void require_send_open(const char* ended_message) const {
        if (send_ended_) {
            throw std::logic_error(ended_message);
        }
    }

    [[nodiscard]] bool aborted() const noexcept {
        return aborted_;
    }
    void mark_aborted() noexcept {
        aborted_ = true;
    }

    [[nodiscard]] asio::cancellation_slot read_cancellation_slot() noexcept {
        return read_cancellation_.slot();
    }
    void cancel_pending_read() noexcept {
        read_cancellation_.emit(asio::cancellation_type::terminal);
    }
    [[nodiscard]] operation_interrupt_source& interrupts() & noexcept RUVIA_LIFETIMEBOUND {
        return interrupts_;
    }

    // Read timeouts and stop tokens emit only on the read cancellation slot,
    // preserving unread buffered bytes and leaving the session reusable.
    [[nodiscard]] operation_interrupt arm_read_interrupt(const operation_options& options, const char* operation_name RUVIA_LIFETIMEBOUND) & RUVIA_LIFETIMEBOUND {
        return operation_interrupt(interrupts_, worker_, options, &read_cancellation_, &wake_read_thunk, operation_name);
    }

    // Output timeouts and stop tokens invoke `abort_target`, since partial
    // wire output cannot be withdrawn.
    [[nodiscard]] operation_interrupt arm_write_interrupt(const operation_options& options, void* target RUVIA_LIFETIMEBOUND, abort_callback_type abort_target, const char* operation_name RUVIA_LIFETIMEBOUND) & RUVIA_LIFETIMEBOUND {
        return operation_interrupt(interrupts_, worker_, options, target, abort_target, operation_name);
    }

    [[nodiscard]] static duplex_read_check make_read_check(operation_interrupt& interrupt RUVIA_LIFETIMEBOUND) noexcept {
        return duplex_read_check{&interrupt, &throw_if_interrupted_thunk};
    }

    void abort_if_active(void* target, abort_callback_type abort_target) noexcept {
        require_current_worker();
        if (operations_.active()) {
            abort_target(target);
        }
    }

    [[nodiscard]] operation_scope::join_operation close_and_join(void* target, abort_callback_type abort_target) & noexcept RUVIA_LIFETIMEBOUND {
        if (any_active()) {
            abort_target(target);
        }
        return operations_.close_and_join();
    }

private:
    static void wake_read_thunk(void* raw) noexcept {
        static_cast<asio::cancellation_signal*>(raw)->emit(asio::cancellation_type::terminal);
    }
    static void throw_if_interrupted_thunk(void* raw) {
        static_cast<operation_interrupt*>(raw)->throw_if_interrupted();
    }

    const worker_ref& worker_;
    bool read_active_{false};
    bool write_active_{false};
    bool receive_ended_{false};
    bool send_ended_{false};
    bool aborted_{false};
    asio::cancellation_signal read_cancellation_;
    operation_interrupt_source interrupts_;
    operation_scope operations_;
};

template <typename start_type>
[[nodiscard]] auto run_interrupted_write_lane(
    bool& write_active,
    const char* lane_in_progress_message,
    operation_interrupt_source& interrupts,
    const worker_ref& worker_value,
    operation_options options,
    void* abort_target,
    operation_interrupt::interrupt_type abort_callback,
    const char* operation_name,
    start_type start) -> decltype(start()) {
    auto lease = acquire_operation_lane(write_active, lane_in_progress_message);
    operation_interrupt interrupt(interrupts, worker_value, options, abort_target, abort_callback, operation_name);
    try {
        if constexpr (std::is_void_v<typename decltype(start())::value_type>) {
            co_await start();
            interrupt.throw_if_interrupted();
        } else {
            auto result = co_await start();
            interrupt.throw_if_interrupted();
            co_return result;
        }
    } catch (...) {
        interrupt.throw_if_interrupted();
        throw;
    }
}

}  // namespace ruvia::detail
