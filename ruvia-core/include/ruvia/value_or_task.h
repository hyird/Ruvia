#pragma once

#include <concepts>
#include <coroutine>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>

#include "ruvia/detail/cold_wait.h"
#include "ruvia/task.h"

namespace ruvia {

// A synchronous fast path and a cold task share one await expression. Keep the
// value in place until extraction; the deferred path uses the task's own
// awaiter, including its capability check, symmetric transfer and retirement.
template <typename t_type>
    requires(std::same_as<t_type, void> || (std::is_object_v<t_type> && std::same_as<t_type, std::remove_cv_t<t_type>> && std::move_constructible<t_type>))
class [[nodiscard]] value_or_task final {
    using stored_value = std::conditional_t<std::is_void_v<t_type>, std::monostate, t_type>;

    struct started final {
        explicit started(task<t_type>&& source) :
            operation_(std::move(source).operator co_await()) {}
        task_awaiter<t_type> operation_;
    };

    struct deferred final {
        explicit deferred(task<t_type>&& source) noexcept :
            source_(std::move(source)) {}

        // Validation precedes ownership transfer. On an affinity error the
        // cold frame must stay here for retirement on its original worker.
        task<t_type> source_;
        std::optional<started> active_;
    };

    struct spent final {};
    using storage_type = std::variant<stored_value, deferred, spent>;

    // Retire even if extracting the value throws. A named operation can
    // outlive its await expression, but its completed task frame must not.
    struct retirement final {
        storage_type& state_;
        ~retirement() {
            state_.template emplace<spent>();
        }
    };

    static storage_type take_cold(storage_type& state) {
        const retirement retire{state};
        if (auto* pending = std::get_if<deferred>(&state)) {
            return storage_type(std::in_place_type<deferred>, std::move(pending->source_));
        }
        return storage_type(std::in_place_index<0>, std::move(std::get<0>(state)));
    }

public:
    using value_type = t_type;

    value_or_task() noexcept
        requires std::is_void_v<t_type>
    = default;

    template <typename input_type>
        requires(std::same_as<std::remove_cvref_t<input_type>, t_type> && std::constructible_from<t_type, input_type&&>)
    value_or_task(input_type&& value) noexcept(std::is_nothrow_constructible_v<t_type, input_type&&>) :
        state_(std::in_place_index<0>, std::forward<input_type>(value)) {}

    value_or_task(task<t_type>&& source) noexcept :
        state_(std::in_place_type<deferred>, std::move(source)) {}

    value_or_task(const value_or_task&) = delete;
    value_or_task& operator=(const value_or_task&) = delete;
    value_or_task(value_or_task&& other) noexcept(std::is_nothrow_move_constructible_v<stored_value>) :
        wait_(std::move(other.wait_)),
        state_(take_cold(other.state_)) {}
    value_or_task& operator=(value_or_task&&) = delete;
    void operator&() const = delete;

    [[nodiscard]] bool ready() const noexcept {
        return state_.index() == 0;
    }

    [[nodiscard]] bool await_ready() {
        wait_.start();
        return ready();
    }

    [[nodiscard]] std::coroutine_handle<> await_suspend(std::coroutine_handle<> continuation) {
        auto& pending = std::get<deferred>(state_);
        auto& active = pending.active_.emplace(std::move(pending.source_));
        // A symmetric transfer starts only after we return the handle. A
        // failed start above or below never publishes the continuation.
        const auto next = active.operation_.await_suspend(continuation);
        wait_.suspend();
        return next;
    }

    [[nodiscard]] t_type await_resume()
        requires(!std::is_void_v<t_type>)
    {
        return resume();
    }

    void await_resume()
        requires std::is_void_v<t_type>
    {
        resume();
    }

private:
    t_type resume() {
        wait_.resume();
        const retirement retire{state_};
        if (auto* pending = std::get_if<deferred>(&state_)) {
            return pending->active_->operation_.await_resume();
        }
        if constexpr (!std::is_void_v<t_type>) {
            return std::move(std::get<0>(state_));
        }
    }

    detail::cold_wait wait_;
    storage_type state_;
};

}  // namespace ruvia
