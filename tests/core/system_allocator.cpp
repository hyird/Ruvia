#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

#include <asio/io_context.hpp>

#include "ruvia/allocator.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_runtime.h"

namespace ruvia::test {

struct alignas(4096) aligned_value final {
    explicit aligned_value(int value) noexcept :
        value_(value),
        addresses_aligned_(is_aligned(this)) {}
    aligned_value(aligned_value&& other) noexcept :
        value_(other.value_),
        addresses_aligned_(other.addresses_aligned_ && is_aligned(&other) && is_aligned(this)) {}

    int value_;
    bool addresses_aligned_;
    // Fill the alignment boundary explicitly to avoid MSVC C4324.
    std::array<std::byte, 4096 - sizeof(int) - sizeof(bool)> padding_;

private:
    static bool is_aligned(const void* address) noexcept {
        return reinterpret_cast<std::uintptr_t>(address) % alignof(aligned_value) == 0;
    }
};

task<aligned_value> make_value(worker_attachment& owner, std::unique_ptr<aligned_value> value) {
    // Exercise the aligned promise without relying on compiler alignment of coroutine locals.
    collect_thread_heap();
    owner.request_stop();
    co_return std::move(*value);
}

}  // namespace ruvia::test

int main() {
    asio::io_context io;
    ruvia::worker_attachment owner(io);
    auto root = owner.worker().submit(ruvia::test::make_value(owner, std::make_unique<ruvia::test::aligned_value>(42))).take_value();
    owner.run();
    const auto result = std::move(root).take_value();
    return result.addresses_aligned_ && result.value_ == 42 ? 0 : 1;
}
