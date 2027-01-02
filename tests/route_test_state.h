#pragma once

#include <utility>

#include "ruvia/context.h"
#include "ruvia/middleware.h"
#include "ruvia/task.h"

namespace ruvia::test {

template <typename state_type>
struct provide_state final {
    state_type value_;

    task<void> invoke(context& c, next& run) const {
        auto binding = c.state().bind(value_);
        co_await run();
    }
};

namespace {

// Only for values read synchronously by a test controller's static routes().
// End the scope before suspension. Request-time probes use provide_state instead.
template <typename state_type>
class registration_state final {
public:
    explicit registration_state(state_type& value) noexcept :
        previous_(std::exchange(active_, &value)) {}
    registration_state(const registration_state&) = delete;
    registration_state& operator=(const registration_state&) = delete;
    ~registration_state() {
        active_ = previous_;
    }

    [[nodiscard]] static state_type& get() noexcept {
        return *active_;
    }

private:
    inline static thread_local state_type* active_ = nullptr;
    state_type* previous_;
};

}  // namespace
}  // namespace ruvia::test
