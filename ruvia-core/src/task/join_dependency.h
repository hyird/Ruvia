#pragma once

#include <utility>

namespace ruvia::detail {

// A synchronous callback holds a reservation that its owner's join must drain.
// Keep every nested owner visible, not just the innermost one.
template <typename owner_type>
class join_dependency final {
public:
    explicit join_dependency(const owner_type& owner) noexcept :
        owner_(owner),
        previous_(std::exchange(current_, this)) {}
    join_dependency(const join_dependency&) = delete;
    join_dependency& operator=(const join_dependency&) = delete;
    ~join_dependency() {
        current_ = previous_;
    }

    [[nodiscard]] static bool contains(const owner_type& owner) noexcept {
        return any([&owner](const owner_type& pending) noexcept {
            return &pending == &owner;
        });
    }

    template <typename predicate_type>
    [[nodiscard]] static bool any(predicate_type matches) noexcept {
        for (auto* scope = current_; scope != nullptr; scope = scope->previous_) {
            if (matches(scope->owner_)) {
                return true;
            }
        }
        return false;
    }

private:
    static inline thread_local const join_dependency* current_ = nullptr;
    const owner_type& owner_;
    const join_dependency* previous_;
};

}  // namespace ruvia::detail
