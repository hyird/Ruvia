#include <algorithm>
#include <array>
#include <barrier>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <future>
#include <istream>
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
#include <asio/detached.hpp>
#include <asio/error.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/read_until.hpp>
#include <asio/ssl/context.hpp>
#include <asio/ssl/error.hpp>
#include <asio/ssl/stream.hpp>
#include <asio/steady_timer.hpp>
#include <asio/streambuf.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/use_future.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>
#include <openssl/evp.h>

#include "backend_client_fixture.h"
#include "http_server_fixture.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/entity_storage.h"
#include "ruvia/event_loop.h"
#include "ruvia/model_json.h"
#include "ruvia/redis_orm.h"
#include "ruvia/task.h"
#include "ruvia/task_scope.h"
#include "worker_task_fixture.h"

namespace redis_repository_core_tests {

using ruvia::redis_index_kind;

RUVIA_REDIS_ENTITY(test_redis_user, "users", RUVIA_REDIS_COLUMN(id, ruvia::string, ruvia::redis_column_options{.primary_key_ = true}), RUVIA_REDIS_COLUMN(name, std::string), RUVIA_REDIS_COLUMN(active, bool), RUVIA_REDIS_COLUMN(role, std::string, ruvia::redis_column_options{.nullable_ = true}), RUVIA_REDIS_COLUMN(age, std::int32_t, ruvia::redis_column_options{.nullable_ = true}), RUVIA_REDIS_COLUMN(score, double, ruvia::redis_column_options{.nullable_ = true}));

// Built once and borrowed by every repository, like an application would.
const ruvia::redis_search_mapping& test_redis_user_mapping() {
    static const auto mapping = ruvia::redis_search_mapping::create<test_redis_user>({.indexes_ = {{.column_ = "name", .kind_ = redis_index_kind::tag}}});
    return mapping;
}

RUVIA_REDIS_ENTITY(test_redis_unsigned_pk_user, "upk_users", RUVIA_REDIS_COLUMN(id, std::uint64_t, ruvia::redis_column_options{.primary_key_ = true}), RUVIA_REDIS_COLUMN(name, std::string));

RUVIA_REDIS_ENTITY(test_redis_signed_pk_user, "spk_users", RUVIA_REDIS_COLUMN(id, std::int64_t, ruvia::redis_column_options{.primary_key_ = true}), RUVIA_REDIS_COLUMN(name, std::string));

RUVIA_REDIS_ENTITY(redis_search_page_row, "search-page", RUVIA_REDIS_COLUMN(id, ruvia::string, ruvia::redis_column_options{.primary_key_ = true}), RUVIA_REDIS_COLUMN(name, std::string), RUVIA_REDIS_COLUMN(role, std::string, ruvia::redis_column_options{.nullable_ = true}), RUVIA_REDIS_COLUMN(Role, std::string), RUVIA_REDIS_COLUMN(score, double));

template <ruvia::fixed_string prefix>
struct namespaced_hash final : ruvia::redis_entity_base<namespaced_hash<prefix>, prefix,
                                   RUVIA_REDIS_COLUMN(id, std::string, ruvia::redis_column_options{.primary_key_ = true})> {};

class redis_test_worker final {
public:
    explicit redis_test_worker(asio::io_context& io_context) :
        io_context_(io_context),
        attachment_(ruvia::event_loop_attachment(io_context)) {}

    redis_test_worker(const redis_test_worker&) = delete;
    redis_test_worker& operator=(const redis_test_worker&) = delete;

    ~redis_test_worker() {
        ruvia::test::retire_backend_attachment(attachment_);
    }

    [[nodiscard]] ruvia::event_loop loop() const noexcept {
        return attachment_.loop();
    }

    [[nodiscard]] ruvia::event_loop_attachment& attachment() noexcept {
        return attachment_;
    }

    void run() {
        io_context_.restart();
        attachment_.run();
    }

    void stop() noexcept {
        io_context_.stop();
    }

private:
    asio::io_context& io_context_;
    ruvia::event_loop_attachment attachment_;
};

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

    asio::awaitable<std::string> read_line() {
        std::string result{};
        char value = 0;
        for (;;) {
            co_await asio::async_read(socket_, asio::buffer(&value, 1), asio::use_awaitable);
            if (value == '\r') {
                co_await asio::async_read(socket_, asio::buffer(&value, 1), asio::use_awaitable);
                if (value != '\n') {
                    throw std::runtime_error("invalid RESP line ending");
                }
                co_return result;
            }
            result.push_back(value);
        }
    }

    asio::awaitable<void> read_command() {
        std::vector<std::string> arguments{};
        char marker = 0;
        co_await asio::async_read(socket_, asio::buffer(&marker, 1), asio::use_awaitable);
        if (marker != '*') {
            throw std::runtime_error("invalid RESP command array");
        }
        const auto count = std::stoull(std::string(co_await read_line()));
        for (std::size_t index = 0; index != count; ++index) {
            co_await asio::async_read(socket_, asio::buffer(&marker, 1), asio::use_awaitable);
            if (marker != '$') {
                throw std::runtime_error("invalid RESP bulk string");
            }
            const auto length = std::stoull(std::string(co_await read_line()));
            std::string value(length, '\0');
            co_await asio::async_read(socket_, asio::buffer(value), asio::use_awaitable);
            std::array<char, 2> line_ending{};
            co_await asio::async_read(socket_, asio::buffer(line_ending), asio::use_awaitable);
            if (line_ending != std::array<char, 2>{'\r', '\n'}) {
                throw std::runtime_error("invalid RESP bulk ending");
            }
            arguments.push_back(std::move(value));
        }
        commands_.push_back(std::move(arguments));
    }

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
                for (const auto& reply : replies_) {
                    co_await read_command();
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

[[nodiscard]] ruvia::redis_config make_redis_config(const redis_command_server& server) {
    ruvia::redis_config config;
    config.host_ = "127.0.0.1";
    config.tls_.mode_ = ruvia::client_tls_mode::disabled;
    config.port_ = server.port();
    config.pool_size_per_worker_ = 1;
    return config;
}

template <typename exercise_type>
void with_live_redis_repository(exercise_type exercise) {
    const auto* port_text = std::getenv("RUVIA_REDIS_REPOSITORY_PORT");
    if (port_text == nullptr) {
        GTEST_SKIP() << "Set RUVIA_REDIS_REPOSITORY_PORT to an isolated Redis with Search";
    }
    const std::string_view port_string(port_text);
    std::uint16_t port = 0;
    const auto [end, error] = std::from_chars(port_string.data(), port_string.data() + port_string.size(), port);
    ASSERT_EQ(error, std::errc{});
    ASSERT_EQ(end, port_string.data() + port_string.size());
    ASSERT_NE(port, 0);

    decltype(auto) io = ruvia::test::new_test_io_context();
    redis_test_worker worker(io);
    ruvia::redis_config config;
    config.host_ = "127.0.0.1";
    config.port_ = port;
    config.tls_.mode_ = ruvia::client_tls_mode::disabled;
    config.pool_size_per_worker_ = 1;
    ruvia::redis_client client(worker.loop(), config);
    ruvia::test::drive_backend_client(worker.attachment(), client, exercise);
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

TEST(Ruvia, redis_connect_requires_ok_for_auth_and_database_selection) {
    for (const bool authenticate : {false, true}) {
        redis_command_server server(std::vector<std::string>{":1\r\n"});
        auto config = make_redis_config(server);
        if (authenticate) {
            config.password_ = "test";
        } else {
            config.database_ = 1;
        }
        ruvia::event_loop_pool pool({.loop_count_ = 1});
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
        ruvia::redis_client client(worker.loop(), make_redis_config(server));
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
        ruvia::redis_client client(worker.loop(), make_redis_config(server));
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
    ruvia::redis_client client(worker.loop(), make_redis_config(server));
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
            ruvia::redis_client client(worker.loop(), make_redis_config(server));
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
        auto config = make_redis_config(server);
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
            ruvia::redis_client client(worker.loop(), make_redis_config(server));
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
        ruvia::redis_client client(worker.loop(), make_redis_config(server));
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
    auto config = make_redis_config(server);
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
RUVIA_REDIS_ENTITY(redis_query_user, "query-user", RUVIA_REDIS_COLUMN(id, ruvia::string, ruvia::redis_column_options{.primary_key_ = true}), RUVIA_REDIS_COLUMN(email, ruvia::string), RUVIA_REDIS_COLUMN(age, std::int32_t));
}

namespace {
RUVIA_REDIS_ENTITY(redis_signed_pk_entity, "signed-pk", RUVIA_REDIS_COLUMN(id, std::int64_t, ruvia::redis_column_options{.primary_key_ = true}), RUVIA_REDIS_COLUMN(name, ruvia::string));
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

RUVIA_REDIS_ENTITY(redis_user, "user", RUVIA_REDIS_COLUMN(id, ruvia::string, ruvia::redis_column_options{.primary_key_ = true}), RUVIA_REDIS_COLUMN(name, std::string), RUVIA_REDIS_COLUMN(active, bool), RUVIA_REDIS_COLUMN(age, std::int32_t, ruvia::redis_column_options{.nullable_ = true}), RUVIA_REDIS_COLUMN(score, double, ruvia::redis_column_options{.nullable_ = true}));

RUVIA_REDIS_ENTITY(nullable_redis_text, "text_value", RUVIA_REDIS_COLUMN(id, std::int64_t, ruvia::redis_column_options{.primary_key_ = true}), RUVIA_REDIS_COLUMN(text, ruvia::string, ruvia::redis_column_options{.nullable_ = true}));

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

RUVIA_REDIS_ENTITY(client_user, "client_users", RUVIA_REDIS_COLUMN(id, ruvia::string, ruvia::redis_column_options{.primary_key_ = true}), RUVIA_REDIS_COLUMN(name, ruvia::string));

// Deterministic RESP peer, not an external Redis dependency. All sockets and
// cancellation run on its own thread, including cleanup after a failed test.
class redis_peer final {
public:
    enum class mode_type : std::uint8_t { normal,
        coalesced_pings,
        coalesced_arrays,
        coalesced_large,
        huge_array,
        nested_arrays,
        deep_arrays,
        valid_nested_array,
        reject_then_ping,
        batch_echo,
        barrier_success,
        barrier_stall,
        barrier_malformed,
        barrier_error,
        transaction_success,
        transaction_exec_error,
        transaction_wrong_exec,
        transaction_queue_error,
        slow_blocking_connect,
        stall_select,
        close_after_reply };

    explicit redis_peer(mode_type mode = mode_type::normal, asio::ssl::context* tls_context = nullptr) :
        mode_(mode),
        tls_context_(tls_context),
        acceptor_(io_, {asio::ip::tcp::v4(), 0}),
        socket_(io_),
        port_(acceptor_.local_endpoint().port()),
        work_(asio::make_work_guard(io_)),
        done_(asio::co_spawn(io_, serve(), asio::use_future)),
        thread_([this] {
            io_.run();
        }) {}

    ~redis_peer() {
        asio::post(io_, [this] {
            std::error_code ignored;
            acceptor_.close(ignored);
            socket_.close(ignored);
            blocking_socket_.close(ignored);
            work_.reset();
        });
        thread_.join();
        try {
            done_.get();
        } catch (const std::system_error&) {
        }
    }

    ruvia::redis_config config() const {
        return {.host_ = "127.0.0.1", .port_ = port_, .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1, .connect_timeout_ = std::chrono::seconds(2), .command_timeout_ = std::chrono::seconds(2)};
    }

    void wait_for_blocked_command() {
        auto blocked = blocked_.get_future();
        if (blocked.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
            throw std::runtime_error("Redis test peer did not receive the command");
        }
        blocked.get();
    }

    std::vector<std::string> expiration_command() {
        return expiration_.get_future().get();
    }

    std::vector<std::vector<std::string>> batch_commands() {
        return batch_commands_.get_future().get();
    }

    void wait_for_closed_connection() {
        auto closed = closed_.get_future();
        if (closed.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
            throw std::runtime_error("Redis test peer did not close the connection");
        }
    }

    std::vector<std::string> authentication_command() const {
        return std::vector<std::string>(authentication_);
    }

private:
    // Longer than the blocking wait in the test plus its one-second reply
    // grace, and shorter than the configured connect timeout.
    static constexpr auto slow_select_delay = std::chrono::milliseconds(1500);

    template <typename stream_type>
    asio::awaitable<std::string> line(stream_type& stream, asio::streambuf& buffer) {
        co_await asio::async_read_until(stream, buffer, "\r\n", asio::use_awaitable);
        std::istream input(&buffer);
        std::string value{};
        std::getline(input, value);
        value.pop_back();
        co_return value;
    }

    asio::awaitable<void> serve() {
        co_await acceptor_.async_accept(socket_, asio::use_awaitable);
        if (mode_ == mode_type::slow_blocking_connect) {
            // The ordinary pool keeps the first connection; the lazy blocking
            // pool opens the second, whose SELECT reply is delayed.
            asio::co_spawn(io_, serve_connection(socket_, buffer_, false), asio::detached);
            co_await acceptor_.async_accept(blocking_socket_, asio::use_awaitable);
            co_await serve_connection(blocking_socket_, blocking_buffer_, true);
            co_return;
        }
        // A TLS idle probe can retire a connection with unread session tickets.
        // Like Redis, keep accepting after a peer end instead of leaving the
        // next connection in the listen backlog without a handshake.
        for (;;) {
            try {
                co_await serve_transport();
            } catch (const std::system_error& error) {
                if (!acceptor_.is_open()) {
                    co_return;
                }
                if (error.code() != asio::error::eof && error.code() != asio::error::connection_reset && error.code() != asio::ssl::error::stream_truncated) {
                    throw;
                }
            }
            std::error_code ignored;
            socket_.close(ignored);
            buffer_.consume(buffer_.size());
            if (mode_ == mode_type::close_after_reply && first_connection_) {
                closed_.set_value();
            }
            first_connection_ = false;
            co_await acceptor_.async_accept(socket_, asio::use_awaitable);
        }
    }

    asio::awaitable<void> serve_transport() {
        if (tls_context_ != nullptr) {
            asio::ssl::stream<asio::ip::tcp::socket&> stream(socket_, *tls_context_);
            co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
            co_await serve_connection(stream, buffer_, false);
        } else {
            co_await serve_connection(socket_, buffer_, false);
        }
    }

    template <typename stream_type>
    asio::awaitable<void> serve_connection(stream_type& stream, asio::streambuf& buffer, bool slow_select) {
        bool in_transaction = false;
        bool write_seen = false;
        std::vector<std::vector<std::string>> transaction_commands{};
        std::vector<std::string> queued_replies{};
        for (;;) {
            const auto header_value = co_await line(stream, buffer);
            const auto count = std::stoi(std::string(std::string_view(header_value).substr(1)));
            std::vector<std::string> args{};
            for (int index = 0; index < count; ++index) {
                const auto bulk = co_await line(stream, buffer);
                const auto size = static_cast<std::size_t>(std::stoul(std::string(std::string_view(bulk).substr(1))));
                if (buffer.size() < size + 2) {
                    co_await asio::async_read(stream, buffer, asio::transfer_exactly(size + 2 - buffer.size()), asio::use_awaitable);
                }
                std::string arg(size, '\0');
                std::istream input(&buffer);
                input.read(arg.data(), static_cast<std::streamsize>(size));
                input.ignore(2);
                args.push_back(std::move(arg));
            }
            if (args.front() == "STALL" || args.front() == "AUTH" || (args.front() == "SELECT" && mode_ == mode_type::stall_select)) {
                if (args.front() == "AUTH") {
                    authentication_ = args;
                }
                blocked_.set_value();
                // Read again without replying; client cancellation closes this socket.
                continue;
            }
            std::string reply{};
            const bool transaction_mode = mode_ == mode_type::transaction_success || mode_ == mode_type::transaction_exec_error || mode_ == mode_type::transaction_wrong_exec || mode_ == mode_type::transaction_queue_error;
            const bool barrier_mode = mode_ == mode_type::barrier_success || mode_ == mode_type::barrier_stall || mode_ == mode_type::barrier_malformed || mode_ == mode_type::barrier_error;
            if (barrier_mode && (args.front() == "SET" || args.front() == "WAIT" || args.front() == "WAITAOF")) {
                transaction_commands.push_back(args);
                if (args.front() == "SET") {
                    write_seen = true;
                    reply = "+OK\r\n";
                } else if (mode_ == mode_type::barrier_stall || mode_ == mode_type::barrier_malformed) {
                    batch_commands_.set_value(transaction_commands);
                    blocked_.set_value();
                    if (mode_ == mode_type::barrier_stall) {
                        // Leave the barrier reply unread until cancellation closes this socket.
                        continue;
                    }
                    reply = "?invalid\r\n";
                } else if (args.front() == "WAIT") {
                    reply = mode_ == mode_type::barrier_error ? "-ERR barrier failed\r\n" : (write_seen ? ":1\r\n" : ":0\r\n");
                } else {
                    // State belongs to this accepted socket, not to the peer.
                    reply = write_seen ? "*2\r\n:1\r\n:1\r\n" : "*2\r\n:0\r\n:0\r\n";
                    batch_commands_.set_value(transaction_commands);
                }
            } else if (transaction_mode && (in_transaction || args.front() == "MULTI")) {
                transaction_commands.push_back(args);
                if (args.front() == "MULTI") {
                    in_transaction = true;
                    reply = "+OK\r\n";
                } else if (args.front() == "EXEC") {
                    in_transaction = false;
                    batch_commands_.set_value(transaction_commands);
                    if (mode_ == mode_type::transaction_exec_error) {
                        reply = "-EXECABORT discarded\r\n";
                    } else if (mode_ == mode_type::transaction_wrong_exec) {
                        reply = "+OK\r\n";
                    } else {
                        reply = "*" + std::string(std::to_string(queued_replies.size())) + "\r\n";
                        for (const auto& queued : queued_replies) {
                            reply += queued;
                        }
                    }
                } else {
                    queued_replies.push_back("$" + std::string(std::to_string(args.back().size())) + std::string("\r\n") + args.back() + "\r\n");
                    reply = mode_ == mode_type::transaction_queue_error ? "-ERR queue failed\r\n" : "+QUEUED\r\n";
                }
            } else if (mode_ == mode_type::batch_echo && args.front() != "PING") {
                reply = "$" + std::string(std::to_string(args.back().size())) + std::string("\r\n") + args.back() + "\r\n";
            } else if ((mode_ == mode_type::coalesced_pings || mode_ == mode_type::coalesced_arrays || mode_ == mode_type::coalesced_large) && args.front() == "PING") {
                if (co_await line(stream, buffer) != "*1" || co_await line(stream, buffer) != "$4" || co_await line(stream, buffer) != "PING") {
                    throw std::runtime_error("expected second pipelined PING");
                }
                if (mode_ == mode_type::coalesced_large) {
                    reply = "$65537\r\n" + std::string(65537, 'x') + "\r\n+PONG\r\n";
                } else {
                    reply = mode_ == mode_type::coalesced_arrays ? "*3\r\n+\r\n+\r\n+\r\n*3\r\n+\r\n+\r\n+\r\n" : "+PONG\r\n+PONG\r\n";
                }
            } else if ((mode_ == mode_type::huge_array || (mode_ == mode_type::reject_then_ping && first_connection_)) && args.front() == "PING") {
                reply = "*1048576\r\n";
            } else if (mode_ == mode_type::nested_arrays && args.front() == "PING") {
                for (int index = 0; index < 100; ++index) {
                    reply.append("*300\r\n");
                }
            } else if (mode_ == mode_type::deep_arrays && args.front() == "PING") {
                for (int index = 0; index < 5; ++index) {
                    reply.append("*1\r\n");
                }
            } else if (mode_ == mode_type::valid_nested_array && args.front() == "PING") {
                for (int index = 0; index < 4; ++index) {
                    reply.append("*1\r\n");
                }
                reply.append("+PONG\r\n");
            } else if (args.front() == "PING") {
                reply = args.size() == 1 ? "+PONG\r\n" : "$" + std::string(std::to_string(args[1].size())) + std::string("\r\n") + args[1] + "\r\n";
            } else if (args.front() == "NESTED") {
                reply = "*2\r\n*2\r\n$20\r\n" + std::string(20, 'a') + "\r\n$20\r\n" + std::string(20, 'b') + "\r\n$1\r\nc\r\n";
            } else if (args.front() == "GET") {
                reply = "$128\r\n" + std::string(128, 'v') + "\r\n";
            } else if (args.front() == "EXPIREAT" || args.front() == "PEXPIREAT") {
                expiration_.set_value(args);
                reply = ":1\r\n";
            } else if (args.front() == "HGETALL") {
                reply = "*4\r\n$2\r\nid\r\n$1\r\n1\r\n$4\r\nname\r\n$128\r\n" + std::string(128, 'n') + "\r\n";
            } else if (args.front() == "SELECT") {
                if (slow_select) {
                    asio::steady_timer delay(io_, slow_select_delay);
                    co_await delay.async_wait(asio::use_awaitable);
                }
                reply = "+OK\r\n";
            } else if (args.front() == "BLPOP") {
                reply = args[1] == "filled" ? "*2\r\n$6\r\nfilled\r\n$3\r\n" + std::string("a\0b", 3) + "\r\n" : "*-1\r\n";
            } else {
                reply = "-ERR test error\r\n";
            }
            co_await asio::async_write(stream, asio::buffer(reply), asio::use_awaitable);
            if (mode_ == mode_type::close_after_reply && first_connection_) {
                co_return;
            }
        }
    }

    mode_type mode_;
    asio::ssl::context* tls_context_;
    bool first_connection_{true};
    asio::io_context io_;
    asio::ip::tcp::acceptor acceptor_;
    asio::ip::tcp::socket socket_;
    asio::ip::tcp::socket blocking_socket_{io_};
    std::uint16_t port_;
    asio::streambuf buffer_;
    asio::streambuf blocking_buffer_;
    std::promise<void> blocked_;
    std::promise<void> closed_;
    // Written before blocked_ is satisfied; read after wait_for_blocked_command().
    std::vector<std::string> authentication_{};
    std::promise<std::vector<std::string>> expiration_;
    std::promise<std::vector<std::vector<std::string>>> batch_commands_;
    asio::executor_work_guard<asio::io_context::executor_type> work_;
    std::future<void> done_;
    std::thread thread_;
};

ruvia::task<void> check_commands(ruvia::redis_client& client) {
    co_await client.connect();
    bool duplicate_rejected = false;
    try {
        co_await client.connect();
    } catch (const std::logic_error&) {
        duplicate_rejected = true;
    }
    EXPECT_TRUE(duplicate_rejected);
    auto redis = client.executor();
    // A rejected second connect must not tear down the successful first one.
    co_await redis.ping();
    auto retained = co_await redis.get("retained");
    EXPECT_TRUE(retained.has_value());
    auto users = redis.repository<client_user>();
    auto user_value = co_await users.find_first({.where_ = client_user::column<"id">() == "1"});
    EXPECT_TRUE(user_value.has_value());
    std::string mutable_ping(128, 'm');
    auto cold_ping = redis.ping(mutable_ping);
    mutable_ping.assign(128, 'n');
    const auto owned_echo = co_await std::move(cold_ping);
    EXPECT_TRUE(owned_echo == std::string_view(std::string(128, 'm')));
    for (int index = 0; index < 32; ++index) {
        auto cold = redis.get(std::string(128, 'k'));
        (void)cold;
        auto echo = co_await redis.ping(std::string(128, 'x'));
        EXPECT_TRUE(echo == std::string_view(std::string(128, 'x')));
        EXPECT_TRUE(*retained == std::string_view(std::string(128, 'v')));
        EXPECT_TRUE(user_value->get<"name">().view() == std::string_view(std::string(128, 'n')));
    }
    bool failed = false;
    try {
        (void)co_await redis.set("bad", "value");
    } catch (const ruvia::redis_error&) {
        failed = true;
    }
    EXPECT_TRUE(failed);
    co_await redis.ping();
    auto cold = redis.get("not-started");
    co_await client.shutdown();
    co_await client.shutdown();
    bool expired = false;
    try {
        (void)redis.get("closed");
    } catch (const std::logic_error&) {
        expired = true;
    }
    EXPECT_TRUE(expired);
    EXPECT_TRUE(*retained == std::string_view(std::string(128, 'v')));
}

ruvia::task<void> check_blocking_wait_starts_at_write(ruvia::redis_client& client) {
    co_await client.connect();
    auto redis = client.executor();
    const std::array<std::string_view, 1> keys{"filled"};
    const auto wait = ruvia::redis_block_wait::for_duration(std::chrono::milliseconds(100));
    // The lazy blocking connection spends longer in SELECT than the wait plus
    // its reply grace; that time must not count against the server-side wait.
    const auto first = co_await redis.blpop(keys, wait);
    EXPECT_TRUE(first && first->key() == "filled" && first->value() == std::string_view("a\0b", 3));
    // The connection stayed healthy: the peer accepts no third connection.
    const std::array<std::string_view, 1> empty_keys{"queue"};
    const auto second = co_await redis.blpop(empty_keys, wait);
    EXPECT_TRUE(!second.has_value());
    EXPECT_TRUE(first && first->value() == std::string_view("a\0b", 3));
    co_await client.shutdown();
}

ruvia::task<void> check_coalesced_replies(ruvia::redis_client& client, bool arrays = false) {
    co_await client.connect();
    auto pipeline = client.executor().pipeline();
    pipeline.command("PING").command("PING");
    bool accepted = false;
    try {
        const auto replies = co_await std::move(pipeline).exec();
        accepted = replies.size() == 2;
        if (accepted && arrays) {
            accepted = replies[0].kind() == ruvia::redis_value::kind_type::array && replies[1].kind() == ruvia::redis_value::kind_type::array && replies[0].array().size() == 3 && replies[1].array().size() == 3;
        } else if (accepted) {
            accepted = replies[0].string() == "PONG" && replies[1].string() == "PONG";
        }
    } catch (const ruvia::redis_error&) {
    }
    EXPECT_TRUE(accepted);
    co_await client.shutdown();
}

ruvia::task<void> check_owned_pipeline(ruvia::redis_client& client) {
    co_await client.connect();
    const std::string binary_key("key\0binary", 10);
    std::string binary_value(64 * 1024, 'v');
    binary_value[5] = '\0';
    auto cold = [&] {
        auto pipeline = client.executor().pipeline();
        auto key = decltype(binary_key)(binary_key);
        auto value = decltype(binary_value)(binary_value);
        pipeline.get(key).set(key, value).incr_by(key, std::numeric_limits<std::int64_t>::min()).zadd(key, 1.5, "member");
        key.assign(128, 'x');
        value.assign(128, 'y');
        return std::move(pipeline).exec();
    }();
    const auto retained = co_await std::move(cold);
    EXPECT_EQ(retained.size(), std::size_t{4});
    EXPECT_TRUE(retained[0].string() == std::string_view(binary_key));
    EXPECT_TRUE(retained[1].string() == std::string_view(binary_value));
    EXPECT_TRUE(retained[2].string() == "-9223372036854775808");
    EXPECT_TRUE(retained[3].string() == "member");
    auto next_value = client.executor().pipeline();
    next_value.get(std::string(256, 'n'));
    const auto replies = co_await std::move(next_value).exec();
    EXPECT_EQ(replies.size(), std::size_t{1});
    EXPECT_TRUE(retained[1].string() == std::string_view(binary_value));
    co_await client.shutdown();
    EXPECT_TRUE(retained[0].string() == std::string_view(binary_key));
}

ruvia::task<void> check_owned_transaction(ruvia::redis_client& client, redis_peer::mode_type mode) {
    co_await client.connect();
    const std::string binary_key("key\0binary", 10);
    std::string binary_value(64 * 1024, 'v');
    binary_value[5] = '\0';
    auto cold = [&] {
        auto transaction = client.executor().multi();
        auto key = decltype(binary_key)(binary_key);
        auto value = decltype(binary_value)(binary_value);
        transaction.set(key, value).get(key);
        key.assign(128, 'x');
        value.assign(128, 'y');
        return std::move(transaction).exec();
    }();
    bool accepted = false;
    try {
        const auto retained = co_await std::move(cold);
        EXPECT_TRUE(mode == redis_peer::mode_type::transaction_success);
        EXPECT_EQ(retained.size(), std::size_t{2});
        EXPECT_TRUE(retained[0].string() == std::string_view(binary_value));
        EXPECT_TRUE(retained[1].string() == std::string_view(binary_key));
        co_await client.executor().ping();
        co_await client.shutdown();
        EXPECT_TRUE(retained[0].string() == std::string_view(binary_value));
        accepted = true;
    } catch (const ruvia::redis_error& error) {
        EXPECT_TRUE(mode != redis_peer::mode_type::transaction_success);
        EXPECT_TRUE(error.code() == ruvia::backend_error_code::command_failed);
        if (mode == redis_peer::mode_type::transaction_queue_error) {
            EXPECT_TRUE((std::string_view(error.what()).find("reply 1") != std::string_view::npos));
            EXPECT_TRUE((std::string_view(error.what()).find("queue failed") != std::string_view::npos));
        } else if (mode == redis_peer::mode_type::transaction_exec_error) {
            EXPECT_TRUE((std::string_view(error.what()).find("EXECABORT") != std::string_view::npos));
        }
        accepted = true;
    }
    EXPECT_TRUE(accepted);
    co_await client.shutdown();
}

ruvia::task<void> check_oversized_reply(ruvia::redis_client& client) {
    co_await client.connect();
    bool rejected = false;
    try {
        (void)co_await client.executor().get("large");
    } catch (const ruvia::redis_error& error) {
        rejected = error.code() == ruvia::backend_error_code::protocol_error;
    }
    EXPECT_TRUE(rejected);
    co_await client.shutdown();
}

ruvia::task<void> check_huge_declared_array(ruvia::redis_client& client) {
    co_await client.connect();
    bool rejected = false;
    try {
        co_await client.executor().ping();
    } catch (const ruvia::redis_error& error) {
        rejected = error.code() == ruvia::backend_error_code::protocol_error;
    }
    EXPECT_TRUE(rejected);
    co_await client.shutdown();
}

ruvia::task<void> check_nested_array_at_depth_limit(ruvia::redis_client& client) {
    co_await client.connect();
    const std::string_view command[]{"PING"};
    const auto reply = co_await client.executor().command(std::span<const std::string_view>(command));
    const ruvia::redis_value* value = &reply;
    bool valid = true;
    for (int index = 0; index < 4; ++index) {
        if (value->kind() != ruvia::redis_value::kind_type::array || value->array().size() != 1) {
            valid = false;
            break;
        }
        value = &value->array()[0];
    }
    EXPECT_TRUE(valid && value->is_string() && value->string() == "PONG");
    co_await client.shutdown();
}

ruvia::task<void> check_reconnect_after_budget_rejection(ruvia::redis_client& client) {
    co_await client.connect();
    auto redis = client.executor();
    bool rejected = false;
    try {
        co_await redis.ping();
    } catch (const ruvia::redis_error& error) {
        rejected = error.code() == ruvia::backend_error_code::protocol_error;
    }
    EXPECT_TRUE(rejected);
    co_await redis.ping();
    co_await client.shutdown();
}

ruvia::task<void> blocked_command(ruvia::redis_client& client, ruvia::stop_token stop = {}) {
    co_await client.connect();
    auto executor = client.executor().with_options({.stop_token_ = std::move(stop)});
    auto copied = executor;
    (void)co_await copied.with_options({}).command("STALL");
}

ruvia::task<void> connect_until_stopped(ruvia::redis_client& client, bool& cancelled) {
    try {
        co_await client.connect();
    } catch (const ruvia::redis_error&) {
        cancelled = true;
    }
}

ruvia::task<void> check_expiration(ruvia::redis_client& client, std::chrono::system_clock::time_point expires_at) {
    co_await client.connect();
    const bool applied = co_await client.executor().expire_at("session", expires_at);
    EXPECT_TRUE(applied);
    co_await client.shutdown();
}

ruvia::task<void> check_runtime_executor_timeout(ruvia::event_loop loop, ruvia::redis_config config) {
    config.command_timeout_.reset();
    auto worker_value = loop.worker();
    ruvia::redis_client client(loop, config);
    co_await client.connect();
    auto executor = client.executor().with_options({.timeout_ = std::chrono::seconds(5)});
    auto copied = executor;
    auto inherited = copied.with_options({});
    auto shortened = inherited.with_options({.timeout_ = std::chrono::milliseconds(100)});
    auto derived = shortened.with_options({.timeout_ = std::chrono::seconds(5)});
    auto cold_operation = derived.command("STALL");
    (void)co_await ruvia::sleep_for(worker_value, std::chrono::milliseconds(250));
    const auto started = std::chrono::steady_clock::now();
    bool command_timed_out = false;
    try {
        (void)co_await std::move(cold_operation);
    } catch (const ruvia::redis_error& error) {
        command_timed_out = error.code() == ruvia::backend_error_code::timeout;
    }
    const auto elapsed = std::chrono::steady_clock::now() - started;
    EXPECT_TRUE(command_timed_out);
    // Cold time must not consume the deadline; a longer override cannot relax it.
    EXPECT_TRUE(elapsed >= std::chrono::milliseconds(50));
    EXPECT_TRUE(elapsed < std::chrono::seconds(2));
    co_await client.shutdown();
}

TEST(Ruvia, redis_client_handle_options_survive_copy_and_derivation) {
    redis_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    pool.start();
    pool.loop(0).submit(check_runtime_executor_timeout(pool.loop(0), peer.config())).take_value().take_value();
    pool.join();
}

TEST(Ruvia, redis_client_accepts_many_user_sources_and_replaces_old_handle_cancellation) {
    for (std::size_t selected = 0; selected != 6; ++selected) {
        redis_peer peer;
        ruvia::event_loop_pool pool({.loop_count_ = 1});
        auto config = peer.config();
        config.command_timeout_.reset();
        ruvia::redis_client client(pool.loop(0), config);
        std::array<ruvia::stop_source, 6> sources;
        std::array<ruvia::stop_token, 6> tokens;
        for (std::size_t index = 0; index != sources.size(); ++index) {
            tokens[index] = sources[index].token();
        }
        ruvia::stop_group group{tokens};
        ruvia::stop_source old;
        old.request_stop();
        auto run = [&]() -> ruvia::task<void> {
            co_await client.connect();
            auto original = client.executor().with_options({.stop_token_ = old.token()});
            auto copied = original;
            auto configured = copied.with_options({.stop_token_ = group.token()}).with_options({});
            auto cold = configured.command("STALL");
            bool cancelled = false;
            try {
                (void)co_await std::move(cold);
            } catch (const ruvia::redis_error& error) {
                cancelled = error.code() == ruvia::backend_error_code::cancelled;
            }
            EXPECT_TRUE(cancelled);
            co_await client.shutdown();
        };
        pool.start();
        auto pending = pool.loop(0).submit(run()).take_value();
        peer.wait_for_blocked_command();
        sources[selected].request_stop();
        std::move(pending).take_value();
        pool.join();
    }
}

TEST(Ruvia, redis_client_cold_operation_retains_explicit_group_after_handle_destruction) {
    redis_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    auto run = [&]() -> ruvia::task<void> {
        co_await client.connect();
        ruvia::stop_source first;
        ruvia::stop_source second;
        ruvia::stop_group cancellation{first.token(), second.token()};
        auto cold = [&] {
            auto configured = client.executor().with_options({.stop_token_ = cancellation.token()});
            auto copied = configured;
            return copied.with_options({}).command("PING");
        }();
        second.request_stop();
        bool cancelled = false;
        try {
            (void)co_await std::move(cold);
        } catch (const ruvia::redis_error& error) {
            cancelled = error.code() == ruvia::backend_error_code::cancelled;
        }
        EXPECT_TRUE(cancelled);
        co_await client.executor().ping();
        co_await client.shutdown();
    };
    pool.start();
    pool.loop(0).submit(run()).take_value().take_value();
    pool.join();
}

TEST(Ruvia, redis_client_runs_on_its_event_loop_and_retains_results) {
    redis_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 2});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    auto wrong_loop = pool.loop(1).submit(client.connect()).take_value();
    bool rejected = false;
    try {
        std::move(wrong_loop).take_value();
    } catch (const std::logic_error&) {
        rejected = true;
    }
    EXPECT_TRUE(rejected);
    pool.loop(0).submit(check_commands(client)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_client_needs_a_loop_with_a_blocking_pool_to_look_up_a_dns_host) {
    const ruvia::redis_config config{.host_ = "localhost", .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}};
    bool rejected = false;
    {
        ruvia::event_loop_pool pool({.loop_count_ = 1, .blocking_pool_ = static_cast<ruvia::blocking_pool*>(nullptr)});
        try {
            ruvia::redis_client client(pool.loop(0), config);
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        pool.join();
    }
    EXPECT_TRUE(rejected);
    // The same configuration is accepted once the loop borrows a pool.
    ruvia::blocking_pool lookups({.thread_count_ = 1});
    ruvia::event_loop_pool pool({.loop_count_ = 1, .blocking_pool_ = &lookups});
    {
        ruvia::redis_client client(pool.loop(0), config);
    }
    pool.join();
    lookups.join();
}

ruvia::task<void> check_self_nested_copy(ruvia::redis_client& client) {
    co_await client.connect();
    auto redis = client.executor();
    const auto reply = co_await redis.command("NESTED");
    {
        ruvia::redis_value value(reply);
        // The source is a subtree of the destination; assigning must not read
        // storage the assignment already released.
        value = value.array()[0];
        EXPECT_TRUE(value.kind() == ruvia::redis_value::kind_type::array);
        EXPECT_TRUE(value.array().size() == 2);
        EXPECT_TRUE(value.array()[0].string() == std::string(20, 'a'));
        EXPECT_TRUE(value.array()[1].string() == std::string(20, 'b'));
    }
    co_await client.shutdown();
}

TEST(Ruvia, redis_value_copy_assignment_from_its_own_subtree) {
    redis_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    pool.loop(0).submit(check_self_nested_copy(client)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

ruvia::task<void> check_reconnect_after_peer_close(ruvia::redis_client& client, redis_peer& peer) {
    co_await client.connect();
    auto redis = client.executor();
    EXPECT_TRUE(co_await redis.ping("first") == "first");
    peer.wait_for_closed_connection();
    // The idle connection the peer closed must be replaced, not written to.
    EXPECT_TRUE(co_await redis.ping("second") == "second");
    co_await client.shutdown();
}

TEST(Ruvia, redis_pool_replaces_an_idle_connection_the_peer_closed) {
    redis_peer peer(redis_peer::mode_type::close_after_reply);
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    pool.loop(0).submit(check_reconnect_after_peer_close(client, peer)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_blocking_wait_is_not_consumed_by_a_slow_lazy_connect) {
    redis_peer peer(redis_peer::mode_type::slow_blocking_connect);
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    auto config = peer.config();
    config.database_ = 1;
    ruvia::redis_client client(pool.loop(0), config);
    pool.start();
    pool.loop(0).submit(check_blocking_wait_starts_at_write(client)).take_value().take_value();
    pool.join();
}

TEST(Ruvia, redis_pipeline_owns_binary_input_and_retains_ordered_replies) {
    redis_peer peer(redis_peer::mode_type::batch_echo);
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    pool.loop(0).submit(check_owned_pipeline(client)).take_value().take_value();
    pool.join();
}

TEST(Ruvia, redis_live_pipeline_preserves_nested_replies_and_shared_mget_order) {
    with_live_redis_repository([](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto first_key = ruvia::test::isolated_name("ruvia:qa:pipeline:first");
        const auto second_key = ruvia::test::isolated_name("ruvia:qa:pipeline:second");
        const auto empty_key = ruvia::test::isolated_name("ruvia:qa:pipeline:empty");
        const auto missing_key = ruvia::test::isolated_name("ruvia:qa:pipeline:missing");
        constexpr std::string_view binary_value("a\0b", 3);
        auto redis = connected.executor();
        auto batch = redis.pipeline();
        batch.del(missing_key)
            .set(first_key, binary_value)
            .set(second_key, "second")
            .set(empty_key, "")
            .eval("return {17, {'', false, {}, -7}, 'tail'}")
            .mget(second_key, missing_key, empty_key, first_key, second_key)
            .get(first_key);
        const auto replies = co_await std::move(batch).exec();

        using values_type = std::vector<std::optional<std::string>>;
        values_type forwards;
        values_type backwards;
        auto read_forwards = [&]() -> ruvia::task<void> {
            forwards = co_await redis.mget(first_key, missing_key, empty_key, second_key, first_key);
        };
        auto read_backwards = [&]() -> ruvia::task<void> {
            backwards = co_await redis.mget(second_key, empty_key, missing_key, first_key);
        };
        ruvia::task_scope readers(connected.worker());
        readers.spawn(read_forwards());
        readers.spawn(read_backwards());
        co_await readers.join();
        (void)co_await redis.del(first_key, second_key, empty_key);

        EXPECT_EQ(forwards, (values_type{std::string(binary_value), std::nullopt, "", "second", std::string(binary_value)}));
        EXPECT_EQ(backwards, (values_type{"second", "", std::nullopt, std::string(binary_value)}));

        const auto check_batch = [&] {
            ASSERT_EQ(replies.size(), 7U);
            EXPECT_TRUE(replies[0].is_integer());
            EXPECT_EQ(replies[1].string(), "OK");
            EXPECT_EQ(replies[2].string(), "OK");
            EXPECT_EQ(replies[3].string(), "OK");
            const auto nested = replies[4].array();
            ASSERT_EQ(nested.size(), 3U);
            EXPECT_EQ(nested[0].integer(), 17);
            const auto children = nested[1].array();
            ASSERT_EQ(children.size(), 4U);
            EXPECT_EQ(children[0].string(), "");
            EXPECT_TRUE(children[1].is_null());
            EXPECT_TRUE(children[2].array().empty());
            EXPECT_EQ(children[3].integer(), -7);
            EXPECT_EQ(nested[2].string(), "tail");

            const auto multi = replies[5].array();
            ASSERT_EQ(multi.size(), 5U);
            EXPECT_EQ(multi[0].string(), "second");
            EXPECT_TRUE(multi[1].is_null());
            EXPECT_EQ(multi[2].string(), "");
            EXPECT_EQ(multi[3].string(), binary_value);
            EXPECT_EQ(multi[4].string(), "second");
            EXPECT_EQ(replies[6].string(), binary_value);
        };
        check_batch();
    });
}

TEST(Ruvia, redis_pipeline_barriers_follow_writes_on_the_same_connection_and_drain_command_errors) {
    for (const auto mode : {redis_peer::mode_type::barrier_success, redis_peer::mode_type::barrier_error}) {
        redis_peer peer(mode);
        ruvia::event_loop_pool pool({.loop_count_ = 1});
        ruvia::redis_client client(pool.loop(0), peer.config());
        auto exercise = [&]() -> ruvia::task<void> {
            co_await client.connect();
            auto pipeline = client.executor().with_options({.timeout_ = std::chrono::seconds(1)}).pipeline();
            pipeline.set("barrier-key", "value").command("WAIT", "1", "100").command("WAITAOF", "1", "1", "100");
            const auto replies = co_await std::move(pipeline).exec();
            EXPECT_EQ(replies.size(), std::size_t{3});
            if (replies.size() == 3) {
                EXPECT_EQ(replies[0].string(), std::string_view("OK"));
                if (mode == redis_peer::mode_type::barrier_error) {
                    EXPECT_TRUE(replies[1].kind() == ruvia::redis_value::kind_type::error_reply);
                } else {
                    EXPECT_EQ(replies[1].integer(), std::int64_t{1});
                }
                const auto fsynced = replies[2].array();
                EXPECT_EQ(fsynced.size(), std::size_t{2});
                if (fsynced.size() == 2) {
                    EXPECT_EQ(fsynced[0].integer(), std::int64_t{1});
                    EXPECT_EQ(fsynced[1].integer(), std::int64_t{1});
                }
            }
            co_await client.executor().ping();
            co_await client.shutdown();
        };
        pool.start();
        pool.loop(0).submit(exercise()).take_value().take_value();
        pool.join();
        const std::vector<std::vector<std::string>> expected({std::vector<std::string>({std::string("SET"), std::string("barrier-key"), std::string("value")}), std::vector<std::string>({std::string("WAIT"), std::string("1"), std::string("100")}), std::vector<std::string>({std::string("WAITAOF"), std::string("1"), std::string("1"), std::string("100")})});
        EXPECT_TRUE(peer.batch_commands() == expected);
    }
}

TEST(Ruvia, redis_transaction_owns_framing_and_handles_exec_outcomes) {
    for (const auto mode : {redis_peer::mode_type::transaction_success, redis_peer::mode_type::transaction_exec_error, redis_peer::mode_type::transaction_wrong_exec, redis_peer::mode_type::transaction_queue_error}) {
        redis_peer peer(mode);
        ruvia::event_loop_pool pool({.loop_count_ = 1});
        ruvia::redis_client client(pool.loop(0), peer.config());
        pool.start();
        pool.loop(0).submit(check_owned_transaction(client, mode)).take_value().take_value();
        pool.join();
        const std::string key("key\0binary", 10);
        std::string value(64 * 1024, 'v');
        value[5] = '\0';
        const std::vector<std::vector<std::string>> expected({
            std::vector<std::string>({std::string("MULTI")}),
            std::vector<std::string>({std::string("SET"), std::string(key), std::string(value)}),
            std::vector<std::string>({std::string("GET"), std::string(key)}),
            std::vector<std::string>({std::string("EXEC")}),
        });
        EXPECT_TRUE(peer.batch_commands() == expected);
    }
}

TEST(Ruvia, redis_pipeline_reply_limit_counts_each_reply_not_the_tcp_batch) {
    redis_peer peer(redis_peer::mode_type::coalesced_pings);
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    auto config = peer.config();
    config.max_reply_bytes_ = 7;
    ruvia::redis_client client(pool.loop(0), config);
    pool.start();
    pool.loop(0).submit(check_coalesced_replies(client)).take_value().take_value();
    pool.join();
}

TEST(Ruvia, redis_pipeline_preserves_large_and_following_coalesced_replies) {
    redis_peer peer(redis_peer::mode_type::coalesced_large);
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    auto exercise = [&]() -> ruvia::task<void> {
        co_await client.connect();
        auto pipeline = client.executor().pipeline();
        pipeline.command("PING").command("PING");
        const auto replies = co_await std::move(pipeline).exec();
        EXPECT_EQ(replies.size(), std::size_t{2});
        if (replies.size() == 2) {
            EXPECT_TRUE(replies[0].string() == std::string(65537, 'x'));
            EXPECT_TRUE(replies[1].string() == "PONG");
        }
        co_await client.shutdown();
    };
    pool.start();
    pool.loop(0).submit(exercise()).take_value().take_value();
    pool.join();
}

TEST(Ruvia, redis_pipeline_array_element_budget_resets_for_each_reply) {
    redis_peer peer(redis_peer::mode_type::coalesced_arrays);
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    auto config = peer.config();
    config.max_reply_bytes_ = 13;
    ruvia::redis_client client(pool.loop(0), config);
    pool.start();
    pool.loop(0).submit(check_coalesced_replies(client, true)).take_value().take_value();
    pool.join();
}

TEST(Ruvia, redis_client_reply_limit_still_rejects_oversized_single_reply) {
    redis_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    auto config = peer.config();
    config.max_reply_bytes_ = 7;
    ruvia::redis_client client(pool.loop(0), config);
    pool.start();
    pool.loop(0).submit(check_oversized_reply(client)).take_value().take_value();
    pool.join();
}

TEST(Ruvia, redis_reply_budget_rejects_impossible_declared_array_before_its_elements_arrive) {
    redis_peer peer(redis_peer::mode_type::huge_array);
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    auto config = peer.config();
    config.max_reply_bytes_ = 1024;
    ruvia::redis_client client(pool.loop(0), config);
    pool.start();
    pool.loop(0).submit(check_huge_declared_array(client)).take_value().take_value();
    pool.join();
}

TEST(Ruvia, redis_reply_budget_rejects_aggregate_nested_array_declarations) {
    redis_peer peer(redis_peer::mode_type::nested_arrays);
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    auto config = peer.config();
    config.max_reply_bytes_ = 1024;
    ruvia::redis_client client(pool.loop(0), config);
    pool.start();
    pool.loop(0).submit(check_huge_declared_array(client)).take_value().take_value();
    pool.join();
}

TEST(Ruvia, redis_reply_depth_rejects_incomplete_nested_array) {
    redis_peer peer(redis_peer::mode_type::deep_arrays);
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    auto config = peer.config();
    config.max_array_depth_ = 4;
    ruvia::redis_client client(pool.loop(0), config);
    pool.start();
    pool.loop(0).submit(check_huge_declared_array(client)).take_value().take_value();
    pool.join();
}

TEST(Ruvia, redis_reply_array_at_the_depth_limit_is_accepted) {
    redis_peer peer(redis_peer::mode_type::valid_nested_array);
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    auto config = peer.config();
    config.max_array_depth_ = 4;
    ruvia::redis_client client(pool.loop(0), config);
    pool.start();
    pool.loop(0).submit(check_nested_array_at_depth_limit(client)).take_value().take_value();
    pool.join();
}

TEST(Ruvia, redis_reader_budget_rebinds_after_protocol_failure_and_reconnect) {
    redis_peer peer(redis_peer::mode_type::reject_then_ping);
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    auto config = peer.config();
    config.max_reply_bytes_ = 1024;
    ruvia::redis_client client(pool.loop(0), config);
    pool.start();
    pool.loop(0).submit(check_reconnect_after_budget_rejection(client)).take_value().take_value();
    pool.join();
}

TEST(Ruvia, redis_client_expire_at_preserves_the_requested_deadline) {
    redis_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    const auto expires_at = std::chrono::system_clock::time_point{std::chrono::seconds(2'000'000'000)} + std::chrono::microseconds(1'001);
    pool.loop(0).submit(check_expiration(client, expires_at)).take_value().take_value();
    const auto command = peer.expiration_command();
    pool.join();
    EXPECT_EQ(command, (std::vector<std::string>({std::string("PEXPIREAT"), std::string("session"), std::string("2000000000002")})));
}

ruvia::task<void> check_pipeline_abort_and_reconnect(ruvia::redis_client& client, ruvia::operation_options options, ruvia::backend_error_code expected, std::string_view barrier = {}) {
    co_await client.connect();
    std::exception_ptr failure;
    try {
        auto pipeline = client.executor().with_options(std::move(options)).pipeline();
        if (barrier.empty()) {
            pipeline.command("STALL");
        } else {
            pipeline.set("barrier-key", "value");
            if (barrier == "WAIT") {
                pipeline.command(barrier, "1", "0");
            } else {
                pipeline.command(barrier, "1", "1", "0");
            }
        }
        bool rejected = false;
        try {
            (void)co_await std::move(pipeline).exec();
        } catch (const ruvia::redis_error& error) {
            rejected = error.code() == expected;
        }
        EXPECT_TRUE(rejected);
        // The failed pipeline must return its only slot and retire the partial
        // exchange before a fresh command establishes a new connection.
        co_await client.executor().ping();
        auto next = client.executor().pipeline();
        next.command("PING");
        const auto replies = co_await std::move(next).exec();
        EXPECT_EQ(replies.size(), std::size_t{1});
        if (!replies.empty()) {
            EXPECT_EQ(replies[0].string(), std::string_view("PONG"));
        }
    } catch (...) {
        failure = std::current_exception();
    }
    co_await client.shutdown();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

TEST(Ruvia, redis_pipeline_timeout_and_cancellation_release_the_slot_for_reconnect) {
    for (const bool cancel : {false, true}) {
        redis_peer peer;
        ruvia::event_loop_pool pool({.loop_count_ = 1});
        ruvia::redis_client client(pool.loop(0), peer.config());
        ruvia::stop_source stop;
        pool.start();
        auto pending = pool.loop(0).submit(check_pipeline_abort_and_reconnect(client, {.timeout_ = cancel ? std::chrono::seconds(5) : std::chrono::milliseconds(100), .stop_token_ = stop.token()}, cancel ? ruvia::backend_error_code::cancelled : ruvia::backend_error_code::timeout)).take_value();
        peer.wait_for_blocked_command();
        if (cancel) {
            stop.request_stop();
        }
        std::move(pending).take_value();
        pool.join();
    }
}

TEST(Ruvia, redis_pipeline_barrier_timeout_cancellation_and_protocol_failure_retire_the_connection) {
    for (const auto barrier : {"WAIT", "WAITAOF"}) {
        for (const auto failure : {0, 1, 2, 3}) {
            const bool cancel = failure == 1;
            const bool pool_timeout = failure == 2;
            const bool malformed = failure == 3;
            redis_peer peer(malformed ? redis_peer::mode_type::barrier_malformed : redis_peer::mode_type::barrier_stall);
            ruvia::event_loop_pool pool({.loop_count_ = 1});
            auto config = peer.config();
            config.command_timeout_ = pool_timeout ? std::chrono::milliseconds(100) : std::chrono::seconds(5);
            ruvia::redis_client client(pool.loop(0), config);
            ruvia::stop_source stop;
            ruvia::operation_options options{.stop_token_ = stop.token()};
            if (!pool_timeout) {
                options.timeout_ = cancel || malformed ? std::chrono::seconds(5) : std::chrono::milliseconds(100);
            }
            const auto expected = malformed ? ruvia::backend_error_code::protocol_error : (cancel ? ruvia::backend_error_code::cancelled : ruvia::backend_error_code::timeout);
            pool.start();
            auto pending = pool.loop(0).submit(check_pipeline_abort_and_reconnect(client, options, expected, barrier)).take_value();
            peer.wait_for_blocked_command();
            if (cancel) {
                stop.request_stop();
            }
            std::move(pending).take_value();
            pool.join();
            std::vector<std::vector<std::string>> commands({std::vector<std::string>({std::string("SET"), std::string("barrier-key"), std::string("value")}), std::vector<std::string>({std::string(barrier), std::string("1")})});
            if (std::string_view(barrier) == "WAITAOF") {
                commands.back().push_back("1");
            }
            commands.back().push_back("0");
            EXPECT_TRUE(peer.batch_commands() == commands);
        }
    }
}

TEST(Ruvia, redis_client_loop_stop_cancels_and_joins_pending_commands) {
    redis_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    auto pending = pool.loop(0).submit(blocked_command(client)).take_value();
    peer.wait_for_blocked_command();
    pool.request_stop();
    bool cancelled = false;
    try {
        std::move(pending).take_value();
    } catch (const ruvia::redis_error&) {
        cancelled = true;
    }
    pool.join();
    EXPECT_TRUE(cancelled);
}

TEST(Ruvia, redis_client_request_stop_and_shutdown_waiters_join_pending_commands) {
    redis_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    std::array<ruvia::stop_source, 6> sources;
    ruvia::stop_group group{sources[0].token(), sources[1].token(), sources[2].token(), sources[3].token(), sources[4].token(), sources[5].token()};
    pool.start();
    auto pending = pool.loop(0).submit(blocked_command(client, group.token())).take_value();
    peer.wait_for_blocked_command();
    client.request_stop();
    auto closing = pool.loop(0).submit(client.shutdown()).take_value();
    auto also_closing = pool.loop(0).submit(client.shutdown()).take_value();
    bool cancelled = false;
    try {
        std::move(pending).take_value();
    } catch (const ruvia::redis_error&) {
        cancelled = true;
    }
    std::move(closing).take_value();
    std::move(also_closing).take_value();
    pool.loop(0).submit(client.shutdown()).take_value().take_value();
    pool.request_stop();
    pool.join();
    EXPECT_TRUE(cancelled);
    EXPECT_TRUE(!group.token().stop_requested());
}

TEST(Ruvia, redis_client_event_loop_stop_awaits_retirement_of_pending_authentication) {
    for (const bool use_attachment_run : {false, true}) {
        redis_peer peer;
        auto config = peer.config();
        config.password_ = "stall-authentication";
        asio::io_context io;
        auto attachment = ruvia::event_loop_attachment(io);
        ruvia::redis_client client(attachment.loop(), config);
        bool cancelled = false;
        auto root = attachment.loop().submit(connect_until_stopped(client, cancelled)).take_value();
        std::thread driver([&] {
            if (use_attachment_run) {
                attachment.run();
            } else {
                io.run();
            }
        });
        peer.wait_for_blocked_command();
        attachment.request_stop();
        driver.join();
        std::move(root).take_value();
        EXPECT_TRUE(cancelled);
        EXPECT_TRUE(!client.worker().accepting());
    }
}

TEST(Ruvia, redis_client_shutdown_joins_an_inflight_connect) {
    redis_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    auto config = peer.config();
    config.password_ = "stall-authentication";
    ruvia::redis_client client(pool.loop(0), config);
    pool.start();
    auto connecting = pool.loop(0).submit(client.connect()).take_value();
    peer.wait_for_blocked_command();
    bool duplicate_rejected = false;
    try {
        pool.loop(0).submit(client.connect()).take_value().take_value();
    } catch (const std::logic_error&) {
        duplicate_rejected = true;
    }
    EXPECT_TRUE(duplicate_rejected);
    auto closing = pool.loop(0).submit(client.shutdown()).take_value();
    bool cancelled = false;
    try {
        std::move(connecting).take_value();
    } catch (const ruvia::redis_error&) {
        cancelled = true;
    }
    std::move(closing).take_value();
    pool.join();
    EXPECT_TRUE(cancelled);
}

// An ACL username must reach the server even without a password; otherwise the
// connection silently runs as the default user.
TEST(Ruvia, redis_client_authenticates_a_username_without_password) {
    redis_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    auto config = peer.config();
    config.username_ = "app";
    ruvia::redis_client client(pool.loop(0), config);
    pool.start();
    auto connecting = pool.loop(0).submit(client.connect()).take_value();
    peer.wait_for_blocked_command();
    const std::vector<std::string> expected({std::string("AUTH"), std::string("app"), std::string("")});
    EXPECT_TRUE(peer.authentication_command() == expected);
    auto closing = pool.loop(0).submit(client.shutdown()).take_value();
    bool cancelled = false;
    try {
        std::move(connecting).take_value();
    } catch (const ruvia::redis_error&) {
        cancelled = true;
    }
    std::move(closing).take_value();
    pool.join();
    EXPECT_TRUE(cancelled);
}

TEST(Ruvia, redis_client_fresh_request_stop_and_loop_stop_share_worker_completion) {
    for (int iteration = 0; iteration < 64; ++iteration) {
        ruvia::event_loop_pool pool({.loop_count_ = 1});
        ruvia::redis_client client(pool.loop(0), {.pool_size_per_worker_ = 1});
        pool.start();
        std::barrier rendezvous(2);
        std::thread closer([&] {
            rendezvous.arrive_and_wait();
            client.request_stop();
        });
        rendezvous.arrive_and_wait();
        pool.request_stop();
        closer.join();
        pool.join();
        EXPECT_TRUE(!client.worker().accepting());
    }
}

TEST(Ruvia, redis_client_cold_connect_can_be_discarded_without_starting_the_pool) {
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    {
        ruvia::redis_client client(pool.loop(0), {.host_ = "127.0.0.1"});
        auto discarded = client.connect();
        (void)discarded;
        EXPECT_THROW((void)client.executor(), std::logic_error);
    }
    pool.join();
}

// The host feeds the shared client transport and TLS SNI path, so it must be
// an unbracketed IP literal or an ASCII DNS name.
TEST(Ruvia, redis_client_rejects_invalid_hosts_at_configuration) {
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    for (const std::string_view host :
        {std::string_view("a::b::c"), std::string_view("-leading.example"),
            std::string_view("b\xc3\xbc"
                             "cher.example"),
            std::string_view("host:6379")}) {
        std::string message{};
        try {
            ruvia::redis_client client(pool.loop(0), {.host_ = std::string(host)});
        } catch (const std::invalid_argument& error) {
            message = error.what();
        }
        EXPECT_EQ(message, std::string("redis host is invalid"));
    }
    pool.join();
}

TEST(Ruvia, redis_client_failed_connect_can_be_shutdown) {
    asio::io_context io;
    // Bound but not listening: no other process can claim this port.
    asio::ip::tcp::acceptor unavailable(io);
    unavailable.open(asio::ip::tcp::v4());
    unavailable.bind({asio::ip::tcp::v4(), 0});
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), {.host_ = "127.0.0.1", .port_ = unavailable.local_endpoint().port(), .pool_size_per_worker_ = 1, .connect_timeout_ = std::chrono::seconds(1)});
    pool.start();
    bool failed = false;
    try {
        pool.loop(0).submit(client.connect()).take_value().take_value();
    } catch (const ruvia::redis_error&) {
        failed = true;
    }
    pool.loop(0).submit(client.shutdown()).take_value().take_value();
    pool.join();
    EXPECT_TRUE(failed);
}

TEST(Ruvia, redis_tls_authenticates_identity_and_retains_public_results) {
    ruvia::test::tls_identity identity("redis.test");
    redis_peer peer(redis_peer::mode_type::normal, &identity.context_);
    auto config = peer.config();
    config.tls_ = {.ca_file_ = identity.ca_file_, .server_name_ = "redis.test"};
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), config);
    pool.start();
    pool.loop(0).submit(check_commands(client)).take_value().take_value();
    pool.join();
}

TEST(Ruvia, redis_tls_rejects_untrusted_and_wrong_name_before_authentication) {
    ruvia::test::tls_identity identity("redis.test");
    for (const bool trust_ca : {false, true}) {
        redis_peer peer(redis_peer::mode_type::normal, &identity.context_);
        auto config = peer.config();
        config.password_ = "must-not-send";
        config.tls_ = {.ca_file_ = trust_ca ? std::optional<std::filesystem::path>(identity.ca_file_) : std::nullopt, .server_name_ = trust_ca ? "wrong.test" : "redis.test"};
        ruvia::event_loop_pool pool({.loop_count_ = 1});
        ruvia::redis_client client(pool.loop(0), config);
        pool.start();
        bool rejected = false;
        try {
            pool.loop(0).submit(client.connect()).take_value().take_value();
        } catch (const ruvia::redis_error& error) {
            rejected = error.code() == ruvia::backend_error_code::connect_failed;
        }
        EXPECT_TRUE(rejected);
        pool.loop(0).submit(client.shutdown()).take_value().take_value();
        pool.join();
    }
}

TEST(Ruvia, redis_tls_shutdown_joins_pending_authenticated_transport_io) {
    ruvia::test::tls_identity identity("redis.test");
    redis_peer peer(redis_peer::mode_type::normal, &identity.context_);
    auto config = peer.config();
    config.tls_ = {.ca_file_ = identity.ca_file_, .server_name_ = "redis.test"};
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), config);
    {
        auto cold = client.connect();
    }
    pool.start();
    auto pending = pool.loop(0).submit(blocked_command(client)).take_value();
    peer.wait_for_blocked_command();
    client.request_stop();
    bool cancelled = false;
    try {
        std::move(pending).take_value();
    } catch (const ruvia::redis_error&) {
        cancelled = true;
    }
    pool.loop(0).submit(client.shutdown()).take_value().take_value();
    pool.join();
    EXPECT_TRUE(cancelled);
}

TEST(Ruvia, redis_client_connect_options_own_inputs_and_cover_authentication_and_selection) {
    using namespace std::chrono_literals;
    for (const bool select : {false, true}) {
        for (const bool cancel : {false, true}) {
            redis_peer peer(select ? redis_peer::mode_type::stall_select : redis_peer::mode_type::normal);
            auto config = peer.config();
            config.password_ = select ? "" : "stall-authentication";
            config.database_ = select ? 1 : 0;
            config.connect_timeout_ = 5s;
            config.command_timeout_ = 5s;
            ruvia::event_loop_pool pool({.loop_count_ = 1});
            ruvia::redis_client client(pool.loop(0), config);
            ruvia::stop_source stop;
            ruvia::operation_options options{.timeout_ = cancel ? 5s : 100ms, .stop_token_ = stop.token()};
            auto cold = client.connect(options);
            // Neither later input changes nor time spent cold may alter the operation.
            options = {};
            if (!cancel) {
                std::this_thread::sleep_for(150ms);
            }
            const auto started = std::chrono::steady_clock::now();
            pool.start();
            auto connecting = pool.loop(0).submit(std::move(cold)).take_value();
            peer.wait_for_blocked_command();
            if (cancel) {
                stop.request_stop();
            }
            std::optional<std::error_code> observed;
            try {
                std::move(connecting).take_value();
            } catch (const ruvia::redis_error& error) {
                observed = error.code();
            }
            EXPECT_EQ(observed, cancel ? ruvia::backend_error_code::cancelled : ruvia::backend_error_code::timeout);
            if (!cancel) {
                const auto elapsed = std::chrono::steady_clock::now() - started;
                EXPECT_GE(elapsed, 100ms);
                EXPECT_LT(elapsed, 2s);
            }
            pool.loop(0).submit(client.shutdown()).take_value().take_value();
            pool.request_stop();
            pool.join();
        }
    }
}

TEST(Ruvia, redis_client_connect_options_cannot_relax_configured_startup_limits) {
    using namespace std::chrono_literals;
    for (const bool command_limit : {false, true}) {
        redis_peer peer;
        auto config = peer.config();
        config.password_ = "stall-authentication";
        config.connect_timeout_ = command_limit ? 5s : 100ms;
        config.command_timeout_ = command_limit ? 100ms : 5s;
        ruvia::event_loop_pool pool({.loop_count_ = 1});
        ruvia::redis_client client(pool.loop(0), config);
        pool.start();
        const auto started = std::chrono::steady_clock::now();
        bool timed_out = false;
        try {
            pool.loop(0).submit(client.connect({.timeout_ = 5s})).take_value().take_value();
        } catch (const ruvia::redis_error& error) {
            timed_out = error.code() == ruvia::backend_error_code::timeout;
        }
        EXPECT_TRUE(timed_out);
        EXPECT_LT(std::chrono::steady_clock::now() - started, 2s);
        pool.loop(0).submit(client.shutdown()).take_value().take_value();
        pool.request_stop();
        pool.join();
    }
}

TEST(Ruvia, redis_client_connect_preflight_observes_stopped_tokens_and_expired_deadlines_before_dns) {
    using namespace std::chrono_literals;
    for (const bool cancel : {false, true}) {
        ruvia::event_loop_pool pool({.loop_count_ = 1});
        ruvia::redis_client client(pool.loop(0), {.host_ = "must-not-resolve.invalid", .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1});
        ruvia::stop_source stop;
        stop.request_stop();
        ruvia::operation_options options;
        if (cancel) {
            options.stop_token_ = stop.token();
        } else {
            options.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::now() - 1ms);
        }
        auto cold = client.connect(options);
        pool.start();
        std::optional<std::error_code> observed;
        try {
            pool.loop(0).submit(std::move(cold)).take_value().take_value();
        } catch (const ruvia::redis_error& error) {
            observed = error.code();
        }
        EXPECT_EQ(observed, cancel ? ruvia::backend_error_code::cancelled : ruvia::backend_error_code::timeout);
        pool.loop(0).submit(client.shutdown()).take_value().take_value();
        pool.request_stop();
        pool.join();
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
            ruvia::redis_client client(worker.loop(), make_redis_config(server));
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
            ruvia::redis_client client(worker.loop(), make_redis_config(server));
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
        ruvia::redis_client client(worker.loop(), make_redis_config(server));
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
    ruvia::redis_client client(worker.loop(), make_redis_config(server));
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
        ruvia::redis_client client(worker.loop(), make_redis_config(server));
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
    RUVIA_OPTIONAL_FIELD(note, ruvia::string, RUVIA_NULLABLE));

RUVIA_MODEL(
    surface_redis_dto,
    RUVIA_REQUIRED_FIELD(id, ruvia::uuid),
    RUVIA_REQUIRED_FIELD(handle, ruvia::string),
    RUVIA_REQUIRED_FIELD(tier, account_tier),
    RUVIA_REQUIRED_FIELD(credits, std::int64_t),
    RUVIA_OPTIONAL_FIELD(note, ruvia::string, RUVIA_NULLABLE));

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
