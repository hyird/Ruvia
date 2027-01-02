#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "event_loop/failure_description.h"
#include "event_loop/worker_loop_gate.h"
#include "ruvia/failure_report.h"
#include "ruvia/worker_runtime.h"
#include "task/join_dependency.h"
#include "worker/worker_dispatcher.h"

namespace ruvia {

namespace {

struct failure_description_hash final {
    [[nodiscard]] std::size_t operator()(const detail::failure_description& key) const noexcept {
        std::size_t seed = key.type_.hash_code();
        seed ^= std::hash<std::string_view>{}(key.what_) + 0x9e3779b9U + (seed << 6U) + (seed >> 2U);
        return seed;
    }
};

struct failure_summary_group final {
    std::exception_ptr nonstandard_;
    // Borrow the map key (stable across rehash) or the non-standard literal.
    std::string_view detail_;
    std::size_t count_{1};
};

}  // namespace

struct worker_group::impl_type final {
    enum class startup_phase : std::uint8_t {
        ready,
        serving,
    };

    void seal() {
        std::unique_lock lock(mutex_);
        if (sealed_) {
            lock.unlock();
            throw std::logic_error("worker group can only be started once");
        }
        sealed_ = true;
    }

    [[nodiscard]] bool launch_members(const worker_group& group) {
        for (auto* member : members_) {
            // A concurrent stop can still win the runtime's launch transition
            // after the group check; start() then returns false.
            if (group.stop_requested() || !member->start()) {
                return false;
            }
        }
        return true;
    }

    void wait_for_stop_dispatch() noexcept {
        // A phase entered by a stop observer has already closed every gate
        // through request_stop(). Its outer dispatch needs it to return.
        if (detail::join_dependency<impl_type>::contains(*this)) {
            return;
        }
        std::unique_lock lock(mutex_);
        stop_changed_.wait(lock, [this] {
            return !stop_dispatching_;
        });
    }

    [[nodiscard]] std::exception_ptr observe_phase_failure() noexcept {
        std::exception_ptr failure;
        worker_runtime* member = nullptr;
        {
            const std::lock_guard lock(mutex_);
            failure = failure_;
            member = failed_member_;
        }
        if (member != nullptr) {
            // Observe only the exception actually delivered, preserving other reports.
            static_cast<void>(member->observe_failure());
        }
        return failure;
    }

    [[noreturn]] void rethrow_phase_failure(worker_group& group, std::exception_ptr fallback) {
        group.request_stop();
        wait_for_stop_dispatch();
        auto failure = observe_phase_failure();
        std::rethrow_exception(failure ? failure : std::move(fallback));
    }

    [[nodiscard]] bool wait_for_members(worker_group& group, startup_phase phase) {
        const auto wait = phase == startup_phase::ready ? &worker_runtime::wait_until_ready : &worker_runtime::wait_until_serving;
        for (auto* member : members_) {
            if (!settle(group, (member->*wait)(), phase)) {
                return false;
            }
        }
        return settle(group, true, phase);
    }

    [[nodiscard]] bool settle(worker_group& group, bool reached, startup_phase phase) {
        bool was_stopping = false;
        {
            const std::lock_guard lock(mutex_);
            was_stopping = stopping_;
            if (reached && !stopping_ && !failure_) {
                return true;
            }
        }
        group.request_stop();
        wait_for_stop_dispatch();
        auto failure = observe_phase_failure();
        bool member_stopped = false;
        {
            const std::lock_guard lock(mutex_);
            member_stopped = member_stopped_;
        }
        if (failure) {
            std::rethrow_exception(failure);
        }
        if (member_stopped || (!reached && !was_stopping)) {
            throw std::runtime_error(phase == startup_phase::ready ? "worker stopped before the group was ready" : "worker stopped before the group was serving");
        }
        return false;
    }

    // Borrowed members in registration order.
    std::vector<worker_runtime*> members_;
    std::atomic_bool failure_admission_closed_{false};
    mutable std::mutex mutex_;
    std::condition_variable stop_changed_;
    bool stopping_{false};
    bool stop_dispatching_{false};
    bool sealed_{false};
    bool ready_{false};
    bool serve_requested_{false};
    bool member_stopped_{false};
    std::exception_ptr failure_;
    worker_runtime* failed_member_{nullptr};
    std::thread::id joining_thread_;
    bool joined_{false};
    std::exception_ptr join_failure_;
};

worker_group::worker_group() :
    impl_(std::make_unique<impl_type>()) {}

worker_group::~worker_group() {
    for (auto* member : impl_->members_) {
        member->unbind_group(*this);
    }
}

void worker_group::add(worker_runtime& member) {
    // Growth can reenter add() or request_stop(). Allocate separate storage
    // unlocked and recheck admission before committing either side of the link.
    std::vector<worker_runtime*> grown;
    std::unique_lock lock(impl_->mutex_);
    auto& members = impl_->members_;
    for (;;) {
        if (impl_->sealed_ || impl_->stopping_) {
            lock.unlock();
            throw std::logic_error("worker group members must be added before start or stop");
        }
        if (members.size() < members.capacity()) {
            break;
        }
        if (grown.capacity() > members.size()) {
            grown.assign(members.begin(), members.end());
            members.swap(grown);
            break;
        }
        const auto capacity = members.size() * 2 + 1;
        lock.unlock();
        grown.reserve(capacity);
        lock.lock();
    }
    if (!member.bind_group(*this)) {
        lock.unlock();
        throw std::logic_error("worker group member must be cold and belong to one group");
    }
    members.push_back(&member);
}

void worker_group::launch() {
    impl_->seal();
    try {
        (void)impl_->launch_members(*this);
    } catch (...) {
        const auto launch_failure = std::current_exception();
        (void)join(launch_failure);
        std::rethrow_exception(launch_failure);
    }
}

bool worker_group::start() {
    impl_->seal();
    try {
        if (!impl_->launch_members(*this)) {
            return impl_->settle(*this, false, impl_type::startup_phase::ready);
        }
        if (!impl_->wait_for_members(*this, impl_type::startup_phase::ready)) {
            return false;
        }
        const std::lock_guard lock(impl_->mutex_);
        impl_->ready_ = true;
        return true;
    } catch (...) {
        impl_->rethrow_phase_failure(*this, std::current_exception());
    }
}

bool worker_group::serve() {
    {
        std::unique_lock lock(impl_->mutex_);
        if (!impl_->ready_) {
            lock.unlock();
            throw std::logic_error("worker group must be ready before it serves");
        }
        if (impl_->serve_requested_) {
            lock.unlock();
            throw std::logic_error("worker group can only serve once");
        }
        impl_->serve_requested_ = true;
    }
    try {
        for (auto* member : impl_->members_) {
            if (stop_requested()) {
                return impl_->settle(*this, false, impl_type::startup_phase::serving);
            }
            member->request_serve();
        }
        return impl_->wait_for_members(*this, impl_type::startup_phase::serving);
    } catch (...) {
        impl_->rethrow_phase_failure(*this, std::current_exception());
    }
}

void worker_group::member_failed(worker_runtime& member, std::exception_ptr failure) noexcept {
    {
        const std::lock_guard lock(impl_->mutex_);
        if (!impl_->failure_) {
            impl_->failure_ = std::move(failure);
            impl_->failed_member_ = &member;
        }
    }
    request_stop();
}

void worker_group::member_stopping() noexcept {
    {
        const std::lock_guard lock(impl_->mutex_);
        // A member already reached by a group stop must not fan it out again.
        if (impl_->stopping_) {
            return;
        }
        impl_->member_stopped_ = true;
    }
    request_stop();
}

void worker_group::request_stop() noexcept {
    {
        const std::lock_guard lock(impl_->mutex_);
        if (impl_->stopping_) {
            return;
        }
        impl_->stopping_ = true;
        impl_->stop_dispatching_ = true;
        // Abort all phase waits and close every gate before entering any
        // observer. A repeat caller can then return without recursively
        // dispatching the next member or waiting for a callback to finish.
        for (auto* member : impl_->members_) {
            member->prepare_group_stop();
        }
    }
    {
        const detail::join_dependency notification(*impl_);
        // An observer can block retirement of every later member. Their
        // async join callers can arrive while that observer is running.
        const auto contains = [this](const detail::worker_dispatcher& caller) noexcept {
            for (const auto* member : impl_->members_) {
                if (detail::worker_runtime_access::pending_stop_depends_on(*member, caller)) {
                    return true;
                }
            }
            return false;
        };
        const detail::pending_wakes callers(contains);
        const detail::join_dependency pending(callers);
        for (auto* member : impl_->members_) {
            member->dispatch_group_stop();
        }
    }
    const std::lock_guard lock(impl_->mutex_);
    impl_->stop_dispatching_ = false;
    // Notify before releasing the mutex: a waking join may retire this owner.
    impl_->stop_changed_.notify_all();
}

bool worker_group::stop_requested() const noexcept {
    const std::lock_guard lock(impl_->mutex_);
    return impl_->stopping_;
}

const char* worker_group::join_rejection() const noexcept {
    const std::lock_guard lock(impl_->mutex_);
    for (const auto* member : impl_->members_) {
        const auto& worker = member->worker();
        if (worker.is_current()) {
            return "cannot join a worker group from one of its members";
        }
        const auto* dispatcher = detail::worker_dispatcher::of(worker);
        if (dispatcher->notifying_shutdown_on_current_thread()) {
            return "cannot join a worker group while notifying one of its members to stop";
        }
        if (detail::join_dependency<worker_runtime::impl_type>::contains(*member->impl_)) {
            return "cannot join a worker group from a member failure hook";
        }
        if (dispatcher->join_depends_on_current_thread()) {
            return "cannot join a worker group from a thread one of its members must wait for";
        }
    }
    // Exception diagnostics can run user code before the join result is published.
    return impl_->joining_thread_ == std::this_thread::get_id() ? "cannot reenter a worker group join on its joining thread" : nullptr;
}

bool worker_group::failure_admission_closed() const noexcept {
    return impl_->failure_admission_closed_.load(std::memory_order_acquire);
}

std::exception_ptr worker_group::join(std::exception_ptr primary) {
    if (const auto* self_join_message = join_rejection()) {
        throw std::logic_error(self_join_message);
    }
    return join_members(std::move(primary));
}

std::exception_ptr worker_group::join_members(std::exception_ptr primary) noexcept {
    request_stop();
    {
        std::unique_lock lock(impl_->mutex_);
        impl_->stop_changed_.wait(lock, [this] {
            return !impl_->stop_dispatching_ && impl_->joining_thread_ == std::thread::id{};
        });
        if (impl_->joined_) {
            return impl_->join_failure_;
        }
        impl_->joining_thread_ = std::this_thread::get_id();
    }
    for (auto* member : impl_->members_) {
        try {
            member->join();
        } catch (...) {
            // The lifecycle caller cannot recover a partially joined group.
            std::terminate();
        }
    }
    // A joined member can still accept a failure while a later member drains.
    // Freeze admission, then join every such hook even with a supplied primary.
    impl_->failure_admission_closed_.store(true, std::memory_order_release);
    for (auto* member : impl_->members_) {
        if (auto failure = member->recorded_failure(); !primary && failure) {
            primary = std::move(failure);
        }
    }
    // Collapse equivalent failures from additional workers into one summary line.
    std::size_t index = 0;
    // Even constructing an empty unordered_map can allocate on MSVC.
    std::optional<std::unordered_map<detail::failure_description, std::size_t, failure_description_hash>> keyed_groups;
    std::vector<failure_summary_group> groups;
    try {
        // A sole primary belongs to the caller; don't invoke its what().
        std::optional<detail::failure_description> primary_key;
        bool primary_classified = false;
        std::vector<std::size_t> unkeyed_groups;
        for (; index != impl_->members_.size(); ++index) {
            const auto failure = impl_->members_[index]->observe_failure();
            if (failure == nullptr || failure == primary) {
                continue;
            }
            if (!primary_classified) {
                primary_key = detail::classify_failure(primary);
                primary_classified = true;
            }
            if (auto key = detail::classify_failure(failure)) {
                if (primary_key && *key == *primary_key) {
                    continue;
                }
                if (!keyed_groups) {
                    keyed_groups.emplace();
                }
                const auto [it, inserted] = keyed_groups->try_emplace(std::move(*key), groups.size());
                if (inserted) {
                    groups.push_back({nullptr, it->first.text()});
                } else {
                    ++groups[it->second].count_;
                }
            } else {
                bool matched = false;
                for (const auto group_index : unkeyed_groups) {
                    if (groups[group_index].nonstandard_ == failure) {
                        ++groups[group_index].count_;
                        matched = true;
                        break;
                    }
                }
                if (!matched) {
                    unkeyed_groups.push_back(groups.size());
                    groups.push_back({failure, "unknown exception"});
                }
            }
        }
    } catch (...) {
        // Allocation failed; report remaining members individually below.
    }
    for (const auto& group : groups) {
        detail::report_unhandled_failure_detail("additional worker", group.detail_, group.count_);
    }
    for (; index != impl_->members_.size(); ++index) {
        const auto failure = impl_->members_[index]->observe_failure();
        if (failure != nullptr && !equivalent_failures(failure, primary)) {
            report_unhandled_failure("additional worker", failure);
        }
    }
    const std::lock_guard lock(impl_->mutex_);
    impl_->join_failure_ = std::move(primary);
    impl_->joining_thread_ = {};
    impl_->joined_ = true;
    impl_->stop_changed_.notify_all();
    return impl_->join_failure_;
}

}  // namespace ruvia
