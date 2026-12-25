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
#include "ruvia/http_io_buffer.h"
#include "ruvia/stop_token.h"
#include "ruvia/worker_signal.h"

namespace ruvia::detail {
namespace {

[[nodiscard]] const worker_ref& require_redis_worker(const worker_ref& worker_value) {
    if (!worker_value.valid()) {
        throw std::invalid_argument("redis pool requires a valid worker");
    }
    return worker_value;
}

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
        return active_ && !connecting_ && !closing_ && !stalled() && pending_ < redis_pool::pipeline_depth;
    }
    [[nodiscard]] std::size_t room() const noexcept {
        return redis_pool::pipeline_depth - pending_;
    }

    std::array<shared_member*, redis_pool::pipeline_depth> records_{};
    std::size_t head_{0};
    std::size_t pending_{0};
    std::size_t staged_count_{0};
    std::size_t sent_{0};
    std::size_t live_members_{0};
    std::string staging_buffer_{};
    std::exception_ptr failure_{};
    worker_signal state_changed_;
    worker_signal writer_idle_;
    bool active_{false};
    bool connecting_{false};
    bool writing_{false};
    bool write_scheduled_{false};
    bool closing_{false};
};

redis_pool::shared_member::shared_member(redis_pool& pool, redis_request_wire wire, redis_reply_target target, const operation_deadline& operation_timeout_value, const stop_token& stop_token_value) :
    pool_(pool),
    wire_(std::move(wire)),
    operation_timeout_(operation_timeout_value),
    stop_token_(stop_token_value),
    target_(target) {
    if (!pool_.slots_.worker().is_current()) {
        throw std::logic_error("worker cancellation operation id must be allocated on its bound worker");
    }
    if (stop_token_.stoppable()) {
        cancellation_ticket_ = pool_.shared_cancellations_.insert(this);
        try {
            cancellation_.bind(pool_.shared_cancellation_target_, cancellation_id_, cancellation_ticket_);
            cancellation_.arm(stop_token_);
        } catch (...) {
            cancellation_.reset();
            if (cancellation_ticket_ != 0) {
                (void)pool_.shared_cancellations_.erase(std::exchange(cancellation_ticket_, 0));
            }
            throw;
        }
    }
}

redis_pool::shared_member::~shared_member() {
    cancellation_.reset();
    if (cancellation_ticket_ != 0) {
        (void)pool_.shared_cancellations_.erase(std::exchange(cancellation_ticket_, 0));
    }
    timer_.cancel();
    pool_.retire_shared_member(*this);
}

void redis_pool::shared_member::arm_command_timer() {
    timer_.cancel();
    if (const auto deadline_point = operation_timeout_.constrained_by(pool_.command_timeout_).deadline()) {
        if (*deadline_point <= std::chrono::steady_clock::now()) {
            pool_.abandon_shared_member(*this, client_abort_reason::timeout);
            pool_.settle_shared_member(*this, shared_event::command_timed_out);
            return;
        }
        (void)schedule_io_timer(timer_, pool_.slots_.worker(), *deadline_point, [this](worker_timer_status status) noexcept {
            if (status == worker_timer_status::expired && phase_ == shared_phase::in_flight && event_ == shared_event::none) {
                pool_.abandon_shared_member(*this, client_abort_reason::timeout);
                pool_.settle_shared_member(*this, shared_event::command_timed_out);
            }
        });
    }
}

// Releasing a slot can hand it directly to a parked shared command. The
// cancellation guard must retire before this lease returns the slot.
class redis_pool::exclusive_lease final {
public:
    exclusive_lease(redis_pool& pool, std::size_t slot) noexcept :
        pool_(pool),
        slot_(slot) {}
    exclusive_lease(const exclusive_lease&) = delete;
    exclusive_lease& operator=(const exclusive_lease&) = delete;
    ~exclusive_lease() {
        pool_.release_slot(slot_);
    }

private:
    redis_pool& pool_;
    std::size_t slot_;
};

redis_pool::redis_pool(asio::io_context& io_context, const redis_config_storage& config, asio::ssl::context& tls_context, std::optional<timeout_duration> command_timeout, std::size_t pool_size, const worker_ref& worker_value, bool allow_sharing) :
    config_(config),
    command_timeout_(command_timeout),
    allow_sharing_(allow_sharing),
    slots_(*this, pool_size, require_redis_worker(worker_value)),
    connections_(),
    shared_groups_(),
    admission_gate_(this, [](void* owner) noexcept {
        static_cast<redis_pool*>(owner)->dispatch_shareable();
    }),
    shared_cancellation_target_(allow_sharing ? make_worker_cancellation_target(*this, slots_.worker()) : nullptr),
    io_tasks_(slots_.worker()) {
    connections_.reserve(pool_size);
    if (allow_sharing_) {
        shared_groups_.reserve(pool_size);
        shared_load_buckets_.resize(pool_size);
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
    if (shared_cancellation_target_ != nullptr) {
        shared_cancellation_target_->detach(*this);
    }
}

task<void> redis_pool::connect(operation_options options) {
    return connect_slots_concurrently(
        *this,
        slots_,
        connections_.size(),
        operation_deadline(options.timeout_),
        std::move(options.stop_token_),
        [this](std::size_t slot, const operation_deadline& connect_deadline) {
        return connections_[slot]->connect(&connect_deadline, command_timeout_);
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
    while (auto* front = parked_.front()) {
        auto& head = *front;
        unpark_shared_member(head);
        head.phase_ = shared_phase::settled;
        settle_shared_member(head, shared_event::closing);
    }
    for (std::size_t slot = 0; slot < connections_.size(); ++slot) {
        connections_[slot]->abort(client_abort_reason::closing);
        if (allow_sharing_) {
            shared_load_buckets_.remove(slot);
            auto& group = *shared_groups_[slot];
            if (group.active_) {
                group.closing_ = true;
                for (std::size_t offset = 0; offset < group.pending_; ++offset) {
                    const auto idx = (group.head_ + offset) % pipeline_depth;
                    if (auto* member = std::exchange(group.records_[idx], nullptr)) {
                        member->timer_.cancel();
                        member->phase_ = shared_phase::settled;
                        settle_shared_member(*member, shared_event::closing);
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

void redis_pool::slot_policy::throw_acquire_failure(const redis_pool&, wait_status status) {
    switch (status) {
        case wait_status::timed_out:
            throw redis_error(backend_error_code::timeout, "redis connection pool acquire timed out");
        case wait_status::cancelled:
            throw redis_error(backend_error_code::cancelled, "redis operation cancelled");
        case wait_status::closed:
        case wait_status::worker_stopping:
            throw redis_error(backend_error_code::closing, "redis pool is closing");
        case wait_status::value:
            break;
    }
    std::terminate();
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

task<void> redis_pool::execute_exclusive_wire(redis_request_wire wire, redis_reply_target target, operation_deadline operation_timeout_value, std::optional<timeout_duration> reply_timeout, stop_token stop_token_value) {
    const auto slot = allow_sharing_
        ? co_await admission_gate_.acquire(slots_, operation_timeout_value, config_.acquire_timeout_, stop_token_value)
        : co_await slots_.acquire(operation_timeout_value, config_.acquire_timeout_, stop_token_value);
    const exclusive_lease lease(*this, slot);
    slot_pool_type::cancellation_guard cancellation(slots_, slot, stop_token_value);
    auto& connection = *connections_[slot];
    std::exception_ptr sink_failure;
    try {
        slots_.throw_if_aborted(slot);
        if (!connection.reusable_idle()) {
            co_await connection.connect(&operation_timeout_value, command_timeout_);
        }
        slots_.throw_if_aborted(slot);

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
        slots_.throw_if_aborted(slot);
    } catch (...) {
        cancellation.finish();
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
    shared_load_buckets_.update(slot, group.joinable(), group.pending_);
}

std::optional<std::size_t> redis_pool::roomiest_shared_slot() const noexcept {
    return shared_load_buckets_.roomiest_slot();
}

void redis_pool::join_shared_slot(shared_member& member, std::size_t slot, shared_join_role role) {
    auto& group = *shared_groups_[slot];
    const auto idx = (group.head_ + group.pending_) % pipeline_depth;
    if (auto* const owned = std::get_if<std::string>(&member.wire_); owned != nullptr && group.staging_buffer_.empty()) {
        group.staging_buffer_.swap(*owned);
    } else {
        try {
            group.staging_buffer_.append(command_wire_view(member.wire_));
        } catch (...) {
            if (role == shared_join_role::new_slot) {
                slots_.release(slot);
            }
            throw;
        }
    }
    member.wire_.emplace<borrowed_text>();
    group.records_[idx] = &member;
    ++group.pending_;
    ++group.staged_count_;
    ++group.live_members_;
    member.slot_ = slot;
    member.record_index_ = idx;
    member.phase_ = shared_phase::in_flight;

    if (role == shared_join_role::new_slot) {
        group.active_ = true;
        group.closing_ = false;
        group.failure_ = nullptr;
        const bool already_connected = connections_[slot]->reusable_idle();
        group.connecting_ = !already_connected;
        group.write_scheduled_ = already_connected;
        try {
            io_tasks_.spawn(run_shared_slot(slot));
        } catch (...) {
            group.records_[idx] = nullptr;
            group.pending_ = 0;
            group.staged_count_ = 0;
            group.live_members_ = 0;
            group.active_ = false;
            group.connecting_ = false;
            group.write_scheduled_ = false;
            shared_load_buckets_.remove(slot);
            http_clear_string_retaining_small(group.staging_buffer_, 0);
            member.phase_ = shared_phase::admitting;
            slots_.release(slot);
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
    const auto schedule_flush = [&]() noexcept {
        if (!group.closing_ && !group.writing_ && !group.write_scheduled_ && group.staged_count_ != 0) {
            group.write_scheduled_ = true;
            try {
                io_tasks_.spawn(flush_shared_writes(slot, shared_write_start::scheduled));
            } catch (...) {
                group.write_scheduled_ = false;
                fail_shared_group(slot, std::current_exception());
            }
        }
    };
    try {
        member.arm_command_timer();
    } catch (...) {
        abandon_shared_member(member, client_abort_reason::cancelled);
        schedule_flush();
        throw;
    }
    schedule_flush();
}

bool redis_pool::admit_shared_member(shared_member& member) {
    if (!admission_gate_.may_share(member.arrival_)) {
        return false;
    }
    if (const auto free_slot = slots_.try_acquire()) {
        join_shared_slot(member, *free_slot, shared_join_role::new_slot);
        return true;
    }
    if (const auto shared_slot = roomiest_shared_slot()) {
        join_shared_slot(member, *shared_slot, shared_join_role::existing_group);
        return true;
    }
    return false;
}

void redis_pool::park_shared_member(shared_member& member, const operation_deadline& admission_deadline) {
    member.admission_deadline_ = admission_deadline;
    if (const auto deadline_point = admission_deadline.deadline()) {
        if (*deadline_point <= std::chrono::steady_clock::now()) {
            slot_policy::throw_acquire_failure(*this, wait_status::timed_out);
        }
        (void)schedule_io_timer(member.timer_, slots_.worker(), *deadline_point, [this, &member](worker_timer_status status) noexcept {
            if (status == worker_timer_status::expired && member.phase_ == shared_phase::parked) {
                unpark_shared_member(member);
                member.phase_ = shared_phase::settled;
                settle_shared_member(member, shared_event::acquire_timed_out);
            }
        });
    }
    parked_.push_back(member);
    member.phase_ = shared_phase::parked;
}

void redis_pool::unpark_shared_member(shared_member& member) noexcept {
    member.timer_.cancel();
    parked_.erase(member);
}

bool redis_pool::try_join_parked_member(shared_member& member, std::size_t slot, shared_join_role role) noexcept {
    unpark_shared_member(member);
    try {
        join_shared_slot(member, slot, role);
        return true;
    } catch (...) {
        member.failure_ = std::current_exception();
        member.phase_ = shared_phase::settled;
        settle_shared_member(member, shared_event::failed);
        return false;
    }
}

redis_pool::shared_member* redis_pool::next_waiter() noexcept {
    while (auto* front = parked_.front()) {
        auto& head = *front;
        const bool stopped = head.stopped();
        if (!stopped && !head.admission_deadline_.expired()) {
            return &head;
        }
        unpark_shared_member(head);
        head.phase_ = shared_phase::settled;
        settle_shared_member(head, stopped ? shared_event::cancelled : shared_event::acquire_timed_out);
    }
    return nullptr;
}

void redis_pool::dispatch_shareable() noexcept {
    while (!slots_.closing()) {
        auto* waiting = next_waiter();
        if (waiting == nullptr || !admission_gate_.may_share(waiting->arrival_)) {
            return;
        }
        if (const auto free_slot = slots_.try_acquire()) {
            (void)try_join_parked_member(*waiting, *free_slot, shared_join_role::new_slot);
        } else if (const auto shared_slot = roomiest_shared_slot()) {
            (void)try_join_parked_member(*waiting, *shared_slot, shared_join_role::existing_group);
        } else {
            return;
        }
    }
}

void redis_pool::release_slot(std::size_t slot) noexcept {
    auto* waiting = allow_sharing_ && !slots_.closing() ? next_waiter() : nullptr;
    if (waiting != nullptr && admission_gate_.may_share(waiting->arrival_)) {
        if (!try_join_parked_member(*waiting, slot, shared_join_role::new_slot)) {
            dispatch_shareable();
        }
        return;
    }
    slots_.release(slot);
}

void redis_pool::settle_shared_member(shared_member& member, shared_event event) noexcept {
    member.event_ = event;
    if (auto continuation = std::exchange(member.continuation_, {})) {
        slots_.worker().defer_resume(continuation);
    }
}

void redis_pool::abandon_shared_member(shared_member& member, client_abort_reason abort_if_empty) noexcept {
    member.timer_.cancel();
    if (member.phase_ != shared_phase::in_flight) {
        return;
    }
    auto& group = *shared_groups_[member.slot_];
    if (group.records_[member.record_index_] == &member) {
        group.records_[member.record_index_] = nullptr;
        if (member.record_index_ == group.head_ && connections_[member.slot_]->reply_in_progress()) {
            connections_[member.slot_]->detach_direct_sink();
        }
        if (group.live_members_ != 0 && --group.live_members_ == 0) {
            group.closing_ = true;
            connections_[member.slot_]->abort(abort_if_empty);
            group.state_changed_.notify();
        }
        sync_shared_slot_load(member.slot_);
    }
    member.phase_ = shared_phase::settled;
}

void redis_pool::retire_shared_member(shared_member& member) noexcept {
    if (member.phase_ == shared_phase::parked) {
        unpark_shared_member(member);
        member.phase_ = shared_phase::settled;
    } else if (member.phase_ == shared_phase::in_flight) {
        abandon_shared_member(member, client_abort_reason::cancelled);
    }
}

void redis_pool::cancel_operation_by_id(std::uint64_t cancellation_id) noexcept {
    auto* const member = shared_cancellations_.erase(cancellation_id);
    if (member == nullptr) {
        return;
    }
    member->cancellation_ticket_ = 0;
    member->cancel_requested_ = true;
    if (member->phase_ == shared_phase::parked) {
        unpark_shared_member(*member);
        member->phase_ = shared_phase::settled;
        settle_shared_member(*member, shared_event::cancelled);
    } else if (member->phase_ == shared_phase::in_flight && member->event_ == shared_event::none) {
        abandon_shared_member(*member, client_abort_reason::cancelled);
        settle_shared_member(*member, shared_event::cancelled);
    }
}

void redis_pool::fail_shared_group(std::size_t slot, const std::exception_ptr& failure) noexcept {
    shared_load_buckets_.remove(slot);
    auto& group = *shared_groups_[slot];
    if (!group.closing_) {
        group.closing_ = true;
        group.failure_ = failure;
    }
    connections_[slot]->close();
    for (std::size_t offset = 0; offset < group.pending_; ++offset) {
        const auto idx = (group.head_ + offset) % pipeline_depth;
        if (auto* member = std::exchange(group.records_[idx], nullptr)) {
            member->timer_.cancel();
            member->phase_ = shared_phase::settled;
            member->failure_ = group.failure_;
            settle_shared_member(*member, shared_event::failed);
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
    if (!group.closing_ && !slots_.closing() && !group.writing_ && group.staged_count_ != 0) {
        auto& connection = *connections_[slot];
        group.writing_ = true;
        try {
            do {
                auto& write_buffer = connection.write_buffer();
                // The transport borrows the sent batch until completion. New
                // commands stage in the buffer just returned by the connection.
                write_buffer.swap(group.staging_buffer_);
                http_clear_string_retaining_small(group.staging_buffer_, redis_retained_write_buffer_bytes);
                group.sent_ += std::exchange(group.staged_count_, 0);
                group.state_changed_.notify();

                const redis_connection::request_buffer_guard release(write_buffer, redis_request_content::ordinary);
                const auto written = co_await connection.start_transport_write(operation_deadline(command_timeout_));
                if (group.closing_ || slots_.closing()) {
                    break;
                }
                connection.finish_transport_write(written);
            } while (group.staged_count_ != 0);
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
            const auto connect_deadline = group.records_[group.head_]->operation_timeout_;
            connection.close();
            co_await connection.connect(&connect_deadline, command_timeout_);
            group.connecting_ = false;
            sync_shared_slot_load(slot);
            if (!group.closing_ && !slots_.closing()) {
                if (auto* const head_member = group.records_[group.head_]) {
                    head_member->arm_command_timer();
                }
                dispatch_shareable();
            }
        } else if (group.write_scheduled_) {
            co_await yield_worker_turn{slots_.worker()};
            group.write_scheduled_ = false;
            group.writer_idle_.notify();
        }

        if (!group.closing_ && !slots_.closing() && group.staged_count_ != 0 && !group.writing_) {
            co_await flush_shared_writes(slot, shared_write_start::immediate);
        }

        while (!group.closing_ && !slots_.closing()) {
            if (group.pending_ == 0) {
                dispatch_shareable();
                if (group.pending_ == 0) {
                    break;
                }
            }
            if (group.sent_ == 0) {
                if (!group.writing_ && !group.write_scheduled_ && group.staged_count_ != 0) {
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
                    settle_shared_member(*member, shared_event::failed);
                } else {
                    if (reply) {
                        std::get<std::reference_wrapper<redis_value>>(member->target_).get() = std::move(*reply);
                    }
                    settle_shared_member(*member, shared_event::completed);
                }
            }
            sync_shared_slot_load(slot);
            dispatch_shareable();
        }
    } catch (...) {
        if (!group.closing_ && !slots_.closing()) {
            fail_shared_group(slot, std::current_exception());
        }
    }

    group.active_ = false;
    shared_load_buckets_.remove(slot);
    while (group.writing_ || group.write_scheduled_) {
        co_await group.writer_idle_.wait();
    }

    if (group.closing_ || slots_.closing() || group.pending_ != 0 || !connection.reusable_idle()) {
        connection.close();
    }
    group.records_.fill(nullptr);
    group.head_ = 0;
    group.pending_ = 0;
    group.staged_count_ = 0;
    group.sent_ = 0;
    group.live_members_ = 0;
    group.failure_ = nullptr;
    group.connecting_ = false;
    group.closing_ = false;
    group.active_ = false;
    http_clear_string_retaining_small(group.staging_buffer_, redis_retained_write_buffer_bytes);
    release_slot(slot);
}

task<void> redis_pool::execute_shared_wire(redis_request_wire wire, redis_reply_target target, operation_deadline operation_timeout_value, stop_token stop_token_value) {
    if (slots_.closing()) {
        throw redis_error(backend_error_code::closing, "redis pool is closing");
    }
    if (stop_token_value.stop_requested()) {
        throw redis_error(backend_error_code::cancelled, "redis operation cancelled");
    }
    const auto admission_deadline = operation_timeout_value.constrained_by(config_.acquire_timeout_);
    if (admission_deadline.expired()) {
        slot_policy::throw_acquire_failure(*this, wait_status::timed_out);
    }

    shared_member member(*this, std::move(wire), target, operation_timeout_value, stop_token_value);
    // Registration can deliver a racing stop inline, before the member has
    // either a queue position or a flight for the callback to retire.
    if (member.stopped()) {
        throw redis_error(backend_error_code::cancelled, "redis operation cancelled");
    }
    member.arrival_ = admission_gate_.next_arrival();
    if (!parked_.empty() || !admit_shared_member(member)) {
        park_shared_member(member, admission_deadline);
    }

    const auto outcome = co_await shared_member::wait{member};
    switch (outcome) {
        case shared_event::completed:
            co_return;
        case shared_event::failed:
            std::rethrow_exception(member.failure_);
        case shared_event::acquire_timed_out:
            slot_policy::throw_acquire_failure(*this, wait_status::timed_out);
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
    const operation_deadline deadline(options.timeout_);
    co_await execute_wire(wire_for_send(command), sink, deadline, std::move(options.stop_token_));
}

task<redis_value> redis_pool::execute(redis_owned_command command, operation_options options, std::optional<timeout_duration> reply_timeout, request_io_metrics* io_metrics) {
    return execute_decoded<redis_value>(std::move(command), std::identity{}, std::move(options), reply_timeout, io_metrics);
}

task<redis_value> redis_pool::execute(std::vector<std::string> args, operation_options options, std::optional<timeout_duration> reply_timeout, request_io_metrics* io_metrics) {
    return execute_decoded<redis_value>(std::move(args), std::identity{}, std::move(options), reply_timeout, io_metrics);
}

task<void> redis_pool::execute_wire(redis_request_wire wire, redis_reply_target target, const operation_deadline& deadline, stop_token stop, std::optional<timeout_duration> reply_timeout) {
    if (command_wire_view(wire).empty()) {
        throw std::invalid_argument("redis command must not be empty");
    }
    if (allow_sharing_ && !reply_timeout.has_value()) {
        return execute_shared_wire(std::move(wire), target, deadline, std::move(stop));
    }
    return execute_exclusive_wire(std::move(wire), target, deadline, reply_timeout, std::move(stop));
}

task<std::vector<redis_value>> redis_pool::execute_pipeline(redis_batch_wire commands, operation_options options, request_io_metrics* io_metrics, redis_batch_mode mode) {
    scoped_request_io_timer timer(io_metrics, "redis");
    if (mode == redis_batch_mode::pipeline && commands.size() == 0) {
        co_return std::vector<redis_value>{};
    }

    const operation_deadline operation_timeout_value(options.timeout_);
    const auto slot = allow_sharing_
        ? co_await admission_gate_.acquire(slots_, operation_timeout_value, config_.acquire_timeout_, options.stop_token_)
        : co_await slots_.acquire(operation_timeout_value, config_.acquire_timeout_, options.stop_token_);
    const exclusive_lease lease(*this, slot);
    slot_pool_type::cancellation_guard cancellation(slots_, slot, options.stop_token_);
    auto& connection = *connections_[slot];
    transaction_reply reply{};
    try {
        slots_.throw_if_aborted(slot);
        if (!connection.reusable_idle()) {
            co_await connection.connect(&operation_timeout_value, command_timeout_);
        }
        slots_.throw_if_aborted(slot);

        const auto deadline_value = operation_timeout_value.constrained_by(command_timeout_);
        if (mode == redis_batch_mode::pipeline) {
            std::vector<redis_value> result;
            const auto count = commands.size();
            result.reserve(count);
            commands.drain_to(connection.write_buffer());
            co_await connection.write_request(deadline_value);
            while (result.size() < count) {
                if (auto buffered = connection.try_read_buffered_reply()) {
                    result.emplace_back(std::move(*buffered));
                } else {
                    result.emplace_back(co_await connection.read_reply(deadline_value));
                }
                slots_.throw_if_aborted(slot);
            }
            co_return result;
        }
        reply = co_await execute_transaction(slot, commands, deadline_value);
    } catch (...) {
        cancellation.finish();
        connection.close();
        throw;
    }
    throw_if_redis_transaction_reply_error(reply.value_, reply.index_);
    if (!reply.value_.is_array()) {
        throw redis_error(backend_error_code::command_failed, "unexpected redis transaction reply");
    }
    co_return std::move(reply.value_).take_array();
}

}  // namespace ruvia::detail
