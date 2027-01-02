// Core SQL & standalone backend loops: offline SQL/schema generation (default),
// HTTP server with direct SQL/streaming/transactions (--serve), and standalone
// worker_pool event-loop backends (--loops).
// Build with RUVIA_ENABLE_MARIADB=ON and/or RUVIA_ENABLE_POSTGRESQL=ON.

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "backend_config.h"
#include "ruvia/app.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/db_client.h"
#include "ruvia/db_installer.h"
#include "ruvia/db_migration.h"
#ifdef RUVIA_ENABLE_POSTGRESQL
#include "ruvia/db_pg_query.h"
#include "ruvia/db_pg_schema.h"
#endif
#include "ruvia/db_query.h"
#include "ruvia/db_repository.h"
#include "ruvia/db_schema.h"
#include "ruvia/middleware.h"
#ifdef RUVIA_ENABLE_REDIS
#include "ruvia/redis_client.h"
#include "ruvia/redis_entity.h"
#include "ruvia/redis_executor.h"
#include "ruvia/redis_repository.h"
#endif
#include "ruvia/routes.h"
#include "ruvia/worker_pool.h"

namespace ruvia::examples::sql_core_example {
using namespace ruvia;

RUVIA_MODEL(device, RUVIA_DB_TABLE("orm_demo_device"), RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK), RUVIA_REQUIRED_FIELD(name, std::string));
#ifdef RUVIA_ENABLE_REDIS
RUVIA_MODEL(cached_device, RUVIA_REDIS_PREFIX("devices"), RUVIA_REQUIRED_FIELD(id, std::string, RUVIA_PK), RUVIA_REQUIRED_FIELD(name, std::string));
#endif

db_driver configured_driver(std::optional<std::string_view> name) {
#if defined(RUVIA_ENABLE_MARIADB)
    if (!name || *name == "mariadb") {
        return db_driver::mariadb;
    }
#endif
#if defined(RUVIA_ENABLE_POSTGRESQL)
    if (!name || *name == "postgresql") {
        return db_driver::postgresql;
    }
#endif
    throw std::invalid_argument("unknown or disabled RUVIA_DB_DRIVER");
}

void print_query(const db_query& query, db_driver driver) {
    const auto stmt = query.compile(driver);
    std::cout << stmt.sql() << "\nparams=" << stmt.params().size() << "\n\n";
}

void print_offline_sql() {
    db_query q;
    const auto amt = db_expr::table_column("o", "amount");
    const auto total = db_expr::sum(amt);
    q.select({db_expr::table_column("u", "name"), total.as("total")}).from("users", "u").join(db_join_type::inner, "orders", "o", db_expr::table_column("u", "id") == db_expr::table_column("o", "user_id")).where(amt.between(10, 1000)).group_by({db_expr::table_column("u", "id"), db_expr::table_column("u", "name")}).having(total > 100).order_by(total, order_direction::desc).limit(10);
    print_query(q, db_driver::postgresql);
    print_query(q, db_driver::mariadb);

    db_query ins;
    ins.insert_into("users", {"id", "name"}).values({db_expr::value(7), db_expr::value("Ada")});
    print_query(ins, db_driver::postgresql);
    db_query upd;
    upd.update("users").set("name", db_expr::value("Grace")).where(db_expr::column("id") == 7);
    print_query(upd, db_driver::mariadb);

#ifdef RUVIA_ENABLE_POSTGRESQL
    pg_query candidates;
    candidates.select(db_expr::column("id")).from("jobs").where(db_expr::column("state") == "ready").limit(5).lock({.mode_ = pg_row_lock::update, .wait_ = db_row_lock_wait::skip_locked});
    pg_query claim;
    claim.with("candidates", candidates).update("jobs", "j").set("state", db_expr::value("running")).update_from("candidates", "c").where(db_expr::table_column("j", "id") == db_expr::table_column("c", "id")).returning({db_expr::table_column("j", "id")});
    const auto claimed = claim.compile();
    std::cout << claimed.sql() << "\n\n";

    pg_schema schema;
    const std::array<std::string_view, 3> quality{"raw", "checked", "invalid"};
    schema.create_enum("sample_quality", quality);
    schema.create_table(pg_table_definition{.name_ = "samples", .columns_ = {{.name_ = "device", .type_ = {.data_type_ = db_data_type::text}}, {.name_ = "quality", .type_ = {.custom_name_ = "sample_quality"}, .default_value_ = db_expr::value("raw")}, {.name_ = "recorded_at", .type_ = {.data_type_ = db_data_type::timestamp_tz}}}, .if_not_exists_ = true});
    schema.create_index(pg_index_definition{.name_ = "samples_device_time", .table_ = "samples", .keys_ = {{.column_ = "device"}, {.column_ = "recorded_at", .order_ = order_direction::desc}}, .if_not_exists_ = true});
    schema.create_extension("timescaledb");
    auto ts = schema.timescale();
    ts.create_hypertable({.table_ = "samples", .time_column_ = "recorded_at", .chunk_interval_ = db_expr::raw_sql("INTERVAL '1 day'"), .if_not_exists_ = true});
    ts.add_retention_policy("samples", db_expr::raw_sql("INTERVAL '90 days'"));
    for (const auto& m : schema.compile("samples_001")) {
        std::cout << m.id() << '\n'
                  << m.sql() << "\n\n";
    }
    pg_procedure proc;
    proc.declare_variable({.name_ = "rev", .type_ = {.data_type_ = db_data_type::integer}, .default_value_ = db_expr::value(1)});
    proc.begin_if(db_expr::column("rev") < 2);
    proc.assign("rev", db_expr::value(2));
    proc.end_if();
    std::cout << proc.body() << '\n';
#endif
}

class database_controller final {
public:
    static void routes(ruvia::routes& r) {
        auto group = r.group("/db");
        group.get("/users/:id", &database_controller::find_user);
        group.get("/users", &database_controller::stream_users);
        group.post("/users", &database_controller::create_user);
        group.post("/transfer", &database_controller::transfer);
    }

private:
    task<http_response> find_user(buffered_context& c) {
        const auto sql = db(c);
        auto result = co_await sql.query(sql.driver() == db_driver::postgresql ? "SELECT id, name FROM users WHERE id = $1" : "SELECT id, name FROM users WHERE id = ?", c.request().param("id").value_or(""));
        co_return response::text(result.empty() ? "not found\n" : "found\n", {.status_ = result.empty() ? http_status::not_found : http_status::ok});
    }

    task<http_response> stream_users(buffered_context& c) {
        std::string body;
        auto rows = co_await db(c).query_stream("SELECT name FROM users ORDER BY id");
        while (auto row = co_await rows.read()) {
            const auto name = row->find("name");
            if (name.status_ != unique_lookup_status::found) {
                throw std::runtime_error("missing unique name column");
            }
            body.append(name.value_.as<std::string_view>().value_or("")).push_back('\n');
        }
        co_return response::text(std::move(body));
    }

    task<http_response> create_user(buffered_context& c) {
        const auto name = co_await c.body().read_text();
        const auto sql = db(c);
        std::optional<std::uint64_t> id;
        if (sql.driver() == db_driver::postgresql) {
            auto res = co_await sql.query<"INSERT INTO users(name) VALUES ($1) RETURNING id", db_driver::postgresql>(name);
            const auto col = res.empty() ? db_field_lookup{} : res.front().find("id");
            if (col.status_ == unique_lookup_status::found) {
                id = col.value_.as<std::uint64_t>();
            }
        } else {
            id = (co_await sql.execute<"INSERT INTO users(name) VALUES (?)">(name)).last_insert_id();
        }
        if (!id) {
            throw std::runtime_error("INSERT did not return a valid user id");
        }
        std::string body("created id=");
        append_decimal(body, *id);
        body.push_back('\n');
        co_return response::text(std::move(body), {.status_ = http_status::created});
    }

    task<http_response> transfer(buffered_context& c) {
        const bool transferred = co_await db(c).with_options({.timeout_ = std::chrono::seconds(5)}).in_transaction([](db_transaction& tx) -> task<bool> {
            const auto update = tx.driver() == db_driver::postgresql ? "UPDATE accounts SET balance = balance + $1 WHERE id = $2" : "UPDATE accounts SET balance = balance + ? WHERE id = ?";
            if ((co_await tx.execute(update, -100, 1)).affected_rows() != 1 || (co_await tx.execute(update, 100, 2)).affected_rows() != 1) {
                co_await tx.rollback();
                co_return false;
            }
            co_return true;
        });
        if (!transferred) {
            co_return response::text("transfer account missing\n", {.status_ = http_status::conflict});
        }
        co_return response::text("transfer committed\n");
    }
};

struct loop_backends final {
    loop_backends(worker_ref owner, const db_config& sql
#ifdef RUVIA_ENABLE_REDIS
        ,
        const redis_config& cache
#endif
        ) :
        loop_(std::move(owner)),
        db_(loop_, sql)
#ifdef RUVIA_ENABLE_REDIS
        ,
        redis_(loop_, cache)
#endif
    {
    }

    task<void> run_once() {
        std::exception_ptr failure;
        try {
            co_await db_.connect();
#ifdef RUVIA_ENABLE_REDIS
            co_await redis_.connect();
            (void)co_await redis_.executor().repository<cached_device>().find_first({.where_ = redis_column<cached_device, "id">() == "1"});
#endif
            (void)co_await db_.executor().repository<device>().find_first({.where_ = db_column<device, "id">() == 1});
        } catch (...) {
            failure = std::current_exception();
        }
#ifdef RUVIA_ENABLE_REDIS
        co_await example::shutdown_backend(redis_, failure);
#endif
        co_await example::shutdown_backend(db_, failure);
        if (failure) {
            std::rethrow_exception(failure);
        }
    }

    worker_ref loop_;
    db_client db_;
#ifdef RUVIA_ENABLE_REDIS
    redis_client redis_;
#endif
};

void run_standalone_loops(const example::environment& env) {
    const auto sql = example::database_config(env, configured_driver(env.get("RUVIA_DB_DRIVER")));
#ifdef RUVIA_ENABLE_REDIS
    const auto cache = example::redis_config(env);
#endif
    worker_pool pool({.worker_count_ = 2});
    std::vector<std::unique_ptr<loop_backends>> backends;
    for (std::size_t i = 0; i < pool.worker_count(); ++i) {
#ifdef RUVIA_ENABLE_REDIS
        backends.push_back(std::make_unique<loop_backends>(pool.worker(i), sql, cache));
#else
        backends.push_back(std::make_unique<loop_backends>(pool.worker(i), sql));
#endif
    }
    std::vector<root_task<void>> tasks;
    tasks.reserve(backends.size());
    pool.start();
    std::exception_ptr failure;
    try {
        for (auto& b : backends) {
            auto submitted = b->loop_.submit(b->run_once());
            if (!submitted.accepted()) {
                throw std::runtime_error("backend worker rejected lookup");
            }
            tasks.push_back(std::move(submitted).take_value());
        }
    } catch (...) {
        // Accepted tasks borrow their backend until they finish.
        failure = std::current_exception();
    }
    for (auto& t : tasks) {
        try {
            std::move(t).take_value();
        } catch (...) {
            if (!failure) {
                failure = std::current_exception();
            }
        }
    }
    pool.request_stop();
    pool.join();
    if (failure) {
        std::rethrow_exception(failure);
    }
    std::cout << "All loops completed backend lookups.\n";
}

}  // namespace ruvia::examples::sql_core_example

int main(int argc, char** argv) {
    using namespace ruvia::examples::sql_core_example;
    try {
        if (argc == 1) {
            print_offline_sql();
            return 0;
        }
        auto& app = ruvia::app();
        app.load_dotenv();
        const example::environment env(&app.env());
        const std::string_view mode(argv[1]);
        if (argc == 2 && mode == "--loops") {
            run_standalone_loops(env);
            return 0;
        }
        if (argc != 2 || mode != "--serve") {
            throw std::invalid_argument("usage: ruvia_example_sql_core [--serve|--loops]");
        }
        auto config = example::database_config(env, configured_driver(env.get("RUVIA_DB_DRIVER")));
        config.acquire_timeout_ = std::chrono::seconds(2);
        config.command_timeout_ = std::chrono::seconds(30);
        if (config.username_.empty() || config.database_.empty()) {
            throw std::invalid_argument("set RUVIA_DB_USER and RUVIA_DB_DATABASE");
        }
        static const std::array mariadb_migrations{
            ruvia::db_migration{{.id_ = "001_users", .sql_ = "CREATE TABLE IF NOT EXISTS users (id BIGINT UNSIGNED NOT NULL AUTO_INCREMENT PRIMARY KEY, name VARCHAR(120) NOT NULL)"}},
            ruvia::db_migration{{.id_ = "002_accounts", .sql_ = "CREATE TABLE IF NOT EXISTS accounts (id BIGINT UNSIGNED NOT NULL PRIMARY KEY, balance BIGINT NOT NULL)"}},
        };
        static const std::array pg_migrations{
            ruvia::db_migration{{.id_ = "001_users", .sql_ = "CREATE TABLE IF NOT EXISTS users (id BIGINT GENERATED BY DEFAULT AS IDENTITY PRIMARY KEY, name VARCHAR(120) NOT NULL)"}},
            ruvia::db_migration{{.id_ = "002_accounts", .sql_ = "CREATE TABLE IF NOT EXISTS accounts (id BIGINT PRIMARY KEY, balance BIGINT NOT NULL)"}},
        };
        if (env.get<bool>("RUVIA_DB_MIGRATE").value_or(false)) {
            if (config.driver_ == ruvia::db_driver::postgresql) {
                ruvia::db_migrator::run(config, pg_migrations);
            } else {
                ruvia::db_migrator::run(config, mariadb_migrations);
            }
        }
        app.install(ruvia::use_db(config))
            .controller<database_controller>()
            .append_listener({.address_ = "0.0.0.0", .service_ = ruvia::http_service{.port_ = 8086}})
            .set_workers({.worker_count_ = 2, .process_signal_handlers_ = ruvia::process_signal_handler_policy::install})
            .run();
    } catch (...) {
        std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
        return 1;
    }
}
