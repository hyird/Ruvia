#pragma once

#include <cstddef>
#include <utility>

#include "ruvia/db_command_set.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/pool_lease.h"

namespace ruvia::detail {

// A SQL connection can cross coroutine and facade boundaries. Only a drained
// exchange may return it for reuse, and even then the driver audits the session.
// Unwinding or dropping a partially constructed owner disconnects it instead.
class db_connection_lease final {
public:
    template <typename driver_type>
    db_connection_lease(db_pool<driver_type>& pool RUVIA_LIFETIMEBOUND, pool_lease grant) noexcept :
        pool_(&pool),
        grant_(std::move(grant)) {
        pool.retire_dead_idle_connection(grant_.slot());
    }
    db_connection_lease(const db_connection_lease&) = delete;
    db_connection_lease& operator=(const db_connection_lease&) = delete;
    db_connection_lease(db_connection_lease&&) noexcept = default;
    db_connection_lease& operator=(db_connection_lease&&) = delete;
    ~db_connection_lease();

    [[nodiscard]] const db_pool_ref_type& pool() const& noexcept RUVIA_LIFETIMEBOUND {
        return pool_;
    }
    const db_pool_ref_type& pool() const&& = delete;
    [[nodiscard]] std::size_t slot() const {
        return grant_.slot();
    }

    enum class outcome : bool {
        drained,
        discard,
    };
    void finish(outcome result) noexcept;

private:
    db_pool_ref_type pool_;
    pool_lease grant_;
};

}  // namespace ruvia::detail
