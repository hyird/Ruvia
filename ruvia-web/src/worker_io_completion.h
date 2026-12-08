#pragma once

#include <coroutine>
#include <cstddef>
#include <system_error>

#include "ruvia/asio_bridge.h"
#include "ruvia/duplex_byte_transport.h"
#include "ruvia/suspend_race.h"

namespace ruvia::detail {

// The initiating operation and its completion both run on the owning Worker.
// An inline completion publishes only its result; a later one resumes the waiter.
class worker_io_completion final {
public:
    [[nodiscard]] duplex_io_completion callback() & noexcept {
        return {this, &complete};
    }
    duplex_io_completion callback() && = delete;

    [[nodiscard]] bool suspend(std::coroutine_handle<> continuation) noexcept {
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

}  // namespace ruvia::detail
