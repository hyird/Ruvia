// PostgreSQL computed columns and transaction options. Print the migration by
// default; --migrate --run applies it and exercises the repository against the
// database selected by RUVIA_DB_HOST/PORT/USER/PASSWORD/DATABASE.
// Build with RUVIA_ENABLE_POSTGRESQL=ON. Includes generated columns, RETURNING,
// retained entity results, transaction isolation and read-only transactions.
// backend_config.h backend_tls() reads RUVIA_DB_TLS/CA/CERT/KEY for database transport.

#include <chrono>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

#include "backend_config.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_migration.h"
#include "ruvia/db_repository.h"
#include "ruvia/db_schema.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/middleware.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_timer.h"

namespace ruvia::examples::orm_columns_example {
using namespace ruvia;

RUVIA_DB_ENTITY(line_item, "orm_column_line_item", RUVIA_DB_COLUMN(id, std::int64_t, db_column_options{.primary_key_ = true}), RUVIA_DB_COLUMN(quantity, std::int64_t), RUVIA_DB_COLUMN(unit_price, std::int64_t), RUVIA_DB_COLUMN(total, std::int64_t, db_column_options{.generated_type_ = db_generated_type::stored}));

void require(bool condition, std::string_view message) {
    if (!condition) {
        throw std::runtime_error(std::string(message));
    }
}

auto migrations() {
    db_schema schema({.driver_ = db_driver::postgresql});
    schema.create_table<line_item>({.generated_columns_ = {{"total", db_expr::column("quantity") * db_expr::column("unit_price")}}});
    return schema.compile("orm_columns_001");
}

task<void> run_cancelled_transaction(db_executor session, stop_token stop, bool& cancelled) {
    cancelled = co_await session.in_transaction([stop = std::move(stop)](db_transaction& transaction) -> task<bool> {
        bool op_cancelled = false;
        try {
            (void)co_await transaction.with_options({.timeout_ = std::chrono::seconds(5), .stop_token_ = stop}).query("SELECT pg_sleep(3)");
        } catch (const db_error& error) {
            op_cancelled = error.code() == backend_error_code::cancelled;
        }
        co_return op_cancelled && !transaction.active();
    });
}

task<void> verify_operation_options(db_client& db) {
    const auto session = db.executor();
    {
        co_await session.in_transaction([](db_transaction& transaction) -> task<void> {
            stop_source stopped;
            stopped.request_stop();
            bool cancelled = false;
            try {
                (void)co_await transaction.with_options({.stop_token_ = stopped.token()}).repository<line_item>().find_and_count();
            } catch (const db_error& error) {
                cancelled = error.code() == backend_error_code::cancelled;
            }
            require(cancelled && transaction.active(), "pre-cancelled ORM operation consumed the transaction");
            const auto rows = co_await transaction.with_options({.timeout_ = std::chrono::seconds(1)}).repository<line_item>().find();
            (void)rows;
            co_await transaction.savepoint("bounded", {.timeout_ = std::chrono::seconds(1)});
            co_await transaction.rollback_to_savepoint("bounded", {.timeout_ = std::chrono::seconds(1)});
            co_await transaction.release_savepoint("bounded", {.timeout_ = std::chrono::seconds(1)});
            co_await transaction.commit({.timeout_ = std::chrono::seconds(1)});
        });
    }
    {
        const bool timed_out = co_await session.with_options({.timeout_ = std::chrono::milliseconds(200)}).in_transaction([](db_transaction& transaction) -> task<bool> {
            bool op_timed_out = false;
            try {
                (void)co_await transaction.with_options({.timeout_ = std::chrono::milliseconds(100)}).with_options({.timeout_ = std::chrono::seconds(5)}).query("SELECT pg_sleep(3)");
            } catch (const db_error& error) {
                op_timed_out = error.code() == backend_error_code::timeout;
            }
            co_return op_timed_out && !transaction.active();
        });
        require(timed_out, "transaction options relaxed the inherited operation budget");
    }
    {
        stop_source stop;
        bool cancelled = false;
        task_group pending(db.worker());
        pending.spawn(run_cancelled_transaction(session, stop.token(), cancelled));
        (void)co_await sleep_for(db.worker(), std::chrono::milliseconds(50));
        stop.request_stop();
        co_await pending.join();
        require(cancelled, "inflight transaction cancellation did not retire its lease");
    }
    const auto reusable = co_await session.query("SELECT 1 AS ready");
    require(reusable.size() == 1, "retired transaction prevented the next connection from being used");
}

task<void> demonstrate(db_client& db, db_client& concurrent) {
    auto session = db.executor();
    auto items = session.repository<line_item>();
    line_item input;
    input.set<"id">(1);
    input.set<"quantity">(3);
    input.set<"unit_price">(7);
    // Even explicitly supplied computed values are excluded from writes.
    input.set<"total">(-1);
    (void)co_await items.delete_by(line_item::column<"id">() == 1);
    require((co_await items.insert(input)).affected_rows() == 1, "INSERT affected row count differs");
    const auto inserted = co_await items.find_first({.where_ = line_item::column<"id">() == 1});
    require(inserted && inserted->get<"total">() == 21, "computed INSERT value differs");

    line_item changes;
    changes.set<"quantity">(4);
    changes.set<"total">(-2);
    require((co_await items.update(line_item::column<"id">() == 1, changes)).affected_rows() == 1, "UPDATE affected row count differs");
    const auto updated = co_await items.find_first({.where_ = line_item::column<"id">() == 1});
    require(updated && updated->get<"total">() == 28, "computed UPDATE value differs");
    input.set<"quantity">(5);
    require((co_await items.upsert(input, "id")).affected_rows() == 1, "UPSERT affected row count differs");
    const auto retained = co_await items.find_first({.where_ = line_item::column<"id">() == 1});
    require(retained && retained->get<"total">() == 35, "computed UPSERT value differs");

    co_await session.in_transaction([concurrent_db = concurrent.executor()](db_transaction& snapshot) -> task<void> {
        auto snapshot_items = snapshot.repository<line_item>();
        const auto before = co_await snapshot_items.find_first({.where_ = line_item::column<"id">() == 1});
        line_item concurrent_changes;
        concurrent_changes.set<"quantity">(6);
        require((co_await concurrent_db.repository<line_item>().update(line_item::column<"id">() == 1, concurrent_changes)).affected_rows() == 1, "concurrent UPDATE affected row count differs");
        const auto after = co_await snapshot_items.find_first({.where_ = line_item::column<"id">() == 1});
        require(before && after && before->get<"total">() == 35 && after->get<"total">() == 35, "repeatable-read snapshot changed after another connection committed");

        bool rejected = false;
        try {
            (void)co_await snapshot_items.update(line_item::column<"id">() == 1, concurrent_changes);
        } catch (const db_error& error) {
            rejected = error.code() == backend_error_code::command_failed;
        }
        require(rejected, "read-only transaction accepted a write");
    }, {.isolation_ = db_transaction_isolation::repeatable_read, .access_mode_ = db_transaction_access_mode::read_only});
    // Failed transactions are retired by the backend. A new transaction must
    // retain the server defaults, without inheriting read-only access.
    co_await session.in_transaction([](db_transaction& writable) -> task<void> {
        line_item writable_changes;
        writable_changes.set<"quantity">(6);
        require((co_await writable.repository<line_item>().update(line_item::column<"id">() == 1, writable_changes)).affected_rows() == 1, "writable UPDATE affected row count differs");
    });
    const auto current = co_await items.find_first({.where_ = line_item::column<"id">() == 1});
    require(current && current->get<"total">() == 42, "default transaction failed to write");
    require(retained->get<"total">() == 35, "later operation changed retained entity data");
    co_await verify_operation_options(db);
    std::cout << "Computed INSERT/UPDATE/UPSERT, retained results, repeatable-read snapshot, "
                 "read-only rejection, default transaction, per-operation budgets and cancellation verified.\n";
}

task<void> run(db_client& db, db_client& concurrent, event_loop_attachment& attachment) {
    std::exception_ptr failure;
    try {
        co_await db.connect({.timeout_ = std::chrono::seconds(5)});
        co_await concurrent.connect({.timeout_ = std::chrono::seconds(5)});
        co_await demonstrate(db, concurrent);
    } catch (...) {
        failure = std::current_exception();
    }
    co_await db.shutdown();
    co_await concurrent.shutdown();
    attachment.request_stop();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

db_config config() {
    auto& app = ruvia::app();
    app.load_dotenv();
    return example::database_config(example::environment(&app.env()), db_driver::postgresql);
}
}  // namespace ruvia::examples::orm_columns_example

int main(int argc, char** argv) {
    using namespace ruvia;
    using namespace ruvia::examples::orm_columns_example;
    try {
        bool migrate = false, execute = false;
        for (int i = 1; i < argc; ++i) {
            if (std::string_view(argv[i]) == "--migrate") {
                migrate = true;
            } else if (std::string_view(argv[i]) == "--run") {
                execute = true;
            } else {
                throw std::invalid_argument("usage: ruvia_example_orm_columns [--migrate] [--run]");
            }
        }
        const auto changes = migrations();
        for (const auto& migration : changes) {
            std::cout << migration.sql() << ";\n";
        }
        if (!migrate && !execute) {
            return 0;
        }
        const auto settings = config();
        if (migrate) {
            ruvia::db_migrator::run(settings, changes);
        }
        if (execute) {
            asio::io_context context_value(asio::config_from_concurrency_hint(ASIO_CONCURRENCY_HINT_UNSAFE_IO));
            auto attachment = event_loop_attachment(context_value);
            db_client db(attachment.loop(), settings);
            db_client concurrent(attachment.loop(), settings);
            auto root = attachment.loop().submit(run(db, concurrent, attachment)).take_value();
            attachment.run();
            std::move(root).take_value();
        }
    } catch (...) {
        std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
        return 1;
    }
}
