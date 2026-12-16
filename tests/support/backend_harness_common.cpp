#include "backend_harness_common.h"

#include <charconv>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include <asio/io_context.hpp>

#include "ruvia/asio_bridge.h"

namespace ruvia::test {

std::string isolated_name(std::string_view base) {
#ifdef _WIN32
    static const auto suffix = "_" + std::to_string(_getpid());
#else
    static const auto suffix = "_" + std::to_string(getpid());
#endif
    std::string name;
    name.reserve(base.size() + suffix.size());
    name.append(base);
    name.append(suffix);
    return name;
}

std::optional<std::uint16_t> backend_port(const char* variable) {
    const auto* text = std::getenv(variable);
    if (text == nullptr) {
        return std::nullopt;
    }
    const auto* last = text + std::strlen(text);
    std::uint16_t port{};
    const auto [end, error] = std::from_chars(text, last, port);
    if (error != std::errc{} || end != last || port == 0) {
        throw std::invalid_argument(std::string(variable) + " must be a nonzero TCP port");
    }
    return port;
}

void drive_backend_task(event_loop_attachment& attachment, task<void> operation) {
    const auto loop = attachment.loop();
    auto completed = loop.submit(std::move(operation)).take_value();
    auto& io = ruvia::asio_context(loop);
    io.restart();
    std::jthread runner([&attachment] {
        attachment.run();
    });
    completed.wait();
    io.stop();
    runner.join();
    std::move(completed).take_value();
}

void retire_backend_attachment(event_loop_attachment& attachment) {
    auto loop = attachment.loop();
    if (!loop.worker().valid()) {
        return;
    }
    auto& io = ruvia::asio_context(loop);
    attachment.request_stop();
    io.restart();
    attachment.run();
}

}  // namespace ruvia::test
