#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "ruvia/capability_scope.h"
#include "ruvia/db_command_set.h"
#include "ruvia/db_result.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"

namespace ruvia {

namespace detail {
class db_query_cache_state;
struct db_write_set;
}  // namespace detail

class request_io_metrics;

class db_stream_result final {
public:
    db_stream_result(const db_stream_result&) = delete;
    db_stream_result& operator=(const db_stream_result&) = delete;
    // Operations borrow the address-stable state owned by this object, so a
    // move transfers the state without invalidating a cold or running frame.
    db_stream_result(db_stream_result&& other) noexcept;
    db_stream_result& operator=(db_stream_result&&) = delete;
    ~db_stream_result();

    [[nodiscard]] bool active() const noexcept;
    // Available when query_stream() completes, including empty row sets.
    // Names remain valid through reads, EOF and close, until this state dies.
    [[nodiscard]] std::span<const std::string> column_names() const& RUVIA_LIFETIMEBOUND;
    std::span<const std::string> column_names() const&& = delete;
    // Each read returns a lightweight view valid until the next read() or close().
    [[nodiscard]] task<std::optional<db_row>> read(operation_options operation = {}) & RUVIA_LIFETIMEBOUND;
    [[nodiscard]] task<void> close(operation_options operation = {}) & RUVIA_LIFETIMEBOUND;

private:
    friend class db_executor;
    template <typename driver_type>
    friend class detail::db_pool;

    struct state_type;
    using state_owner_type = std::unique_ptr<state_type>;

    db_stream_result() noexcept;
    db_stream_result(detail::db_pool_ref_type client, std::size_t slot, std::vector<std::string> column_names, operation_options options);
    void reset() noexcept;
    void bind_capability_scope(::ruvia::capability_scope& scope, request_io_metrics* io_metrics, std::unique_ptr<const linked_operation_options> request_link, stop_token request_stop);
    void attach_write_invalidation(detail::db_query_cache_state* cache, detail::db_write_set&& writes) noexcept;
    void expire_capability() noexcept;

    // Declared before state_: the lease token links through it until state_ dies.
    std::unique_ptr<const linked_operation_options> request_link_;
    stop_token request_stop_{};
    state_owner_type state_;
    request_io_metrics* io_metrics_{nullptr};
    ::ruvia::capability_registration<&db_stream_result::expire_capability> registration_;
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
