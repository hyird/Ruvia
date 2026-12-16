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

#include "event_loop_state.h"
#include "fnv1a.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/failure_report.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_runtime.h"
#include "worker_capacity.h"

namespace ruvia {

namespace {

std::size_t default_loop_count() noexcept {
    return (std::max)(std::size_t{1}, static_cast<std::size_t>(std::thread::hardware_concurrency()));
}

}  // namespace

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
struct worker_pool::impl_type final {
    explicit impl_type(worker_pool_options options);
    void bind_callbacks(const std::shared_ptr<impl_type>& self);
    void report_failure(detail::event_loop_state& loop, std::exception_ptr failure) noexcept;
    void request_stop() noexcept;
    [[nodiscard]] std::exception_ptr join() noexcept;
    [[nodiscard]] const char* join_rejection() const noexcept;

    std::shared_ptr<blocking_pool> owned_blocking_pool_;
    std::vector<std::shared_ptr<detail::event_loop_state>> loops_;
    worker_group group_;
    std::atomic_bool all_loops_stopped_{false};
    std::mutex failure_mutex_;
    bool joined_{false};
    alignas(64) std::atomic<std::size_t> next_index_{0};
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

worker_pool::impl_type::impl_type(worker_pool_options options) {
    const auto count = options.loop_count_ == 0 ? default_loop_count() : options.loop_count_;
    const detail::worker_queue_capacity capacity(options.queue_capacity_);
    const auto pool = detail::resolve_blocking_pool(options.blocking_pool_);
    if (const auto* const owner = std::get_if<std::shared_ptr<blocking_pool>>(&pool)) {
        owned_blocking_pool_ = *owner;
    }
    loops_.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        loops_.push_back(std::make_shared<detail::event_loop_state>(capacity.value(), options.io_policy_, pool));
        loops_.back()->install_shutdown_registration();
    }
}

void worker_pool::impl_type::bind_callbacks(const std::shared_ptr<impl_type>& self) {
    const std::weak_ptr<impl_type> weak_owner = self;
    for (const auto& loop : loops_) {
        const std::weak_ptr<detail::event_loop_state> weak_loop = loop;
        loop->failure_sink_ = [weak_owner, weak_loop](std::exception_ptr failure) noexcept {
            if (const auto owner = weak_owner.lock()) {
                if (const auto locked_loop = weak_loop.lock()) {
                    owner->report_failure(*locked_loop, std::move(failure));
                    return;
                }
            }
            report_unhandled_failure("event loop failure after pool retirement", std::move(failure));
        };
        auto* const stable_runtime = &loop->owned_runtime();
        stable_runtime->configure({
            .stop_admission_ = [weak_loop, stable_runtime]() noexcept {
            if (const auto locked_loop = weak_loop.lock()) {
                locked_loop->complete_stop_admission();
            } else {
                // Construction rollback can destroy an unpublished
                // state before its core owner drains this control.
                stable_runtime->finalize();
            }
        },
        });
        group_.add(*stable_runtime);
    }
}

void worker_pool::impl_type::report_failure(detail::event_loop_state& loop, std::exception_ptr failure) noexcept {
    if (!failure) {
        return;
    }
    if (group_.failure_admission_closed_.load(std::memory_order_acquire)) {
        report_unhandled_failure("event loop failure after pool retirement", std::move(failure));
        return;
    }
    if (!loop.owned_runtime().fail(failure)) {
        if (group_.failure_admission_closed_.load(std::memory_order_acquire)) {
            report_unhandled_failure("event loop failure after pool retirement", std::move(failure));
        } else if (!equivalent_failures(failure, loop.recorded_failure())) {
            report_unhandled_failure("additional event loop failure", std::move(failure));
        }
    }
    request_stop();
}

void worker_pool::impl_type::request_stop() noexcept {
    if (all_loops_stopped_.load(std::memory_order_acquire)) {
        return;
    }
    group_.request_stop();
    for (const auto& loop : loops_) {
        loop->stop();
    }
    all_loops_stopped_.store(true, std::memory_order_release);
}

std::exception_ptr worker_pool::impl_type::join() noexcept {
    auto failure = group_.join_members(nullptr);
    for (const auto& loop : loops_) {
        loop->dispatcher_.wait_for_reservations();
    }
    const std::lock_guard lock(failure_mutex_);
    if (joined_) {
        return nullptr;
    }
    joined_ = true;
    return failure;
}

const char* worker_pool::impl_type::join_rejection() const noexcept {
    if (const auto* rejection = group_.join_rejection()) {
        return rejection;
    }
    return owned_blocking_pool_ ? detail::blocking_pool_access::join_rejection(*owned_blocking_pool_) : nullptr;
}

worker_pool::worker_pool(worker_pool_options options) :
    impl_(std::make_shared<impl_type>(options)) {
    impl_->bind_callbacks(impl_);
}

worker_pool::~worker_pool() {
    if (impl_->join_rejection() != nullptr) {
        std::terminate();
    }
    impl_->request_stop();
    const auto failure = impl_->join();
    if (impl_->owned_blocking_pool_) {
        impl_->owned_blocking_pool_->join();
    }
    if (failure) {
        // Destroying a pool that was never joined explicitly makes this the
        // only place its first failure is ever observed, and a destructor
        // cannot rethrow it further. Report rather than end here.
        report_unhandled_failure("event loop pool", failure);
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
    impl_->request_stop();
    const auto failure = impl_->join();
    if (impl_->owned_blocking_pool_) {
        impl_->owned_blocking_pool_->join();
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
}

std::size_t worker_pool::loop_count() const noexcept {
    return impl_->loops_.size();
}

event_loop_ref worker_pool::loop(std::size_t index) const {
    if (index >= impl_->loops_.size()) {
        throw std::out_of_range("event loop index is out of range");
    }
    return event_loop_ref(impl_->loops_[index]);
}

event_loop_ref worker_pool::next_loop() noexcept {
    const auto index = impl_->next_index_.fetch_add(1, std::memory_order_relaxed);
    return event_loop_ref(impl_->loops_[index % impl_->loops_.size()]);
}

event_loop_ref worker_pool::loop_for(std::uint64_t key) const noexcept {
    return event_loop_ref(impl_->loops_[key % impl_->loops_.size()]);
}

std::uint64_t worker_selection_hash(std::string_view key) noexcept {
    return detail::fnv1a_accumulate(detail::fnv1a_offset_basis, key);
}

event_loop_ref worker_pool::loop_for(std::string_view key) const noexcept {
    return loop_for(worker_selection_hash(key));
}

}  // namespace ruvia
