#pragma once

#include <initializer_list>
#include <memory>
#include <span>

#include "ruvia/event_loop_ref.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/move_only_function.h"
#include "ruvia/stop_token.h"

namespace ruvia {

class worker_pool;

// Watches OS termination signals (SIGINT and SIGTERM by default) on a
// caller-owned event_loop_ref without requiring ruvia::application. Cancels
// cleanly when stopped or when the bound loop stops.
class process_signal_watcher final {
public:
    using callback_type = move_only_function<void(int)>;

    process_signal_watcher(const event_loop_ref& loop, callback_type on_signal);
    process_signal_watcher(const event_loop_ref& loop, std::span<const int> signals, callback_type on_signal);
    process_signal_watcher(const event_loop_ref& loop, std::initializer_list<int> signals, callback_type on_signal);
    process_signal_watcher(const event_loop_ref& loop, stop_source& stop RUVIA_LIFETIMEBOUND);
    process_signal_watcher(const event_loop_ref& loop, std::span<const int> signals, stop_source& stop RUVIA_LIFETIMEBOUND);
    process_signal_watcher(const event_loop_ref& loop, std::initializer_list<int> signals, stop_source& stop RUVIA_LIFETIMEBOUND);
    process_signal_watcher(const event_loop_ref& loop, worker_pool& pool RUVIA_LIFETIMEBOUND);
    process_signal_watcher(const event_loop_ref& loop, std::span<const int> signals, worker_pool& pool RUVIA_LIFETIMEBOUND);
    process_signal_watcher(const event_loop_ref& loop, std::initializer_list<int> signals, worker_pool& pool RUVIA_LIFETIMEBOUND);

    process_signal_watcher(const process_signal_watcher&) = delete;
    process_signal_watcher& operator=(const process_signal_watcher&) = delete;
    process_signal_watcher(process_signal_watcher&&) noexcept;
    process_signal_watcher& operator=(process_signal_watcher&&) noexcept;
    ~process_signal_watcher();

    void cancel() noexcept;

private:
    struct impl_type;
    std::shared_ptr<impl_type> impl_;
};

}  // namespace ruvia
