#include "ruvia/redis_repository.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/error.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/use_future.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>
#include <openssl/evp.h>

#include "redis_peer.h"
#include "redis_test_harness.h"
#include "ruvia/entity_interop.h"
#include "ruvia/entity_storage.h"
#include "ruvia/model_json.h"
#include "ruvia/redis_entity.h"
#include "ruvia/task.h"
#include "ruvia/worker_pool.h"
#include "web/db/redis_repository_support.h"
#include "worker_task_fixture.h"

namespace redis_repository_core_tests {
namespace {
using ruvia::redis_index_kind;

RUVIA_REDIS_ENTITY(test_redis_user, "users", RUVIA_REDIS_COLUMN(id, ruvia::model_string, ruvia::redis_column_options{.primary_key_ = true}), RUVIA_REDIS_COLUMN(name, std::string), RUVIA_REDIS_COLUMN(active, bool), RUVIA_REDIS_COLUMN(role, std::string, ruvia::redis_column_options{.nullable_ = true}), RUVIA_REDIS_COLUMN(age, std::int32_t, ruvia::redis_column_options{.nullable_ = true}), RUVIA_REDIS_COLUMN(score, double, ruvia::redis_column_options{.nullable_ = true}));

// Built once and borrowed by every repository, like an application would.
const ruvia::redis_search_mapping& test_redis_user_mapping() {
    static const auto mapping = ruvia::redis_search_mapping::create<test_redis_user>({.indexes_ = {{.column_ = "name", .kind_ = redis_index_kind::tag}}});
    return mapping;
}

RUVIA_REDIS_ENTITY(test_redis_unsigned_pk_user, "upk_users", RUVIA_REDIS_COLUMN(id, std::uint64_t, ruvia::redis_column_options{.primary_key_ = true}), RUVIA_REDIS_COLUMN(name, std::string));

RUVIA_REDIS_ENTITY(test_redis_signed_pk_user, "spk_users", RUVIA_REDIS_COLUMN(id, std::int64_t, ruvia::redis_column_options{.primary_key_ = true}), RUVIA_REDIS_COLUMN(name, std::string));

RUVIA_REDIS_ENTITY(redis_search_page_row, "search-page", RUVIA_REDIS_COLUMN(id, ruvia::model_string, ruvia::redis_column_options{.primary_key_ = true}), RUVIA_REDIS_COLUMN(name, std::string), RUVIA_REDIS_COLUMN(role, std::string, ruvia::redis_column_options{.nullable_ = true}), RUVIA_REDIS_COLUMN(Role, std::string), RUVIA_REDIS_COLUMN(score, double));

template <ruvia::fixed_string prefix>
struct namespaced_hash final : ruvia::redis_entity_base<namespaced_hash<prefix>, prefix,
                                   RUVIA_REDIS_COLUMN(id, std::string, ruvia::redis_column_options{.primary_key_ = true})> {};

// Deterministic RESP2 peer: answers each command array with the next canned
// reply and records every received command. A stalled peer leaves its first
// command unanswered until the client closes the connection.
class redis_command_server final {
public:
    struct stalled_tag final {};

    explicit redis_command_server(std::vector<std::string> replies, std::chrono::milliseconds reply_delay = {}) :
        redis_command_server(std::move(replies), false, reply_delay) {}

    explicit redis_command_server(stalled_tag) :
        redis_command_server(std::vector<std::string>(), true, {}) {}

    ~redis_command_server() noexcept {
        const int unwinding = std::uncaught_exceptions();
        try {
            finish();
        } catch (const std::exception& error) {
            if (unwinding == 0) {
                ADD_FAILURE() << "redis_command_server failed: " << error.what();
            }
        } catch (...) {
            if (unwinding == 0) {
                ADD_FAILURE() << "redis_command_server failed with unknown exception";
            }
        }
    }

    [[nodiscard]] std::uint16_t port() const {
        return acceptor_.local_endpoint().port();
    }

    void wait_until_commands_read() {
        if (commands_read_future_.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
            throw std::runtime_error("Redis peer did not receive its commands");
        }
        commands_read_future_.get();
    }

    [[nodiscard]] const std::vector<std::vector<std::string>>& commands() const noexcept {
        return commands_;
    }

    void finish() {
        if (finished_) {
            return;
        }
        finished_ = true;
        asio::post(io_context_, [this] {
            closing_ = true;
            std::error_code ignored;
            acceptor_.close(ignored);
            socket_.close(ignored);
            gate_.cancel();
            work_.reset();
        });
        thread_.join();
        done_.get();
    }

private:
    redis_command_server(std::vector<std::string> replies, bool stalled, std::chrono::milliseconds reply_delay) :
        replies_(std::move(replies)),
        reply_delay_(reply_delay),
        gate_(io_context_),
        acceptor_(io_context_, {asio::ip::tcp::v4(), 0}),
        socket_(io_context_),
        work_(asio::make_work_guard(io_context_)),
        commands_read_future_(commands_read_.get_future()),
        done_(asio::co_spawn(io_context_, serve(stalled), asio::use_future)),
        thread_([this] {
            io_context_.run();
        }) {}

    asio::awaitable<void> serve(bool stalled) {
        bool commands_ready = false;
        try {
            co_await acceptor_.async_accept(socket_, asio::use_awaitable);
            if (stalled) {
                // Leave the command unanswered until public cancellation closes
                // the connection; no pool-buffer warm-up is required.
                char marker = 0;
                co_await asio::async_read(socket_, asio::buffer(&marker, 1), asio::use_awaitable);
                gate_.expires_at(asio::steady_timer::time_point::max());
                commands_read_.set_value();
                commands_ready = true;
                std::error_code error;
                co_await gate_.async_wait(asio::redirect_error(asio::use_awaitable, error));
            } else {
                ruvia::test::redis_command_reader reader;
                for (const auto& reply : replies_) {
                    commands_.push_back(co_await reader.read(socket_));
                    if (reply_delay_.count() > 0) {
                        gate_.expires_after(reply_delay_);
                        co_await gate_.async_wait(asio::use_awaitable);
                    }
                    co_await asio::async_write(socket_, asio::buffer(reply), asio::use_awaitable);
                }
                commands_read_.set_value();
                commands_ready = true;
                std::array<char, 64> buffer{};
                for (;;) {
                    co_await socket_.async_read_some(asio::buffer(buffer), asio::use_awaitable);
                }
            }
        } catch (const std::system_error& error) {
            if (!commands_ready && !closing_) {
                commands_read_.set_exception(std::current_exception());
            }
            if (error.code() != asio::error::eof && error.code() != asio::error::connection_reset && !(closing_ && (error.code() == asio::error::operation_aborted || error.code() == asio::error::bad_descriptor))) {
                throw;
            }
        } catch (...) {
            if (!commands_ready) {
                commands_read_.set_exception(std::current_exception());
            }
            throw;
        }
    }

    std::vector<std::string> replies_{};
    std::chrono::milliseconds reply_delay_;
    asio::io_context io_context_;
    asio::steady_timer gate_;
    asio::ip::tcp::acceptor acceptor_;
    asio::ip::tcp::socket socket_;
    asio::executor_work_guard<asio::io_context::executor_type> work_;
    std::promise<void> commands_read_;
    std::future<void> commands_read_future_;
    std::future<void> done_;
    std::vector<std::vector<std::string>> commands_{};
    bool closing_{false};
    bool finished_{false};
    std::thread thread_;
};

[[nodiscard]] test_redis_user make_user(std::string_view id = "u-1") {
    test_redis_user user;
    user.set<"id">(id);
    user.set<"name">("Alice");
    user.set<"active">(true);
    user.set<"role">("admin");
    user.set<"age">(32);
    user.set<"score">(4.5);
    return user;
}

template <typename fn_type>
[[nodiscard]] bool throws_invalid_argument(fn_type&& function) {
    try {
        function();
    } catch (const std::invalid_argument&) {
        return true;
    }
    return false;
}

// Runs `exercise` against the connected client on the worker thread while the
// peer answers; a peer failure surfaces after the worker has stopped.
template <typename exercise_type>
void exercise_with_server(redis_test_worker& worker, ruvia::redis_client& client, redis_command_server& server, exercise_type exercise) {
    auto root = worker.loop().submit(ruvia::test::exercise_backend_client(client, exercise)).take_value();
    std::jthread runner([&worker] {
        worker.run();
    });
    std::exception_ptr peer_failure;
    try {
        server.wait_until_commands_read();
    } catch (...) {
        peer_failure = std::current_exception();
        client.request_stop();
    }
    root.wait();
    worker.stop();
    runner.join();
    server.finish();
    std::move(root).take_value();
    if (peer_failure) {
        std::rethrow_exception(peer_failure);
    }
}

[[nodiscard]] std::string sha1_hex(std::string_view text) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    std::size_t digest_size = 0;
    if (EVP_Q_digest(nullptr, "SHA1", nullptr, text.data(), text.size(), digest.data(), &digest_size) != 1) {
        throw std::runtime_error("test SHA1 digest failed");
    }
    std::string hex{};
    for (std::size_t index = 0; index < digest_size; ++index) {
        hex.push_back("0123456789abcdef"[digest[index] >> 4]);
        hex.push_back("0123456789abcdef"[digest[index] & 0x0F]);
    }
    return hex;
}

}  // namespace

TEST(Ruvia, redis_connect_requires_ok_for_auth_and_database_selection) {
    for (const bool authenticate : {false, true}) {
        redis_command_server server(std::vector<std::string>{":1\r\n"});
        auto config = ruvia::test::redis_peer_config(server.port());
        if (authenticate) {
            config.password_ = "test";
        } else {
            config.database_ = 1;
        }
        ruvia::worker_pool pool({.loop_count_ = 1});
        ruvia::redis_client client(pool.loop(0), config);
        pool.start();
        try {
            pool.loop(0).submit(client.connect()).take_value().take_value();
            ADD_FAILURE() << "connection setup accepted an integer instead of OK";
        } catch (const ruvia::redis_error& error) {
            EXPECT_EQ(error.code(), ruvia::backend_error_code::protocol_error);
        }
        pool.loop(0).submit(client.shutdown()).take_value().take_value();
        pool.join();
        server.finish();
    }
}

TEST(Ruvia, redis_repository_insert_owns_input_through_async_handoff) {
    redis_command_server server(std::vector<std::string>({std::string(":1\r\n")}));
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    redis_test_worker worker(io_context);
    {
        ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(server.port()));
        const std::string input_id(160, 'i');
        const std::string input_name(160, 'n');

        std::uint64_t affected_entities = 0;
        exercise_with_server(worker, client, server, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
            const auto repository = connected.executor().repository<test_redis_user>(test_redis_user_mapping());
            std::optional<test_redis_user> input;
            input.emplace();
            input->set<"id">(input_id);
            input->set<"name">(input_name);
            input->set<"active">(true);
            input->set<"role">("admin");
            auto pending = repository.insert(*input);
            input.reset();
            // Destroying the entity before the operation starts must be safe.
            // The repository has synchronously copied every field into operation storage.
            affected_entities = (co_await std::move(pending)).affected_entities();
        });
        EXPECT_EQ(server.commands().size(), std::size_t{1});
        bool contains_id = false;
        bool contains_name = false;
        for (const auto& command : server.commands()) {
            for (const auto& arg : command) {
                contains_id = contains_id || arg == input_id;
                contains_name = contains_name || arg == input_name;
            }
        }
        EXPECT_TRUE(contains_id);
        EXPECT_TRUE(contains_name);
        EXPECT_EQ(affected_entities, std::uint64_t{1});
    }
}

TEST(Ruvia, redis_cached_script_owns_source_keys_and_arguments_before_starting) {
    const std::string key(160, 'k');
    const std::string argument("a\0b", 3);
    constexpr std::string_view body_text = "return {KEYS[1], ARGV[1]}";
    for (const auto& [cached, padding] : {std::pair{true, 32U * 1024U}, std::pair{false, 32U * 1024U}, std::pair{false, 0U}}) {
        std::string source;
        if (padding != 0) {
            source.append("--").append(padding, 's').push_back('\n');
        }
        source.append(body_text);
        redis_command_server server(cached ? std::vector<std::string>{":7\r\n"} : std::vector<std::string>{"-NOSCRIPT No matching script.\r\n", ":7\r\n"});
        decltype(auto) io = ruvia::test::new_test_io_context();
        redis_test_worker worker(io);
        ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(server.port()));
        exercise_with_server(worker, client, server, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
            auto operation = [&] {
                std::string body(source);
                const ruvia::redis_script script(body);
                body.assign("not the script");
                const std::string owned_key(key);
                const std::string owned_argument(argument);
                const std::array<std::string_view, 1> keys{owned_key};
                const std::array<std::string_view, 6> args{owned_argument, "", "c\r\nd", "3", "4", "5"};
                return connected.executor().eval_script(script, keys, args);
            }();
            const auto result = co_await std::move(operation);
            EXPECT_EQ(result.integer(), 7);
        });
        const auto& commands = server.commands();
        ASSERT_EQ(commands.size(), cached ? 1U : 2U);
        EXPECT_EQ(commands[0], (std::vector<std::string>{"EVALSHA", sha1_hex(source), "1", key, argument, "", "c\r\nd", "3", "4", "5"}));
        if (!cached) {
            EXPECT_EQ(commands[1], (std::vector<std::string>{"EVAL", source, "1", key, argument, "", "c\r\nd", "3", "4", "5"}));
        }
    }
}

TEST(Ruvia, redis_cached_script_only_reloads_the_noscript_error_token) {
    redis_command_server server(std::vector<std::string>{"-NOSCRIPTING application error\r\n"});
    decltype(auto) io = ruvia::test::new_test_io_context();
    redis_test_worker worker(io);
    ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(server.port()));
    exercise_with_server(worker, client, server, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        const ruvia::redis_script script("return 1");
        const auto reply = co_await connected.executor().eval_script(script);
        EXPECT_EQ(reply.kind(), ruvia::redis_value::kind_type::error_reply);
        EXPECT_EQ(reply.error(), "NOSCRIPTING application error");
    });
    EXPECT_EQ(server.commands().size(), 1U);
}

TEST(Ruvia, redis_repository_scripts_run_by_digest_and_reload_on_noscript) {
    // A warm server answers EVALSHA directly; a server whose script cache
    // lacks the script replies NOSCRIPT, and the same operation reloads the
    // body through EVAL under the digest it first named.
    const std::string noscript("-NOSCRIPT No matching script. Please use EVAL.\r\n");
    for (const bool cached : {true, false}) {
        redis_command_server server(cached ? std::vector<std::string>({std::string(":1\r\n"), std::string(":1\r\n")}) : std::vector<std::string>({std::string(noscript), std::string(":1\r\n"), std::string(noscript), std::string(":1\r\n")}));
        decltype(auto) io_context = ruvia::test::new_test_io_context();
        redis_test_worker worker(io_context);
        std::uint64_t inserted = 0;
        std::uint64_t removed = 0;
        {
            ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(server.port()));
            exercise_with_server(worker, client, server, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
                const auto repository = connected.executor().repository<test_redis_user>(test_redis_user_mapping());
                const auto user = make_user();
                inserted = (co_await repository.insert(user)).affected_entities();
                removed = (co_await repository.remove(user)).affected_entities();
            });
        }
        EXPECT_EQ(inserted, std::uint64_t{1});
        EXPECT_EQ(removed, std::uint64_t{1});
        const auto& commands = server.commands();
        const std::size_t expected_commands = cached ? 2 : 4;
        EXPECT_EQ(commands.size(), expected_commands);
        if (commands.size() != expected_commands) {
            continue;
        }
        const std::size_t stride = cached ? 1 : 2;
        for (std::size_t operation = 0; operation < 2; ++operation) {
            const auto& by_digest = commands[operation * stride];
            EXPECT_TRUE(by_digest.size() >= 4 && by_digest[0] == "EVALSHA" && by_digest[1].size() == 40 && by_digest[2] == "1" && by_digest[3].ends_with(":u-1"));
            if (!cached) {
                const auto& reloaded = commands[operation * stride + 1];
                EXPECT_TRUE(reloaded.size() == by_digest.size() && reloaded[0] == "EVAL" && reloaded[1].find("redis.call") != std::string::npos);
                EXPECT_EQ(sha1_hex(reloaded[1]), by_digest[1]);
                EXPECT_TRUE(std::equal(reloaded.begin() + 2, reloaded.end(), by_digest.begin() + 2, by_digest.end()));
            }
        }
        // Insert and delete are distinct scripts.
        EXPECT_TRUE(commands[0][1] != commands[stride][1]);
    }
}

TEST(Ruvia, redis_repository_search_prefixes_distinguish_delimiters_and_literal_escapes) {
    const auto storage_prefix = []<ruvia::fixed_string prefix>() {
        const auto mapping = ruvia::redis_search_mapping::create<namespaced_hash<prefix>>({.indexes_ = {{.column_ = "id", .kind_ = redis_index_kind::tag}}});
        const auto command = mapping.compile_create_index();
        return std::string(command.arguments()[6]);
    };
    const std::array prefixes{storage_prefix.operator()<"ns">(), storage_prefix.operator()<"ns:">(), storage_prefix.operator()<"ns:child">(), storage_prefix.operator()<"ns%3Achild">()};
    for (std::size_t i = 0; i < prefixes.size(); ++i) {
        for (std::size_t j = 0; j < prefixes.size(); ++j) {
            if (i != j) {
                EXPECT_FALSE(prefixes[i].starts_with(prefixes[j])) << prefixes[i] << " matches " << prefixes[j];
            }
        }
    }
}

TEST(Ruvia, redis_repository_live_colliding_legacy_ids_have_isolated_reads_writes_and_search) {
    using namespace ruvia;
    using parent = namespaced_hash<"ruvia-isolation">;
    using child = namespaced_hash<"ruvia-isolation:child">;
    const redis_repository_config config{.indexes_ = {{.column_ = "id", .kind_ = redis_index_kind::tag}}};
    const auto parent_mapping = redis_search_mapping::create<parent>(config);
    const auto child_mapping = redis_search_mapping::create<child>(config);
    with_live_redis_repository([&](redis_client& connected) -> task<void> {
        const auto parents = connected.executor().repository<parent>(parent_mapping);
        const auto children = connected.executor().repository<child>(child_mapping);
        co_await parents.create_index();
        co_await children.create_index();
        parent p;
        p.set<"id">("child:42");
        child c;
        c.set<"id">("42");
        EXPECT_EQ((co_await parents.insert(p)).affected_entities(), 1U);
        EXPECT_EQ((co_await children.insert(c)).affected_entities(), 1U);
        // The queued search owns its decoding namespace even when the
        // short-lived repository and its mapping no longer exist.
        auto search = [&] {
            auto local = redis_search_mapping::create<parent>(config);
            return connected.executor().repository<parent>(local).find_and_count();
        }();
        const auto [rows, count] = co_await std::move(search);
        EXPECT_EQ(count, 1U);
        EXPECT_EQ(rows.size(), 1U);
        if (!rows.empty()) {
            EXPECT_EQ(rows.front().get<"id">(), "child:42");
        }
        EXPECT_EQ(co_await children.count(), 1U);
        EXPECT_EQ((co_await children.delete_by_id("42")).affected_entities(), 1U);
        EXPECT_FALSE((co_await children.find_by_id("42")).has_value());
        EXPECT_TRUE((co_await parents.find_by_id("child:42")).has_value());
        EXPECT_EQ((co_await parents.delete_by_id("child:42")).affected_entities(), 1U);
        co_await children.drop_index();
        co_await parents.drop_index();
    });
}

TEST(Ruvia, redis_repository_live_duplicate_insert_preserves_projected_entity) {
    using namespace std::chrono_literals;

    const auto mapping = ruvia::redis_search_mapping::create<test_redis_user>({
        .indexes_ = {
            {.column_ = "name", .kind_ = redis_index_kind::tag},
            {.column_ = "role", .kind_ = redis_index_kind::tag},
            {.column_ = "score", .kind_ = redis_index_kind::numeric},
        },
    });
    with_live_redis_repository([&](ruvia::redis_client& connected) -> ruvia::task<void> {
        constexpr std::string_view id = "茶-🍵";
        constexpr std::string_view name = "Étagère 東京";
        constexpr std::string_view next_name = "Récolte 台北";
        constexpr double score = -0.12345678912345678;
        const auto repository = connected.executor().repository<test_redis_user>(mapping);
        co_await repository.create_index();

        auto user = make_user(id);
        user.set<"name">(name).set<"role">("").set<"score">(score);
        EXPECT_EQ((co_await repository.insert(user, {.ttl_ = 5min})).affected_entities(), 1U);
        test_redis_user duplicate;
        duplicate.set<"id">(id).set<"name">(next_name);
        try {
            EXPECT_EQ((co_await repository.insert(duplicate, {.persist_ = true})).affected_entities(), 0U);
        } catch (const ruvia::redis_error& error_value) {
            ADD_FAILURE() << error_value.what();
        }
        EXPECT_EQ((co_await repository.ttl_by_id(id)).state(), ruvia::redis_ttl_state::expiring);
        const auto original = co_await repository.find_first({
            .where_ = (test_redis_user::column<"name">() == name) && (test_redis_user::column<"score">() == score),
        });
        EXPECT_TRUE(original.has_value());
        if (original) {
            EXPECT_EQ(original->get<"id">().view(), id);
            EXPECT_EQ(original->get<"score">(), score);
            EXPECT_TRUE(original->has_value<"role">() && original->get<"role">().empty());
        }

        test_redis_user changes;
        changes.set<"name">(next_name).set_null<"role">();
        EXPECT_EQ((co_await repository.update_by_id(id, changes)).affected_entities(), 1U);
        const auto updated = co_await repository.find_first({
            .where_ = (test_redis_user::column<"name">() == next_name) && test_redis_user::column<"role">().is_null(),
        });
        EXPECT_TRUE(updated.has_value());
        if (updated) {
            EXPECT_EQ(updated->get<"name">(), next_name);
            EXPECT_EQ(updated->get<"score">(), score);
            EXPECT_TRUE(updated->is_null<"role">());
        }
        EXPECT_EQ((co_await repository.delete_by_id(id)).affected_entities(), 1U);
        EXPECT_EQ((co_await repository.update_by_id(id, changes)).affected_entities(), 0U);
        co_await repository.drop_index();
    });
}

RUVIA_REDIS_ENTITY(redis_projection_row, "projection", RUVIA_REDIS_COLUMN(name, std::string), RUVIA_REDIS_COLUMN(id, std::string, ruvia::redis_column_options{.primary_key_ = true}), RUVIA_REDIS_COLUMN(score, std::int32_t, ruvia::redis_column_options{.nullable_ = true}));

TEST(Ruvia, redis_repository_live_projection_owns_order_and_checks_hidden_identity) {
    with_live_redis_repository([](ruvia::redis_client& connected) -> ruvia::task<void> {
        constexpr std::string_view id("a\0b", 3);
        const auto executor = connected.executor();
        const auto repo = executor.repository<redis_projection_row>();
        redis_projection_row row;
        row.set<"id">(id).set<"name">("Ada");
        EXPECT_EQ((co_await repo.insert(row)).affected_entities(), 1U);

        auto lookup = [&] {
            std::string field = "name";
            const std::array<ruvia::borrowed_text, 2> projection{"score", field};
            return repo.find_first({.where_ = redis_projection_row::column<"id">() == id, .select_ = projection});
        }();
        const auto projected = co_await std::move(lookup);
        EXPECT_TRUE(projected.has_value());
        if (projected) {
            EXPECT_FALSE(projected->is_set<"id">());
            EXPECT_TRUE(projected->is_null<"score">());
            EXPECT_EQ(projected->get<"name">(), "Ada");
            EXPECT_FALSE(projected->is_dirty<"name">());
        }

        constexpr std::array<std::string_view, 2> explicit_key{"score", "id"};
        const auto keyed = co_await repo.find_by_id(id, explicit_key);
        EXPECT_TRUE(keyed.has_value());
        if (keyed) {
            EXPECT_EQ(keyed->get<"id">(), id);
            EXPECT_FALSE(keyed->is_set<"name">());
        }

        const auto key = std::string("projection:").append(id);
        (void)co_await executor.hset(key, "id", "different");
        constexpr std::array<std::string_view, 1> name_only{"name"};
        try {
            (void)co_await repo.find_by_id(id, name_only);
            ADD_FAILURE() << "accepted a mismatched unselected primary key";
        } catch (const ruvia::redis_error& error) {
            EXPECT_EQ(error.code(), ruvia::backend_error_code::protocol_error);
        }
        (void)co_await executor.del(key);
        EXPECT_FALSE((co_await repo.find_by_id(id, name_only)).has_value());
        EXPECT_FALSE((co_await repo.find_by_id(id, explicit_key)).has_value());
    });
}

TEST(Ruvia, redis_repository_live_sorted_pages_reflect_native_hash_update) {
    const auto mapping = ruvia::redis_search_mapping::create<redis_search_page_row>({
        .indexes_ = {
            {.column_ = "role", .kind_ = redis_index_kind::tag, .sortable_ = true},
            {.column_ = "Role", .kind_ = redis_index_kind::tag},
            {.column_ = "score", .kind_ = redis_index_kind::numeric, .sortable_ = true},
        },
    });
    with_live_redis_repository([&](ruvia::redis_client& connected) -> ruvia::task<void> {
        constexpr auto role = redis_search_page_row::column<"role">();
        constexpr auto team_role = redis_search_page_row::column<"Role">();
        constexpr auto score = redis_search_page_row::column<"score">();
        const auto executor = connected.executor();
        const auto repository = executor.repository<redis_search_page_row>(mapping);
        co_await repository.create_index();

        constexpr std::array<std::string_view, 5> ids{"z", "a", "b", "c", "d"};
        constexpr std::array<std::optional<std::string_view>, ids.size()> roles{"Editor", "", std::nullopt, "Owner", "Editor"};
        constexpr std::string_view included_role = "Members";
        constexpr std::string_view excluded_role = "Guests";
        constexpr std::string_view old_name = "Original name retained in the first search result";
        constexpr std::string_view new_name = "Updated name returned by the next search query";
        for (std::size_t index = 0; index < ids.size(); ++index) {
            redis_search_page_row row;
            row.set<"id">(ids[index]).set<"name">(old_name).set<"Role">(index == ids.size() - 1 ? excluded_role : included_role).set<"score">(static_cast<double>(index + 1));
            if (roles[index]) {
                row.set<"role">(*roles[index]);
            }
            EXPECT_EQ((co_await repository.insert(row)).affected_entities(), 1U);
        }

        // Redis guarantees repeatable LIMIT paging with a unique sort field.
        // Filter on a case-distinct TAG alias while reading both original hash fields.
        constexpr auto matching = ids.size() - 1;
        for (const auto direction : {ruvia::order_direction::asc, ruvia::order_direction::desc}) {
            const bool ascending = direction == ruvia::order_direction::asc;
            for (std::size_t offset = 0; offset < matching; ++offset) {
                const auto [page, count] = co_await repository.find_and_count({
                    .where_ = team_role == included_role,
                    .order_ = ascending ? score.asc() : score.desc(),
                    .offset_ = offset,
                    .limit_ = 1,
                });
                EXPECT_EQ(count, matching);
                EXPECT_EQ(page.size(), 1U);
                if (!page.empty()) {
                    const auto index = ascending ? offset : matching - 1 - offset;
                    const auto& row = page.front();
                    EXPECT_EQ(row.get<"id">().view(), ids[index]);
                    EXPECT_EQ(row.get<"Role">(), included_role);
                    EXPECT_EQ(row.get<"score">(), static_cast<double>(index + 1));
                    if (roles[index]) {
                        EXPECT_TRUE(row.has_value<"role">() && row.get<"role">() == *roles[index]);
                    } else {
                        EXPECT_TRUE(row.is_null<"role">());
                    }
                }
            }
        }

        const auto sorted_roles = co_await repository.find({
            .where_ = (team_role == included_role) && role.is_not_null(),
            .order_ = role.asc(),
            .offset_ = 1,
            .limit_ = 1,
        });
        EXPECT_EQ(sorted_roles.size(), 1U);
        if (!sorted_roles.empty()) {
            const auto& row = sorted_roles.front();
            EXPECT_EQ(row.get<"id">().view(), ids.front());
            EXPECT_TRUE(row.has_value<"role">() && row.get<"role">() == "Editor");
        }

        const auto [empty_roles, empty_count] = co_await repository.find_and_count({.where_ = role == "", .order_ = role.asc(), .limit_ = 1});
        EXPECT_EQ(empty_count, 1U);
        EXPECT_EQ(empty_roles.size(), 1U);
        if (!empty_roles.empty()) {
            const auto& row = empty_roles.front();
            EXPECT_EQ(row.get<"id">().view(), ids[1]);
            EXPECT_TRUE(row.has_value<"role">() && row.get<"role">().empty());
        }
        const auto [null_roles, null_count] = co_await repository.find_and_count({.where_ = role.is_null(), .limit_ = 1});
        EXPECT_EQ(null_count, 1U);
        EXPECT_EQ(null_roles.size(), 1U);
        if (!null_roles.empty()) {
            const auto& row = null_roles.front();
            EXPECT_EQ(row.get<"id">().view(), ids[2]);
            EXPECT_TRUE(row.is_null<"role">());
        }
        EXPECT_EQ(co_await repository.count({.where_ = score == 2.0}), 1U);

        // Native HSET updates the indexed NUMERIC value and an unindexed
        // projection in the existing entity hash, without the ORM write script.
        EXPECT_EQ(co_await executor.hset("search-page:a", "score", "6.5", "name", new_name), 0);
        EXPECT_EQ(co_await repository.count({.where_ = score == 2.0}), 0U);
        EXPECT_EQ(co_await repository.count({.where_ = score == 6.5}), 1U);
        const auto first = co_await repository.find_first({.order_ = score.desc()});
        EXPECT_TRUE(first.has_value());
        if (first) {
            EXPECT_EQ(first->get<"id">().view(), ids[1]);
            EXPECT_EQ(first->get<"name">(), new_name);
            EXPECT_EQ(first->get<"score">(), 6.5);
            EXPECT_TRUE(first->has_value<"role">() && first->get<"role">().empty());
        }
        // Later writes must not change an already materialized projection.
        if (!empty_roles.empty()) {
            EXPECT_EQ(empty_roles.front().get<"name">(), old_name);
            EXPECT_EQ(empty_roles.front().get<"score">(), 2.0);
        }

        for (const auto id : ids) {
            EXPECT_EQ((co_await repository.delete_by_id(id)).affected_entities(), 1U);
        }
        co_await repository.drop_index();
    });
}

TEST(Ruvia, redis_repository_script_reload_shares_the_operation_timeout) {
    using namespace ruvia;
    using namespace std::chrono_literals;
    // Each reply fits a fresh one-second budget, but their combined delay
    // exceeds it. Both commands must have reached the peer before timeout.
    for (const bool remove : {false, true}) {
        redis_command_server server(std::vector<std::string>({std::string("-NOSCRIPT No matching script. Please use EVAL.\r\n"), std::string(":1\r\n")}), 650ms);
        decltype(auto) io_context = test::new_test_io_context();
        redis_test_worker worker(io_context);
        auto config = ruvia::test::redis_peer_config(server.port());
        config.command_timeout_ = std::nullopt;
        bool timed_out = false;
        {
            redis_client client(worker.loop(), config);
            auto exercise = [&](redis_client& connected) -> task<void> {
                const auto repository = connected.executor().with_options({.timeout_ = 1s}).repository<test_redis_user>(test_redis_user_mapping());
                const auto user = make_user();
                try {
                    if (remove) {
                        (void)co_await repository.remove(user);
                    } else {
                        (void)co_await repository.insert(user);
                    }
                } catch (const redis_error& error) {
                    timed_out = error.code() == backend_error_code::timeout;
                }
            };
            auto root = worker.loop().submit(test::exercise_backend_client(client, exercise)).take_value();
            std::jthread runner([&worker] {
                worker.run();
            });
            root.wait();
            worker.stop();
            runner.join();
            server.finish();
            std::move(root).take_value();
        }
        EXPECT_TRUE(timed_out);
        const auto& commands = server.commands();
        EXPECT_EQ(commands.size(), std::size_t{2});
        if (commands.size() == 2) {
            EXPECT_TRUE(commands[0][0] == "EVALSHA");
            EXPECT_TRUE(commands[1][0] == "EVAL");
        }
    }
}

// FT.SEARCH always pages; without limit_ find() returns one default page.
TEST(Ruvia, redis_repository_find_without_limit_returns_one_default_page) {
    for (const bool paged : {false, true}) {
        // An FT.SEARCH page that reports more matches than it returns.
        redis_command_server server(std::vector<std::string>({std::string("*1\r\n:150\r\n")}));
        decltype(auto) io_context = ruvia::test::new_test_io_context();
        redis_test_worker worker(io_context);
        std::optional<std::size_t> returned_rows;
        {
            ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(server.port()));
            exercise_with_server(worker, client, server, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
                const auto repository = connected.executor().repository<test_redis_user>(test_redis_user_mapping());
                ruvia::redis_find_options options;
                if (paged) {
                    options.limit_ = ruvia::redis_find_default_limit;
                }
                returned_rows = (co_await repository.find(options)).size();
            });
        }
        // An unset limit_ is the same request as an explicit default page.
        EXPECT_EQ(returned_rows, std::optional<std::size_t>(0U));
        EXPECT_EQ(server.commands().size(), std::size_t{1});
        if (server.commands().size() == 1) {
            const auto& args = server.commands().front();
            EXPECT_TRUE(args.size() >= 6U && args[0] == "FT.SEARCH" && args[3] == "LIMIT" && args[4] == "0" && args[5] == "100");
        }
    }
}

TEST(Ruvia, redis_repository_search_consumes_expired_documents_without_truncation) {
    const std::string reply("*3\r\n:1\r\n$7\r\nusers:1\r\n$-1\r\n");
    redis_command_server server(std::vector<std::string>({std::string(reply), std::string(reply), std::string(reply)}));
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    redis_test_worker worker(io_context);
    {
        ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(server.port()));
        exercise_with_server(worker, client, server, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
            const auto repository = connected.executor().repository<test_redis_user>(test_redis_user_mapping());
            // A returned null document occupies the complete search page even
            // though the expired entity is omitted from the decoded rows.
            const auto rows = co_await repository.find();
            EXPECT_TRUE(rows.empty());
            const auto first = co_await repository.find_first({});
            EXPECT_TRUE(!first.has_value());
            const auto [counted_rows, count] = co_await repository.find_and_count();
            EXPECT_TRUE(counted_rows.empty());
            EXPECT_EQ(count, std::uint64_t{1});
        });
    }
    EXPECT_EQ(server.commands().size(), std::size_t{3});
}

TEST(Ruvia, redis_repository_pre_cancelled_operations_report_cancellation) {
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    redis_test_worker worker(io_context);
    ruvia::test::with_connected_redis_client(worker.attachment(), {}, [&](ruvia::redis_client& client) -> ruvia::task<void> {
        const auto executor = client.executor();
        ruvia::stop_source cancellation;
        cancellation.request_stop();
        const auto repository = executor.with_options({.stop_token_ = cancellation.token()}).repository<test_redis_user>(test_redis_user_mapping());
        const std::string id(2048, 'i');

        auto exercise = [&]() -> ruvia::task<void> {
            for (int index = 0; index != 64; ++index) {
                bool cancelled = false;
                try {
                    auto operation = repository.exists({.where_ = test_redis_user::column<"name">() == id});
                    (void)co_await std::move(operation);
                } catch (const ruvia::redis_error& error) {
                    cancelled = error.code() == ruvia::backend_error_code::cancelled;
                }
                EXPECT_TRUE(cancelled);
            }
        };

        co_await exercise();
    });
}

TEST(Ruvia, redis_repository_input_may_die_before_a_cancelled_await) {
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    redis_test_worker worker(io_context);
    ruvia::test::with_connected_redis_client(worker.attachment(), {}, [&](ruvia::redis_client& client) -> ruvia::task<void> {
        const auto executor = client.executor();
        ruvia::stop_source cancellation;
        cancellation.request_stop();
        const auto repository = executor.with_options({.stop_token_ = cancellation.token()}).repository<test_redis_user>(test_redis_user_mapping());

        std::optional<test_redis_user> input;
        input.emplace();
        input->set<"id">(std::string(160, 'i'));
        input->set<"name">(std::string(160, 'n'));
        input->set<"active">(true);
        auto pending = repository.insert(*input);
        input.reset();

        auto exercise = [&]() -> ruvia::task<void> {
            bool cancelled = false;
            try {
                (void)co_await std::move(pending);
            } catch (const ruvia::redis_error& error) {
                cancelled = error.code() == ruvia::backend_error_code::cancelled;
            }
            EXPECT_TRUE(cancelled);
        };
        co_await exercise();
    });
}

TEST(Ruvia, redis_repository_inflight_operation_observes_cancellation) {
    redis_command_server server(redis_command_server::stalled_tag{});
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    redis_test_worker worker(io_context);
    auto config = ruvia::test::redis_peer_config(server.port());
    config.command_timeout_ = std::nullopt;
    {
        ruvia::redis_client client(worker.loop(), config);
        ruvia::stop_source cancellation;

        std::optional<std::error_code> observed_error;
        auto exercise = [&](ruvia::redis_client& connected) -> ruvia::task<void> {
            const auto repository = connected.executor().with_options({.stop_token_ = cancellation.token()}).repository<test_redis_user>(test_redis_user_mapping());
            try {
                (void)co_await repository.delete_by_id("u-1");
            } catch (const ruvia::redis_error& error) {
                observed_error = error.code();
            }
        };
        auto root = worker.loop().submit(ruvia::test::exercise_backend_client(client, exercise)).take_value();
        std::jthread runner([&worker] {
            worker.run();
        });
        std::exception_ptr peer_failure;
        try {
            server.wait_until_commands_read();
        } catch (...) {
            peer_failure = std::current_exception();
            client.request_stop();
        }
        cancellation.request_stop();
        root.wait();
        worker.stop();
        runner.join();
        server.finish();
        std::move(root).take_value();
        EXPECT_EQ(observed_error, std::optional{ruvia::make_error_code(ruvia::backend_error_code::cancelled)});
        if (peer_failure) {
            std::rethrow_exception(peer_failure);
        }
    }
}

TEST(Ruvia, redis_repository_rejects_invalid_input_before_io) {
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    redis_test_worker worker(io_context);
    ruvia::test::with_connected_redis_client(worker.attachment(), {}, [&](ruvia::redis_client& client) -> ruvia::task<void> {
        const auto repository = client.executor().repository<test_redis_user>(test_redis_user_mapping());

        test_redis_user missing_id;
        missing_id.set<"name">("Alice");
        missing_id.set<"active">(true);
        EXPECT_TRUE(throws_invalid_argument([&] {
            (void)repository.insert(missing_id);
        }));
        EXPECT_TRUE(throws_invalid_argument([&] {
            (void)repository.insert(make_user(), {.ttl_ = std::chrono::milliseconds(0)});
        }));
        EXPECT_TRUE(throws_invalid_argument([&] {
            (void)repository.insert(make_user(), {.ttl_ = std::chrono::milliseconds(10), .persist_ = true});
        }));
        EXPECT_TRUE(throws_invalid_argument([&] {
            (void)repository.find_first({.where_ = test_redis_user::column<"id">() == ""});
        }));
        EXPECT_TRUE(throws_invalid_argument([&] {
            (void)repository.find_by_id("u-1", {"name", "name"});
        }));
        for (const auto invalid : {std::numeric_limits<std::int64_t>::min(), std::numeric_limits<std::int64_t>::min() + 5, std::int64_t{-1}}) {
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)repository.find_first({.limit_ = invalid});
            }));
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)repository.count({.offset_ = invalid});
            }));
        }
        for (const auto invalid : {static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)()) + 1, (std::numeric_limits<std::uint64_t>::max)()}) {
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)repository.find_first({.limit_ = invalid});
            }));
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)repository.count({.offset_ = invalid});
            }));
        }
        EXPECT_TRUE(throws_invalid_argument([&] {
            (void)repository.exists({.order_ = test_redis_user::column<"role">().asc()});
        }));

        const auto indexed_user_mapping = ruvia::redis_search_mapping::create<test_redis_user>({
            .indexes_ = {
                {.column_ = "id", .kind_ = redis_index_kind::tag},
                {.column_ = "age", .kind_ = redis_index_kind::numeric},
            },
        });
        const auto indexed_users = client.executor().repository<test_redis_user>(indexed_user_mapping);
        EXPECT_TRUE(throws_invalid_argument([&] {
            (void)indexed_users.find({.where_ = test_redis_user::column<"age">() == true});
        }));
        EXPECT_TRUE(throws_invalid_argument([&] {
            (void)indexed_users.find({.where_ = test_redis_user::column<"age">().in({true, false})});
        }));
        EXPECT_TRUE(throws_invalid_argument([&] {
            (void)indexed_users.find({.where_ = test_redis_user::column<"id">() == ""});
        }));
        EXPECT_TRUE(throws_invalid_argument([&] {
            (void)indexed_users.find({.where_ = test_redis_user::column<"id">().in({"u-1", ""})});
        }));

        const auto unsigned_mapping = ruvia::redis_search_mapping::create<test_redis_unsigned_pk_user>({.indexes_ = {{.column_ = "id", .kind_ = redis_index_kind::numeric}}});
        // A mapping only serves the entity it was created for.
        EXPECT_TRUE(throws_invalid_argument([&] {
            (void)client.executor().repository<test_redis_signed_pk_user>(unsigned_mapping);
        }));
        const auto unsigned_repo = client.executor().repository<test_redis_unsigned_pk_user>(unsigned_mapping);
        test_redis_unsigned_pk_user unsigned_changes;
        unsigned_changes.set<"name">("Alice");
        EXPECT_TRUE(throws_invalid_argument([&] {
            (void)unsigned_repo.find_first({.where_ = test_redis_unsigned_pk_user::column<"id">() == -1});
        }));
        EXPECT_TRUE(throws_invalid_argument([&] {
            (void)unsigned_repo.find_first({.where_ = test_redis_unsigned_pk_user::column<"id">() == -1.0});
        }));
        EXPECT_TRUE(throws_invalid_argument([&] {
            (void)unsigned_repo.update_by_id(-1, unsigned_changes);
        }));

        const auto signed_mapping = ruvia::redis_search_mapping::create<test_redis_signed_pk_user>({.indexes_ = {{.column_ = "id", .kind_ = redis_index_kind::numeric}}});
        const auto signed_repo = client.executor().repository<test_redis_signed_pk_user>(signed_mapping);
        test_redis_signed_pk_user signed_changes;
        signed_changes.set<"name">("Bob");
        EXPECT_TRUE(throws_invalid_argument([&] {
            (void)signed_repo.find_first({.where_ = test_redis_signed_pk_user::column<"id">() == std::numeric_limits<std::uint64_t>::max()});
        }));
        EXPECT_TRUE(throws_invalid_argument([&] {
            (void)signed_repo.update_by_id(std::numeric_limits<std::uint64_t>::max(), signed_changes);
        }));
        co_return;
    });
}

namespace {
RUVIA_REDIS_ENTITY(redis_query_user, "query-user", RUVIA_REDIS_COLUMN(id, ruvia::model_string, ruvia::redis_column_options{.primary_key_ = true}), RUVIA_REDIS_COLUMN(email, ruvia::model_string), RUVIA_REDIS_COLUMN(age, std::int32_t));
}

namespace {
RUVIA_REDIS_ENTITY(redis_signed_pk_entity, "signed-pk", RUVIA_REDIS_COLUMN(id, std::int64_t, ruvia::redis_column_options{.primary_key_ = true}), RUVIA_REDIS_COLUMN(name, ruvia::model_string));
}  // namespace

TEST(Ruvia, redis_predicate_self_combination_preserves_operands) {
    const auto mapping = ruvia::redis_search_mapping::create<redis_signed_pk_entity>({
        .indexes_ = {{.column_ = "id", .kind_ = ruvia::redis_index_kind::numeric}},
    });
    const auto single = redis_signed_pk_entity::column<"id">() == std::int64_t{1};
    const auto single_cmd = mapping.compile_find({.where_ = single});
    ASSERT_GE(single_cmd.arguments().size(), std::size_t{3});
    EXPECT_EQ(single_cmd.arguments()[2], "@id:[1 1]");

    for (const bool use_or : {false, true}) {
        auto predicate = single;
        if (use_or) {
            predicate.or_where(predicate);
        } else {
            predicate.and_where(predicate);
        }
        const auto compiled = mapping.compile_find({.where_ = predicate});
        ASSERT_GE(compiled.arguments().size(), std::size_t{3});
        EXPECT_EQ(compiled.arguments()[2], use_or ? "(@id:[1 1]|@id:[1 1])" : "(@id:[1 1] @id:[1 1])");
    }
}

TEST(Ruvia, redis_predicate_preserves_nested_right_groups_and_copied_lists) {
    const auto mapping = ruvia::redis_search_mapping::create<redis_query_user>({
        .indexes_ = {{.column_ = "age", .kind_ = redis_index_kind::numeric}, {.column_ = "email", .kind_ = redis_index_kind::text}},
    });
    constexpr auto age = redis_query_user::column<"age">();
    constexpr auto email = redis_query_user::column<"email">();
    auto group = age.between(18, 65) || !(email.matches(" \talpha \n") && age.in({21, 42}));
    const auto copy = group;
    group.and_where(group);
    const auto nested = mapping.compile_find({.where_ = (age == 7) && copy});
    EXPECT_EQ(nested.arguments()[2], "(@age:[7 7] (@age:[18 65]|-((@email:(alpha) (@age:[21 21]|@age:[42 42])))))");
    const auto repeated = mapping.compile_find({.where_ = group});
    const auto original = mapping.compile_find({.where_ = copy});
    EXPECT_EQ(repeated.arguments()[2], "(" + original.arguments()[2] + " " + original.arguments()[2] + ")");
}

TEST(Ruvia, redis_predicate_negation_and_entity_column_name) {
    static_assert(redis_query_user::column_name<"email">() == "email");
    const auto mapping = ruvia::redis_search_mapping::create<redis_query_user>({
        .indexes_ = {{.column_ = "email", .kind_ = ruvia::redis_index_kind::tag}},
    });
    const auto pred = !(redis_query_user::column<"email">() == "alice@example.com");
    const auto compiled = mapping.compile_find({.where_ = pred});
    ASSERT_GE(compiled.arguments().size(), std::size_t{3});
    EXPECT_EQ(compiled.arguments()[2], "-(@__ruvia_tag_email:{x616c696365406578616d706c652e636f6d})");
    const ruvia::redis_predicate empty;
    EXPECT_TRUE(ruvia::test::throws_on([&] {
        (void)!empty;
    }));
}

namespace {
const ruvia::redis_repository_config search_config{
    .indexes_ = {
        {.column_ = "email", .kind_ = ruvia::redis_index_kind::tag, .sortable_ = true},
        {.column_ = "age", .kind_ = ruvia::redis_index_kind::numeric},
    },
};

template <typename command_type>
concept borrows_temporary_command = requires(command_type command) { std::move(command).arguments(); };
static_assert(!borrows_temporary_command<ruvia::redis_compiled_command>);
// Sort fields come only from typed field references.
static_assert(!std::is_constructible_v<ruvia::redis_order_term, std::string_view, ruvia::order_direction>);
}  // namespace

TEST(Ruvia, redis_search_compilation_owns_configuration_and_binary_predicates) {
    auto command = [&] {
        std::string column = "email";
        const ruvia::redis_repository_config config{
            .indexes_ = {
                {.column_ = "age", .kind_ = ruvia::redis_index_kind::numeric},
                {.column_ = column, .kind_ = ruvia::redis_index_kind::tag, .sortable_ = true},
            },
        };
        const auto mapping = ruvia::redis_search_mapping::create<redis_query_user>(config);
        column.assign("age");
        std::string text("a|{ }\0", 6);
        constexpr auto age = redis_query_user::column<"age">();
        ruvia::redis_find_options options{
            .where_ = (redis_query_user::column<"email">() == text) && age.between(18, 65) && age.in({21, 42}),
            .order_ = redis_query_user::column<"email">().desc(),
            .offset_ = 2,
            .limit_ = 3,
        };
        text.assign("changed");
        return mapping.compile_find(options);
    }();
    const auto args = command.arguments();
    ASSERT_EQ(args.size(), std::size_t{11});
    // The index name comes only from the RUVIA_REDIS_ENTITY prefix.
    EXPECT_EQ(args[1], "query-user:idx");
    EXPECT_EQ(args[2], "((@__ruvia_tag_email:{x617c7b207d00} @age:[18 65]) (@age:[21 21]|@age:[42 42]))");
    EXPECT_EQ(args[4], "2");
    EXPECT_EQ(args[5], "3");
    EXPECT_EQ(args[7], "__ruvia_sort_email");
    EXPECT_EQ(args[8], "DESC");
}

TEST(Ruvia, redis_search_mapping_rejects_invalid_schema_and_query_fields_offline) {
    using mapping_type = ruvia::redis_search_mapping;
    for (const ruvia::redis_repository_config& config : {ruvia::redis_repository_config{.indexes_ = {{.column_ = "missing"}}}, ruvia::redis_repository_config{.indexes_ = {{.column_ = "age", .kind_ = ruvia::redis_index_kind::tag}}}, ruvia::redis_repository_config{.indexes_ = {{.column_ = "email"}, {.column_ = "email"}}}}) {
        EXPECT_THROW((void)mapping_type::create<redis_query_user>(config), std::invalid_argument);
    }
    const auto mapping = mapping_type::create<redis_query_user>(search_config);
    EXPECT_THROW((void)mapping.compile_find({.where_ = redis_query_user::column<"id">() == "id"}), std::invalid_argument);
    EXPECT_THROW((void)mapping.compile_find({.where_ = redis_signed_pk_entity::column<"id">() == 1}), std::invalid_argument);
    EXPECT_THROW((void)mapping.compile_find({.where_ = redis_query_user::column<"age">() == true}), std::invalid_argument);
    EXPECT_THROW((void)mapping.compile_find({.where_ = redis_query_user::column<"age">() == std::uint64_t{9007199254740992}}), std::invalid_argument);
    EXPECT_THROW((void)mapping.compile_find({.order_ = redis_query_user::column<"age">().asc()}, ruvia::redis_search_mode::count), std::invalid_argument);
    EXPECT_THROW((void)mapping.compile_find({.order_ = redis_query_user::column<"age">().asc()}), std::invalid_argument);
    constexpr std::array<ruvia::borrowed_text, 2> duplicate{"email", "email"};
    EXPECT_THROW((void)mapping.compile_find({.select_ = duplicate}, ruvia::redis_search_mode::count), std::invalid_argument);
    const auto no_indexes = mapping_type::create<redis_query_user>();
    EXPECT_THROW((void)no_indexes.compile_create_index(), std::invalid_argument);
}

TEST(Ruvia, redis_search_compilation_preserves_empty_tag_and_zero_first_page) {
    const auto mapping = ruvia::redis_search_mapping::create<redis_query_user>(search_config);
    const auto empty = mapping.compile_find({.where_ = redis_query_user::column<"email">() == ""});
    const auto missing = mapping.compile_find({.where_ = redis_query_user::column<"email">().is_null()});
    EXPECT_EQ(empty.arguments()[2], "@__ruvia_tag_email:{x}");
    EXPECT_EQ(missing.arguments()[2], "ismissing(@__ruvia_tag_email)");
    // Redis Search rejects a nonzero offset when the requested page is empty.
    // An empty page must still report the unpaged number of matches.
    for (const auto mode : {ruvia::redis_search_mode::rows, ruvia::redis_search_mode::first, ruvia::redis_search_mode::count}) {
        const auto page = mapping.compile_find({.order_ = redis_query_user::column<"email">().asc(), .offset_ = 9, .limit_ = 0}, mode);
        const auto args = page.arguments();
        ASSERT_GE(args.size(), std::size_t{6});
        EXPECT_EQ(args[3], "LIMIT");
        EXPECT_EQ(args[4], "0");
        EXPECT_EQ(args[5], "0");
    }
    const auto count = mapping.compile_find({.offset_ = 9, .limit_ = 4}, ruvia::redis_search_mode::count);
    EXPECT_EQ(count.arguments()[4], "0");
    EXPECT_EQ(count.arguments()[5], "0");
}

TEST(Ruvia, redis_search_mapping_and_commands_support_copy_and_move_assignment) {
    auto destination = ruvia::redis_search_mapping::create<redis_query_user>({});
    auto command = destination.compile_drop_index();
    {
        auto source = ruvia::redis_search_mapping::create<redis_query_user>(search_config);
        const auto copy = source;
        const auto copied_command = copy.compile_create_index();
        destination = source;
        destination = std::move(source);
        command = copied_command;
        auto moved_command = copy.compile_create_index();
        command = std::move(moved_command);
    }
    const auto recreated = destination.compile_create_index();
    ASSERT_EQ(command.arguments().size(), recreated.arguments().size());
    for (std::size_t i = 0; i != command.arguments().size(); ++i) {
        EXPECT_EQ(command.arguments()[i], recreated.arguments()[i]);
    }
}

TEST(Ruvia, redis_search_index_compilation_keeps_tag_shadows_and_documents) {
    const auto mapping = ruvia::redis_search_mapping::create<redis_query_user>({
        .indexes_ = {{.column_ = "email", .kind_ = ruvia::redis_index_kind::tag, .sortable_ = true}},
    });
    const auto create = mapping.compile_create_index();
    // Hashes live at <prefix>:<id>, indexed as <prefix>:idx.
    const std::string_view expected[]{
        "FT.CREATE",
        "query-user:idx",
        "ON",
        "HASH",
        "PREFIX",
        "1",
        "query-user:",
        "SCHEMA",
        "__ruvia_tag_email",
        "TAG",
        "CASESENSITIVE",
        "INDEXMISSING",
        "email",
        "AS",
        "__ruvia_sort_email",
        "TAG",
        "SORTABLE",
        "NOINDEX",
    };
    ASSERT_EQ(create.arguments().size(), std::size(expected));
    for (std::size_t i = 0; i != std::size(expected); ++i) {
        EXPECT_EQ(create.arguments()[i], expected[i]);
    }
    const auto drop = mapping.compile_drop_index();
    ASSERT_EQ(drop.arguments().size(), std::size_t{2});
    EXPECT_EQ(drop.arguments()[0], "FT.DROPINDEX");
    EXPECT_EQ(drop.arguments()[1], "query-user:idx");
}

RUVIA_REDIS_ENTITY(redis_user, "user", RUVIA_REDIS_COLUMN(id, ruvia::model_string, ruvia::redis_column_options{.primary_key_ = true}), RUVIA_REDIS_COLUMN(name, std::string), RUVIA_REDIS_COLUMN(active, bool), RUVIA_REDIS_COLUMN(age, std::int32_t, ruvia::redis_column_options{.nullable_ = true}), RUVIA_REDIS_COLUMN(score, double, ruvia::redis_column_options{.nullable_ = true}));

RUVIA_REDIS_ENTITY(nullable_redis_text, "text_value", RUVIA_REDIS_COLUMN(id, std::int64_t, ruvia::redis_column_options{.primary_key_ = true}), RUVIA_REDIS_COLUMN(text, ruvia::model_string, ruvia::redis_column_options{.nullable_ = true}));

RUVIA_REDIS_ENTITY(numeric_redis_entity, "numeric_input", RUVIA_REDIS_COLUMN(id, std::int32_t, ruvia::redis_column_options{.primary_key_ = true}), RUVIA_REDIS_COLUMN(score, float, ruvia::redis_column_options{.nullable_ = true}));

TEST(Ruvia, redis_repository_live_tag_predicates_match_whole_binary_values) {
    with_live_redis_repository([](ruvia::redis_client& connected) -> ruvia::task<void> {
        using row_type = nullable_redis_text;
        const auto mapping = ruvia::redis_search_mapping::create<row_type>({
            .indexes_ = {{.column_ = "text", .kind_ = redis_index_kind::tag, .sortable_ = true}},
        });
        const auto search = connected.executor().repository<row_type>(mapping);
        const auto writer = connected.executor().repository<row_type>();
        co_await search.create_index();
        constexpr auto column = row_type::column<"text">();
        const std::string prefix(4000, 'a');
        std::string bytes;
        for (unsigned byte = 0; byte < 256; ++byte) {
            bytes.push_back(static_cast<char>(byte));
        }
        // Include prefixes, split/case variants, empty vs missing and values
        // sharing more bytes than a single Redis Search TAG can index.
        const std::vector<std::string> values{"red,Blue", "red", "red,blue", "  red  ", "", bytes, prefix, prefix + 'b', prefix + 'c'};
        for (std::size_t i = 0; i <= values.size(); ++i) {
            row_type row;
            row.set<"id">(static_cast<std::int64_t>(i));
            if (i < values.size()) {
                row.set<"text">(values[i]);
            }
            EXPECT_EQ((co_await writer.insert(row)).affected_entities(), 1U);
        }

        constexpr std::array<ruvia::borrowed_text, 2> projection{"id", "text"};
        for (std::size_t i = 0; i < values.size(); ++i) {
            const auto [rows, count] = co_await search.find_and_count({.where_ = column == values[i], .select_ = projection});
            EXPECT_EQ(count, 1U) << i;
            EXPECT_EQ(rows.size(), 1U) << i;
            if (!rows.empty()) {
                EXPECT_EQ(rows.front().get<"id">(), static_cast<std::int64_t>(i));
                EXPECT_EQ(rows.front().get<"text">().view(), values[i]);
            }
        }
        EXPECT_FALSE(co_await search.exists({.where_ = column == "Blue"}));
        EXPECT_EQ(co_await search.count({.where_ = column != "red"}), values.size() - 1);
        const std::array<std::string_view, 2> included{values[0], values.back()};
        EXPECT_EQ(co_await search.count({.where_ = column.in(std::span<const std::string_view>(included))}), 2U);
        EXPECT_EQ(co_await search.count({.where_ = column.not_in(std::span<const std::string_view>(included))}), values.size() - 2);
        EXPECT_EQ(co_await search.count({.where_ = column.is_null()}), 1U);

        row_type changes;
        changes.set_null<"text">();
        EXPECT_EQ((co_await writer.update_by_id(0, changes)).affected_entities(), 1U);
        EXPECT_FALSE(co_await search.exists({.where_ = column == values[0]}));
        EXPECT_EQ(co_await search.count({.where_ = column.is_null()}), 2U);
        changes.set<"text">(bytes);
        EXPECT_EQ((co_await writer.update_by_id(0, changes)).affected_entities(), 1U);
        EXPECT_EQ(co_await search.count({.where_ = column == bytes}), 2U);
        for (std::size_t i = 0; i <= values.size(); ++i) {
            EXPECT_EQ((co_await writer.delete_by_id(static_cast<std::int64_t>(i))).affected_entities(), 1U);
        }
        co_await search.drop_index();
    });
}

TEST(Ruvia, redis_repository_live_float_score_matches_its_exact_widened_value) {
    with_live_redis_repository([](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto mapping = ruvia::redis_search_mapping::create<numeric_redis_entity>({
            .indexes_ = {{.column_ = "score", .kind_ = redis_index_kind::numeric, .sortable_ = true}},
        });
        const auto repository = connected.executor().repository<numeric_redis_entity>(mapping);
        co_await repository.create_index();

        constexpr float score = 0.1F;
        constexpr double widened = static_cast<double>(score);
        constexpr auto column = numeric_redis_entity::column<"score">();
        numeric_redis_entity row;
        row.set<"id">(1).set<"score">(score);
        EXPECT_EQ((co_await repository.insert(row)).affected_entities(), 1U);
        EXPECT_EQ(co_await repository.count({.where_ = column == score}), 1U);
        EXPECT_EQ(co_await repository.count({.where_ = column < widened}), 0U);
        EXPECT_EQ(co_await repository.count({.where_ = column == 0.1}), 0U);
        EXPECT_EQ(co_await repository.count({.where_ = column.between(widened, widened)}), 1U);

        const auto projected = co_await repository.find_first({.where_ = column == widened, .order_ = column.asc()});
        EXPECT_TRUE(projected.has_value());
        if (projected) {
            EXPECT_EQ(projected->get<"score">(), score);
        }
        EXPECT_EQ((co_await repository.delete_by_id(1)).affected_entities(), 1U);
        co_await repository.drop_index();
    });
}

TEST(Ruvia, redis_entity_rejects_numeric_overflow_without_changing_identity_or_field_state) {
    numeric_redis_entity value;
    value.set<"id">(7);
    const auto above_signed = static_cast<std::int64_t>((std::numeric_limits<std::int32_t>::max)()) + 1;
    bool id_rejected = false;
    try {
        value.set<"id">(above_signed);
    } catch (const std::out_of_range&) {
        id_rejected = true;
    }
    EXPECT_TRUE(id_rejected);
    EXPECT_EQ(value.get<"id">(), 7);
    // 绑定层接受的有限 double，仍可能无法表示为实体的 float 字段。
    const auto oversized = ruvia::parse_json<double>("1.7976931348623157e308").value();
    EXPECT_EQ(oversized, (std::numeric_limits<double>::max)());
    for (int state = 0; state != 3; ++state) {
        if (state == 1) {
            value.set_null<"score">();
        } else if (state == 2) {
            value.set<"score">(1.5);
        }
        bool score_rejected = false;
        try {
            value.set<"score">(oversized);
        } catch (const std::out_of_range&) {
            score_rejected = true;
        }
        EXPECT_TRUE(score_rejected);
        EXPECT_EQ(value.is_set<"score">(), state != 0);
        EXPECT_EQ(value.is_null<"score">(), state == 1);
        if (state == 2) {
            EXPECT_EQ(value.get<"score">(), 1.5F);
        }
    }
    value.set<"id">(static_cast<std::int64_t>((std::numeric_limits<std::int32_t>::min)()));
    EXPECT_EQ(value.get<"id">(), (std::numeric_limits<std::int32_t>::min)());
}

TEST(Ruvia, redis_entity_tracks_unset_value_and_null_states) {
    redis_user user_value;

    EXPECT_EQ(redis_user::key_prefix(), std::string_view("user"));
    EXPECT_TRUE(!user_value.is_set<"id">());
    EXPECT_TRUE(!user_value.is_null<"id">());
    EXPECT_TRUE(ruvia::test::throws_on([&] {
        (void)user_value.get<"id">();
    }));

    user_value.set<"id">("u-1");
    user_value.set<"name">("Alice");
    user_value.set<"active">(true);
    user_value.set<"age">(32);
    user_value.set<"score">(4.5);
    EXPECT_TRUE(user_value.is_set<"id">());
    EXPECT_EQ(user_value.get<"id">().view(), std::string_view("u-1"));
    EXPECT_EQ(std::string_view(user_value.get<"name">()), std::string_view("Alice"));
    EXPECT_TRUE(user_value.get<"active">());
    EXPECT_EQ(user_value.get<"age">(), 32);
    EXPECT_EQ(user_value.get<"score">(), 4.5);

    user_value.set_null<"age">();
    EXPECT_TRUE(user_value.is_set<"age">());
    EXPECT_TRUE(user_value.is_null<"age">());
    EXPECT_TRUE(ruvia::test::throws_on([&] {
        (void)user_value.get<"age">();
    }));

    user_value.reset<"age">();
    EXPECT_TRUE(!user_value.is_set<"age">());
    EXPECT_TRUE(!user_value.is_null<"age">());
}

TEST(Ruvia, redis_entity_move_preserves_owned_values_and_resource) {
    {
        redis_user source_value;
        source_value.set<"id">(std::string(120, 'i'));
        source_value.set<"name">(std::string(120, 'n'));
        source_value.set<"active">(true);

        redis_user moved(std::move(source_value));
        EXPECT_EQ(moved.get<"id">().size(), std::size_t{120});
        EXPECT_EQ(std::string_view(moved.get<"name">()).size(), std::size_t{120});
        EXPECT_TRUE(moved.get<"active">());
        source_value.set<"id">("reused");
        source_value.set<"name">("new name");
        EXPECT_EQ(moved.get<"id">().size(), std::size_t{120});
        EXPECT_EQ(std::string_view(moved.get<"name">()).size(), std::size_t{120});
    }
}

TEST(Ruvia, redis_error_supports_standard_system_error_conditions) {
    const ruvia::redis_error timeout(ruvia::backend_error_code::timeout, "redis timed out");
    const ruvia::redis_error cancelled(ruvia::backend_error_code::cancelled, "redis cancelled");
    const ruvia::redis_error command(ruvia::backend_error_code::command_failed, "WRONGTYPE");
    EXPECT_TRUE(timeout.code() == ruvia::backend_error_code::timeout);
    EXPECT_TRUE(timeout.code() == std::errc::timed_out);
    EXPECT_TRUE(cancelled.code() == std::errc::operation_canceled);
    EXPECT_TRUE(command.code() == ruvia::backend_error_code::command_failed);
    EXPECT_TRUE(command.code() != std::errc::io_error);
    EXPECT_TRUE(std::string_view(timeout.what()).find("redis timed out") != std::string_view::npos);
    for (const auto* error : {&timeout, &cancelled, &command}) {
        try {
            throw *error;
        } catch (const std::system_error& caught) {
            EXPECT_TRUE(caught.code() == error->code());
        }
    }
}

namespace {

template <typename repo_type, typename id_type, typename entity_type>
concept can_redis_update_by_id = requires(const repo_type& repository, const id_type& id, const entity_type& changes) {
    repository.update_by_id(id, changes);
};

template <typename repo_type, typename id_type>
concept can_redis_delete_by_id = requires(const repo_type& repository, const id_type& id) {
    repository.delete_by_id(id);
};

template <typename repo_type, typename id_type>
concept can_redis_expire_by_id = requires(const repo_type& repository, const id_type& id, std::chrono::seconds ttl) {
    repository.expire_by_id(id, ttl);
};

template <typename repo_type, typename id_type>
concept can_redis_ttl_by_id = requires(const repo_type& repository, const id_type& id) {
    repository.ttl_by_id(id);
};

}  // namespace

TEST(Ruvia, redis_repository_by_id_enforces_pk_types_and_wire_keys) {
    using namespace std::chrono_literals;

    static_assert(ruvia::redis_entity<test_redis_user>);
    static_assert(ruvia::redis_entity<test_redis_unsigned_pk_user>);
    static_assert(ruvia::redis_entity<test_redis_signed_pk_user>);
    static_assert(!ruvia::redis_entity<int>);
    static_assert(test_redis_user::key_prefix() == "users");

    using text_repo_type = ruvia::redis_repository<test_redis_user>;
    using unsigned_repo_type = ruvia::redis_repository<test_redis_unsigned_pk_user>;
    using signed_repo_type = ruvia::redis_repository<test_redis_signed_pk_user>;

    static_assert(can_redis_update_by_id<text_repo_type, const char*, test_redis_user>);
    static_assert(can_redis_update_by_id<text_repo_type, std::string_view, test_redis_user>);
    static_assert(can_redis_delete_by_id<text_repo_type, std::string>);
    static_assert(can_redis_expire_by_id<text_repo_type, std::string_view>);
    static_assert(can_redis_ttl_by_id<text_repo_type, std::string_view>);

    static_assert(!can_redis_update_by_id<text_repo_type, int, test_redis_user>);
    static_assert(!can_redis_update_by_id<text_repo_type, bool, test_redis_user>);
    static_assert(!can_redis_update_by_id<text_repo_type, double, test_redis_user>);
    static_assert(!can_redis_update_by_id<text_repo_type, std::nullptr_t, test_redis_user>);
    static_assert(!can_redis_delete_by_id<text_repo_type, int>);
    static_assert(!can_redis_expire_by_id<text_repo_type, std::nullptr_t>);
    static_assert(!can_redis_ttl_by_id<text_repo_type, double>);

    static_assert(can_redis_update_by_id<unsigned_repo_type, std::uint64_t, test_redis_unsigned_pk_user>);
    static_assert(can_redis_delete_by_id<unsigned_repo_type, int>);
    static_assert(can_redis_expire_by_id<signed_repo_type, std::int64_t>);
    static_assert(can_redis_ttl_by_id<signed_repo_type, int>);

    static_assert(!can_redis_update_by_id<unsigned_repo_type, bool, test_redis_unsigned_pk_user>);
    static_assert(!can_redis_update_by_id<unsigned_repo_type, double, test_redis_unsigned_pk_user>);
    static_assert(!can_redis_update_by_id<unsigned_repo_type, std::string_view, test_redis_unsigned_pk_user>);
    static_assert(!can_redis_delete_by_id<unsigned_repo_type, const char*>);
    static_assert(!can_redis_expire_by_id<unsigned_repo_type, std::nullptr_t>);
    static_assert(!can_redis_ttl_by_id<unsigned_repo_type, std::string_view>);
    static_assert(!can_redis_update_by_id<signed_repo_type, bool, test_redis_signed_pk_user>);
    static_assert(!can_redis_delete_by_id<signed_repo_type, std::string_view>);
    static_assert(!can_redis_expire_by_id<signed_repo_type, double>);
    static_assert(!can_redis_ttl_by_id<signed_repo_type, const char*>);

    const auto unsigned_mapping = ruvia::redis_search_mapping::create<test_redis_unsigned_pk_user>({.indexes_ = {{.column_ = "id", .kind_ = ruvia::redis_index_kind::numeric}}});
    const auto signed_mapping = ruvia::redis_search_mapping::create<test_redis_signed_pk_user>({.indexes_ = {{.column_ = "id", .kind_ = ruvia::redis_index_kind::numeric}}});

    {
        decltype(auto) io_context = ruvia::test::new_test_io_context();
        redis_test_worker worker(io_context);
        ruvia::test::with_connected_redis_client(worker.attachment(), {}, [&](ruvia::redis_client& client) -> ruvia::task<void> {
            const auto text_repo = client.executor().repository<test_redis_user>(test_redis_user_mapping());
            const auto unsigned_repo = client.executor().repository<test_redis_unsigned_pk_user>(unsigned_mapping);
            const auto signed_repo = client.executor().repository<test_redis_signed_pk_user>(signed_mapping);

            test_redis_user text_changes;
            text_changes.set<"name">("Alice");
            test_redis_unsigned_pk_user unsigned_changes;
            unsigned_changes.set<"name">("Bob");
            test_redis_signed_pk_user signed_changes;
            signed_changes.set<"name">("Carol");

            const char* null_id = nullptr;
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)text_repo.update_by_id("", text_changes);
            }));
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)text_repo.update_by_id(null_id, text_changes);
            }));
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)text_repo.delete_by_id("");
            }));
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)text_repo.delete_by_id(null_id);
            }));
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)text_repo.expire_by_id("", 30s);
            }));
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)text_repo.expire_by_id(null_id, 30s);
            }));
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)text_repo.expire_by_id("u-1", 0s);
            }));
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)text_repo.expire_by_id("u-1", -1s);
            }));
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)text_repo.ttl_by_id("");
            }));
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)text_repo.ttl_by_id(null_id);
            }));

            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)unsigned_repo.update_by_id(-1, unsigned_changes);
            }));
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)unsigned_repo.delete_by_id(-1);
            }));
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)unsigned_repo.expire_by_id(-1, 30s);
            }));
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)unsigned_repo.ttl_by_id(-1);
            }));

            const auto too_large_for_signed = std::numeric_limits<std::uint64_t>::max();
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)signed_repo.update_by_id(too_large_for_signed, signed_changes);
            }));
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)signed_repo.delete_by_id(too_large_for_signed);
            }));
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)signed_repo.expire_by_id(too_large_for_signed, 30s);
            }));
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)signed_repo.ttl_by_id(too_large_for_signed);
            }));
            co_return;
        });
    }

    {
        redis_command_server server(std::vector<std::string>{":1\r\n", ":1\r\n", ":1234\r\n", ":1\r\n"});
        decltype(auto) io_context = ruvia::test::new_test_io_context();
        redis_test_worker worker(io_context);
        {
            ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(server.port()));
            std::uint64_t updated_count = 0;
            bool expired = false;
            std::optional<ruvia::redis_ttl> ttl;
            std::uint64_t deleted_count = 0;
            exercise_with_server(worker, client, server, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
                const auto text_repo = connected.executor().repository<test_redis_user>(test_redis_user_mapping());
                test_redis_user changes;
                changes.set<"name">("Alice");
                updated_count = (co_await text_repo.update_by_id("u-1", changes)).affected_entities();
                expired = co_await text_repo.expire_by_id("u-1", 30s);
                ttl = co_await text_repo.ttl_by_id("u-1");
                deleted_count = (co_await text_repo.delete_by_id("u-1")).affected_entities();
            });
            EXPECT_EQ(updated_count, std::uint64_t{1});
            EXPECT_TRUE(expired);
            ASSERT_TRUE(ttl.has_value());
            EXPECT_EQ(ttl->state(), ruvia::redis_ttl_state::expiring);
            EXPECT_EQ(ttl->remaining(), std::optional<std::chrono::milliseconds>(1234ms));
            EXPECT_EQ(deleted_count, std::uint64_t{1});
        }
        const auto& commands = server.commands();
        ASSERT_EQ(commands.size(), std::size_t{4});
        ASSERT_GE(commands[0].size(), std::size_t{4});
        EXPECT_EQ(commands[0][0], "EVALSHA");
        EXPECT_EQ(commands[0][3], "users:u-1");
        EXPECT_EQ(commands[1], (std::vector<std::string>{"EXPIRE", "users:u-1", "30"}));
        EXPECT_EQ(commands[2], (std::vector<std::string>{"PTTL", "users:u-1"}));
        ASSERT_GE(commands[3].size(), std::size_t{4});
        EXPECT_EQ(commands[3][0], "EVALSHA");
        EXPECT_EQ(commands[3][3], "users:u-1");
    }

    {
        redis_command_server server(std::vector<std::string>{":1\r\n", ":1\r\n"});
        decltype(auto) io_context = ruvia::test::new_test_io_context();
        redis_test_worker worker(io_context);
        {
            ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(server.port()));
            bool expired = false;
            std::uint64_t deleted_count = 0;
            exercise_with_server(worker, client, server, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
                const auto unsigned_repo = connected.executor().repository<test_redis_unsigned_pk_user>(unsigned_mapping);
                expired = co_await unsigned_repo.expire_by_id(42U, 60s);
                deleted_count = (co_await unsigned_repo.delete_by_id(42U)).affected_entities();
            });
            EXPECT_TRUE(expired);
            EXPECT_EQ(deleted_count, std::uint64_t{1});
        }
        const auto& commands = server.commands();
        ASSERT_EQ(commands.size(), std::size_t{2});
        EXPECT_EQ(commands[0], (std::vector<std::string>{"EXPIRE", "upk_users:42", "60"}));
        ASSERT_GE(commands[1].size(), std::size_t{4});
        EXPECT_EQ(commands[1][0], "EVALSHA");
        EXPECT_EQ(commands[1][3], "upk_users:42");
    }
}

TEST(Ruvia, redis_repository_text_wildcards_scope_multiword_and_escape_question_mark) {
    const auto text_mapping = ruvia::redis_search_mapping::create<test_redis_user>({
        .indexes_ = {{.column_ = "name", .kind_ = redis_index_kind::text}},
    });
    redis_command_server server(std::vector<std::string>{
        "*1\r\n:0\r\n",
        "*1\r\n:0\r\n",
        "*1\r\n:0\r\n",
    });
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    redis_test_worker worker(io_context);
    {
        ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(server.port()));
        exercise_with_server(worker, client, server, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
            const auto repo = connected.executor().repository<test_redis_user>(text_mapping);
            EXPECT_TRUE((co_await repo.find({.where_ = test_redis_user::column<"name">().starts_with("foo bar")})).empty());
            EXPECT_TRUE((co_await repo.find({.where_ = test_redis_user::column<"name">().starts_with(" foo ")})).empty());
            EXPECT_TRUE((co_await repo.find({.where_ = test_redis_user::column<"name">().contains("a?b c")})).empty());
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)repo.find({.where_ = test_redis_user::column<"name">().starts_with("   ")});
            }));
        });
    }
    const auto& commands = server.commands();
    ASSERT_EQ(commands.size(), std::size_t{3});
    ASSERT_GE(commands[0].size(), std::size_t{3});
    EXPECT_EQ(commands[0][2], "@name:(foo* bar*)");
    ASSERT_GE(commands[1].size(), std::size_t{3});
    EXPECT_EQ(commands[1][2], "@name:foo*");
    ASSERT_GE(commands[2].size(), std::size_t{3});
    EXPECT_EQ(commands[2][2], "@name:(*a\\?b* *c*)");
}

TEST(Ruvia, redis_repository_rejects_untrusted_non_string_and_empty_pk_replies_with_protocol_error) {
    // 1. HGETALL with non-string field value (integer instead of bulk string)
    // 2. HMGET projection with non-string value
    // 3. HMGET projection selecting primary key when stored primary key is empty ""
    redis_command_server server(std::vector<std::string>{
        "*4\r\n$2\r\nid\r\n$3\r\nu-1\r\n$4\r\nname\r\n:42\r\n",
        "*2\r\n$3\r\nu-1\r\n:42\r\n",
        "*2\r\n$0\r\n\r\n$5\r\nAlice\r\n",
    });
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    redis_test_worker worker(io_context);
    ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(server.port()));
    exercise_with_server(worker, client, server, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto repo = connected.executor().repository<test_redis_user>(test_redis_user_mapping());
        auto expect_protocol_error = [](auto task_op) -> ruvia::task<void> {
            bool got_protocol_error = false;
            try {
                (void)co_await std::move(task_op);
            } catch (const ruvia::redis_error& err) {
                got_protocol_error = err.code() == ruvia::backend_error_code::protocol_error;
            }
            EXPECT_TRUE(got_protocol_error);
        };
        co_await expect_protocol_error(repo.find_by_id("u-1"));
        co_await expect_protocol_error(repo.find_by_id("u-1", {"id", "name"}));
        co_await expect_protocol_error(repo.find_by_id("u-1", {"id", "name"}));
    });
}

TEST(Ruvia, redis_repository_update_short_circuits_pk_only_and_validates_expiration) {
    redis_command_server server(std::vector<std::string>{});
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    redis_test_worker worker(io_context);
    {
        ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(server.port()));
        std::uint64_t pk_only_affected = 99;
        std::uint64_t unset_dirty_affected = 99;
        bool expired_rejected = false;
        exercise_with_server(worker, client, server, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
            const auto repo = connected.executor().repository<test_redis_user>(test_redis_user_mapping());
            test_redis_user pk_only;
            pk_only.set<"id">("u-1");
            pk_only_affected = (co_await repo.update(pk_only)).affected_entities();

            test_redis_user unset_dirty;
            unset_dirty.set<"id">("u-1");
            unset_dirty.clear_dirty();
            unset_dirty.mark_dirty<"name">();
            unset_dirty_affected = (co_await repo.update(unset_dirty)).affected_entities();

            co_await connected.shutdown();
            try {
                (void)repo.update(pk_only);
            } catch (const std::logic_error&) {
                expired_rejected = true;
            }
        });
        EXPECT_EQ(pk_only_affected, std::uint64_t{0});
        EXPECT_EQ(unset_dirty_affected, std::uint64_t{0});
        EXPECT_TRUE(expired_rejected);
    }
    EXPECT_TRUE(server.commands().empty());
}

TEST(Ruvia, redis_repository_rejects_non_finite_floating_values_with_invalid_argument) {
    redis_command_server server(std::vector<std::string>{});
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    redis_test_worker worker(io_context);
    {
        ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(server.port()));
        exercise_with_server(worker, client, server, [](ruvia::redis_client& connected) -> ruvia::task<void> {
            const auto repo = connected.executor().repository<test_redis_user>(test_redis_user_mapping());
            for (const double invalid : {
                     std::numeric_limits<double>::quiet_NaN(),
                     std::numeric_limits<double>::infinity(),
                     -std::numeric_limits<double>::infinity(),
                 }) {
                test_redis_user entity;
                entity.set<"id">("u-1");
                entity.set<"name">("Ada");
                entity.set<"active">(true);
                entity.set<"score">(invalid);
                EXPECT_THROW((void)repo.insert(entity), std::invalid_argument);
                EXPECT_THROW((void)repo.update(entity), std::invalid_argument);
            }
            co_return;
        });
    }
    EXPECT_TRUE(server.commands().empty());
}

}  // namespace redis_repository_core_tests

namespace redis_entity_interop_test {

enum class account_tier : std::uint8_t {
    free,
    pro,
    enterprise,
};

RUVIA_ENUM(
    account_tier,
    RUVIA_ENUM_VALUE(account_tier::free, "free"),
    RUVIA_ENUM_VALUE(account_tier::pro, "pro"),
    RUVIA_ENUM_VALUE(account_tier::enterprise, "enterprise"));

RUVIA_REDIS_ENTITY(
    surface_redis_account,
    "acct",
    RUVIA_REDIS_COLUMN(id, ruvia::uuid, {.primary_key_ = true}),
    RUVIA_REDIS_COLUMN(handle, std::string),
    RUVIA_REDIS_COLUMN(tier, account_tier),
    RUVIA_REDIS_COLUMN(credits, std::int64_t),
    RUVIA_REDIS_COLUMN(note, std::string, {.nullable_ = true}));

RUVIA_MODEL(
    surface_redis_patch_dto,
    RUVIA_OPTIONAL_FIELD(credits, std::int64_t),
    RUVIA_OPTIONAL_FIELD(note, ruvia::model_string, RUVIA_NULLABLE));

RUVIA_MODEL(
    surface_redis_dto,
    RUVIA_REQUIRED_FIELD(id, ruvia::uuid),
    RUVIA_REQUIRED_FIELD(handle, ruvia::model_string),
    RUVIA_REQUIRED_FIELD(tier, account_tier),
    RUVIA_REQUIRED_FIELD(credits, std::int64_t),
    RUVIA_OPTIONAL_FIELD(note, ruvia::model_string, RUVIA_NULLABLE));

}  // namespace redis_entity_interop_test

TEST(Ruvia, redis_entity_interop) {
    using namespace redis_entity_interop_test;

    surface_redis_account acct;
    const ruvia::uuid uid("018f3b5c-7d8e-7000-8000-010203040506");
    acct.set<"id">(uid).set<"handle">("alice").set<"tier">(account_tier::pro).set<"credits">(100).set<"note">("vip");

    auto cloned = acct.clone();
    auto patch = ruvia::parse_json<surface_redis_patch_dto>(R"({"credits":250,"note":null})").value();
    ruvia::apply_model_patch(cloned, patch);
    EXPECT_EQ(cloned.get<"credits">(), 250);
    EXPECT_TRUE(cloned.is_null<"note">());
    EXPECT_EQ(acct.get<"note">(), "vip");

    const std::string json_text = ruvia::to_json(cloned);
    EXPECT_EQ(json_text, R"({"id":"018f3b5c-7d8e-7000-8000-010203040506","handle":"alice","tier":"pro","credits":250,"note":null})");

    const auto dto = ruvia::from_entity<surface_redis_dto>(cloned);
    EXPECT_EQ(dto.get<"id">(), uid);
    EXPECT_EQ(dto.get<"tier">(), account_tier::pro);
    EXPECT_EQ(dto.get<"credits">(), 250);
    EXPECT_TRUE(dto.is_null<"note">());

    // Vector arguments deduce cleanly through argument_list<T> on redis_field_reference::in / not_in.
    const auto mapping = ruvia::redis_search_mapping::create<surface_redis_account>({
        .indexes_ = {
            {.column_ = "handle", .kind_ = ruvia::redis_index_kind::tag},
            {.column_ = "credits", .kind_ = ruvia::redis_index_kind::numeric},
        },
    });
    const std::vector<std::string> handles{"alice", "bob"};
    const std::vector<std::int64_t> credit_tiers{100, 250};
    const auto compiled = mapping.compile_find({
        .where_ = surface_redis_account::column<"handle">().in(handles) &&
            surface_redis_account::column<"credits">().not_in(credit_tiers),
    });
    EXPECT_FALSE(compiled.arguments().empty());
}
