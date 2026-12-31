#pragma once

#include <exception>
#include <memory>

#include "ruvia/move_only_function.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"

namespace ruvia::detail {

// Unlike a loop root, this lease keeps the start worker attached without
// delaying stop admission: a task may need the stop hook to finish.
class task_worker_lease final {
public:
    task_worker_lease() noexcept = default;
    task_worker_lease(task_worker_lease&&) noexcept = default;
    task_worker_lease& operator=(task_worker_lease&&) = delete;
    ~task_worker_lease();

    // Bind once on the start worker and release there, even if the result
    // owner is transferred to a different executor.
    void bind(worker_ref worker) noexcept;
    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }

private:
    worker_ref worker_;
};

// Prepare the entire owner before queue publication. Discarding it retires a
// cold task; starting it transfers ownership to its intrusive completion node.
class worker_task final {
public:
    worker_task(task<void>&& task_value, move_only_function<void(std::exception_ptr) noexcept> on_complete);
    worker_task(worker_task&&) noexcept;
    ~worker_task();

    void start(worker_ref worker) &&;

private:
    struct state;
    std::unique_ptr<state> state_;
};

}  // namespace ruvia::detail
