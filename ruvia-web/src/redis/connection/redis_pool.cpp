#include "redis/connection/redis_pool.h"

#include <array>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <asio/io_context.hpp>
#include <asio/ssl/context.hpp>

#include "redis/command/redis_codec.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/detail/worker_io_timer.h"
#include "ruvia/pool_lease.h"
#include "ruvia/stop_token.h"
#include "ruvia/worker_signal.h"

namespace ruvia::detail {
namespace {

[[nodiscard]] std::string_view command_wire_view(const redis_request_wire& wire) noexcept {
    if (const auto* owned = std::get_if<std::string>(&wire)) {
        return *owned;
    }
    return std::get<borrowed_text>(wire).view();
}

struct yield_worker_turn final {
    const worker_ref& worker_;

    [[nodiscard]] bool await_ready() const noexcept {
        return false;
    }
    void operator&() const = delete;
    void await_suspend(std::coroutine_handle<> continuation) const noexcept {
        worker_.defer_resume(continuation);
    }
    void await_resume() const noexcept {}
};

}  // namespace

struct redis_pool::shared_slot_group final {
    explicit shared_slot_group(const worker_ref& worker) :
        state_changed_(worker),
        writer_idle_(worker) {}

    [[nodiscard]] bool stalled() const noexcept {
        return pending_ != 0 && records_[head_] == nullptr;
    }
    [[nodiscard]] bool joinable() const noexcept {
        return lease_ && !connecting_ && !closing_ && !stalled() && pending_ < redis_pool::pipeline_depth;
    }

    std::array<shared_member*, redis_pool::pipeline_depth> records_{};
    std::size_t head_{0};
    std::size_t pending_{0};
    std::size_t sent_{0};
    std::size_t live_members_{0};
    worker_signal state_changed_;
    worker_signal writer_idle_;
    std::optional<pool_lease> lease_;
    bool connecting_{false};
    bool writing_{false};
    bool write_scheduled_{false};
    bool closing_{false};
};

redis_pool::shared_member::shared_member(redis_pool& pool, redis_request_wire wire, redis_reply_target target, operation_deadline& operation_timeout_value, stop_token stop_token_value) :
    request(pool.admission_, std::move(stop_token_value)),
    pool_(pool),
    wire_(std::move(wire)),
    operation_timeout_(operation_timeout_value),
    target_(target) {}

redis_pool::shared_member::~shared_member() {
    retire();
    if (phase_ == shared_phase::in_flight) {
        pool_.abandon_shared_member(*this, client_abort_reason::cancelled);
    }
}

void redis_pool::shared_member::join() noexcept {
    try {
        pool_.join_shared_slot(*this, std::nullopt);
    } catch (...) {
        failure_ = std::current_exception();
        phase_ = shared_phase::settled;
        settle(shared_event::failed);
    }
}

void redis_pool::shared_member::cancel_active() noexcept {
    if (phase_ == shared_phase::in_flight && event_ == shared_event::none) {
        pool_.abandon_shared_member(*this, client_abort_reason::cancelled);
        settle(shared_event::cancelled);
    }
}

bool redis_pool::shared_member::interrupt_if_needed() noexcept {
    if (stopped()) {
        cancel_active();
        return true;
    }
    if (operation_timeout_.expired()) {
        pool_.abandon_shared_member(*this, client_abort_reason::timeout);
        settle(shared_event::command_timed_out);
        return true;
    }
    return false;
}

void redis_pool::shared_member::arm_command_timer() {
    timer_.cancel();
    operation_timeout_ = operation_timeout_.constrained_by(pool_.command_timeout_);
    if (const auto deadline_point = operation_timeout_.deadline()) {
        if (*deadline_point <= std::chrono::steady_clock::now()) {
            pool_.abandon_shared_member(*this, client_abort_reason::timeout);
            settle(shared_event::command_timed_out);
            return;
        }
        (void)schedule_io_timer(timer_, pool_.slots_.worker(), *deadline_point, [this](worker_timer_status status) noexcept {
            if (status == worker_timer_status::expired && phase_ == shared_phase::in_flight && event_ == shared_event::none) {
                pool_.abandon_shared_member(*this, client_abort_reason::timeout);
                settle(shared_event::command_timed_out);
            }
        });
    }
}

redis_pool::redis_pool(asio::io_context& io_context, const redis_config_storage& config, asio::ssl::context& tls_context, std::optional<timeout_duration> command_timeout, std::size_t pool_size, worker_ref worker_value, bool allow_sharing) :
    config_(config),
    command_timeout_(command_timeout),
    allow_sharing_(allow_sharing),
    slots_(*this, pool_size, std::move(worker_value)),
    admission_(slots_, allow_sharing),
    io_tasks_(slots_.worker()) {
    connections_.reserve(pool_size);
    if (allow_sharing_) {
        shared_groups_.reserve(pool_size);
    }
    for (std::size_t i = 0; i < pool_size; ++i) {
        connections_.push_back(std::make_unique<redis_connection>(io_context, tls_context, slots_.worker(), config_, wire_counters_));
        if (allow_sharing_) {
            shared_groups_.push_back(std::make_unique<shared_slot_group>(slots_.worker()));
        }
    }
}

redis_pool::~redis_pool() {
    close_now();
}

task<void> redis_pool::connect(operation_options options) {
    return connect_slots_concurrently(
        slots_,
        connections_.size(),
        operation_deadline(options.timeout_),
        std::move(options.stop_token_),
        [this](std::size_t slot, const operation_deadline& connect_deadline) {
        return connections_[slot]->connect(connect_deadline, command_timeout_);
    },
        [this]() noexcept {
        disconnect_all();
    },
        []() {
        throw redis_error(backend_error_code::timeout, "redis connect timed out");
    });
}

void redis_pool::disconnect_all() noexcept {
    for (std::size_t slot = 0; slot < connections_.size(); ++slot) {
        connections_[slot]->close();
        slots_.reset_abort(slot);
    }
}

void redis_pool::retain_dns_during_shutdown() noexcept {
    for (const auto& connection : connections_) {
        connection->retain_dns_during_shutdown();
    }
}

void redis_pool::close_now() noexcept {
    if (!slots_.close()) {
        return;
    }
    io_tasks_.request_stop();
    for (std::size_t slot = 0; slot < connections_.size(); ++slot) {
        connections_[slot]->abort(client_abort_reason::closing);
        if (allow_sharing_) {
            admission_.load_.remove(slot);
            auto& group = *shared_groups_[slot];
            if (group.lease_) {
                group.closing_ = true;
                for (std::size_t offset = 0; offset < group.pending_; ++offset) {
                    const auto idx = (group.head_ + offset) % pipeline_depth;
                    if (auto* member = std::exchange(group.records_[idx], nullptr)) {
                        member->timer_.cancel();
                        member->phase_ = shared_phase::settled;
                        member->settle(shared_event::closing);
                    }
                }
                group.live_members_ = 0;
                group.state_changed_.notify();
            }
        }
    }
}

task<void> redis_pool::join() {
    if (joined_) {
        co_return;
    }
    joined_ = true;
    co_await io_tasks_.join();
}

void redis_pool::slot_policy::throw_acquire_timeout(const redis_pool&) {
    throw redis_error(backend_error_code::timeout, "redis connection pool acquire timed out");
}

void redis_pool::slot_policy::throw_aborted(const redis_pool&, pool_slot_abort_reason reason) {
    switch (reason) {
        case pool_slot_abort_reason::cancelled:
            throw redis_error(backend_error_code::cancelled, "redis operation cancelled");
        case pool_slot_abort_reason::closing:
            throw redis_error(backend_error_code::closing, "redis pool is closing");
        case pool_slot_abort_reason::none:
            break;
    }
    std::terminate();
}

void redis_pool::slot_policy::cancel_slot(redis_pool& pool, std::size_t slot) noexcept {
    pool.connections_[slot]->abort(client_abort_reason::cancelled);
}

void redis_pool::prepare_write_buffer(std::string& write_buffer, redis_owned_command& source) {
    const auto wire = source.view();
    if (wire.empty()) {
        throw std::invalid_argument("redis command must not be empty");
    }
    if (source.inline_size_ == 0) {
        write_buffer = std::move(source.wire_);
    } else {
        write_buffer.assign(wire.data(), wire.size());
    }
    source.inline_size_ = 0;
}

redis_request_wire redis_pool::wire_for_send(redis_owned_command& source) noexcept {
    if (source.inline_size_ == 0) {
        return std::move(source.wire_);
    }
    return borrowed_text(source.view());
}

redis_request_wire redis_pool::wire_for_send(std::vector<std::string>& source) {
    std::string out;
    append_resp_command(out, source);
    std::vector<std::string>{}.swap(source);
    return out;
}

redis_pool::exclusive_lease::exclusive_lease(redis_pool& pool, pool_lease grant, const stop_token& stop) :
    grant_(std::move(grant)),
    connection_(*pool.connections_[grant_.slot()]),
    cancellation_(pool.slots_, grant_.slot(), stop) {
    // Arming the cancellation guard can synchronously abort the slot.
    pool.slots_.throw_if_aborted(grant_.slot());
}

redis_pool::exclusive_lease::~exclusive_lease() {
    cancellation_.finish();
    if (connection_.connected() && !connection_.reusable_idle()) {
        connection_.close();
    }
}

// A grant or a buffered reply can complete before the worker dispatches
// cancellation or a timer. Neither path necessarily waits on the transport.
void redis_pool::check_operation(const operation_deadline& deadline, const stop_token& stop) const {
    slots_.require_active(stop.stop_requested());
    if (deadline.expired()) {
        throw redis_error(backend_error_code::timeout, "redis operation timed out");
    }
}

redis_pool::exclusive_lease redis_pool::accept_grant(pool_lease grant, const operation_deadline& deadline, const stop_token& stop) {
    check_operation(deadline, stop);
    return exclusive_lease(*this, std::move(grant), stop);
}

task<void> redis_pool::execute_exclusive_wire(redis_request_wire wire, redis_reply_target target, operation_deadline operation_timeout_value, std::optional<timeout_duration> reply_timeout, stop_token stop_token_value) {
    auto lease = accept_grant(co_await admission_.acquire(operation_timeout_value, config_.acquire_timeout_, stop_token_value), operation_timeout_value, stop_token_value);
    auto& connection = lease.connection_;
    std::exception_ptr sink_failure;
    try {
        if (!connection.reusable_idle()) {
            co_await connection.connect(operation_timeout_value, command_timeout_);
        }
        slots_.require_active(stop_token_value.stop_requested());

        auto& write_buffer = connection.write_buffer();
        if (auto* owned = std::get_if<std::string>(&wire)) {
            write_buffer = std::move(*owned);
        } else {
            write_buffer.assign(command_wire_view(wire));
        }
        wire.emplace<borrowed_text>();

        const auto deadline_value = operation_timeout_value.constrained_by(command_timeout_).constrained_by(reply_timeout);
        {
            const redis_connection::request_buffer_guard release(write_buffer, redis_request_content::ordinary);
            const auto written = co_await connection.start_transport_write(deadline_value);
            connection.finish_transport_write(written);
        }
        if (auto* sink = std::get_if<redis_direct_sink>(&target)) {
            if (!connection.try_read_buffered_reply_direct(sink, sink_failure)) {
                co_await connection.finish_direct_reply(deadline_value, sink_failure);
            }
        } else {
            auto& reply = std::get<std::reference_wrapper<redis_value>>(target).get();
            if (auto buffered = connection.try_read_buffered_reply()) {
                reply = std::move(*buffered);
            } else {
                reply = co_await connection.read_reply(deadline_value);
            }
        }
        check_operation(deadline_value, stop_token_value);
    } catch (...) {
        connection.close();
        throw;
    }
    if (sink_failure != nullptr) {
        std::rethrow_exception(sink_failure);
    }
}

void redis_pool::sync_shared_slot_load(std::size_t slot) noexcept {
    if (!allow_sharing_) {
        return;
    }
    const auto& group = *shared_groups_[slot];
    admission_.load_.update(slot, group.joinable(), group.pending_);
}

void redis_pool::join_shared_slot(shared_member& member, std::optional<pool_lease> lease) {
    const auto slot = member.slot_;
    auto& group = *shared_groups_[slot];
    const auto idx = (group.head_ + group.pending_) % pipeline_depth;
    group.records_[idx] = &member;
    ++group.pending_;
    ++group.live_members_;
    member.record_index_ = idx;
    member.phase_ = shared_phase::in_flight;

    if (lease) {
        group.lease_.emplace(std::move(*lease));
        group.closing_ = false;
        const bool already_connected = connections_[slot]->reusable_idle();
        group.connecting_ = !already_connected;
        group.write_scheduled_ = already_connected;
        try {
            io_tasks_.spawn(run_shared_slot(slot));
        } catch (...) {
            group.records_[idx] = nullptr;
            group.pending_ = 0;
            group.live_members_ = 0;
            group.connecting_ = false;
            group.write_scheduled_ = false;
            admission_.load_.remove(slot);
            member.phase_ = shared_phase::admitting;
            group.lease_.reset();
            throw;
        }
        sync_shared_slot_load(slot);
        if (already_connected && member.phase_ == shared_phase::in_flight && member.event_ == shared_event::none) {
            try {
                member.arm_command_timer();
            } catch (...) {
                abandon_shared_member(member, client_abort_reason::cancelled);
                throw;
            }
        }
        return;
    }

    sync_shared_slot_load(slot);
    try {
        member.arm_command_timer();
    } catch (...) {
        abandon_shared_member(member, client_abort_reason::cancelled);
        throw;
    }
    if (!group.closing_ && !group.writing_ && !group.write_scheduled_ && group.pending_ != group.sent_) {
        group.write_scheduled_ = true;
        try {
            io_tasks_.spawn(flush_shared_writes(slot, shared_write_start::scheduled));
        } catch (...) {
            group.write_scheduled_ = false;
            fail_shared_group(slot, std::current_exception());
        }
    }
}

void redis_pool::abandon_shared_member(shared_member& member, client_abort_reason abort_if_empty) noexcept {
    member.timer_.cancel();
    if (member.phase_ != shared_phase::in_flight) {
        return;
    }
    auto& group = *shared_groups_[member.slot_];
    if (group.records_[member.record_index_] == &member) {
        const auto offset = (member.record_index_ + pipeline_depth - group.head_) % pipeline_depth;
        const bool frees_capacity = offset >= group.sent_ && group.pending_ == pipeline_depth;
        if (offset < group.sent_) {
            // Only a command already handed to the transport leaves an orphan reply.
            group.records_[member.record_index_] = nullptr;
            if (offset == 0 && connections_[member.slot_]->reply_in_progress()) {
                connections_[member.slot_]->detach_direct_sink();
            }
        } else {
            --group.pending_;
            for (auto i = offset; i < group.pending_; ++i) {
                const auto index = (group.head_ + i) % pipeline_depth;
                auto* next = group.records_[(index + 1) % pipeline_depth];
                group.records_[index] = next;
                next->record_index_ = index;
            }
            group.records_[(group.head_ + group.pending_) % pipeline_depth] = nullptr;
        }
        if (group.live_members_ != 0 && --group.live_members_ == 0) {
            group.closing_ = true;
            connections_[member.slot_]->abort(abort_if_empty);
            group.state_changed_.notify();
        }
        sync_shared_slot_load(member.slot_);
        // Removing an unsent command can admit a waiter before any reply arrives.
        if (frees_capacity && group.joinable()) {
            admission_.dispatch();
        }
    }
    member.phase_ = shared_phase::settled;
}

void redis_pool::fail_shared_group(std::size_t slot, const std::exception_ptr& failure) noexcept {
    admission_.load_.remove(slot);
    auto& group = *shared_groups_[slot];
    group.closing_ = true;
    connections_[slot]->close();
    for (std::size_t offset = 0; offset < group.pending_; ++offset) {
        const auto idx = (group.head_ + offset) % pipeline_depth;
        if (auto* member = std::exchange(group.records_[idx], nullptr)) {
            member->timer_.cancel();
            member->phase_ = shared_phase::settled;
            member->failure_ = failure;
            member->settle(shared_event::failed);
        }
    }
    group.live_members_ = 0;
    group.state_changed_.notify();
}

task<void> redis_pool::flush_shared_writes(std::size_t slot, shared_write_start start) {
    auto& group = *shared_groups_[slot];
    if (start == shared_write_start::scheduled) {
        co_await yield_worker_turn{slots_.worker()};
        // An immediate flush can run before the scheduled writer's turn.
        // Only the scheduled writer may clear its reservation.
        group.write_scheduled_ = false;
    }
    if (!group.closing_ && !slots_.closing() && !group.writing_ && group.pending_ != group.sent_) {
        auto& connection = *connections_[slot];
        group.writing_ = true;
        try {
            do {
                auto& write_buffer = connection.write_buffer();
                const redis_connection::request_buffer_guard release(write_buffer, redis_request_content::ordinary);
                write_buffer.clear();
                // The reader can drain the previous wave before a scheduled
                // writer runs. No remaining input can belong to these commands.
                if (group.sent_ == 0) {
                    connection.require_idle();
                }
                // Keep each wire with its caller until the writer's turn. Stop
                // callbacks and timers can still be queued behind this writer.
                while (group.sent_ != group.pending_) {
                    auto& member = *group.records_[(group.head_ + group.sent_) % pipeline_depth];
                    if (member.interrupt_if_needed()) {
                        continue;
                    }
                    if (auto* owned = std::get_if<std::string>(&member.wire_); owned && write_buffer.empty()) {
                        write_buffer = std::move(*owned);
                    } else {
                        write_buffer.append(command_wire_view(member.wire_));
                    }
                    member.wire_.emplace<borrowed_text>();
                    ++group.sent_;
                }
                if (write_buffer.empty()) {
                    break;
                }
                group.state_changed_.notify();
                const auto written = co_await connection.start_transport_write(operation_deadline(command_timeout_));
                if (group.closing_ || slots_.closing()) {
                    break;
                }
                connection.finish_transport_write(written);
            } while (group.pending_ != group.sent_);
        } catch (...) {
            if (!group.closing_ && !slots_.closing()) {
                fail_shared_group(slot, std::current_exception());
            }
        }
        group.writing_ = false;
    }
    group.writer_idle_.notify();
    group.state_changed_.notify();
}

task<void> redis_pool::run_shared_slot(std::size_t slot) {
    auto& group = *shared_groups_[slot];
    auto& connection = *connections_[slot];
    try {
        if (group.connecting_ && !group.closing_ && !slots_.closing()) {
            // No other command can join until setup is complete. The
            // transport owns this deadline through DNS, TLS, AUTH and SELECT.
            co_await connection.connect(group.records_[group.head_]->operation_timeout_, command_timeout_);
            group.connecting_ = false;
            sync_shared_slot_load(slot);
            if (!group.closing_ && !slots_.closing()) {
                if (auto* const head_member = group.records_[group.head_]) {
                    head_member->arm_command_timer();
                }
                admission_.dispatch();
            }
        } else if (group.write_scheduled_) {
            co_await yield_worker_turn{slots_.worker()};
            group.write_scheduled_ = false;
            group.writer_idle_.notify();
        }

        if (!group.closing_ && !slots_.closing() && group.pending_ != group.sent_ && !group.writing_) {
            co_await flush_shared_writes(slot, shared_write_start::immediate);
        }

        while (!group.closing_ && !slots_.closing()) {
            if (group.pending_ == 0) {
                admission_.dispatch();
                if (group.pending_ == 0) {
                    break;
                }
            }
            if (group.sent_ == 0) {
                if (!group.writing_ && !group.write_scheduled_) {
                    co_await flush_shared_writes(slot, shared_write_start::immediate);
                    continue;
                }
                co_await group.state_changed_.wait();
                continue;
            }

            auto* const pending_head = group.records_[group.head_];
            auto* const sink = pending_head != nullptr ? std::get_if<redis_direct_sink>(&pending_head->target_) : nullptr;
            // Never borrow a member's result slot across a read. A cancelled
            // head leaves an orphan frame for this reader to drain.
            std::optional<redis_value> reply;
            std::exception_ptr sink_failure;
            if (pending_head == nullptr || sink != nullptr) {
                if (!connection.try_read_buffered_reply_direct(sink, sink_failure)) {
                    co_await connection.finish_direct_reply(operation_deadline(command_timeout_), sink_failure);
                }
            } else {
                reply = connection.try_read_buffered_reply();
                if (!reply) {
                    reply.emplace(co_await connection.read_reply(operation_deadline(command_timeout_)));
                }
            }
            if (group.closing_ || slots_.closing()) {
                break;
            }

            // Decoding can run caller code. A foreign stop or deadline may
            // already be visible while its worker callback is still queued.
            if (auto* head = group.records_[group.head_]; head && head->interrupt_if_needed() && group.closing_) {
                break;
            }
            auto* member = std::exchange(group.records_[group.head_], nullptr);
            group.head_ = (group.head_ + 1) % pipeline_depth;
            --group.pending_;
            --group.sent_;
            if (member != nullptr) {
                --group.live_members_;
                member->timer_.cancel();
                member->phase_ = shared_phase::settled;
                if (sink_failure != nullptr) {
                    member->failure_ = std::move(sink_failure);
                    member->settle(shared_event::failed);
                } else {
                    if (reply) {
                        std::get<std::reference_wrapper<redis_value>>(member->target_).get() = std::move(*reply);
                    }
                    member->settle(shared_event::completed);
                }
                // Cancelled followers can outlast the last live reply. There
                // is no caller left to bound a drain or cancel a stuck writer.
                if (group.live_members_ == 0 && group.pending_ != 0) {
                    group.closing_ = true;
                    connection.abort(client_abort_reason::cancelled);
                    break;
                }
            }
            sync_shared_slot_load(slot);
            admission_.dispatch();
        }
    } catch (...) {
        if (!group.closing_ && !slots_.closing()) {
            fail_shared_group(slot, std::current_exception());
        }
    }

    // Stop admitting followers, but pin the slot until the writer has
    // released every transport borrow and the connection is clean.
    const auto lease = std::move(*group.lease_);
    group.lease_.reset();
    admission_.load_.remove(slot);
    while (group.writing_ || group.write_scheduled_) {
        co_await group.writer_idle_.wait();
    }

    if (group.closing_ || slots_.closing() || group.pending_ != 0 || !connection.reusable_idle()) {
        connection.close();
    }
    group.records_.fill(nullptr);
    group.head_ = 0;
    group.pending_ = 0;
    group.sent_ = 0;
    group.live_members_ = 0;
    group.connecting_ = false;
    group.closing_ = false;
}

task<void> redis_pool::execute_shared_wire(redis_request_wire wire, redis_reply_target target, operation_deadline& operation_timeout_value, stop_token stop_token_value, retained_io_token retained_io) {
    shared_member member(*this, std::move(wire), target, operation_timeout_value, std::move(stop_token_value));
    if (auto lease = co_await member.admit(operation_timeout_value.constrained_by(config_.acquire_timeout_), retained_io)) {
        // A queued grant may have outlived the operation. Return it before
        // starting a writer or arming a timer that would abort an idle slot.
        if (operation_timeout_value.expired()) {
            throw redis_error(backend_error_code::timeout, "redis operation timed out");
        }
        join_shared_slot(member, std::move(lease));
        admission_.dispatch();
    }
    switch (co_await shared_member::wait{member}) {
        case shared_event::completed:
            co_return;
        case shared_event::failed:
            std::rethrow_exception(member.failure_);
        case shared_event::command_timed_out:
            throw redis_error(backend_error_code::timeout, "redis command timed out");
        case shared_event::cancelled:
            throw redis_error(backend_error_code::cancelled, "redis operation cancelled");
        case shared_event::closing:
            throw redis_error(backend_error_code::closing, "redis pool is closing");
        case shared_event::none:
            std::terminate();
    }
}

task<void> redis_pool::execute_direct(redis_owned_command command, redis_direct_sink& sink, operation_options options, request_io_metrics* io_metrics) {
    scoped_request_io_timer timer(io_metrics, "redis");
    operation_deadline deadline(options.timeout_);
    co_await execute_wire(wire_for_send(command), sink, deadline, std::move(options.stop_token_));
}

task<redis_value> redis_pool::execute(redis_owned_command command, operation_options options, std::optional<timeout_duration> reply_timeout, request_io_metrics* io_metrics) {
    return execute_decoded<redis_value>(std::move(command), std::identity{}, std::move(options), reply_timeout, io_metrics);
}

task<redis_value> redis_pool::execute(std::vector<std::string> args, operation_options options, std::optional<timeout_duration> reply_timeout, request_io_metrics* io_metrics) {
    return execute_decoded<redis_value>(std::move(args), std::identity{}, std::move(options), reply_timeout, io_metrics);
}

task<void> redis_pool::execute_wire(redis_request_wire wire, redis_reply_target target, operation_deadline& deadline, stop_token stop, std::optional<timeout_duration> reply_timeout, retained_io_token retained_io) {
    if (command_wire_view(wire).empty()) {
        throw std::invalid_argument("redis command must not be empty");
    }
    if (allow_sharing_ && !reply_timeout.has_value()) {
        return execute_shared_wire(std::move(wire), target, deadline, std::move(stop), retained_io);
    }
    // A cold task can outlive the last source of its cancellation token.
    // Finite blocking commands already carry their own reply budget.
    if (!reply_timeout && !deadline.deadline() && !stop.stoppable()) {
        throw std::invalid_argument("blocking redis command requires a stop_token or finite operation timeout");
    }
    return execute_exclusive_wire(std::move(wire), target, deadline, reply_timeout, std::move(stop));
}

task<std::vector<redis_value>> redis_pool::execute_pipeline(redis_batch_wire commands, operation_options options, request_io_metrics* io_metrics, redis_batch_mode mode) {
    if (commands.has_barrier()) {
        require_bounded_redis_wait(options, {}, "redis barrier pipeline requires a stop_token or finite operation timeout");
    }
    const auto count = commands.size();
    const operation_deadline operation_timeout_value(options.timeout_);
    if (mode == redis_batch_mode::pipeline && count == 0) {
        slots_.require_active(options.stop_token_.stop_requested());
        if (operation_timeout_value.expired()) {
            throw redis_error(backend_error_code::timeout, "redis pipeline timed out");
        }
        co_return std::vector<redis_value>{};
    }

    scoped_request_io_timer timer(io_metrics, "redis");
    auto lease = accept_grant(co_await admission_.acquire(operation_timeout_value, config_.acquire_timeout_, options.stop_token_), operation_timeout_value, options.stop_token_);
    const auto slot = lease.grant_.slot();
    auto& connection = lease.connection_;
    transaction_reply reply{};
    try {
        if (!connection.reusable_idle()) {
            co_await connection.connect(operation_timeout_value, command_timeout_);
        }
        slots_.require_active(options.stop_token_.stop_requested());

        const auto deadline_value = operation_timeout_value.constrained_by(command_timeout_);
        if (mode == redis_batch_mode::pipeline) {
            std::vector<redis_value> result;
            result.reserve(count);
            commands.drain_to(connection.write_buffer());
            co_await connection.write_request(deadline_value);
            while (result.size() < count) {
                if (auto buffered = connection.try_read_buffered_reply()) {
                    result.emplace_back(std::move(*buffered));
                } else {
                    result.emplace_back(co_await connection.read_reply(deadline_value));
                }
                check_operation(deadline_value, options.stop_token_);
            }
            co_return result;
        }
        reply = co_await execute_transaction(slot, commands, deadline_value, options.stop_token_);
        if (reply.value_.is_null()) {
            throw redis_error(backend_error_code::protocol_error, "unexpected redis transaction conflict without WATCH");
        }
    } catch (...) {
        connection.close();
        throw;
    }
    reply.throw_if_error(count);
    co_return std::move(reply.value_).take_array();
}

}  // namespace ruvia::detail
