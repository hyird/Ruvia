#pragma once

#include <coroutine>
#include <cstddef>
#include <exception>
#include <system_error>
#include <type_traits>
#include <utility>

#include "ruvia/asio_completion.h"
#include "ruvia/suspend_race.h"
#include "ruvia/worker_ref.h"
#include "transport/duplex_byte_transport.h"

namespace ruvia::detail {

// The operation holds the callback and invokes it once on the initiating Worker.
// An inline completion publishes only its result; a later one resumes the waiter.
class worker_io_completion final {
public:
    worker_io_completion() = default;
    worker_io_completion(const worker_io_completion&) = delete;
    worker_io_completion& operator=(const worker_io_completion&) = delete;
    worker_io_completion(worker_io_completion&&) = delete;
    worker_io_completion& operator=(worker_io_completion&&) = delete;

    ~worker_io_completion() {
        if (state_.unconsumed_after_suspend()) {
            std::terminate();
        }
    }

    template <typename initiate_type>
    [[nodiscard]] bool start_and_suspend(std::coroutine_handle<> continuation, initiate_type&& initiate) & {
        std::forward<initiate_type>(initiate)(duplex_io_completion{this, &complete});
        return state_.suspend(continuation);
    }

    [[nodiscard]] asio_completion<std::size_t> take_value() noexcept {
        return state_.take_value();
    }

private:
    static void complete(void* raw, std::error_code error, std::size_t bytes) {
        auto& state = static_cast<worker_io_completion*>(raw)->state_;
        if (state.complete(asio_completion<std::size_t>(error, bytes))) {
            state.continuation().resume();
        }
    }

    suspend_race_state<asio_completion<std::size_t>> state_;
};

template <typename initiate_type>
class [[nodiscard]] worker_io_awaiter final {
public:
    explicit worker_io_awaiter(initiate_type initiate) noexcept(std::is_nothrow_move_constructible_v<initiate_type>) :
        initiate_(std::move(initiate)) {}

    worker_io_awaiter(const worker_io_awaiter&) = delete;
    worker_io_awaiter& operator=(const worker_io_awaiter&) = delete;
    worker_io_awaiter(worker_io_awaiter&&) = delete;
    worker_io_awaiter& operator=(worker_io_awaiter&&) = delete;
    void operator&() const = delete;

    [[nodiscard]] bool await_ready() const noexcept {
        return false;
    }

    [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) {
        return completion_.start_and_suspend(continuation, initiate_);
    }

    [[nodiscard]] asio_completion<std::size_t> await_resume() noexcept {
        return completion_.take_value();
    }

private:
    initiate_type initiate_;
    worker_io_completion completion_;
};

// Defers the awaiting coroutine to a subsequent turn on `worker_`.
struct worker_turn final {
    explicit worker_turn(const worker_ref& worker_value) noexcept :
        worker_(worker_value) {}
    worker_turn(worker_ref&&) = delete;
    const worker_turn* operator&() const = delete;
    worker_turn* operator&() = delete;

    [[nodiscard]] bool await_ready() const noexcept {
        return false;
    }
    void await_suspend(std::coroutine_handle<> continuation) const noexcept {
        worker_.defer_resume(continuation);
    }
    void await_resume() const noexcept {}

    const worker_ref& worker_;
};

}  // namespace ruvia::detail
