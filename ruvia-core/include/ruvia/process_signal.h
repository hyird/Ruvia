#pragma once

#include <initializer_list>
#include <memory>
#include <span>

#include "ruvia/move_only_function.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

// Watches OS termination signals (SIGINT and SIGTERM by default) on a worker
// without requiring ruvia::application. Must be constructed on the bound
// worker; cancel() and destruction are safe from any thread and also cancel
// automatically when the bound worker stops.
class process_signal_watcher final {
public:
    using callback_type = move_only_function<void(int)>;

    process_signal_watcher(const worker_ref& worker, callback_type on_signal);
    process_signal_watcher(const worker_ref& worker, std::span<const int> signals, callback_type on_signal);
    process_signal_watcher(const worker_ref& worker, std::initializer_list<int> signals, callback_type on_signal);

    process_signal_watcher(const process_signal_watcher&) = delete;
    process_signal_watcher& operator=(const process_signal_watcher&) = delete;
    process_signal_watcher(process_signal_watcher&&) noexcept;
    process_signal_watcher& operator=(process_signal_watcher&&) noexcept;
    ~process_signal_watcher();

    void cancel() noexcept;

private:
    struct impl_type;
    // The outstanding wait owns the state. Concurrent cancel calls only pin it.
    std::weak_ptr<impl_type> impl_;
};

}  // namespace ruvia
