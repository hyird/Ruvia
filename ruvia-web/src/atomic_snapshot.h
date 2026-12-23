#pragma once

#include <atomic>
#include <memory>
#include <utility>

namespace ruvia::detail {

// Keep all access atomic even on standard libraries that only provide the
// shared_ptr overloads of atomic_load_explicit and atomic_store_explicit.
template <typename snapshot_type>
class atomic_snapshot final {
    using pointer = std::shared_ptr<const snapshot_type>;

public:
    explicit atomic_snapshot(pointer initial) noexcept :
        current_(std::move(initial)) {}

    atomic_snapshot(const atomic_snapshot&) = delete;
    atomic_snapshot& operator=(const atomic_snapshot&) = delete;

    [[nodiscard]] pointer load() const noexcept {
        return std::atomic_load_explicit(&current_, std::memory_order_acquire);
    }

    void store(pointer next) noexcept {
        std::atomic_store_explicit(&current_, std::move(next), std::memory_order_release);
    }

private:
#if defined(__cpp_lib_atomic_shared_ptr)
    std::atomic<pointer> current_;
#else
    pointer current_;
#endif
};

}  // namespace ruvia::detail
