#pragma once

#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>

#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <gtest/gtest.h>

#if defined(ASIO_HAS_IOCP)
#include <forward_list>
#include <mutex>
#endif

#include "ruvia/asio_bridge.h"
#include "ruvia/function_ref.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_ref.h"

namespace ruvia::test {

#if defined(ASIO_HAS_IOCP)
[[nodiscard]] inline asio::io_context& new_test_io_context() {
    static std::forward_list<asio::io_context> retained;
    static std::mutex mutex;
    std::forward_list<asio::io_context> pending;
    auto& io = pending.emplace_front();
    std::lock_guard lock(mutex);
    retained.splice_after(retained.before_begin(), pending);
    return io;
}
#else
[[nodiscard]] inline asio::io_context new_test_io_context() {
    return asio::io_context{};
}
#endif

class scoped_temp_directory final {
public:
    explicit scoped_temp_directory(std::string_view prefix = "ruvia-test") {
        const std::filesystem::path root(RUVIA_TEST_TEMP_ROOT);
        std::filesystem::create_directories(root);
        std::random_device random;
        for (int attempt = 0; attempt != 100; ++attempt) {
            auto candidate = root / (std::string(prefix) + "-" + std::to_string(random()) + "-" + std::to_string(random()));
            if (std::filesystem::create_directory(candidate)) {
                path_ = std::move(candidate);
                return;
            }
        }
        throw std::runtime_error("cannot create test directory");
    }

    scoped_temp_directory(const scoped_temp_directory&) = delete;
    scoped_temp_directory& operator=(const scoped_temp_directory&) = delete;

    ~scoped_temp_directory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept {
        return path_;
    }

private:
    std::filesystem::path path_;
};

template <std::size_t count>
[[nodiscard]] inline task<void> join_worker_tasks(const worker_ref& worker, std::array<task<void>, count> tasks) {
    task_group scope(worker);
    std::exception_ptr failure;
    try {
        for (auto& root : tasks) {
            scope.spawn(std::move(root));
        }
    } catch (...) {
        failure = std::current_exception();
    }
    co_await scope.join();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

template <std::size_t count>
[[nodiscard]] inline task<void> join_worker_tasks_then_stop(worker_attachment& attachment, const worker_ref& worker, std::array<task<void>, count> tasks, bool& joined) {
    std::exception_ptr failure;
    try {
        co_await join_worker_tasks(worker, std::move(tasks));
    } catch (...) {
        failure = std::current_exception();
    }
    joined = true;
    attachment.request_stop();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

template <typename... task_types>
inline void run_worker_tasks(worker_attachment& attachment, task_types&&... tasks) {
    bool joined = false;
    const auto worker = attachment.worker();
    auto root = worker.submit(join_worker_tasks_then_stop(attachment, worker, std::array<task<void>, sizeof...(task_types)>{std::forward<task_types>(tasks)...}, joined)).take_value();
    attachment.run();
    if (!joined) {
        throw std::logic_error("worker owner stopped before root tasks joined");
    }
    std::move(root).take_value();
}

struct handoff_worker final {
    explicit handoff_worker(std::size_t capacity = 8, blocking_pool* pool = nullptr) :
        attachment_(io_, {.queue_capacity_ = capacity, .blocking_pool_ = pool}) {}

    explicit handoff_worker(worker_attachment_options options) :
        attachment_(io_, std::move(options)) {}

    void poll_as_runner() {
        const worker_runner_guard runner(attachment_);
        io_.poll();
    }

    void stop_and_run() {
        attachment_.request_stop();
        attachment_.run();
    }

    asio::io_context io_;
    worker_attachment attachment_;
    const worker_ref worker_{attachment_.worker()};
};

// Runs a task factory on a fresh io_context + worker_attachment via run_worker_tasks().
template <typename fn_type>
inline void run_on_io_loop(fn_type&& fn, std::size_t capacity = 8, blocking_pool* pool = nullptr) {
    decltype(auto) io = new_test_io_context();
    worker_attachment attachment(io, {.queue_capacity_ = capacity, .blocking_pool_ = pool});
    const auto worker = attachment.worker();
    if constexpr (std::invocable<fn_type, worker_attachment&, const worker_ref&>) {
        run_worker_tasks(attachment, std::forward<fn_type>(fn)(attachment, worker));
    } else if constexpr (std::invocable<fn_type, asio::io_context&, worker_attachment&, const worker_ref&>) {
        run_worker_tasks(attachment, std::forward<fn_type>(fn)(io, attachment, worker));
    } else if constexpr (std::invocable<fn_type, asio::io_context&, const worker_ref&>) {
        run_worker_tasks(attachment, std::forward<fn_type>(fn)(io, worker));
    } else {
        run_worker_tasks(attachment, std::forward<fn_type>(fn)(worker));
    }
}

// Posts a synchronous callback onto a fresh io_context and drives attachment.run().
// Callbacks taking only (const worker_ref&) auto-stop the attachment upon return.
template <typename fn_type>
inline void post_on_io_loop(fn_type&& fn, std::size_t capacity = 8) {
    handoff_worker owner(capacity);
    asio::post(owner.io_, [&owner, callback = std::forward<fn_type>(fn)]() mutable {
        using cb_type = std::decay_t<fn_type>;
        if constexpr (std::invocable<cb_type&, asio::io_context&, worker_attachment&, const worker_ref&>) {
            callback(owner.io_, owner.attachment_, owner.worker_);
        } else if constexpr (std::invocable<cb_type&, worker_attachment&, const worker_ref&>) {
            callback(owner.attachment_, owner.worker_);
        } else {
            callback(owner.worker_);
            owner.attachment_.request_stop();
        }
    });
    owner.attachment_.run();
}

// Set the hook after constructing a cold offload to intervene only when the
// pool takes ownership. A rejected offload must never invoke its callable.
struct rejected_offload final {
    explicit rejected_offload(function_ref<void()>& on_transfer) :
        on_transfer_(on_transfer) {}

    rejected_offload(rejected_offload&& other) :
        on_transfer_(other.on_transfer_),
        capture_(std::move(other.capture_)) {
        if (on_transfer_) {
            on_transfer_();
        }
    }

    void operator()() const {
        ADD_FAILURE() << "rejected offload was executed";
    }

    function_ref<void()>& on_transfer_;
    std::shared_ptr<int> capture_{std::make_shared<int>(42)};
};

struct destroyed_probe final {
    explicit destroyed_probe(int& destroyed) noexcept :
        destroyed_(&destroyed) {}
    destroyed_probe(destroyed_probe&& other) noexcept :
        destroyed_(std::exchange(other.destroyed_, nullptr)) {}
    ~destroyed_probe() {
        if (destroyed_ != nullptr) {
            ++*destroyed_;
        }
    }

    int* destroyed_;
};

struct payload_tracker final {
    [[nodiscard]] std::size_t live() const noexcept {
        return allocations_ - deallocations_;
    }

    std::size_t allocations_{};
    std::size_t deallocations_{};
};

struct leave_probe final {
    int& count_;
    void notify() const noexcept {
        ++count_;
    }
    void mutate() noexcept {
        ++count_;
    }
};

template <typename t_type>
// Not final: Asio executors keep an allocator as an empty base.
struct counting_allocator {
    using value_type = t_type;

    explicit counting_allocator(payload_tracker& tracker) noexcept :
        tracker_(&tracker) {}
    template <typename other_type>
    counting_allocator(const counting_allocator<other_type>& other) noexcept :
        tracker_(other.tracker_) {}

    [[nodiscard]] t_type* allocate(std::size_t count) {
        ++tracker_->allocations_;
        return std::allocator<t_type>{}.allocate(count);
    }
    void deallocate(t_type* pointer, std::size_t count) noexcept {
        ++tracker_->deallocations_;
        std::allocator<t_type>{}.deallocate(pointer, count);
    }
    template <typename other_type>
    friend bool operator==(const counting_allocator& left, const counting_allocator<other_type>& right) noexcept {
        return left.tracker_ == right.tracker_;
    }

    payload_tracker* tracker_;
};

inline void arm_death_watchdog(std::chrono::seconds timeout = std::chrono::seconds(5)) {
    std::thread([timeout] {
        std::this_thread::sleep_for(timeout);
        std::_Exit(2);
    }).detach();
}

inline void exit_success_on_terminate() noexcept {
    std::set_terminate([] {
        std::_Exit(EXIT_SUCCESS);
    });
}

}  // namespace ruvia::test
