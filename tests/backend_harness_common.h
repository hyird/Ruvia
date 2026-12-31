#pragma once

#include <cstdint>
#include <exception>
#include <optional>
#include <string>
#include <string_view>

#include "ruvia/asio_bridge.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "worker_task_fixture.h"

namespace ruvia::test {

// Live backend tests share one server between concurrent test processes. A
// permanent object (table, lock, Redis key) named through this helper belongs
// to the calling process only: the suffix is stable for the process lifetime
// and differs between processes running at the same time. Short ASCII bases
// stay valid unquoted SQL identifiers within PostgreSQL's 63-byte limit.
[[nodiscard]] std::string isolated_name(std::string_view base);
[[nodiscard]] std::optional<std::uint16_t> backend_port(const char* variable);
void drive_backend_task(worker_attachment& attachment, task<void> operation);
void retire_backend_attachment(worker_attachment& attachment);

// Startup and public client operations share the attached owner. Shutdown is
// awaited before propagating a callback failure.
template <typename client_type, typename callback_type>
inline task<void> exercise_backend_client(client_type& client, callback_type& callback) {
    std::exception_ptr failure;
    try {
        co_await client.connect();
        co_await callback(client);
    } catch (...) {
        failure = std::current_exception();
    }
    co_await client.shutdown();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

template <typename client_type, typename callback_type>
inline void drive_backend_client(worker_attachment& attachment, client_type& client, callback_type&& callback) {
    try {
        drive_backend_task(attachment, exercise_backend_client(client, callback));
    } catch (...) {
        retire_backend_attachment(attachment);
        throw;
    }
    retire_backend_attachment(attachment);
}

}  // namespace ruvia::test
