// HASH CRUD works with ordinary Redis. Run once with --create-index against
// Redis Search before using GET /users. Index creation is explicit and errors
// if the index already exists; this example never drops existing data/indexes.
// Build with RUVIA_ENABLE_REDIS=ON; configure RUVIA_REDIS_HOST/PORT/USER/PASSWORD.
// Run on port 8091. POST {"id":"1","name":"Ada","age":30} as JSON to
// /users, then GET /users/1. GET /users performs the indexed adult search.
// backend_config.h backend_tls() reads RUVIA_REDIS_TLS/CA/CERT/KEY for Redis transport.
#include <chrono>
#include <cstdint>
#include <exception>
#include <future>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>

#include "backend_config.h"
#include "ruvia/app.h"
#include "ruvia/middleware.h"
#include "ruvia/model_binding.h"
#include "ruvia/model_json.h"
#include "ruvia/redis_client.h"
#include "ruvia/redis_entity.h"
#include "ruvia/redis_executor.h"
#include "ruvia/redis_installer.h"
#include "ruvia/redis_repository.h"
#include "ruvia/routes.h"

namespace ruvia::examples::redis_orm_example {

RUVIA_MODEL(cached_user, RUVIA_REDIS_PREFIX("users"), RUVIA_REQUIRED_FIELD(id, ruvia::model_string, RUVIA_PK), RUVIA_REQUIRED_FIELD(name, ruvia::model_string), RUVIA_REQUIRED_FIELD(age, std::uint32_t));

// Validated once and shared read-only by every worker; repositories borrow it.
[[nodiscard]] const ruvia::redis_search_mapping<cached_user>& cached_user_mapping() {
    static const auto mapping = ruvia::redis_search_mapping<cached_user>::create({
        .indexes_ = {
            {.column_ = "name", .kind_ = ruvia::redis_index_kind::tag, .sortable_ = true},
            {.column_ = "age", .kind_ = ruvia::redis_index_kind::numeric},
        },
    });
    return mapping;
}

RUVIA_MODEL(create_cached_user, RUVIA_REQUIRED_FIELD(id, ruvia::model_string, RUVIA_MIN_BYTES(1, "id is required"), RUVIA_MAX_BYTES(64, "id is too long")), RUVIA_REQUIRED_FIELD(name, ruvia::model_string, RUVIA_MIN_BYTES(1, "name is required"), RUVIA_MAX_BYTES(120, "name is too long")), RUVIA_REQUIRED_FIELD(age, std::uint32_t, RUVIA_MAX(130, "age is too large")));

RUVIA_MODEL(cached_user_response, RUVIA_REQUIRED_FIELD(id, ruvia::model_string), RUVIA_REQUIRED_FIELD(name, ruvia::model_string), RUVIA_REQUIRED_FIELD(age, std::uint32_t));

RUVIA_MODEL(cached_users_response, RUVIA_REQUIRED_FIELD(users, ruvia::model_array<cached_user_response>));

class cached_user_controller final {
public:
    ruvia::task<ruvia::http_response> create(ruvia::buffered_context& c, const create_cached_user& request) {
        cached_user user_value;
        user_value.set<"id">(request.get<"id">().view());
        user_value.set<"name">(request.get<"name">().view());
        user_value.set<"age">(request.get<"age">());
        auto users = ruvia::redis(c).repository<cached_user>(cached_user_mapping());
        const auto result_value = co_await users.insert(user_value, {.ttl_ = std::chrono::hours(1)});
        if (result_value.affected_entities() == 0) {
            co_return ruvia::response::error({.status_ = ruvia::http_status::conflict, .message_ = "user already exists"});
        }
        cached_user_response response;
        fill(response, user_value);
        co_return ruvia::response::json(response, {.status_ = ruvia::http_status::created});
    }
    ruvia::task<ruvia::http_response> find(ruvia::buffered_context& c) {
        auto user_value = co_await ruvia::redis(c).repository<cached_user>(cached_user_mapping()).find_first({.where_ = ruvia::redis_column<cached_user, "id">() == c.request().param("id").value_or("")});
        if (!user_value) {
            co_return ruvia::response::error({.status_ = ruvia::http_status::not_found, .message_ = "user not found"});
        }
        cached_user_response response;
        fill(response, *user_value);
        co_return ruvia::response::json(response);
    }
    ruvia::task<ruvia::http_response> adults(ruvia::buffered_context& c) {
        const ruvia::redis_find_options find_options{.where_ = ruvia::redis_column<cached_user, "age">() >= 18, .order_ = ruvia::redis_column<cached_user, "name">().asc(), .limit_ = 20};
        auto users = co_await ruvia::redis(c).repository<cached_user>(cached_user_mapping()).find(find_options);
        cached_users_response response;
        auto& output = response.ensure<"users">();
        for (const auto& user : users) {
            auto& item = output.emplace_back();
            fill(item, user);
        }
        co_return ruvia::response::json(response);
    }

private:
    static void fill(cached_user_response& response, const cached_user& user_value) {
        response.set<"id">(user_value.get<"id">().view());
        response.set<"name">(user_value.get<"name">().view());
        response.set<"age">(user_value.get<"age">());
    }
};

void cached_user_routes(ruvia::routes& r) {
    auto users = r.group("/users");
    users.post("", &cached_user_controller::create, ruvia::json_body<create_cached_user>{});
    users.get("", &cached_user_controller::adults);
    users.get("/:id", &cached_user_controller::find);
}

ruvia::task<void> create_index_task(ruvia::web_worker_context& worker_value, std::promise<void> completion) {
    try {
        co_await ruvia::redis(worker_value).repository<cached_user>(cached_user_mapping()).create_index();
        completion.set_value();
    } catch (...) {
        completion.set_exception(std::current_exception());
    }
}

}  // namespace ruvia::examples::redis_orm_example

int main(int argc, char** argv) {
    using namespace ruvia::examples::redis_orm_example;
    try {
        const bool create_index = argc == 2 && std::string_view(argv[1]) == "--create-index";
        bool failed = false;
        auto& app = ruvia::app();
        app.load_dotenv();
        const example::environment env_value(&app.env());
        auto config = example::redis_config(env_value);
        app.install(ruvia::use_redis(config))
            .routes(cached_user_routes)
            .append_listener({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = 8091}})
            .set_workers({.worker_count_ = 1, .process_signal_handlers_ = ruvia::process_signal_handler_policy::install})
            .add_start_hook([create_index, &failed] {
            if (!create_index) {
                return;
            }
            const auto workers = ruvia::app().worker_refs();
            std::promise<void> completion;
            auto result_value = completion.get_future();
            const auto posted = workers.front().post([completion = std::move(completion)](ruvia::web_worker_context& worker_value) mutable -> ruvia::task<void> {
                return create_index_task(worker_value, std::move(completion));
            });
            if (posted != ruvia::post_status::accepted) {
                failed = true;
            } else {
                // Only the lifecycle caller blocks. Workers are ready before
                // on_start; request admission stays closed until this returns.
                // Abandoning an unstarted job destroys its promise and wakes get().
                try {
                    result_value.get();
                    std::cout << "Redis user index created.\n";
                } catch (...) {
                    std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
                    failed = true;
                }
            }
            // --create-index is a one-shot operation, never a serving mode.
            ruvia::app().request_stop();
        }).run();
        return failed ? 1 : 0;
    } catch (...) {
        std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
        return 1;
    }
}
