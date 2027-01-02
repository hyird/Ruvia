#pragma once

#include <cstddef>
#include <stdexcept>
#include <system_error>
#include <utility>

#include <asio/cancellation_signal.hpp>

#include "ruvia/capability_scope.h"
#include "ruvia/function_ref.h"
#include "ruvia/lane_lease.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_abort.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "transport/duplex_byte_transport.h"
#include "transport/tcp/transport_stream_end.h"

// Shared single-reader / single-writer full-duplex operation lane controller
// for server connections, HTTP tunnels, capsule adapters, and WebSockets.
namespace ruvia::detail {

class duplex_byte_lane final {
public:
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

    [[nodiscard]] capability_scope& scope() & noexcept RUVIA_LIFETIMEBOUND {
        return operations_;
    }
    capability_scope& scope() && = delete;
    [[nodiscard]] const capability_scope& scope() const& noexcept RUVIA_LIFETIMEBOUND {
        return operations_;
    }
    const capability_scope& scope() const&& = delete;

    template <typename value_type>
    [[nodiscard]] task<value_type> attach(task<value_type>&& operation) & RUVIA_LIFETIMEBOUND {
        return operations_.attach(std::move(operation));
    }
    template <typename value_type>
    task<value_type> attach(task<value_type>&&) && = delete;

    [[nodiscard]] bool read_active() const noexcept {
        return read_active_;
    }
    [[nodiscard]] bool write_active() const noexcept {
        return write_active_;
    }
    [[nodiscard]] bool any_active() const noexcept {
        return read_active_ || write_active_;
    }

    [[nodiscard]] lane_lease claim_read(const char* in_progress_message) & RUVIA_LIFETIMEBOUND {
        return acquire_lane(read_active_, in_progress_message);
    }
    [[nodiscard]] lane_lease try_claim_read() & noexcept RUVIA_LIFETIMEBOUND {
        return lane_lease(read_active_);
    }
    [[nodiscard]] lane_lease claim_write(const char* in_progress_message) & RUVIA_LIFETIMEBOUND {
        return acquire_lane(write_active_, in_progress_message);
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
    [[nodiscard]] bool mark_aborted() noexcept {
        return !std::exchange(aborted_, true);
    }

    [[nodiscard]] asio::cancellation_slot read_cancellation_slot() noexcept {
        return read_cancellation_.slot();
    }
    void cancel_pending_read() noexcept {
        read_cancellation_.emit(asio::cancellation_type::terminal);
    }

    // Read timeouts and stop tokens emit only on the read cancellation slot,
    // preserving unread buffered bytes and leaving the session reusable.
    [[nodiscard]] operation_abort_guard arm_read_interrupt(const operation_options& options, const char* operation_name RUVIA_LIFETIMEBOUND) & RUVIA_LIFETIMEBOUND {
        require_live(operation_name);
        return operation_abort_guard(worker_, options, function_ref<void() noexcept>::from_member<&duplex_byte_lane::cancel_pending_read>(*this), operation_name);
    }

    // Output timeouts and stop tokens invoke `abort_target`, since partial
    // wire output cannot be withdrawn.
    [[nodiscard]] operation_abort_guard arm_write_interrupt(const operation_options& options, function_ref<void() noexcept> abort_target, const char* operation_name RUVIA_LIFETIMEBOUND) & RUVIA_LIFETIMEBOUND {
        require_live(operation_name);
        return operation_abort_guard(worker_, options, abort_target, operation_name);
    }

    [[nodiscard]] static duplex_read_check make_read_check(operation_abort_guard& interrupt RUVIA_LIFETIMEBOUND) noexcept {
        return duplex_read_check{&interrupt, &throw_if_interrupted_thunk};
    }

    void abort_if_active(function_ref<void() noexcept> abort_target) noexcept {
        require_current_worker();
        if (operations_.active()) {
            abort_target();
        }
    }

    [[nodiscard]] capability_scope::join_operation close_and_join(function_ref<void() noexcept> abort_target) & noexcept RUVIA_LIFETIMEBOUND {
        if (any_active()) {
            abort_target();
        }
        return operations_.close_and_join();
    }

private:
    // Buffered reads and empty writes need not touch the closed socket.
    void require_live(const char* operation_name) const {
        if (aborted_) {
            throw inbound_transport_error(std::make_error_code(std::errc::operation_canceled), operation_name);
        }
    }

    static void throw_if_interrupted_thunk(void* raw) {
        static_cast<operation_abort_guard*>(raw)->throw_if_interrupted();
    }

    const worker_ref& worker_;
    bool read_active_{false};
    bool write_active_{false};
    bool receive_ended_{false};
    bool send_ended_{false};
    bool aborted_{false};
    asio::cancellation_signal read_cancellation_;
    capability_scope operations_;
};

}  // namespace ruvia::detail
