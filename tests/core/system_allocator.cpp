#include <array>
#include <utility>

#include <asio/io_context.hpp>

#include "ruvia/asio_bridge.h"
#include "ruvia/event_loop.h"
#include "ruvia/task.h"
#include "ruvia/worker_runtime.h"

namespace ruvia::test {

struct alignas(64) aligned_value final {
    std::array<int, 64 / sizeof(int)> values_;
};

task<aligned_value> make_value() {
    co_return aligned_value{.values_ = {42}};
}

task<int> run_with_system_allocator(event_loop_attachment& owner) {
    const auto value = co_await make_value();
    collect_thread_heap();
    owner.request_stop();
    co_return value.values_.front();
}

}  // namespace ruvia::test

int main() {
    asio::io_context io;
    ruvia::event_loop_attachment owner(io);
    auto root = owner.loop().submit(ruvia::test::run_with_system_allocator(owner)).take_value();
    owner.run();
    return std::move(root).take_value() == 42 ? 0 : 1;
}
