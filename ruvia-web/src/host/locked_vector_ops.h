#pragma once

#include <algorithm>
#include <cstddef>
#include <limits>
#include <mutex>
#include <type_traits>
#include <utility>
#include <vector>

// Helpers for growing mutex-guarded vectors without allocating or freeing
// buffer storage while holding the mutex.
namespace ruvia::detail {

[[nodiscard]] constexpr std::size_t locked_vector_growth_capacity(std::size_t current_capacity, std::size_t minimum_capacity = 4) noexcept {
    constexpr auto max_size = (std::numeric_limits<std::size_t>::max)();
    const std::size_t doubled = current_capacity <= max_size / 2U ? current_capacity * 2U : max_size;
    return (std::max)(doubled, minimum_capacity);
}

// Ensures `target.capacity() >= min_capacity` without allocating or freeing
// storage while holding `mutex`. `guard()` runs under `mutex` before swapping
// in the grown buffer; if it throws or returns false, `target` is unchanged
// and every buffer is destroyed after releasing `mutex`.
template <typename value_type, typename guard_type>
void ensure_capacity_outside_lock(std::mutex& mutex, std::vector<value_type>& target, std::size_t min_capacity, guard_type&& guard) {
    std::vector<value_type> grown;
    grown.reserve(min_capacity);
    static_assert(std::is_nothrow_move_constructible_v<value_type>);
    {
        std::lock_guard lock(mutex);
        if constexpr (std::is_void_v<std::invoke_result_t<guard_type&>>) {
            guard();
        } else if (!guard()) {
            return;
        }
        if (target.capacity() < grown.capacity()) {
            for (auto& existing : target) {
                grown.push_back(std::move(existing));
            }
            target.swap(grown);  // Retire the old storage after unlocking.
        }
    }
}

// Runs `try_commit()` under `mutex`. Returning 0 ends the loop; returning a
// nonzero capacity grows `target` outside `mutex` (checked by `can_grow`) and
// retries until `try_commit()` returns 0 or throws.
template <typename value_type, typename try_commit_type, typename guard_type>
void with_locked_vector_capacity(std::mutex& mutex, std::vector<value_type>& target, try_commit_type&& try_commit, guard_type&& can_grow) {
    for (;;) {
        std::size_t needed_capacity = 0;
        {
            std::lock_guard lock(mutex);
            needed_capacity = try_commit();
        }
        if (needed_capacity == 0) {
            return;
        }
        ensure_capacity_outside_lock(mutex, target, needed_capacity, can_grow);
    }
}

}  // namespace ruvia::detail
