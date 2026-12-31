#pragma once

#include <algorithm>
#include <cstddef>
#include <exception>
#include <new>
#include <stdexcept>

#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_ref.h"

namespace ruvia::detail {

inline constexpr std::size_t max_concurrent_alias_connects = 4;
inline constexpr std::size_t max_concurrent_slot_connects = 8;

// Alias and physical-slot startup have the same admission and rollback
// boundary. All cursors and failures are local to the owning worker. Only
// cancellation crosses threads, through a token shared by the attempts.
template <std::size_t concurrency, typename connect_fn, typename check_fn, typename rollback_fn>
[[nodiscard]] task<void> connect_batch(const worker_ref& worker, std::size_t count, operation_options options, connect_fn connect, check_fn check, rollback_fn rollback) {
    static_assert(concurrency > 0);
    if (count == 0) {
        co_return;
    }
    if (!worker.is_current()) {
        throw std::logic_error("connection startup must run on its bound worker");
    }
    const operation_deadline deadline(options.timeout_);
    const auto& user_stop = options.stop_token_;
    check(user_stop, deadline);
    try {
        if (count == 1) {
            co_await connect(0, deadline, user_stop);
        } else {
            task_group tasks(worker);
            const linked_operation_options linked({.stop_token_ = user_stop}, tasks.token());
            const auto& stop = linked.options().stop_token_;
            std::size_t next = 0;
            std::exception_ptr failure;
            const auto fail = [&failure, &tasks]() noexcept {
                // A child can fail synchronously inside spawn(). Stop admission
                // immediately rather than waiting for its completion callback.
                try {
                    throw;
                } catch (const std::bad_alloc&) {
                    failure = std::current_exception();
                } catch (...) {
                    if (!failure) {
                        failure = std::current_exception();
                    }
                }
                tasks.request_stop();
            };
            // The frame owns this closure until every child has joined.
            const auto run = [&next, count, &stop, &check, &deadline, &connect, &fail]() -> task<void> {
                try {
                    while (next < count && !stop.stop_requested()) {
                        check(stop, deadline);
                        co_await connect(next++, deadline, stop);
                    }
                } catch (...) {
                    fail();
                }
            };
            const auto width = (std::min)(count, concurrency);
            try {
                for (std::size_t i = 0; i < width && next < count && !stop.stop_requested(); ++i) {
                    tasks.spawn(run());
                }
            } catch (...) {
                fail();
            }
            co_await tasks.join();
            if (failure) {
                std::rethrow_exception(failure);
            }
        }
        // A stop can arrive between the last successful I/O and publication.
        check(user_stop, deadline);
    } catch (const std::bad_alloc&) {
        rollback();
        throw;
    } catch (...) {
        rollback();
        // Host close and explicit user cancellation take precedence over a
        // transport abort, but elapsed cleanup time must not mask its cause.
        check(user_stop, operation_deadline{});
        throw;
    }
}

}  // namespace ruvia::detail
