#include "redis_pool.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <asio/ssl/context.hpp>
#include <hiredis/hiredis.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>

#include "redis_codec.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/client_tls.h"
#include "ruvia/decimal_text.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/failure_report.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/lane_lease.h"
#include "ruvia/stop_token.h"
#include "worker_io_timer.h"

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

struct redis_pool::shared_member final {
    struct wait final {
        shared_member& member_;

        [[nodiscard]] bool await_ready() const noexcept {
            return member_.event_ != shared_event::none;
        }
        void operator&() const = delete;
        void await_suspend(std::coroutine_handle<> continuation) noexcept {
            member_.continuation_ = continuation;
        }
        [[nodiscard]] shared_event await_resume() noexcept {
            return std::exchange(member_.event_, shared_event::none);
        }
    };

    shared_member(redis_pool& pool, redis_request_wire wire, redis_reply_target target, const operation_deadline& operation_timeout_value, const stop_token& stop_token_value) :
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
                cancellation_.emplace(pool_.shared_cancellation_target_, cancellation_id_, cancellation_ticket_);
                cancellation_->arm(stop_token_);
            } catch (...) {
                cancellation_.reset();
                if (cancellation_ticket_ != 0) {
                    (void)pool_.shared_cancellations_.erase(std::exchange(cancellation_ticket_, 0));
                }
                throw;
            }
        }
    }

    ~shared_member() {
        cancellation_.reset();
        if (cancellation_ticket_ != 0) {
            (void)pool_.shared_cancellations_.erase(std::exchange(cancellation_ticket_, 0));
        }
        timer_.cancel();
        pool_.retire_shared_member(*this);
    }

    shared_member(const shared_member&) = delete;
    shared_member& operator=(const shared_member&) = delete;

    [[nodiscard]] bool stopped() const noexcept {
        return cancel_requested_ || stop_token_.stop_requested();
    }

    void arm_command_timer() {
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

    redis_pool& pool_;
    redis_request_wire wire_;
    operation_deadline operation_timeout_;
    operation_deadline admission_deadline_;
    const stop_token& stop_token_;
    redis_reply_target target_;
    std::exception_ptr failure_{};
    std::coroutine_handle<> continuation_{};
    std::uint64_t arrival_{0};
    std::size_t slot_{0};
    std::size_t record_index_{0};
    shared_phase phase_{shared_phase::admitting};
    shared_event event_{shared_event::none};
    bool cancel_requested_{false};
    shared_member* previous_parked_{nullptr};
    shared_member* next_parked_{nullptr};
    worker_timer_registration timer_;
    std::uint64_t cancellation_id_{0};
    std::uint64_t cancellation_ticket_{0};
    std::optional<worker_cancellation_registration<shared_cancellation_target_type>> cancellation_;
};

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

class redis_pool::exclusive_wait final {
public:
    exclusive_wait(redis_pool& pool, const stop_token& stop) noexcept :
        pool_(pool),
        stop_(stop),
        arrival_(pool.next_arrival()) {}
    exclusive_wait(const exclusive_wait&) = delete;
    exclusive_wait& operator=(const exclusive_wait&) = delete;
    ~exclusive_wait() {
        leave();
    }

    void enter() noexcept {
        if (!queued_) {
            pool_.exclusive_waits_.push_back(*this);
        }
    }

    void leave() noexcept {
        if (pool_.exclusive_waits_.remove(*this)) {
            pool_.dispatch_shareable();
        }
    }

    redis_pool& pool_;
    const stop_token& stop_;
    std::uint64_t arrival_;
    exclusive_wait* previous_{nullptr};
    exclusive_wait* next_{nullptr};
    bool queued_{false};
};

class redis_pool::exclusive_acquire final {
public:
    exclusive_acquire(redis_pool& pool, const operation_deadline& timeout, const stop_token& stop) :
        waiting_(pool, stop),
        acquire_(pool.slots_.acquire(timeout, pool.config_.acquire_timeout_, stop)) {}
    exclusive_acquire(const exclusive_acquire&) = delete;
    exclusive_acquire& operator=(const exclusive_acquire&) = delete;
    void operator&() const = delete;

    [[nodiscard]] bool await_ready() {
        return acquire_.await_ready();
    }
    [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) {
        waiting_.enter();
        acquire_.set_on_leave<&exclusive_wait::leave>(waiting_);
        try {
            if (!acquire_.await_suspend(continuation)) {
                waiting_.leave();
                return false;
            }
            return true;
        } catch (...) {
            waiting_.leave();
            throw;
        }
    }
    [[nodiscard]] std::size_t await_resume() {
        return acquire_.await_resume();
    }

private:
    exclusive_wait waiting_;
    slot_pool_type::acquire_awaiter acquire_;
};

redis_pool::redis_pool(asio::io_context& io_context, const redis_config_storage& config, asio::ssl::context& tls_context, std::optional<timeout_duration> command_timeout, std::size_t pool_size, const worker_ref& worker_value, bool allow_sharing) :
    config_(config),
    command_timeout_(command_timeout),
    allow_sharing_(allow_sharing),
    slots_(*this, pool_size, require_redis_worker(worker_value)),
    connections_(),
    shared_groups_(),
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
    if (connections_.empty()) {
        co_return;
    }
    const operation_deadline deadline(options.timeout_);
    if (connections_.size() == 1) {
        slot_pool_type::cancellation_guard cancellation(slots_, 0, options.stop_token_);
        slots_.throw_if_aborted(0);
        if (deadline.expired()) {
            throw redis_error(backend_error_code::timeout, "redis connect timed out");
        }
        co_await connections_[0]->connect(&deadline, command_timeout_);
        slots_.throw_if_aborted(0);
        co_return;
    }

    if (!slots_.worker().is_current()) {
        throw std::logic_error("worker cancellation registration must run on its bound worker");
    }
    if (slots_.closing()) {
        slot_policy::throw_aborted(*this, pool_slot_abort_reason::closing);
    }
    if (options.stop_token_.stop_requested()) {
        slot_policy::throw_aborted(*this, pool_slot_abort_reason::cancelled);
    }
    if (deadline.expired()) {
        throw redis_error(backend_error_code::timeout, "redis connect timed out");
    }

    constexpr std::size_t max_concurrent_connects = 8;
    const std::size_t worker_count = (std::min)(connections_.size(), max_concurrent_connects);
    stop_source attempt_stop;
    const linked_operation_options linked({.stop_token_ = options.stop_token_}, attempt_stop.token());
    std::size_t next_slot = 0;
    std::exception_ptr first_failure;
    const auto connect_worker = [](redis_pool& self, std::size_t& slot_cursor, std::exception_ptr& failure_out, stop_source& stop_out, const operation_options& linked_options, const operation_deadline& connect_deadline) -> task<void> {
        try {
            while (!failure_out && !stop_out.stop_requested()) {
                const std::size_t slot = slot_cursor++;
                if (slot >= self.connections_.size()) {
                    break;
                }
                // Startup has exclusive access to these slots until the client is ready.
                // Reuse command cancellation routing throughout DNS, TCP/TLS and setup.
                slot_pool_type::cancellation_guard cancellation(self.slots_, slot, linked_options.stop_token_);
                self.slots_.throw_if_aborted(slot);
                if (connect_deadline.expired()) {
                    throw redis_error(backend_error_code::timeout, "redis connect timed out");
                }
                co_await self.connections_[slot]->connect(&connect_deadline, self.command_timeout_);
                self.slots_.throw_if_aborted(slot);
            }
        } catch (...) {
            if (!failure_out) {
                failure_out = std::current_exception();
            }
            stop_out.request_stop();
        }
    };

    task_group connect_tasks(slots_.worker());
    std::exception_ptr spawn_failure;
    try {
        for (std::size_t worker_idx = 0; worker_idx < worker_count; ++worker_idx) {
            connect_tasks.spawn(connect_worker(*this, next_slot, first_failure, attempt_stop, linked.options(), deadline));
        }
    } catch (...) {
        spawn_failure = std::current_exception();
        attempt_stop.request_stop();
    }
    co_await connect_tasks.join();

    if (first_failure != nullptr || spawn_failure != nullptr) {
        disconnect_all();
        if (slots_.closing()) {
            slot_policy::throw_aborted(*this, pool_slot_abort_reason::closing);
        }
        if (options.stop_token_.stop_requested()) {
            slot_policy::throw_aborted(*this, pool_slot_abort_reason::cancelled);
        }
        std::rethrow_exception(first_failure != nullptr ? first_failure : spawn_failure);
    }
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
    while (parked_head_ != nullptr) {
        auto& head = *parked_head_;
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
        ? co_await exclusive_acquire(*this, operation_timeout_value, stop_token_value)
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

std::optional<std::uint64_t> redis_pool::oldest_exclusive_arrival() const noexcept {
    for (const auto* waiting = exclusive_waits_.front(); waiting != nullptr; waiting = waiting->next_) {
        if (!waiting->stop_.stop_requested()) {
            return waiting->arrival_;
        }
    }
    return std::nullopt;
}

bool redis_pool::may_share(std::uint64_t arrival) const noexcept {
    const auto exclusive = oldest_exclusive_arrival();
    return !exclusive.has_value() || arrival < *exclusive;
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
    if (!may_share(member.arrival_)) {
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
    member.previous_parked_ = parked_tail_;
    member.next_parked_ = nullptr;
    if (parked_tail_ != nullptr) {
        parked_tail_->next_parked_ = &member;
    } else {
        parked_head_ = &member;
    }
    parked_tail_ = &member;
    member.phase_ = shared_phase::parked;
}

void redis_pool::unpark_shared_member(shared_member& member) noexcept {
    member.timer_.cancel();
    if (member.previous_parked_ != nullptr) {
        member.previous_parked_->next_parked_ = member.next_parked_;
    } else {
        parked_head_ = member.next_parked_;
    }
    if (member.next_parked_ != nullptr) {
        member.next_parked_->previous_parked_ = member.previous_parked_;
    } else {
        parked_tail_ = member.previous_parked_;
    }
    member.previous_parked_ = nullptr;
    member.next_parked_ = nullptr;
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
    while (parked_head_ != nullptr) {
        auto& head = *parked_head_;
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
        if (waiting == nullptr || !may_share(waiting->arrival_)) {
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
    if (waiting != nullptr && may_share(waiting->arrival_)) {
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
    member.arrival_ = next_arrival();
    if (parked_head_ != nullptr || !admit_shared_member(member)) {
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

class redis_watched_session final {
public:
    redis_watched_session(std::size_t slot, redis_connection& connection, const operation_deadline& deadline, redis_pool::slot_pool_type& slots) :
        slot_(slot),
        connection_(connection),
        deadline_(deadline),
        slots_(slots),
        scope_(slots.worker()) {}

    [[nodiscard]] capability_scope& scope() noexcept {
        return scope_;
    }

    [[nodiscard]] task<redis_value> execute_raw(redis_owned_command command) {
        auto lane = acquire_lane(command_active_, "redis watched transaction already has a command in flight");
        if (connection_tainted_) {
            throw redis_error(backend_error_code::io_error, "watched transaction connection was tainted by an earlier failure");
        }
        try {
            slots_.throw_if_aborted(slot_);
            redis_pool::prepare_write_buffer(connection_.write_buffer(), command);
            co_await connection_.write_request(deadline_);
            redis_value reply;
            if (auto buffered = connection_.try_read_buffered_reply()) {
                reply = std::move(*buffered);
            } else {
                reply = co_await connection_.read_reply(deadline_);
            }
            slots_.throw_if_aborted(slot_);
            co_return reply;
        } catch (...) {
            connection_tainted_ = true;
            connection_.close();
            throw;
        }
    }

    [[nodiscard]] task<void> execute_direct(redis_owned_command command, redis_direct_sink& sink) {
        auto lane = acquire_lane(command_active_, "redis watched transaction already has a command in flight");
        if (connection_tainted_) {
            throw redis_error(backend_error_code::io_error, "watched transaction connection was tainted by an earlier failure");
        }
        std::exception_ptr sink_failure;
        try {
            slots_.throw_if_aborted(slot_);
            redis_pool::prepare_write_buffer(connection_.write_buffer(), command);
            co_await connection_.write_request(deadline_);
            if (!connection_.try_read_buffered_reply_direct(&sink, sink_failure)) {
                co_await connection_.finish_direct_reply(deadline_, sink_failure);
            }
            slots_.throw_if_aborted(slot_);
        } catch (...) {
            connection_tainted_ = true;
            connection_.close();
            throw;
        }
        if (sink_failure != nullptr) {
            std::rethrow_exception(sink_failure);
        }
    }

    bool connection_tainted_{false};

private:
    std::size_t slot_;
    redis_connection& connection_;
    operation_deadline deadline_;
    redis_pool::slot_pool_type& slots_;
    bool command_active_{false};
    capability_scope scope_;
};

capability_scope& watched_session_scope(redis_watched_session& session) noexcept {
    return session.scope();
}

task<redis_value> run_redis_watched_session_raw(redis_watched_session& session, redis_owned_command command) {
    return session.execute_raw(std::move(command));
}

task<void> run_redis_watched_session_direct(redis_watched_session& session, redis_owned_command command, redis_direct_sink& sink) {
    return session.execute_direct(std::move(command), sink);
}

task<redis_pool::transaction_reply> redis_pool::execute_transaction(std::size_t slot, redis_batch_wire& commands, const operation_deadline& deadline) {
    auto& connection = *connections_[slot];
    // Prepare the complete body before entering MULTI. Redis would execute
    // the commands outside a transaction if MULTI were rejected.
    const auto count = commands.size();
    auto body = std::move(connection.write_buffer());
    commands.drain_to(body, "*1\r\n$4\r\nEXEC\r\n");
    connection.write_buffer().assign("*1\r\n$5\r\nMULTI\r\n");
    co_await connection.write_request(deadline);
    {
        auto reply = co_await connection.read_reply(deadline);
        slots_.throw_if_aborted(slot);
        if (reply.is_error()) {
            co_return transaction_reply{0, std::move(reply)};
        }
        if (!reply.is_string() || !http_ascii_equals_ignore_case(reply.string(), "OK")) {
            throw redis_error(backend_error_code::protocol_error, "unexpected redis MULTI reply");
        }
    }

    connection.write_buffer() = std::move(body);
    co_await connection.write_request(deadline);
    // Keep only the first queue error, but drain through EXEC before the
    // caller can report it and return this connection to the pool.
    std::optional<transaction_reply> first_error;
    for (std::size_t index = 1;; ++index) {
        auto reply = connection.try_read_buffered_reply();
        if (!reply) {
            reply.emplace(co_await connection.read_reply(deadline));
        }
        slots_.throw_if_aborted(slot);
        if (index > count) {
            if (first_error) {
                co_return std::move(*first_error);
            }
            co_return transaction_reply{index, std::move(*reply)};
        }
        if (!first_error && reply->is_error()) {
            first_error.emplace(transaction_reply{index, std::move(*reply)});
        }
    }
}

task<bool> redis_pool::execute_watched_transaction(
    redis_owned_command watch_command,
    function_ref<task<void>(redis_watch_session&)> callback,
    operation_options options,
    request_io_metrics* io_metrics) {
    scoped_request_io_timer timer(io_metrics, "redis");
    const operation_deadline operation_timeout_value(options.timeout_);
    const auto slot = allow_sharing_
        ? co_await exclusive_acquire(*this, operation_timeout_value, options.stop_token_)
        : co_await slots_.acquire(operation_timeout_value, config_.acquire_timeout_, options.stop_token_);
    struct watched_slot_guard final {
        redis_pool& pool_;
        std::size_t slot_;
        bool clean_{false};
        ~watched_slot_guard() {
            if (!clean_) {
                pool_.connections_[slot_]->close();
            }
            pool_.release_slot(slot_);
        }
    } lease{*this, slot};
    slot_pool_type::cancellation_guard cancellation(slots_, slot, options.stop_token_);
    auto& connection = *connections_[slot];

    std::exception_ptr failure;
    bool committed = false;
    bool watch_active = false;
    bool connection_tainted = false;
    try {
        slots_.throw_if_aborted(slot);
        if (!connection.reusable_idle()) {
            co_await connection.connect(&operation_timeout_value, command_timeout_);
        }
        slots_.throw_if_aborted(slot);
        const auto deadline_value = operation_timeout_value.constrained_by(command_timeout_);

        {
            connection_tainted = true;
            prepare_write_buffer(connection.write_buffer(), watch_command);
            co_await connection.write_request(deadline_value);
            auto watch_reply = connection.try_read_buffered_reply();
            if (!watch_reply) {
                watch_reply.emplace(co_await connection.read_reply(deadline_value));
            }
            slots_.throw_if_aborted(slot);
            connection_tainted = false;
            if (watch_reply->is_error()) {
                throw redis_error(backend_error_code::command_failed, watch_reply->error());
            }
            if (!watch_reply->is_string() || !http_ascii_equals_ignore_case(watch_reply->string(), "OK")) {
                connection_tainted = true;
                throw redis_error(backend_error_code::protocol_error, "unexpected redis WATCH reply");
            }
            watch_active = true;
        }

        redis_batch_wire queued;
        {
            redis_watched_session session(slot, connection, deadline_value, slots_);
            redis_watch_session tx(session);
            std::exception_ptr callback_failure;
            try {
                co_await callback(tx);
                if (session.connection_tainted_) {
                    connection_tainted = true;
                    throw redis_error(backend_error_code::io_error, "watched transaction connection was tainted by an earlier failure");
                }
                queued = std::exchange(tx.queue_.commands_, {});
            } catch (...) {
                callback_failure = std::current_exception();
            }
            tx.invalidate();
            co_await session.scope().close_and_join();
            connection_tainted = connection_tainted || session.connection_tainted_;
            if (callback_failure != nullptr) {
                std::rethrow_exception(callback_failure);
            }
        }

        const auto queued_count = queued.size();
        if (queued_count == 0) {
            connection_tainted = true;
            connection.write_buffer().assign("*1\r\n$7\r\nUNWATCH\r\n");
            co_await connection.write_request(deadline_value);
            auto unwatch_reply = connection.try_read_buffered_reply();
            if (!unwatch_reply) {
                unwatch_reply.emplace(co_await connection.read_reply(deadline_value));
            }
            slots_.throw_if_aborted(slot);
            if (unwatch_reply->is_error()) {
                throw redis_error(backend_error_code::command_failed, unwatch_reply->error());
            }
            if (!unwatch_reply->is_string() || !http_ascii_equals_ignore_case(unwatch_reply->string(), "OK")) {
                throw redis_error(backend_error_code::protocol_error, "unexpected redis UNWATCH reply");
            }
            watch_active = false;
            connection_tainted = false;
            committed = true;
        } else {
            connection_tainted = true;
            const auto reply = co_await execute_transaction(slot, queued, deadline_value);
            connection_tainted = false;
            // A rejected MULTI leaves WATCH active; EXEC always clears it.
            watch_active = reply.index_ == 0;
            if (!watch_active && reply.index_ <= queued_count) {
                throw_if_redis_transaction_reply_error(reply.value_, reply.index_ - 1);
            }
            if (reply.value_.is_null()) {
                committed = false;
            } else if (reply.value_.is_error()) {
                throw redis_error(backend_error_code::command_failed, reply.value_.error());
            } else if (!reply.value_.is_array()) {
                connection_tainted = true;
                throw redis_error(backend_error_code::protocol_error, "unexpected redis transaction EXEC reply");
            } else {
                const auto exec_items = reply.value_.array();
                for (std::size_t idx = 0; idx < exec_items.size(); ++idx) {
                    throw_if_redis_transaction_reply_error(exec_items[idx], idx);
                }
                committed = true;
            }
        }
    } catch (...) {
        failure = std::current_exception();
    }

    if (failure != nullptr) {
        if (watch_active && !connection_tainted && connection.reusable_idle()) {
            try {
                slots_.throw_if_aborted(slot);
                const auto cleanup_deadline = operation_timeout_value.constrained_by(command_timeout_);
                connection.write_buffer().assign("*1\r\n$7\r\nUNWATCH\r\n");
                co_await connection.write_request(cleanup_deadline);
                auto unwatch_reply = connection.try_read_buffered_reply();
                if (!unwatch_reply) {
                    unwatch_reply.emplace(co_await connection.read_reply(cleanup_deadline));
                }
                slots_.throw_if_aborted(slot);
                if (!unwatch_reply->is_error() && unwatch_reply->is_string() && http_ascii_equals_ignore_case(unwatch_reply->string(), "OK")) {
                    watch_active = false;
                } else {
                    connection_tainted = true;
                }
            } catch (...) {
                connection_tainted = true;
            }
        }
        lease.clean_ = (!watch_active && !connection_tainted && connection.reusable_idle());
        if (!lease.clean_) {
            cancellation.finish();
            connection.close();
        }
        std::rethrow_exception(failure);
    }

    lease.clean_ = true;
    co_return committed;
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
        ? co_await exclusive_acquire(*this, operation_timeout_value, options.stop_token_)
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

namespace {

// Redis has no ALPN identifier, so the TLS handshake offers none.
[[nodiscard]] client_tcp_endpoint redis_endpoint(const redis_config_storage& config) noexcept {
    return {.host_ = config.host_, .port_ = config.port_, .tls_ = config.tls_.mode_ == client_tls_mode::disabled ? nullptr : &config.tls_, .tcp_ = config.tcp_, .alpn_ = {}};
}

[[noreturn]] void throw_redis_abort(client_abort_reason reason, std::string_view timeout_message) {
    switch (reason) {
        case client_abort_reason::cancelled:
            throw redis_error(backend_error_code::cancelled, "redis operation cancelled");
        case client_abort_reason::closing:
            throw redis_error(backend_error_code::closing, "redis connection is closing");
        case client_abort_reason::timeout:
        case client_abort_reason::none:
            break;
    }
    throw redis_error(backend_error_code::timeout, timeout_message);
}

[[noreturn]] void throw_redis_connect_error(const client_transport_result& result) {
    switch (result.status_) {
        case client_transport_status::aborted:
            throw_redis_abort(result.abort_, "redis connect timed out");
        case client_transport_status::resolve_failed:
            throw redis_error(backend_error_code::connect_failed, "redis resolve failed: " + error_code_text(result.error_));
        case client_transport_status::tls_failed:
            throw redis_error(backend_error_code::connect_failed, "redis TLS handshake failed: " + error_code_text(result.error_));
        case client_transport_status::ok:
        case client_transport_status::eof:
        case client_transport_status::connect_failed:
        case client_transport_status::io_failed:
            break;
    }
    throw redis_error(backend_error_code::connect_failed, "redis connect failed: " + error_code_text(result.error_));
}

[[noreturn]] void throw_redis_io_error(const client_transport_result& result) {
    if (result.status_ == client_transport_status::aborted) {
        throw_redis_abort(result.abort_, "redis command timed out");
    }
    if (result.status_ == client_transport_status::eof) {
        throw redis_error(backend_error_code::io_error, "redis server closed the connection");
    }
    throw redis_error(backend_error_code::io_error, error_code_text(result.error_));
}

}  // namespace

void redis_reader_deleter::operator()(redisReader* reader_value) const noexcept {
    if (reader_value != nullptr) {
        redisReaderFree(reader_value);
    }
}

redis_connection::redis_connection(asio::io_context& io_context, asio::ssl::context& tls_context, const worker_ref& worker_value, const redis_config_storage& config, client_wire_counters& counters) :
    config_(config),
    transport_(io_context, tls_context, worker_value, redis_endpoint(config), counters),
    write_buffer_() {}

redis_connection::~redis_connection() = default;

redis_connection::request_buffer_guard::~request_buffer_guard() noexcept {
    if (content_ == redis_request_content::credential) {
        OPENSSL_cleanse(buffer_.data(), buffer_.size());
    }
    http_clear_string_retaining_small(buffer_, redis_retained_write_buffer_bytes);
}

bool redis_connection::reusable_idle() noexcept {
    return connected_ && (reader_ == nullptr || reader_->len == reader_->pos) && transport_.idle_status() == client_idle_transport_status::reusable;
}

void redis_connection::close() noexcept {
    transport_.close();
    connected_ = false;
    reader_.reset();
    if (reply_builder_.has_value()) {
        reply_builder_->clear();
    }
    reply_bytes_ = 0;
    reply_in_progress_ = false;
}

void redis_connection::abort(client_abort_reason reason) noexcept {
    transport_.abort(reason);
    close();
}

void redis_connection::throw_if_aborted() const {
    const auto reason = transport_.abort_reason();
    if (reason == client_abort_reason::cancelled || reason == client_abort_reason::closing) {
        throw_redis_abort(reason, {});
    }
}

std::array<char, redis_read_buffer_bytes>& redis_connection::ensure_read_buffer() {
    if (!read_buffer_) {
        read_buffer_ = std::make_unique_for_overwrite<std::array<char, redis_read_buffer_bytes>>();
    }
    return *read_buffer_;
}

void redis_connection::ensure_reader() {
    if (!reply_builder_.has_value()) {
        reply_builder_.emplace(config_.max_reply_bytes_, config_.max_array_depth_);
    }
    if (reader_ == nullptr) {
        reader_.reset(reply_builder_->create_reader());
        reply_bytes_ = 0;
        reply_in_progress_ = false;
    }
}

void redis_connection::finish_transport_write(const client_transport_result& written) const {
    throw_if_aborted();
    if (!written.ok()) {
        throw_redis_io_error(written);
    }
}

task<void> redis_connection::write_request(const operation_deadline& timeout) {
    // Closing the socket does not end an in-flight write's borrow. Retire the
    // buffer only after the transport task completes, including on exception.
    const request_buffer_guard release(write_buffer_, redis_request_content::ordinary);
    const auto written = co_await start_transport_write(timeout);
    finish_transport_write(written);
}

bool redis_connection::step_buffered_reply(redis_direct_sink* sink, std::optional<redis_value>* value_out, std::exception_ptr* sink_failure) {
    if (!connected_) {
        throw redis_error(backend_error_code::io_error, "redis connection is closed");
    }
    ensure_reader();
    if (!reply_in_progress_) {
        if (sink_failure != nullptr) {
            reply_builder_->begin_direct(sink);
        } else {
            reply_builder_->begin();
        }
        reply_bytes_ = 0;
        reply_in_progress_ = true;
    }
    const auto unread_before = reader_->len - reader_->pos;
    void* raw_reply = nullptr;
    if (redisReaderGetReply(reader_.get(), &raw_reply) != REDIS_OK) {
        reply_in_progress_ = false;
        reply_builder_->throw_if_rejected();
        if (reader_->err == REDIS_ERR_OOM) {
            throw std::bad_alloc();
        }
        throw redis_error(backend_error_code::protocol_error, hiredis_reader_error(*reader_));
    }
    const bool finished = raw_reply != nullptr;
    if (finished && value_out != nullptr) {
        value_out->emplace(redis_reply_builder::take(raw_reply));
    }
    const auto unread_after = reader_->len - reader_->pos;
    const auto consumed = unread_before - unread_after;
    // One socket read can contain multiple replies. Only the bytes parsed for
    // this reply count against its limit; if incomplete, any unread bytes
    // still belong to it and must also stay within the limit.
    if (config_.max_reply_bytes_.has_value()) {
        const auto limit = *config_.max_reply_bytes_;
        if (consumed > limit || reply_bytes_ > limit - consumed || (!finished && unread_after >= limit - (reply_bytes_ + consumed))) {
            reply_in_progress_ = false;
            throw redis_error(backend_error_code::protocol_error, "redis reply exceeds configured limit");
        }
    }
    reply_bytes_ += consumed;
    if (finished) {
        // hiredis normally frees an oversized empty buffer only on the
        // next feed. Release it now, without touching pipelined bytes or
        // changing the successful reply if the shrink allocation fails.
        if (reader_->len == reader_->pos && reader_->maxbuf != 0 && sdsalloc(reader_->buf) > reader_->maxbuf) {
            sdsclear(reader_->buf);
            reader_->len = reader_->pos = 0;
            if (auto* compacted = sdsRemoveFreeSpace(reader_->buf)) {
                reader_->buf = compacted;
            }
        }
        reply_bytes_ = 0;
        reply_in_progress_ = false;
        if (sink_failure != nullptr) {
            *sink_failure = reply_builder_->take_direct_failure();
        }
    }
    return finished;
}

std::optional<redis_value> redis_connection::try_read_buffered_reply() {
    std::optional<redis_value> reply;
    (void)step_buffered_reply(nullptr, &reply, nullptr);
    return reply;
}

bool redis_connection::try_read_buffered_reply_direct(redis_direct_sink* sink, std::exception_ptr& sink_failure) {
    return step_buffered_reply(sink, nullptr, &sink_failure);
}

task<void> redis_connection::finish_reply(const operation_deadline& timeout, std::chrono::steady_clock::time_point* input_time, std::optional<redis_value>* value_out, std::exception_ptr* sink_failure) {
    auto& read_buffer = ensure_read_buffer();
    do {
        auto read_capacity = read_buffer.size();
        if (config_.max_reply_bytes_.has_value()) {
            const auto unread = reader_->len - reader_->pos;
            read_capacity = (std::min)(read_capacity, *config_.max_reply_bytes_ - reply_bytes_ - unread);
        }
        const auto received = co_await transport_.read_some(std::span<char>(read_buffer.data(), read_capacity), timeout);
        // A cancellation or shutdown closed the connection and released its
        // reader; report it before touching the reader again. A close without
        // an owner reason (a failed concurrent write) can still deliver a read
        // that had already completed, so the reader itself is checked too.
        throw_if_aborted();
        if (reader_ == nullptr) {
            throw redis_error(backend_error_code::io_error, "redis connection is closed");
        }
        if (!received.ok()) {
            throw_redis_io_error(received);
        }
        if (input_time != nullptr) {
            *input_time = std::chrono::steady_clock::now();
        }
        if (redisReaderFeed(reader_.get(), read_buffer.data(), received.bytes_) != REDIS_OK) {
            if (reader_->err == REDIS_ERR_OOM) {
                throw std::bad_alloc();
            }
            throw redis_error(backend_error_code::protocol_error, hiredis_reader_error(*reader_));
        }
    } while (!step_buffered_reply(nullptr, value_out, sink_failure));
}

task<redis_value> redis_connection::read_reply(const operation_deadline& timeout, std::chrono::steady_clock::time_point* input_time) {
    std::optional<redis_value> reply;
    if (reply_in_progress_ || !step_buffered_reply(nullptr, &reply, nullptr)) {
        co_await finish_reply(timeout, input_time, &reply, nullptr);
    }
    co_return std::move(*reply);
}

task<void> redis_connection::finish_direct_reply(const operation_deadline& timeout, std::exception_ptr& sink_failure) {
    return finish_reply(timeout, nullptr, nullptr, &sink_failure);
}

task<void> redis_connection::connect(const operation_deadline* operation_timeout_value, std::optional<timeout_duration> command_timeout) {
    if (connected_) {
        // A peer that closed the idle connection or sent unsolicited bytes
        // would desynchronize the next reply; reconnect instead.
        if (reusable_idle()) {
            co_return;
        }
        close();
    }
    const auto deadline_value = operation_timeout_value != nullptr ? operation_timeout_value->constrained_by(config_.connect_timeout_) : operation_deadline(config_.connect_timeout_);
    try {
        // An expired deadline of the retired connection must not abort this one.
        transport_.reset_abort();
        const auto connected = co_await transport_.connect(deadline_value);
        throw_if_aborted();
        if (!connected.ok()) {
            throw_redis_connect_error(connected);
        }
        connected_ = true;
        (void)ensure_read_buffer();
        ensure_reader();
        const auto control_deadline = deadline_value.constrained_by(command_timeout);
        // An ACL user must authenticate by name even without a password (a
        // nopass user accepts any); skipping AUTH would connect as "default".
        if (!config_.username_.empty() || !config_.password_.empty()) {
            const std::string_view password(config_.password_);
            const std::array<std::string_view, 3> user_args{"AUTH", std::string_view(config_.username_), password};
            const std::array<std::string_view, 2> password_args{"AUTH", password};
            const auto auth_args = config_.username_.empty() ? std::span<const std::string_view>(password_args) : std::span<const std::string_view>(user_args);
            co_await exchange_control_command(auth_args, control_deadline, redis_request_content::credential);
        }
        if (config_.protocol_version_.has_value()) {
            co_await exchange_hello_command(*config_.protocol_version_, control_deadline);
        }
        if (config_.database_ != 0) {
            std::array<char, max_decimal_size> database_digits;
            const std::array<std::string_view, 2> args{"SELECT", format_decimal(database_digits, config_.database_)};
            co_await exchange_control_command(args, control_deadline, redis_request_content::ordinary);
        }
    } catch (const redis_error& error) {
        close();
        if (error.code() == backend_error_code::io_error) {
            throw redis_error(backend_error_code::connect_failed, error.what());
        }
        throw;
    } catch (...) {
        close();
        throw;
    }
}

task<void> redis_connection::exchange_control_command(std::span<const std::string_view> args, operation_deadline deadline, redis_request_content content) {
    {
        const request_buffer_guard release(write_buffer_, content);
        write_buffer_.clear();
        append_resp_command(write_buffer_, args);
        const auto written = co_await start_transport_write(deadline);
        finish_transport_write(written);
    }
    const auto reply = co_await read_reply(deadline);
    if (reply.is_error()) {
        throw redis_error(backend_error_code::connect_failed, "Redis connection setup command was rejected");
    }
    if (!reply.is_string() || !http_ascii_equals_ignore_case(reply.string(), "OK")) {
        throw redis_error(backend_error_code::protocol_error, "unexpected Redis connection setup reply");
    }
}

task<void> redis_connection::exchange_hello_command(redis_protocol_version version, operation_deadline deadline) {
    const std::string_view version_arg = version == redis_protocol_version::resp3 ? "3" : "2";
    const std::array<std::string_view, 2> args{"HELLO", version_arg};
    {
        const request_buffer_guard release(write_buffer_, redis_request_content::ordinary);
        write_buffer_.clear();
        append_resp_command(write_buffer_, args);
        const auto written = co_await start_transport_write(deadline);
        finish_transport_write(written);
    }
    const auto reply = co_await read_reply(deadline);
    if (reply.is_error()) {
        throw redis_error(backend_error_code::connect_failed, "Redis connection setup command was rejected");
    }
    if (!reply.is_map() && !reply.is_array()) {
        throw redis_error(backend_error_code::protocol_error, "unexpected Redis HELLO reply");
    }
}

}  // namespace ruvia::detail
