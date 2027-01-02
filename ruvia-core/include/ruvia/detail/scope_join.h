#pragma once

#include <coroutine>
#include <cstdint>

#include "ruvia/detail/cold_wait.h"
#include "ruvia/worker_completion_node.h"

namespace ruvia {

class worker_ref;

namespace detail {

// The scope owns admission, the awaiter owns the suspension obligation.
// A queued wake still belongs to the first join until it observes completion.
class scope_join final : private worker_completion_node {
public:
    [[nodiscard]] bool open() const noexcept {
        return phase_ == phase::open;
    }
    [[nodiscard]] bool joining() const noexcept {
        return phase_ == phase::joining;
    }
    [[nodiscard]] bool joined() const noexcept {
        return phase_ == phase::joined;
    }

    void claim(const char* conflict);
    [[nodiscard]] bool suspend(cold_wait& wait, bool pending, std::coroutine_handle<> continuation) noexcept;
    void notify(const worker_ref& worker) noexcept;
    void finish(cold_wait& wait) noexcept;

private:
    static void resume(worker_completion_node* node);

    enum class phase : std::uint8_t { open,
        joining,
        joined };
    phase phase_{phase::open};
    std::coroutine_handle<> continuation_{};
};

}  // namespace detail
}  // namespace ruvia
