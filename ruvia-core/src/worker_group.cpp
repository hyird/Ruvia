#include <cstddef>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <typeindex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "join_dependency.h"
#include "ruvia/failure_report.h"
#include "ruvia/worker_runtime.h"
#include "worker_dispatcher.h"

namespace ruvia {

namespace {

struct std_failure_key final {
    std::type_index type_;
    std::string what_;
    std::string report_detail_;

    [[nodiscard]] friend bool operator==(const std_failure_key& left, const std_failure_key& right) noexcept {
        return left.type_ == right.type_ && left.what_ == right.what_;
    }
};

struct std_failure_key_hash final {
    [[nodiscard]] std::size_t operator()(const std_failure_key& key) const noexcept {
        std::size_t seed = key.type_.hash_code();
        seed ^= std::hash<std::string_view>{}(key.what_) + 0x9e3779b9U + (seed << 6U) + (seed >> 2U);
        return seed;
    }
};

[[nodiscard]] std::optional<std_failure_key> classify_failure(const std::exception_ptr& failure) {
    if (failure == nullptr) {
        return std::nullopt;
    }
    try {
        std::rethrow_exception(failure);
    } catch (const std::system_error& error) {
        const char* const text = error.what();
        std::string what_text = text != nullptr ? std::string(text) : std::string{};
        std::string detail = system_error_text(error);
        return std_failure_key{std::type_index(typeid(error)), std::move(what_text), std::move(detail)};
    } catch (const std::exception& error) {
        const char* const text = error.what();
        std::string what_text = text != nullptr ? std::string(text) : std::string{};
        return std_failure_key{std::type_index(typeid(error)), what_text, what_text};
    } catch (...) {
        return std::nullopt;
    }
}

struct failure_summary_group final {
    std::exception_ptr first_;
    std::string detail_;
    std::size_t count_{0};
};

}  // namespace

worker_group::~worker_group() {
    for (auto* member : members_) {
        member->unbind_group(*this);
    }
}

void worker_group::add(worker_runtime& member) {
    const std::lock_guard lock(mutex_);
    if (sealed_ || stopping_) {
        throw std::logic_error("worker group members must be added before start or stop");
    }
    members_.push_back(&member);
    try {
        member.bind_group(*this);
    } catch (...) {
        members_.pop_back();
        throw;
    }
}

void worker_group::launch() {
    seal();
    try {
        (void)launch_members();
    } catch (...) {
        const auto launch_failure = std::current_exception();
        (void)join(launch_failure);
        std::rethrow_exception(launch_failure);
    }
}

bool worker_group::start() {
    seal();
    try {
        if (!launch_members()) {
            return settle(false, startup_phase::ready);
        }
        if (!wait_for_members(startup_phase::ready)) {
            return false;
        }
        const std::lock_guard lock(mutex_);
        ready_ = true;
        return true;
    } catch (...) {
        rethrow_phase_failure(std::current_exception());
    }
}

bool worker_group::serve() {
    {
        const std::lock_guard lock(mutex_);
        if (!ready_) {
            throw std::logic_error("worker group must be ready before it serves");
        }
        if (serve_requested_) {
            throw std::logic_error("worker group can only serve once");
        }
        serve_requested_ = true;
    }
    try {
        for (auto* member : members_) {
            if (stop_requested()) {
                return settle(false, startup_phase::serving);
            }
            member->request_serve();
        }
        return wait_for_members(startup_phase::serving);
    } catch (...) {
        rethrow_phase_failure(std::current_exception());
    }
}

void worker_group::member_failed(worker_runtime& member, std::exception_ptr failure) noexcept {
    {
        const std::lock_guard lock(mutex_);
        if (!failure_) {
            failure_ = std::move(failure);
            failed_member_ = &member;
        }
    }
    request_stop();
}

void worker_group::member_stopping() noexcept {
    {
        const std::lock_guard lock(mutex_);
        // A member already reached by a group stop must not fan it out again.
        if (stopping_) {
            return;
        }
        member_stopped_ = true;
    }
    request_stop();
}

void worker_group::request_stop() noexcept {
    bool dispatch = false;
    {
        const std::lock_guard lock(mutex_);
        if (!stopping_) {
            stopping_ = true;
            stop_dispatching_ = true;
            dispatch = true;
        }
    }
    // Publish group stop before notifying members, which can reenter it.
    // Every caller closes admission on all members; repeats are nonwaiting
    // even while the winning dispatch is notifying an earlier member.
    for (auto* member : members_) {
        member->request_stop();
    }
    if (!dispatch) {
        return;
    }
    const std::lock_guard lock(mutex_);
    stop_dispatching_ = false;
    // Notify before releasing the mutex: a waking join may retire this owner.
    stop_changed_.notify_all();
}

bool worker_group::stop_requested() const noexcept {
    const std::lock_guard lock(mutex_);
    return stopping_;
}

const char* worker_group::join_rejection() const noexcept {
    const std::lock_guard lock(mutex_);
    for (const auto* member : members_) {
        const auto& worker = member->worker();
        if (worker.is_current()) {
            return "cannot join a worker group from one of its members";
        }
        const auto* dispatcher = detail::worker_dispatcher::of(worker);
        if (dispatcher->notifying_shutdown_on_current_thread()) {
            return "cannot join a worker group while notifying one of its members to stop";
        }
        if (detail::join_dependency<detail::worker_dispatcher>::contains(*dispatcher)) {
            return "cannot join a worker group while posting to one of its members";
        }
    }
    // Exception diagnostics can run user code before the join result is published.
    return joining_thread_ == std::this_thread::get_id() ? "cannot reenter a worker group join on its joining thread" : nullptr;
}

std::exception_ptr worker_group::join(std::exception_ptr primary) noexcept {
    if (const auto* self_join_message = join_rejection()) {
        try {
            return std::make_exception_ptr(std::logic_error(self_join_message));
        } catch (...) {
            return std::current_exception();
        }
    }
    return join_members(std::move(primary));
}

std::exception_ptr worker_group::join_members(std::exception_ptr primary) noexcept {
    request_stop();
    {
        std::unique_lock lock(mutex_);
        stop_changed_.wait(lock, [this] {
            return !stop_dispatching_ && joining_thread_ == std::thread::id{};
        });
        if (joined_) {
            return join_failure_;
        }
        joining_thread_ = std::this_thread::get_id();
    }
    for (auto* member : members_) {
        try {
            member->join();
        } catch (...) {
            // The lifecycle caller cannot recover a partially joined group.
            std::terminate();
        }
    }
    // Freeze the member failures before selecting or describing any. A
    // concurrent report that passed this gate holds its member's lifecycle
    // mutex, so recorded_failure() below cannot miss its publication.
    failure_admission_closed_.store(true, std::memory_order_release);
    // The returned failure is settled before any report, so it is never also
    // reported here: the caller's primary, else the first member failure in
    // registration order.
    if (primary == nullptr) {
        for (auto* member : members_) {
            if (auto failure = member->recorded_failure(); failure != nullptr) {
                primary = std::move(failure);
                break;
            }
        }
    }
    // Workers commonly fail for one shared cause (an unreachable dependency),
    // so equivalent failures collapse into a single line with their count.
    // Each member's failure is read once with ownership: it is returned as the
    // primary, collapsed into it, or reported here.
    std::size_t index = 0;
    std::vector<failure_summary_group> groups;
    try {
        // Compute primary_key lazily so a single-failure pool never invokes primary's what() twice.
        std::optional<std::optional<std_failure_key>> primary_key;
        std::unordered_map<std_failure_key, std::size_t, std_failure_key_hash> keyed_groups;
        std::vector<std::size_t> unkeyed_groups;
        for (; index != members_.size(); ++index) {
            const auto failure = members_[index]->observe_failure();
            if (failure == nullptr || failure == primary) {
                continue;
            }
            if (!primary_key.has_value()) {
                primary_key.emplace(classify_failure(primary));
            }
            if (auto key = classify_failure(failure); key.has_value()) {
                if (primary_key->has_value() && *key == **primary_key) {
                    continue;
                }
                std::string detail = std::move(key->report_detail_);
                const auto [it, inserted] = keyed_groups.emplace(std::move(*key), groups.size());
                if (inserted) {
                    groups.push_back({failure, std::move(detail), 1});
                } else {
                    ++groups[it->second].count_;
                }
            } else {
                bool matched = false;
                for (const auto group_index : unkeyed_groups) {
                    if (groups[group_index].first_ == failure) {
                        ++groups[group_index].count_;
                        matched = true;
                        break;
                    }
                }
                if (!matched) {
                    unkeyed_groups.push_back(groups.size());
                    groups.push_back({failure, std::string("unknown exception"), 1});
                }
            }
        }
        for (const auto& group : groups) {
            detail::report_unhandled_failure_detail("additional worker", group.detail_, group.count_);
        }
    } catch (...) {
        for (const auto& group : groups) {
            report_unhandled_failure("additional worker", group.first_, group.count_);
        }
        for (; index != members_.size(); ++index) {
            const auto failure = members_[index]->observe_failure();
            if (failure != nullptr && !equivalent_failures(failure, primary)) {
                report_unhandled_failure("additional worker", failure, 1);
            }
        }
    }
    const std::lock_guard lock(mutex_);
    join_failure_ = std::move(primary);
    joining_thread_ = {};
    joined_ = true;
    stop_changed_.notify_all();
    return join_failure_;
}

void worker_group::seal() {
    const std::lock_guard lock(mutex_);
    if (sealed_) {
        throw std::logic_error("worker group can only be started once");
    }
    sealed_ = true;
}

bool worker_group::launch_members() {
    for (auto* member : members_) {
        // A concurrent stop can still win the runtime's launch transition
        // after the group check; start() then returns false.
        if (stop_requested() || !member->start()) {
            return false;
        }
    }
    return true;
}

void worker_group::wait_for_stop_dispatch() noexcept {
    std::unique_lock lock(mutex_);
    stop_changed_.wait(lock, [this] {
        return !stop_dispatching_;
    });
}

void worker_group::rethrow_phase_failure(std::exception_ptr fallback) {
    request_stop();
    wait_for_stop_dispatch();
    auto failure = observe_phase_failure();
    std::rethrow_exception(failure ? failure : std::move(fallback));
}

std::exception_ptr worker_group::observe_phase_failure() noexcept {
    std::exception_ptr failure;
    worker_runtime* member = nullptr;
    {
        const std::lock_guard lock(mutex_);
        failure = failure_;
        member = failed_member_;
    }
    if (member != nullptr) {
        // A phase waiter may be on a different, healthy member. Observe only
        // the exception actually delivered, preserving other failure reports.
        static_cast<void>(member->observe_failure());
    }
    return failure;
}

bool worker_group::wait_for_members(startup_phase phase) {
    const auto wait = phase == startup_phase::ready ? &worker_runtime::wait_until_ready : &worker_runtime::wait_until_serving;
    for (auto* member : members_) {
        if (!settle((member->*wait)(), phase)) {
            return false;
        }
    }
    return settle(true, phase);
}

bool worker_group::settle(bool reached, startup_phase phase) {
    bool was_stopping = false;
    {
        const std::lock_guard lock(mutex_);
        was_stopping = stopping_;
        if (reached && !stopping_ && !failure_) {
            return true;
        }
    }
    request_stop();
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

}  // namespace ruvia
