#include "ruvia/db_migration.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "db_config_storage.h"
#include "db_registry.h"
#include "db_sql_dialect.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/crypto.h"
#include "ruvia/db_executor.h"
#include "ruvia/dns_resolver.h"
#include "ruvia/event_loop.h"
#include "ruvia/operation_interrupt.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"

namespace ruvia {
namespace detail {
namespace {
// PostgreSQL adds dollar-quoted strings to the generic opaque constructs. This
// variant is used by migration statement validation; the MariaDB parameter
// binder intentionally continues to use find_sql_syntax_byte().
[[nodiscard]] constexpr std::size_t find_postgresql_syntax_byte(std::string_view sql, char wanted, std::size_t from = 0) noexcept {
    for (auto index = from; index < sql.size();) {
        const auto next_value = skip_postgresql_sql_atom(sql, index);
        if (next_value == index + 1 && sql[index] == wanted) {
            return index;
        }
        index = next_value;
    }
    return std::string_view::npos;
}

// A migration table name is a SQL identifier that cannot be parameterized, so
// it is restricted to [A-Za-z0-9_] before being quoted -- a configuration
// policy on top of the dialect's quoting rule, which owns the length limit.
[[nodiscard]] bool is_valid_migration_table_name(std::string_view name) noexcept {
    if (name.empty()) {
        return false;
    }
    for (const auto ch : name) {
        const auto c = static_cast<unsigned char>(ch);
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_') {
            continue;
        }
        return false;
    }
    return true;
}

[[nodiscard]] constexpr bool is_migration_whitespace(char ch) noexcept {
    return is_sql_whitespace(ch) || ch == '\f' || ch == '\v';
}

// MariaDB's collations are PAD SPACE, including the binary one the migrations
// table pins, so "v1" and "v1 " are one id there and two everywhere else. An id
// wrapped in whitespace is a typo in every case that matters, so it is refused
// rather than quietly folded.
[[nodiscard]] bool has_surrounding_whitespace(std::string_view id) noexcept {
    return !id.empty() && (is_migration_whitespace(id.front()) || is_migration_whitespace(id.back()));
}

// A migration is one statement. Both backends enforce that anyway -- libpq's
// extended protocol rejects multiple commands outright and the MariaDB
// connection never enables CLIENT_MULTI_STATEMENTS -- but they report it as a
// backend syntax error pointing at the second statement, which reads like the
// SQL is wrong rather than the packaging. A trailing separator is accepted by
// both, so only a separator with statement text after it is refused.
[[nodiscard]] std::size_t skip_migration_comment(std::string_view sql, std::size_t index, db_driver driver) noexcept {
    if (index >= sql.size()) {
        return index;
    }
    if (driver == db_driver::mariadb && sql[index] == '#') {
        return skip_sql_line_comment(sql, index + 1, false);
    }
    if (driver == db_driver::mariadb ? is_mariadb_double_dash_comment(sql, index) : (sql[index] == '-' && index + 1 < sql.size() && sql[index + 1] == '-')) {
        return skip_sql_line_comment(sql, index + 2, driver == db_driver::postgresql);
    }
    if (sql[index] == '/' && index + 1 < sql.size() && sql[index + 1] == '*') {
        if (driver == db_driver::postgresql) {
            return skip_postgresql_block_comment(sql, index);
        }
        // Executable comments contribute SQL tokens, not trivia. MariaDB
        // does not allow statement delimiters within these comments.
        const auto body = sql.substr(index + 2);
        if (body.starts_with('!') || body.starts_with("M!")) {
            return index;
        }
        return skip_sql_block_comment(sql, index);
    }
    return index;
}

[[nodiscard]] bool has_trailing_sql_only(std::string_view sql, std::size_t after, db_driver driver) noexcept {
    for (auto index = after; index < sql.size();) {
        if (!is_migration_whitespace(sql[index])) {
            const auto next_value = skip_migration_comment(sql, index, driver);
            if (next_value == index) {
                return false;
            }
            index = next_value;
            continue;
        }
        ++index;
    }
    return true;
}

[[nodiscard]] bool has_migration_statement_text(std::string_view sql, db_driver driver) noexcept {
    for (auto index = std::size_t{0}; index < sql.size();) {
        if (is_migration_whitespace(sql[index]) || sql[index] == ';') {
            ++index;
            continue;
        }
        const auto next_value = skip_migration_comment(sql, index, driver);
        if (next_value != index) {
            index = next_value;
            continue;
        }
        return true;
    }
    return false;
}

void validate_migration_list(std::span<const db_migration> migrations, db_driver driver) {
    for (const auto& migration : migrations) {
        switch (migration.atomicity()) {
            case db_migration_atomicity::transactional:
            case db_migration_atomicity::unwrapped:
                break;
            default:
                throw std::invalid_argument("database migration atomicity is invalid");
        }
        if (migration.id().empty()) {
            throw std::invalid_argument("database migration id must not be empty");
        }
        if (migration.id().find('\0') != std::string_view::npos) {
            throw std::invalid_argument("database migration id must not contain NUL bytes");
        }
        if (migration.id().size() > 190) {
            throw std::invalid_argument("database migration id must not exceed 190 bytes");
        }
        if (has_surrounding_whitespace(migration.id())) {
            throw std::invalid_argument("database migration id must not begin or end with whitespace");
        }
        if (!has_migration_statement_text(migration.sql(), driver)) {
            throw std::invalid_argument("database migration SQL must not be empty");
        }
        if (migration.sql().find('\0') != std::string_view::npos) {
            throw std::invalid_argument("database migration SQL must not contain NUL bytes");
        }
        const auto separator = driver == db_driver::postgresql ? find_postgresql_syntax_byte(migration.sql(), ';') : find_sql_syntax_byte(migration.sql(), ';', true);
        if (separator != std::string_view::npos && !has_trailing_sql_only(migration.sql(), separator + 1, driver)) {
            throw std::invalid_argument("database migration must contain exactly one SQL statement");
        }
    }
    if (migrations.size() < 2) {
        return;
    }

    // Sort borrowed ids only: the execution plan must keep the caller's order.
    // Older MariaDB history tables may compare ids case-insensitively.
    std::vector<std::string_view> ids;
    ids.reserve(migrations.size());
    for (const auto& migration : migrations) {
        ids.push_back(migration.id());
    }
    const auto lower = [](char ch) noexcept {
        return http_ascii_to_lower(static_cast<unsigned char>(ch));
    };
    std::ranges::sort(ids, [lower](std::string_view left, std::string_view right) {
        return std::ranges::lexicographical_compare(left, right, {}, lower, lower);
    });
    if (std::ranges::adjacent_find(ids, http_ascii_equals_ignore_case) != ids.end()) {
        throw std::invalid_argument("database migration ids must be unique, including case");
    }
}

}  // namespace
}  // namespace detail

namespace {

struct db_migrator_options_storage final {
    db_migrator_options_storage(const db_migrator_options& options, db_driver driver) :
        lock_timeout_(ceil_milliseconds(options.lock_timeout_.value())) {
        const auto table = options.table_.view();
        if (table.size() > detail::db_identifier_length_limit(driver) || !detail::is_valid_migration_table_name(table)) {
            throw std::invalid_argument("database migration table has an invalid backend identifier");
        }
        if (lock_timeout_.count() <= 0) {
            throw std::invalid_argument("database migration lock timeout must be greater than zero");
        }
        if (driver == db_driver::postgresql && lock_timeout_.count() > (std::numeric_limits<std::int32_t>::max)()) {
            throw std::invalid_argument("database migration lock timeout cannot be represented as PostgreSQL milliseconds");
        }
        table_ = table;
    }

    std::string table_;
    std::chrono::milliseconds lock_timeout_;
};

constexpr std::string_view migration_lock_prefix = "ruvia:migrations:";

[[nodiscard]] std::string build_mariadb_migration_lock_name(const detail::db_config_storage& config) {
    std::string name;
    name.reserve(migration_lock_prefix.size() + (!config.database_.empty() ? config.database_.size() : config.host_.size() + 1 + 10));
    name.append(migration_lock_prefix);
    if (!config.database_.empty()) {
        name.append(config.database_);
    } else {
        name.append(config.host_);
        name.push_back(':');
        detail::append_db_number(name, static_cast<std::uint64_t>(config.port_));
    }
    return name;
}

[[nodiscard]] std::string build_create_migrations_table_sql(std::string_view table_value, db_driver driver) {
    std::string sql;
    sql.reserve(table_value.size() + 260);
    sql.append("CREATE TABLE IF NOT EXISTS ");
    detail::append_db_quoted_identifier(sql, table_value, detail::sql_dialect_policy(driver));
    if (driver == db_driver::postgresql) {
        // timestamptz records the instant; PostgreSQL's plain timestamp would
        // record a wall-clock reading whose zone nobody wrote down.
        sql.append(
            " (migration_id VARCHAR(190) PRIMARY KEY,"
            " applied_at TIMESTAMPTZ NOT NULL DEFAULT CURRENT_TIMESTAMP,");
    } else {
        // A binary collation keeps ids that differ only in letter case
        // distinct, matching PostgreSQL. It is still PAD SPACE, so trailing
        // spaces remain invisible to a comparison here; ids carrying them are
        // refused before they reach this table. DATETIME rather than TIMESTAMP:
        // TIMESTAMP is a 32-bit epoch that stops in 2038 and is rewritten
        // across session time zones.
        sql.append(
            " (migration_id VARCHAR(190) CHARACTER SET utf8mb4 COLLATE utf8mb4_bin PRIMARY KEY,"
            " applied_at DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP,");
    }
    // The CHECK is deliberately unnamed: MySQL scopes CHECK constraint names to
    // the schema, so a fixed name would collide the moment a second migration
    // table is created in one database.
    sql.append(" checksum CHAR(64) NOT NULL, CHECK (migration_id <> ''))");
    return sql;
}

// Verify existing history even for an empty migration list. A missing digest
// column cannot be reconstructed from today's SQL without inventing history.
[[nodiscard]] constexpr std::string_view checksum_column_probe_sql(db_driver driver) noexcept {
    return driver == db_driver::postgresql ? "SELECT 1 FROM information_schema.columns WHERE table_schema = current_schema() AND table_name = $1 AND column_name = 'checksum'" : "SELECT 1 FROM information_schema.columns WHERE table_schema = DATABASE() AND table_name = ? AND column_name = 'checksum'";
}

[[nodiscard]] std::string build_find_migration_sql(std::string_view table_value, db_driver driver) {
    std::string sql;
    sql.reserve(table_value.size() + 50);
    sql.append("SELECT checksum FROM ");
    detail::append_db_quoted_identifier(sql, table_value, detail::sql_dialect_policy(driver));
    sql.append(driver == db_driver::postgresql ? " WHERE migration_id = $1 LIMIT 1" : " WHERE migration_id = ? LIMIT 1");
    return sql;
}

[[nodiscard]] std::string build_count_migrations_sql(std::string_view table_value, db_driver driver) {
    constexpr std::string_view prefix = "SELECT COUNT(*) FROM ";
    std::string sql;
    sql.reserve(prefix.size() + table_value.size() + 2);
    sql.append(prefix);
    detail::append_db_quoted_identifier(sql, table_value, detail::sql_dialect_policy(driver));
    return sql;
}

[[nodiscard]] std::string build_insert_migration_sql(std::string_view table_value, db_driver driver) {
    std::string sql;
    sql.reserve(table_value.size() + 40);
    sql.append("INSERT INTO ");
    detail::append_db_quoted_identifier(sql, table_value, detail::sql_dialect_policy(driver));
    sql.append(driver == db_driver::postgresql ? " (migration_id, checksum) VALUES ($1, $2)" : " (migration_id, checksum) VALUES (?, ?)");
    return sql;
}

[[nodiscard]] std::runtime_error migration_drift(std::string_view id) {
    constexpr std::string_view prefix = "database migration '";
    constexpr std::string_view suffix = "' cannot be verified; its recorded checksum is missing or does not match";
    std::string message;
    message.reserve(prefix.size() + id.size() + suffix.size());
    message.append(prefix);
    message.append(id);
    message.append(suffix);
    return std::runtime_error(message);
}

}  // namespace

class detail::db_migration_runner final {
public:
    // The cold task may outlive both the migrator and the caller's plan.
    [[nodiscard]] static task<db_migration_report> run(event_loop loop, db_config_storage config, std::vector<db_migration> migrations, db_migrator_options_storage options, operation_options operation) {
        if (!loop.worker().is_current()) {
            throw std::logic_error("database migration must run on its bound event loop");
        }
        const auto driver = config.driver_;

        // The lock is held by the session, so every migration statement and
        // history row must run on the session that took it: one connection,
        // which never reconnects. A statement that ends or poisons the session
        // (a lost connection, a migration leaving a transaction open) fails
        // every statement after it instead of running them unserialized.
        // transaction_timeout_ stays as configured, like command_timeout_: a
        // transactional migration that outlives it fails with timeout and its
        // session closes, ending the run with the lock released.
        config.pool_size_per_worker_ = 1;
        config.reconnect_ = false;
        if (!config.acquire_timeout_.has_value()) {
            config.acquire_timeout_ = config.command_timeout_;
        }
        db_migration_report report;

        const auto mariadb_lock_name = driver == db_driver::mariadb ? build_mariadb_migration_lock_name(config) : std::string{};
        const auto lock_name = driver == db_driver::mariadb ? std::string_view(mariadb_lock_name) : migration_lock_prefix;
        detail::db_registry registry(asio_context(loop), loop.worker(), std::move(config));
        // One bound for the whole run, connection included: its expiry or stop
        // request closes the dedicated connection, which also releases the lock.
        operation_interrupt_source interrupts;
        std::optional<operation_interrupt> interrupt;
        try {
            interrupt.emplace(interrupts, loop.worker(), operation, &registry, &close_registry, "database migration");
        } catch (const std::system_error& error) {
            if (error.code() == std::errc::timed_out) {
                throw migration_interrupt_error(driver, operation_interrupt_cause::timed_out);
            }
            if (error.code() == std::errc::operation_canceled) {
                throw migration_interrupt_error(driver, operation_interrupt_cause::cancelled);
            }
            throw;
        }

        std::exception_ptr failure;
        try {
            co_await registry.connect();
            ::ruvia::operation_scope operation_scope(loop.worker());
            auto executor = registry.get(operation_scope, nullptr);
            co_await acquire_lock(executor, driver, lock_name, options.lock_timeout_);
            co_await apply_migrations(executor, driver, migrations, options, report);
            // Release explicitly only after a clean run. After a failure the
            // session may already be gone, or still be inside a transaction a
            // failed statement left; closing it below releases the lock in
            // every case, since both lock flavours end with their session.
            if (driver == db_driver::mariadb) {
                (void)co_await executor.execute("DO RELEASE_LOCK(?)", lock_name);
            } else {
                (void)co_await executor.query("SELECT pg_advisory_unlock(hashtextextended($1 || current_database()::text, 0))", lock_name);
            }
        } catch (...) {
            failure = std::current_exception();
        }

        registry.close_now();
        try {
            co_await registry.join_after_operations();
        } catch (...) {
            if (failure == nullptr) {
                failure = std::current_exception();
            }
        }
        if (const auto cause = interrupt->cause()) {
            throw migration_interrupt_error(driver, *cause);
        }
        if (failure != nullptr) {
            std::rethrow_exception(failure);
        }
        co_return report;
    }

private:
    [[nodiscard]] static db_error migration_interrupt_error(db_driver driver, operation_interrupt_cause cause) {
        if (cause == operation_interrupt_cause::timed_out) {
            return db_error(backend_error_code::timeout, driver, "database migration timed out");
        }
        return db_error(backend_error_code::cancelled, driver, "database migration cancelled");
    }

    static void close_registry(void* registry) noexcept {
        static_cast<detail::db_registry*>(registry)->close_now();
    }

    // Serializes concurrent deployers. Both locks are held by the session, so
    // losing the connection releases them -- including the migration's own
    // failure path, which closes it.
    [[nodiscard]] static task<void> acquire_lock(db_executor& executor, db_driver driver, std::string_view lock_name, std::chrono::milliseconds lock_timeout) {
        if (driver == db_driver::mariadb) {
            // Each statement relinquishes its lease. A session that inherits
            // autocommit=0 would be closed by the pool and lose the lock.
            (void)co_await executor.execute("SET SESSION autocommit = 1");
            // Milliseconds are already bounded by int64; rounding after
            // division by 1000 keeps the SQL integer safely in range.
            const auto lock_seconds = std::chrono::ceil<std::chrono::seconds>(lock_timeout).count();
            std::array<db_value, 2> lock_params{db_value{lock_name}, db_value{lock_seconds}};
            auto lock_result = co_await executor.query("SELECT GET_LOCK(?, ?)", std::span<const db_value>(lock_params));
            // GET_LOCK answers 0 on timeout and NULL on error rather than
            // failing the statement, so the wait has to be read out of the row.
            if (lock_result.size() != 1 || lock_result[0].empty() || lock_result[0][0].as<bool>() != true) {
                throw std::runtime_error("database migration lock could not be acquired");
            }
            co_return;
        }

        // PostgreSQL's advisory lock waits without a bound of its own; the
        // session's lock_timeout is what ends that wait. It bounds only this
        // wait: migration statements run on the same session and must keep the
        // server's configured lock_timeout.
        auto set_timeout = [&] {
            std::string timeout_sql;
            timeout_sql.reserve(48);
            timeout_sql.append("SET lock_timeout TO '");
            detail::append_db_number(timeout_sql, static_cast<std::uint64_t>(lock_timeout.count()));
            timeout_sql.append("ms'");
            return executor.execute(timeout_sql);
        }();
        (void)co_await std::move(set_timeout);
        // Explicit and default libpq configurations for the same database
        // must take the same lock.
        (void)co_await executor.query("SELECT pg_advisory_lock(hashtextextended($1 || current_database()::text, 0))", lock_name);
        (void)co_await executor.execute("RESET lock_timeout");
    }

    [[nodiscard]] static task<void> apply_migrations(db_executor& executor, db_driver driver, std::span<const db_migration> migrations, const db_migrator_options_storage& options, db_migration_report& report) {
        auto create_table = [&] {
            const auto sql = build_create_migrations_table_sql(options.table_, driver);
            return executor.execute(sql);
        }();
        (void)co_await std::move(create_table);

        std::array<db_value, 1> table_params{db_value{std::string_view(options.table_)}};
        if ((co_await executor.query(checksum_column_probe_sql(driver), std::span<const db_value>(table_params))).empty()) {
            throw std::runtime_error("database migration history has no checksum column");
        }
        if (migrations.empty()) {
            co_return;
        }

        const auto find_sql = build_find_migration_sql(options.table_, driver);
        // Keep raw digests until comparison or insert into the existing hex history.
        std::vector<sha256_digest> pending_digests;
        std::array<char, 2 * sha256_digest_size> checksum_text;
        for (const auto& migration : migrations) {
            const auto digest = sha256_of(migration.sql());
            std::array<db_value, 1> find_params{db_value{migration.id()}};
            const auto existing = co_await executor.query(find_sql, std::span<const db_value>(find_params));
            if (existing.empty()) {
                if (pending_digests.empty()) {
                    pending_digests.reserve(migrations.size() - report.skipped_.size());
                }
                pending_digests.push_back(digest);
                continue;
            }
            const auto value = existing.front()[0].raw_text();
            if (!value || *value != encode_lower_hex(checksum_text, digest)) {
                throw migration_drift(migration.id());
            }
            if (!pending_digests.empty()) {
                std::string message("database migration '");
                message.append(migrations[report.skipped_.size()].id());
                message.append("' precedes already-applied migration '");
                message.append(migration.id());
                message.append("'; migrations are append-only");
                throw std::runtime_error(message);
            }
            report.skipped_.emplace_back(migration.id());
        }

        // Looking up only the supplied ids cannot detect rows that the plan
        // omits, even if added migrations keep the plan's total length intact.
        const auto history_count = co_await executor.query(build_count_migrations_sql(options.table_, driver));
        if (history_count.front()[0].as<std::uint64_t>() != report.skipped_.size()) {
            throw std::runtime_error("database migration plan omits already-applied migrations; migrations are append-only");
        }
        if (pending_digests.empty()) {
            co_return;
        }

        const auto insert_sql = build_insert_migration_sql(options.table_, driver);
        const auto pending = migrations.subspan(report.skipped_.size());
        for (std::size_t index = 0; index < pending.size(); ++index) {
            const auto& migration = pending[index];
            std::array<db_value, 2> insert_params{db_value{migration.id()}, db_value{encode_lower_hex(checksum_text, pending_digests[index])}};
            // On PostgreSQL the statement and the row recording it commit
            // together, so an interruption between them cannot leave the schema
            // changed and unrecorded. MariaDB commits DDL implicitly, so there
            // is no transaction to put them in and the two-statement window
            // stands.
            if (driver == db_driver::postgresql && migration.atomicity() == db_migration_atomicity::transactional) {
                const auto migration_sql = migration.sql();
                const auto run_tx = [](std::string_view sql_step, std::string_view insert_step, const std::array<db_value, 2>& params, db_transaction& transaction) -> task<void> {
                    (void)co_await transaction.execute(sql_step);
                    (void)co_await transaction.execute(insert_step, std::span<const db_value>(params));
                    co_await transaction.commit();
                };
                co_await executor.in_transaction([migration_sql, &insert_sql, &insert_params, &run_tx](db_transaction& transaction) -> task<void> {
                    return run_tx(migration_sql, insert_sql, insert_params, transaction);
                });
            } else {
                (void)co_await executor.execute(migration.sql());
                (void)co_await executor.execute(insert_sql, std::span<const db_value>(insert_params));
            }
            report.applied_.emplace_back(migration.id());
        }
    }
};

db_migration_report::db_migration_report() noexcept = default;

db_migration_report& db_migration_report::operator=(db_migration_report&& other) noexcept = default;
std::span<const std::string> db_migration_report::applied() const& noexcept {
    return applied_;
}

std::vector<std::string> db_migration_report::take_applied() && noexcept {
    return std::exchange(applied_, {});
}

std::span<const std::string> db_migration_report::skipped() const& noexcept {
    return skipped_;
}

std::vector<std::string> db_migration_report::take_skipped() && noexcept {
    return std::exchange(skipped_, {});
}

bool db_migration_report::changed() const noexcept {
    return !applied_.empty();
}

class db_migrator::storage_type final {
public:
    storage_type(event_loop loop, detail::db_config_storage config, db_migrator_options_storage options) :
        loop_(std::move(loop)),
        config_(std::move(config)),
        options_(std::move(options)) {}

    event_loop loop_;
    detail::db_config_storage config_;
    db_migrator_options_storage options_;
};

db_migrator::storage_owner_type db_migrator::make_storage(event_loop loop, const db_config& config, const db_migrator_options& options) {
    if (!loop.valid()) {
        throw std::invalid_argument("database migrator requires a valid event loop");
    }
    db_migrator_options_storage stored_options(options, config.driver_);
    detail::db_config_storage stored_config(config);
    require_client_host_lookup(stored_config.host_, loop.worker());
    return std::make_unique<storage_type>(std::move(loop), std::move(stored_config), std::move(stored_options));
}

db_migrator::db_migrator(event_loop loop, const db_config& config, const db_migrator_options& options) :
    storage_(make_storage(std::move(loop), config, options)) {}

db_migrator::~db_migrator() = default;

db_migrator::db_migrator(db_migrator&&) noexcept = default;

db_migrator& db_migrator::operator=(db_migrator&&) noexcept = default;

task<db_migration_report> db_migrator::migrate(std::span<const db_migration> migrations, operation_options operation) const& {
    if (storage_ == nullptr) {
        throw std::logic_error("database migrator has been moved from");
    }
    detail::validate_migration_list(migrations, storage_->config_.driver_);
    return detail::db_migration_runner::run(storage_->loop_, storage_->config_, std::vector<db_migration>(migrations.begin(), migrations.end()), storage_->options_, std::move(operation));
}

db_migration_report db_migrator::run(const db_config& config, std::span<const db_migration> migrations, const db_migrator_options& options, operation_options operation) {
    if (worker_ref::current().valid()) {
        throw std::logic_error("use db_migrator::migrate on an event-loop worker");
    }
    // The pool owns the one-thread blocking pool that looks a DNS host up.
    event_loop_pool loops({.loop_count_ = 1});
    const db_migrator migrator(loops.loop(0), config, options);
    auto migration = migrator.migrate(migrations, std::move(operation));
    loops.start();
    auto root = loops.loop(0).submit(std::move(migration)).take_value();
    root.wait();
    loops.join();
    return std::move(root).take_value();
}

}  // namespace ruvia
