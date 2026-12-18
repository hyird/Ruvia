#pragma once

#include <array>
#include <exception>
#include <filesystem>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>

#include <asio/io_context.hpp>

#if defined(ASIO_HAS_IOCP)
#include <forward_list>
#include <mutex>
#endif

#include "ruvia/asio_bridge.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"

namespace ruvia::test {

#ifndef RUVIA_TEST_THROWS_ON_DEFINED
#define RUVIA_TEST_THROWS_ON_DEFINED
template <typename fn_type>
[[nodiscard]] inline bool throws_on(fn_type&& fn) {
    try {
        fn();
        return false;
    } catch (const std::exception&) {
        return true;
    }
}
#endif

#if defined(ASIO_HAS_IOCP)
// Avoid rapid IOCP timer-service teardown between cases. Destroy the retained
// contexts at process shutdown, after the test workers have joined.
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

// Start roots on their handle's owner and drain every root. The roots use
// their own stop sources when exercising cancellation.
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

// The root task holds the loop's retirement open, so a test may stop the
// attachment while its roots still run; the loop retires once they joined.
template <std::size_t count>
[[nodiscard]] inline task<void> join_worker_tasks_then_stop(event_loop_attachment& attachment, const worker_ref& worker, std::array<task<void>, count> tasks, bool& joined) {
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

// Runs the roots on the attached loop, stops the attachment once they have
// joined, and drives the context until the loop retires.
template <typename... task_types>
inline void run_worker_tasks(event_loop_attachment& attachment, task_types&&... tasks) {
    bool joined = false;
    const auto loop = attachment.loop();
    auto root = loop.submit(join_worker_tasks_then_stop(attachment, loop.worker(), std::array<task<void>, sizeof...(task_types)>{std::forward<task_types>(tasks)...}, joined)).take_value();
    attachment.run();
    if (!joined) {
        throw std::logic_error("worker owner stopped before root tasks joined");
    }
    std::move(root).take_value();
}

// Attaches an io_context, runs a single coroutine factory on its worker,
// requests stop on exit (normal or exceptional), drains the loop, and rethrows.
template <typename factory_type>
inline void run_on_loop(factory_type&& factory, event_loop_attachment_options options = {.queue_capacity_ = 8}) {
    decltype(auto) io = new_test_io_context();
    event_loop_attachment attachment(io, std::move(options));
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    auto invoke = [&]() -> task<void> {
        if constexpr (std::is_invocable_v<factory_type&, asio::io_context&, event_loop_attachment&, const event_loop_ref&, const worker_ref&>) {
            return factory(io, attachment, loop, worker);
        } else if constexpr (std::is_invocable_v<factory_type&, asio::io_context&, const event_loop_ref&, const worker_ref&>) {
            return factory(io, loop, worker);
        } else if constexpr (std::is_invocable_v<factory_type&, const event_loop_ref&, const worker_ref&>) {
            return factory(loop, worker);
        } else {
            return factory(loop);
        }
    };
    run_worker_tasks(attachment, invoke());
}

}  // namespace ruvia::test
