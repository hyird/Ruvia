#include "ruvia/worker_pool.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <variant>

#include "event_loop/event_loop_state.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/failure_report.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_runtime.h"

namespace ruvia {

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
struct worker_pool::impl_type final {
    explicit impl_type(const worker_pool_options& options) :
        blocking_pool_(detail::resolve_blocking_pool(options.blocking_pool_)) {
        const auto count = options.loop_count_ == 0 ? (std::max)(std::size_t{1}, static_cast<std::size_t>(std::thread::hardware_concurrency())) : options.loop_count_;
        const worker_runtime_options runtime_options{
            .queue_capacity_ = options.queue_capacity_,
            .io_policy_ = options.io_policy_,
            .blocking_pool_ = detail::observe_blocking_pool(blocking_pool_),
        };
        for (std::size_t i = 0; i < count; ++i) {
            group_.add(workers_.emplace_back(runtime_options));
        }
    }

    [[nodiscard]] std::exception_ptr stop_and_join() noexcept {
        auto failure = group_.join_members(nullptr);
        if (auto* pool = std::get_if<blocking_pool>(&blocking_pool_)) {
            pool->join();
        }
        // The group shares a stable result. Only one pool joiner rethrows it.
        if (failure && failure_observed_.exchange(true, std::memory_order_relaxed)) {
            return nullptr;
        }
        return failure;
    }

    [[nodiscard]] const char* join_rejection() const noexcept {
        if (const auto* rejection = group_.join_rejection()) {
            return rejection;
        }
        const auto* pool = std::get_if<blocking_pool>(&blocking_pool_);
        return pool ? detail::blocking_pool_access::join_rejection(*pool) : nullptr;
    }

    // Destruction unbinds the group before its address-stable members, then
    // releases their shared blocking resource, including on startup rollback.
    detail::event_loop_blocking_pool blocking_pool_;
    std::deque<worker_runtime> workers_;
    worker_group group_;
    std::atomic_bool failure_observed_{false};
    alignas(64) std::atomic<std::size_t> next_index_{0};
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

worker_pool::worker_pool(worker_pool_options options) :
    impl_(std::make_unique<impl_type>(options)) {}

worker_pool::~worker_pool() {
    if (impl_->join_rejection() != nullptr) {
        std::terminate();
    }
    if (const auto failure = impl_->stop_and_join()) {
        report_unhandled_failure("event loop pool", failure);
    }
}

void worker_pool::start() {
    impl_->group_.launch();
}

void worker_pool::request_stop() noexcept {
    impl_->group_.request_stop();
}

void worker_pool::join() {
    if (const auto* rejection = impl_->join_rejection()) {
        throw std::logic_error(rejection);
    }
    if (const auto failure = impl_->stop_and_join()) {
        std::rethrow_exception(failure);
    }
}

std::size_t worker_pool::loop_count() const noexcept {
    return impl_->workers_.size();
}

event_loop_ref worker_pool::loop(std::size_t index) const {
    if (index >= loop_count()) {
        throw std::out_of_range("event loop index is out of range");
    }
    return impl_->workers_[index].loop();
}

event_loop_ref worker_pool::next_loop() noexcept {
    return loop_for(impl_->next_index_.fetch_add(1, std::memory_order_relaxed));
}

event_loop_ref worker_pool::loop_for(std::uint64_t key) const noexcept {
    return impl_->workers_[key % loop_count()].loop();
}

std::uint64_t worker_selection_hash(std::string_view key) noexcept {
    std::uint64_t hash = 14695981039346656037ULL;
    for (const char byte : key) {
        hash = (hash ^ static_cast<unsigned char>(byte)) * 1099511628211ULL;
    }
    return hash;
}

event_loop_ref worker_pool::loop_for(std::string_view key) const noexcept {
    return loop_for(worker_selection_hash(key));
}

}  // namespace ruvia
