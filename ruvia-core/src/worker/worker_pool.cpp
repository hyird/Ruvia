#include "ruvia/worker_pool.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "event_loop/worker_loop_gate.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/detail/worker_capacity.h"
#include "ruvia/failure_report.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_runtime.h"
#include "worker/worker_dispatcher.h"

namespace ruvia {

namespace {

std::size_t default_worker_count() noexcept {
    return (std::max)(std::size_t{1}, static_cast<std::size_t>(std::thread::hardware_concurrency()));
}

}  // namespace

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
struct worker_pool::impl_type final {
    explicit impl_type(worker_pool_options options) {
        const auto count = options.worker_count_ == 0 ? default_worker_count() : options.worker_count_;
        const detail::worker_queue_capacity capacity(options.queue_capacity_);
        const auto pool = detail::resolve_blocking_pool(options.blocking_pool_);
        if (const auto* const owner = std::get_if<std::shared_ptr<blocking_pool>>(&pool)) {
            owned_blocking_pool_ = *owner;
        }
        auto* const raw_pool = detail::observe_blocking_pool(pool);
        workers_.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            workers_.push_back(std::make_unique<worker_runtime>(worker_runtime_options{
                .queue_capacity_ = capacity.value(),
                .io_policy_ = options.io_policy_,
                .blocking_pool_ = raw_pool,
            }));
        }
    }

    void report_failure(worker_runtime& runtime, std::exception_ptr failure) noexcept {
        if (!failure) {
            return;
        }
        if (group_.failure_admission_closed()) {
            report_unhandled_failure("worker failure after pool retirement", std::move(failure));
            return;
        }
        if (!runtime.fail(failure)) {
            if (group_.failure_admission_closed()) {
                report_unhandled_failure("worker failure after pool retirement", std::move(failure));
            } else if (!equivalent_failures(failure, runtime.recorded_failure())) {
                report_unhandled_failure("additional worker failure", std::move(failure));
            }
        }
        request_stop();
    }

    void request_stop() noexcept {
        if (all_workers_stopped_.load(std::memory_order_acquire)) {
            return;
        }
        group_.request_stop();
        all_workers_stopped_.store(true, std::memory_order_release);
    }

    [[nodiscard]] std::exception_ptr stop_and_join() noexcept {
        request_stop();
        auto failure = group_.join_members(nullptr);
        for (const auto& runtime : workers_) {
            runtime->dispatcher().wait_for_reservations();
        }
        {
            const std::lock_guard lock(failure_mutex_);
            if (joined_) {
                failure = nullptr;
            } else {
                joined_ = true;
            }
        }
        if (owned_blocking_pool_) {
            owned_blocking_pool_->join();
        }
        return failure;
    }

    [[nodiscard]] const char* join_rejection() const noexcept {
        if (const auto* rejection = group_.join_rejection()) {
            return rejection;
        }
        return owned_blocking_pool_ ? detail::blocking_pool_access::join_rejection(*owned_blocking_pool_) : nullptr;
    }

    // Declared before workers_ so an owned blocking_pool outlives its workers.
    std::shared_ptr<blocking_pool> owned_blocking_pool_;
    std::vector<std::unique_ptr<worker_runtime>> workers_;
    worker_group group_;
    std::atomic_bool all_workers_stopped_{false};
    std::mutex failure_mutex_;
    bool joined_{false};
    alignas(64) std::atomic<std::size_t> next_index_{0};
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

worker_pool::worker_pool(worker_pool_options options) :
    impl_(std::make_shared<impl_type>(options)) {
    const std::weak_ptr<impl_type> weak_owner = impl_;
    for (const auto& runtime : impl_->workers_) {
        auto* const raw_runtime = runtime.get();
        raw_runtime->set_external_failure_sink([weak_owner, raw_runtime](std::exception_ptr failure) noexcept {
            if (const auto owner = weak_owner.lock()) {
                owner->report_failure(*raw_runtime, std::move(failure));
                return;
            }
            report_unhandled_failure("worker failure after pool retirement", std::move(failure));
        });
        impl_->group_.add(*raw_runtime);
    }
}

worker_pool::~worker_pool() {
    if (impl_->join_rejection() != nullptr) {
        std::terminate();
    }
    if (const auto failure = impl_->stop_and_join()) {
        report_unhandled_failure("worker pool", failure);
    }
}

void worker_pool::start() {
    impl_->group_.launch();
}

void worker_pool::request_stop() noexcept {
    impl_->request_stop();
}

void worker_pool::join() {
    if (const auto* rejection = impl_->join_rejection()) {
        throw std::logic_error(rejection);
    }
    if (const auto failure = impl_->stop_and_join()) {
        std::rethrow_exception(failure);
    }
}

std::size_t worker_pool::worker_count() const noexcept {
    return impl_->workers_.size();
}

worker_ref worker_pool::worker(std::size_t index) const {
    if (index >= impl_->workers_.size()) {
        throw std::out_of_range("worker index is out of range");
    }
    return impl_->workers_[index]->worker();
}

worker_ref worker_pool::next_worker() noexcept {
    const auto index = impl_->next_index_.fetch_add(1, std::memory_order_relaxed);
    return impl_->workers_[index % impl_->workers_.size()]->worker();
}

worker_ref worker_pool::worker_for(std::uint64_t key) const noexcept {
    return impl_->workers_[key % impl_->workers_.size()]->worker();
}

std::uint64_t worker_selection_hash(std::string_view key) noexcept {
    std::uint64_t hash = 14695981039346656037ULL;
    for (const char byte : key) {
        hash = (hash ^ static_cast<unsigned char>(byte)) * 1099511628211ULL;
    }
    return hash;
}

worker_ref worker_pool::worker_for(std::string_view key) const noexcept {
    return worker_for(worker_selection_hash(key));
}

}  // namespace ruvia
