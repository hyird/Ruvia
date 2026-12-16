#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "ruvia/borrowed_text.h"
#include "ruvia/checked_integer.h"
#include "ruvia/client_transport_config.h"
#include "ruvia/ip_address.h"
#include "ruvia/timeout_duration.h"

namespace ruvia {

class db_query_cache_store;

enum class db_driver : std::uint8_t {
    unspecified,
    mariadb,
    postgresql,
};

enum class db_transaction_isolation : std::uint8_t {
    default_,
    read_uncommitted,
    read_committed,
    repeatable_read,
    serializable,
};

enum class db_transaction_access_mode : std::uint8_t {
    default_,
    read_write,
    read_only,
};

enum class db_statement_policy : std::uint8_t {
    cached,
    unnamed_one_shot,
};

struct db_transaction_options final {
    db_transaction_isolation isolation_{db_transaction_isolation::default_};
    db_transaction_access_mode access_mode_{db_transaction_access_mode::default_};
    std::uint32_t max_retries_{0};
    timeout_duration retry_base_delay_{std::chrono::milliseconds(5)};
    timeout_duration retry_max_delay_{std::chrono::milliseconds(200)};
};

// Each worker owns a fixed pool per database alias. Standalone db_client uses
// one pool on its bound event loop; db_migrator uses a dedicated connection.
// By default query() and execute() keep a bounded set of named server-side
// prepared statements per connection (db_statement_policy::cached), while
// dynamic/high-cardinality SQL can select db_statement_policy::unnamed_one_shot;
// streams run as unnamed statements. Outside a transaction, concurrent query()
// and execute() calls on one worker share pooled connections via automatic
// concurrent pipelining (each statement in its own implicit transaction, so
// session state changes like SET or explicit BEGIN are visible to others);
// explicit batches run via db.pipeline() or tx.pipeline().
struct db_config final {
    db_driver driver_{db_driver::unspecified};
    // Host name or unbracketed address only; keep the port in port.
    std::string host_{"127.0.0.1"};
    // Absence selects the driver's standard port: 3306 or 5432. Explicit values
    // are checked before narrowing and must be non-zero. Unlike redis_config
    // there is no tcp_ policy: the driver library opens the socket itself.
    std::optional<port_number> port_{};
    std::string username_{};
    std::string password_{};
    client_tls_config tls_{};
    std::string database_{};
    // Opened at startup; must be positive. Total application connections per
    // alias are worker_count * pool_size_per_worker. A transaction or streaming
    // result holds its connection until completed or released.
    positive_size pool_size_per_worker_{1};
    // Absence disables the corresponding timeout. Integer chrono inputs are
    // rounded up to milliseconds and saturated before any signed narrowing.
    std::optional<timeout_duration> connect_timeout_{std::chrono::seconds(5)};
    // Bound one socket wait for readability or writability, for both drivers,
    // with millisecond precision (including exclusive transactions and streams).
    std::optional<timeout_duration> read_timeout_{};
    std::optional<timeout_duration> write_timeout_{};
    std::optional<timeout_duration> command_timeout_{std::chrono::seconds(30)};
    std::optional<timeout_duration> acquire_timeout_{std::chrono::seconds(5)};
    // Overall deadline of one connection lease: a transaction from the moment
    // in_transaction() acquires its connection (before BEGIN) through commit()
    // or rollback(), and a streaming result from query_stream() until it is
    // exhausted or closed. Every statement inside runs under the earlier of its
    // own deadline (operation timeout and command_timeout_) and the remaining
    // lease time. Expiry while a statement runs fails that statement with
    // backend_error_code::timeout and ends the transaction or stream. Expiry
    // while the caller holds the lease between operations closes the
    // connection at once, so the server rolls the transaction back and
    // releases its locks; the next operation, commit() included, then fails
    // with timeout. The connection is never returned to the pool after expiry.
    // db_migrator applies the same value to transactional migrations.
    std::optional<timeout_duration> transaction_timeout_{std::chrono::seconds(60)};
    db_statement_policy statement_policy_{db_statement_policy::cached};
};

// Query-result caching stores rows in Redis or a caller-supplied
// db_query_cache_store. The types are declared in every build so the public
// layout does not depend on feature macros. A result whose entry the store
// rejects via accepts_entry_size() is returned but not stored. Concurrent
// misses of one key on one worker run one database query; the other callers
// wait for it within their own timeout and stop token.
struct db_cache_config final {
    timeout_duration duration_{std::chrono::seconds(1)};
    bool ignore_errors_{false};
    // Use a distinct namespace for databases sharing one backing store.
    std::string key_prefix_{"ruvia:query-result-cache"};
};

// application startup resolves redis_alias_ to its existing worker-local Redis
// capability unless a custom store_ is supplied.
struct db_query_cache_registration final {
    std::string redis_alias_{"default"};
    db_cache_config policy_{};
    // Optional custom backing store; when set, redis_alias_ is ignored.
    std::shared_ptr<db_query_cache_store> store_{};
};

// Per-query cache setting.
struct db_cache_options final {
    // Empty: the key is derived from the SQL and its parameters.
    borrowed_text id_{};
    // Empty: db_cache_config::duration_. Must be positive.
    std::optional<timeout_duration> duration_{};
    bool enabled_{true};
    // Optional invalidation tags (combined with tables inferred from SQL).
    borrowed_span<std::string_view> tags_{};
};

struct db_registration_config final {
    borrowed_text alias_{"default"};
    db_config config_{};
    // Uses Redis unless a custom db_query_cache_store is supplied; without
    // Redis support, use_db() requires store_ to be set.
    std::optional<db_query_cache_registration> query_cache_{};
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
