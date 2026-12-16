// Standalone PostgreSQL + Redis ORM on application-owned loops, without application.
// Read-only demo: use the orm example's orm_demo_device table (run its migration
// first). Redis HASH lookup needs ordinary Redis, not Redis Search.
// Build with RUVIA_ENABLE_POSTGRESQL=ON and RUVIA_ENABLE_REDIS=ON.
// Configure the RUVIA_DB_* and RUVIA_REDIS_HOST variables used in main().
// Each service is constructed and shut down on its own loop. Operation handles
// borrow their client; mapped entity results own their nested values.
// backend_config.h backend_tls() reads RUVIA_DB_TLS and RUVIA_REDIS_TLS plus CA/CERT/KEY.
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "backend_config.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_repository.h"
#include "ruvia/middleware.h"
#include "ruvia/redis_entity.h"
#include "ruvia/redis_executor.h"
#include "ruvia/redis_repository.h"
#include "ruvia/worker_pool.h"

namespace ruvia::examples::event_loop_backends_example {
using namespace ruvia;

RUVIA_DB_ENTITY(device, "orm_demo_device", RUVIA_DB_COLUMN(id, std::int64_t, db_column_options{.primary_key_ = true}), RUVIA_DB_COLUMN(name, std::string));

RUVIA_REDIS_ENTITY(cached_device, "devices", RUVIA_REDIS_COLUMN(id, model_string, redis_column_options{.primary_key_ = true}), RUVIA_REDIS_COLUMN(name, model_string));

// Application composition, not a framework service registry. Each instance
// owns independent pools and memory; only its loop may use these clients.
struct loop_backends final {
    loop_backends(event_loop_ref owner_value, const db_config& sql, const redis_config& cache) :
        loop_(std::move(owner_value)),
        db_(loop_, sql),
        redis_(loop_, cache) {}

    task<void> connect() {
        co_await db_.connect();
        co_await redis_.connect();
    }

    task<void> shutdown() {
        std::exception_ptr failure;
        try {
            co_await redis_.shutdown();
        } catch (...) {
            failure = std::current_exception();
        }
        try {
            co_await db_.shutdown();
        } catch (...) {
            if (!failure) {
                failure = std::current_exception();
            }
        }
        if (failure) {
            std::rethrow_exception(failure);
        }
    }

    task<void> read() {
        // Both operations explicitly use ORM; no raw SQL/Redis escape hatch.
        auto devices = db_.executor().repository<device>();
        // A primary-key lookup reads the hash directly; no RediSearch index.
        auto cached = redis_.executor().repository<cached_device>();
        auto device = co_await devices.find_first({.where_ = device::column<"id">() == 1});
        auto cache = co_await cached.find_first({.where_ = cached_device::column<"id">() == "1"});
        // Keep worker-affine operations here; mapped entities own their values
        // independently of the client pools.
        if (device && cache) {
            (void)(device->get<"name">() == cache->get<"name">().view());
        }
    }

    event_loop_ref loop_;
    db_client db_;
    redis_client redis_;
};

}  // namespace ruvia::examples::event_loop_backends_example

int main(int argc, char** argv) {
    using namespace ruvia;
    using namespace ruvia::examples::event_loop_backends_example;
    if (argc != 2 || std::string_view(argv[1]) != "--run") {
        std::cout << "Use --run after creating orm_demo_device with the orm example.\n"
                     "Configure RUVIA_DB_HOST/USER/PASSWORD/DATABASE and RUVIA_REDIS_HOST.\n";
        return 0;
    }
    try {
        auto& app = ruvia::app();
        app.load_dotenv();
        const example::environment env(&app.env());
        auto sql = example::database_config(env, db_driver::postgresql);
        if (!env.get("RUVIA_DB_USER")) {
            sql.username_ = "postgres";
        }
        if (!env.get("RUVIA_DB_DATABASE")) {
            sql.database_ = "postgres";
        }
        auto cache = example::redis_config(env);
        worker_pool pool({.loop_count_ = 2});
        std::vector<std::unique_ptr<loop_backends>> backends;
        for (std::size_t index = 0; index < pool.loop_count(); ++index) {
            backends.push_back(std::make_unique<loop_backends>(pool.loop(index), sql, cache));
        }
        pool.start();
        std::exception_ptr failure;
        std::vector<root_task<void>> tasks;
        auto observe = [&] {
            for (auto& task : tasks) {
                try {
                    std::move(task).take_value();
                } catch (...) {
                    if (!failure) {
                        failure = std::current_exception();
                    }
                    for (auto& backend : backends) {
                        backend->redis_.request_stop();
                        backend->db_.request_stop();
                    }
                }
            }
            tasks.clear();
        };
        try {
            for (auto& backend : backends) {
                tasks.push_back(backend->loop_.submit(backend->connect()).take_value());
            }
            // All clients must be ready before publishing any business work.
            observe();
            if (!failure) {
                for (auto& backend : backends) {
                    tasks.push_back(backend->loop_.submit(backend->read()).take_value());
                }
                observe();
            }
            // Stop business admission first; loop threads must remain running
            // until every client has cancelled and joined its operations.
            for (auto& backend : backends) {
                tasks.push_back(backend->loop_.submit(backend->shutdown()).take_value());
            }
            observe();
        } catch (...) {
            if (!failure) {
                failure = std::current_exception();
            }
            // Also covers failure while launching a root task. Loop stop hooks
            // close clients; join drains all previously accepted work.
            pool.request_stop();
            observe();
        }
        pool.request_stop();
        pool.join();
        if (failure) {
            std::rethrow_exception(failure);
        }
        std::cout << "Both loops completed SQL and Redis ORM lookups.\n";
    } catch (...) {
        std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
        return 1;
    }
}
