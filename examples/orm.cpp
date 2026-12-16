// PostgreSQL ORM example. With no arguments, print the generated migration. --migrate applies the demo migration; --run executes the demo on the
// database selected by RUVIA_DB_HOST/PORT/USER/PASSWORD/DATABASE.
// Build with RUVIA_ENABLE_POSTGRESQL=ON. Covers typed CRUD, projections,
// CTE writes, locks, returning rows, arrays, trigger functions and query caches.
// RUVIA_ORM_CACHE_REDIS_HOST/PORT opt into the Redis cache provider when built.
// Use a demo database: --run inserts, changes and deletes demonstration rows.
// backend_config.h backend_tls() reads RUVIA_DB_TLS/CA/CERT/KEY and equivalent cache options.

#include <array>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "backend_config.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_migration.h"
#include "ruvia/db_pg_query.h"
#include "ruvia/db_pg_repository.h"
#include "ruvia/db_pg_schema.h"
#include "ruvia/db_query.h"
#include "ruvia/db_repository.h"
#include "ruvia/db_schema.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/middleware.h"
#ifdef RUVIA_ENABLE_REDIS
#include "ruvia/redis_executor.h"
#endif

namespace ruvia::examples::orm_example {
using namespace ruvia;

RUVIA_DB_ENTITY(device, "orm_demo_device", RUVIA_DB_COLUMN(id, std::int64_t, db_column_options{.primary_key_ = true}), RUVIA_DB_COLUMN(name, std::string), RUVIA_DB_COLUMN(revision, std::int64_t, db_column_options{.default_expression_ = fixed_string{"1"}}), RUVIA_DB_COLUMN(labels, std::vector<std::string>, db_column_options{.default_expression_ = fixed_string{"ARRAY[]::text[]"}}));

RUVIA_DB_PROJECTION(device_summary, RUVIA_DB_COLUMN(id, std::int64_t), RUVIA_DB_COLUMN(label, std::string), RUVIA_DB_COLUMN(rank, std::int64_t));

auto migrations() {
    pg_schema schema;
    schema.create_table<device>({.if_not_exists_ = true});
    schema.create_index(pg_index_definition{.name_ = "orm_demo_device_labels", .table_ = device::table_name(), .keys_ = {{.column_ = "labels"}}, .if_not_exists_ = true, .method_ = pg_index_method::gin});

    pg_procedure version;
    version.begin_if(db_expr::table_column("new", "name").is_distinct_from(db_expr::table_column("old", "name")));
    version.assign("new.revision", db_expr::table_column("old", "revision") + 1);
    version.end_if();
    version.return_value(db_expr::column("new"));
    schema.create_trigger_function("orm_demo_version", version, {.replace_ = true});
    schema.drop_trigger(device::table_name(), "orm_demo_version", {.if_exists_ = true});
    schema.create_trigger({.name_ = "orm_demo_version", .table_ = device::table_name(), .function_ = "orm_demo_version", .events_ = {pg_trigger_event::update}});
    return schema.compile("orm_demo_001");
}

task<void> demonstrate(db_client& db) {
    auto executor = db.executor();
    auto devices = executor.repository<device>();
    device input;
    input.set<"id">(1);
    input.set<"name">("Pump station");
    input.set<"revision">(1);
    std::vector<std::string> labels;
    labels.emplace_back("telemetry");
    labels.emplace_back("zone-a");
    input.set<"labels">(std::move(labels));
    // Explicit primary-key conflict target; skips update when values match.
    const auto upserted = co_await devices.upsert(input, "id", {.skip_update_if_no_values_changed_ = true});
    std::cout << "upserted=" << upserted.affected_rows() << '\n';

    const std::array find_order{device::column<"id">().asc()};
    const db_find_options find_options{.where_ = device::column<"id">().between(1, 100) && device::column<"name">().like("%station%") && pg_column(device::column<"labels">()).array_contains({"telemetry"}), .order_ = find_order, .limit_ = 20};
    auto [found, total] = co_await devices.find_and_count(find_options);
    std::cout << "total=" << total << '\n';
    for (const auto& device : found) {
        std::cout << device.get<"id">() << ": " << device.get<"name">() << '\n';
    }

    device patch;
    patch.set<"name">("Pump station updated");
    (void)co_await devices.update(device::column<"id">() == 1, patch);
    (void)co_await devices.update(device::column<"id">() == 1, {device::column<"revision">().increment(1)});
    (void)co_await devices.update(device::column<"id">() == 1, {device::column<"revision">().decrement(1)});
    std::cout << "exists=" << co_await devices.exists({.where_ = device::column<"id">() == 1}) << '\n';
    const auto one = co_await devices.find_first({.where_ = device::column<"id">() == 1});
    if (one) {
        std::cout << "revision=" << one->get<"revision">() << '\n';
    }

    auto builder = devices.query_builder("d");
    builder.where(device::column<"revision">() >= 1);
    std::cout << "matching=" << co_await builder.get_count() << '\n';
    builder.limit(1);
    auto [page, matching] = co_await builder.get_many_and_count();
    std::cout << "page=" << page.size() << ", matching=" << matching << '\n';

    auto summary = devices.query_builder("d");
    const std::array<db_order_term, 1> summary_order{{{db_expr::table_column("d", "id")}}};
    summary.select({{"id"}, {"label", db_expr::call("upper", {db_expr::table_column("d", "name")})}, {"rank", db_expr::call("row_number").over({.order_by_ = summary_order})}});
    const auto summaries = co_await summary.get_many<device_summary>();
    for (const auto& item : summaries) {
        std::cout << item.get<"rank">() << ": " << item.get<"label">() << '\n';
    }
    auto update_summary = devices.update_builder();
    update_summary.where(device::column<"id">() == 1)
        .set({
            {"name", db_expr::call("upper", {db_expr::column("name")})},
            device::column<"revision">().increment(1),
        })
        .returning({{"id"}, device::column<"name">().as("label"), device::column<"revision">().as("rank")});
    const auto changed = co_await update_summary.get_first<device_summary>();
    if (changed) {
        std::cout << "updated=" << changed->get<"label">() << '\n';
    }

    co_await executor.in_transaction([](db_transaction& transaction) -> task<void> {
        auto transactional = transaction.repository<device>();
        auto candidates = transactional.query_builder("candidate");
        candidates.where(device::column<"id">() == 1).limit(1).lock({.mode_ = db_row_lock::update, .skip_locked_ = true});
        auto claim = transactional.update_builder("target");
        pg_write_query_builder(claim).update_from_cte("candidates", "candidate");
        claim.set(device::column<"name">().set("Claimed device")).where(device::column<"id">("target") == device::column<"id">("candidate")).returning();
        auto claimed = transactional.query_builder("claimed");
        claimed.with("candidates", candidates).with("claimed", claim).from_cte("claimed");
        const auto claimed_devices = co_await claimed.get_many();
        std::cout << "claimed=" << claimed_devices.size() << '\n';
        const db_find_options transaction_page{.where_ = device::column<"id">() == 1, .offset_ = 10, .limit_ = 1};
        auto [empty_page, transaction_total] = co_await transactional.find_and_count(transaction_page);
        std::cout << "empty page=" << empty_page.size() << ", transaction total=" << transaction_total << '\n';
        const auto locked = co_await transactional.find_first({.where_ = device::column<"id">() == 1, .lock_ = db_lock_options{.mode_ = db_row_lock::update, .skip_locked_ = true}});
        if (locked) {
            (void)co_await transactional.remove(*locked);
        }
        co_await transaction.rollback();
    });
    std::cout << "after rollback=" << co_await devices.count() << '\n';
}

#ifdef RUVIA_ENABLE_REDIS
task<void> demonstrate_cache(db_client& db) {
    auto executor = db.executor();
    auto devices = executor.repository<device>();
    const std::array cache_order{device::column<"id">().asc()};
    const db_find_options options{.order_ = cache_order, .limit_ = 20, .cache_ = db_cache_options{.id_ = "device-page", .duration_ = std::chrono::seconds(30)}};
    auto [page, total] = co_await devices.find_and_count(options);
    std::cout << "cached page=" << page.size() << ", total=" << total << '\n';
    auto query = devices.query_builder();
    query.cache({.duration_ = std::chrono::seconds(5)});
    std::cout << "cached count=" << co_await query.get_count() << '\n';
    // The id covers the page and the count find_and_count derived from it.
    const std::array<std::string_view, 1> ids{"device-page"};
    co_await executor.query_result_cache().remove(ids);
}
#endif

task<void> run(const db_config& settings, event_loop_attachment& attachment, const example::environment& env) {
    std::exception_ptr failure;
    std::unique_ptr<db_client> db;
#ifdef RUVIA_ENABLE_REDIS
    std::unique_ptr<redis_client> redis;
#endif
    try {
        if (const auto port = env.get<std::uint16_t>("RUVIA_ORM_CACHE_REDIS_PORT")) {
#ifdef RUVIA_ENABLE_REDIS
            auto config = example::redis_config(env, "RUVIA_ORM_CACHE_REDIS");
            redis = std::make_unique<redis_client>(attachment.loop(), config);
            co_await redis->connect();
            auto store_value = redis->executor();
            db = std::make_unique<db_client>(attachment.loop(), settings, store_value, db_cache_config{.key_prefix_ = "orm-demo"});
#else
            (void)port;
            throw std::invalid_argument("ORM query caching requires Redis support");
#endif
        } else {
            db = std::make_unique<db_client>(attachment.loop(), settings);
        }
        co_await db->connect();
        co_await demonstrate(*db);
#ifdef RUVIA_ENABLE_REDIS
        if (redis) {
            co_await demonstrate_cache(*db);
        }
#endif
    } catch (...) {
        failure = std::current_exception();
    }
    if (db) {
        co_await db->shutdown();
    }
#ifdef RUVIA_ENABLE_REDIS
    if (redis) {
        co_await redis->shutdown();
    }
#endif
    attachment.request_stop();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

db_config config(const example::environment& env) {
    return example::database_config(env, db_driver::postgresql);
}
}  // namespace ruvia::examples::orm_example

int main(int argc, char** argv) {
    using namespace ruvia;
    using namespace ruvia::examples::orm_example;
    try {
        bool migrate = false, execute = false;
        for (int i = 1; i < argc; ++i) {
            if (std::string_view(argv[i]) == "--migrate") {
                migrate = true;
            } else if (std::string_view(argv[i]) == "--run") {
                execute = true;
            } else {
                throw std::invalid_argument("usage: ruvia_example_orm [--migrate] [--run]");
            }
        }
        const auto changes = migrations();
        for (const auto& migration : changes) {
            std::cout << migration.sql() << ";\n";
        }
        if (!migrate && !execute) {
            return 0;
        }
        auto& app = ruvia::app();
        app.load_dotenv();
        const example::environment env(&app.env());
        const auto settings = config(env);
        if (migrate) {
            ruvia::db_migrator::run(settings, changes);
        }
        if (execute) {
            asio::io_context context_value(asio::config_from_concurrency_hint(ASIO_CONCURRENCY_HINT_UNSAFE_IO));
            auto attachment = event_loop_attachment(context_value);
            auto root = attachment.loop().submit(run(settings, attachment, env)).take_value();
            attachment.run();
            std::move(root).take_value();
        }
    } catch (...) {
        std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
        return 1;
    }
}
