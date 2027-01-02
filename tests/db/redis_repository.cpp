#include "ruvia/redis_repository.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <openssl/evp.h>

#include "db/redis_client_test_support.h"
#include "db/redis_peer.h"
#include "db/redis_repository_support.h"
#include "redis_test_harness.h"
#include "ruvia/data_common.h"
#include "ruvia/model_json.h"
#include "ruvia/redis_client.h"
#include "ruvia/redis_entity.h"
#include "ruvia/task.h"
#include "ruvia/worker_pool.h"
#include "worker_task_fixture.h"

namespace redis_repository_core_tests {
namespace {

using redis_client_test::expect_redis_error;
using redis_client_test::scripted_redis_peer;
using redis_client_test::with_scripted_redis;

RUVIA_MODEL(test_redis_user,
    RUVIA_REDIS_PREFIX("users"),
    RUVIA_REQUIRED_FIELD(id, std::string, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(name, std::string, RUVIA_REDIS_TAG),
    RUVIA_REQUIRED_FIELD(active, bool),
    RUVIA_OPTIONAL_FIELD(role, std::string, RUVIA_NULLABLE, RUVIA_REDIS_TAG),
    RUVIA_OPTIONAL_FIELD(age, std::int32_t, RUVIA_NULLABLE, RUVIA_REDIS_NUMERIC),
    RUVIA_OPTIONAL_FIELD(score, double, RUVIA_NULLABLE, RUVIA_REDIS_NUMERIC));

RUVIA_MODEL(test_redis_text_user,
    RUVIA_REDIS_PREFIX("users"),
    RUVIA_REQUIRED_FIELD(id, std::string, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(name, std::string, RUVIA_REDIS_TEXT));

RUVIA_MODEL(test_redis_indexed_pk_user,
    RUVIA_REDIS_PREFIX("users"),
    RUVIA_REQUIRED_FIELD(id, std::string, RUVIA_PK, RUVIA_REDIS_TAG),
    RUVIA_OPTIONAL_FIELD(age, std::int32_t, RUVIA_NULLABLE, RUVIA_REDIS_NUMERIC));

RUVIA_MODEL(test_redis_unsigned_pk_user,
    RUVIA_REDIS_PREFIX("upk_users"),
    RUVIA_REQUIRED_FIELD(id, std::uint64_t, RUVIA_PK, RUVIA_REDIS_NUMERIC),
    RUVIA_REQUIRED_FIELD(name, std::string));

RUVIA_MODEL(test_redis_unsigned_tag_pk_user,
    RUVIA_REDIS_PREFIX("upk_users"),
    RUVIA_REQUIRED_FIELD(id, std::uint64_t, RUVIA_PK, RUVIA_REDIS_TAG),
    RUVIA_REQUIRED_FIELD(name, std::string));

RUVIA_MODEL(test_redis_signed_pk_user,
    RUVIA_REDIS_PREFIX("spk_users"),
    RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK, RUVIA_REDIS_NUMERIC),
    RUVIA_REQUIRED_FIELD(name, std::string));

RUVIA_MODEL(redis_search_page_row,
    RUVIA_REDIS_PREFIX("search-page"),
    RUVIA_REQUIRED_FIELD(id, std::string, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(name, std::string),
    RUVIA_OPTIONAL_FIELD(role, std::string, RUVIA_NULLABLE, RUVIA_REDIS_TAG, RUVIA_REDIS_SORTABLE),
    RUVIA_REQUIRED_FIELD(Role, std::string, RUVIA_REDIS_TAG),
    RUVIA_REQUIRED_FIELD(score, double, RUVIA_REDIS_NUMERIC, RUVIA_REDIS_SORTABLE));

RUVIA_MODEL(redis_projection_row,
    RUVIA_REDIS_PREFIX("projection"),
    RUVIA_REQUIRED_FIELD(name, std::string),
    RUVIA_REQUIRED_FIELD(id, std::string, RUVIA_PK),
    RUVIA_OPTIONAL_FIELD(score, std::int32_t, RUVIA_NULLABLE));

RUVIA_MODEL(redis_query_user,
    RUVIA_REDIS_PREFIX("query-user"),
    RUVIA_REQUIRED_FIELD(id, std::string, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(email, std::string, RUVIA_REDIS_TAG, RUVIA_REDIS_SORTABLE),
    RUVIA_REQUIRED_FIELD(age, std::int32_t, RUVIA_REDIS_NUMERIC));

RUVIA_MODEL(redis_text_query_user,
    RUVIA_REDIS_PREFIX("query-user"),
    RUVIA_REQUIRED_FIELD(id, std::string, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(email, std::string, RUVIA_REDIS_TEXT),
    RUVIA_REQUIRED_FIELD(age, std::int32_t, RUVIA_REDIS_NUMERIC));

RUVIA_MODEL(redis_email_only_query_user,
    RUVIA_REDIS_PREFIX("query-user"),
    RUVIA_REQUIRED_FIELD(id, std::string, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(email, std::string, RUVIA_REDIS_TAG, RUVIA_REDIS_SORTABLE),
    RUVIA_REQUIRED_FIELD(age, std::int32_t));

RUVIA_MODEL(redis_unindexed_query_user,
    RUVIA_REDIS_PREFIX("query-user"),
    RUVIA_REQUIRED_FIELD(id, std::string, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(email, std::string),
    RUVIA_REQUIRED_FIELD(age, std::int32_t));

RUVIA_MODEL(redis_custom_index_and_field_user,
    RUVIA_REDIS_PREFIX("custom_users"),
    RUVIA_REDIS_INDEX("idx_custom_users"),
    RUVIA_REQUIRED_FIELD(id, std::string, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(full_name, std::string, RUVIA_REDIS_FIELD("name"), RUVIA_REDIS_TAG, RUVIA_REDIS_SORTABLE),
    RUVIA_REQUIRED_FIELD(years, std::int32_t, RUVIA_REDIS_FIELD("age"), RUVIA_REDIS_NUMERIC));

RUVIA_MODEL(redis_signed_pk_entity,
    RUVIA_REDIS_PREFIX("signed-pk"),
    RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK, RUVIA_REDIS_NUMERIC),
    RUVIA_REQUIRED_FIELD(name, std::string));

RUVIA_MODEL(nullable_redis_text,
    RUVIA_REDIS_PREFIX("text_value"),
    RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK),
    RUVIA_OPTIONAL_FIELD(text, std::string, RUVIA_NULLABLE, RUVIA_REDIS_TAG, RUVIA_REDIS_SORTABLE));

RUVIA_MODEL(unindexed_nullable_redis_text,
    RUVIA_REDIS_PREFIX("text_value"),
    RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK),
    RUVIA_OPTIONAL_FIELD(text, std::string, RUVIA_NULLABLE));

RUVIA_MODEL(numeric_redis_entity,
    RUVIA_REDIS_PREFIX("numeric_input"),
    RUVIA_REQUIRED_FIELD(id, std::int32_t, RUVIA_PK),
    RUVIA_OPTIONAL_FIELD(score, float, RUVIA_NULLABLE, RUVIA_REDIS_NUMERIC, RUVIA_REDIS_SORTABLE));

// Invalid declarative models rejected at compile time by redis_entity concept.
RUVIA_MODEL(bad_float_tag_entity,
    RUVIA_REDIS_PREFIX("bad"),
    RUVIA_REQUIRED_FIELD(id, std::string, RUVIA_PK),
    RUVIA_OPTIONAL_FIELD(score, float, RUVIA_NULLABLE, RUVIA_REDIS_TAG));

RUVIA_MODEL(bad_sortable_unindexed_entity,
    RUVIA_REDIS_PREFIX("bad"),
    RUVIA_REQUIRED_FIELD(id, std::string, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(name, std::string, RUVIA_REDIS_SORTABLE));

RUVIA_MODEL(bad_duplicate_redis_field_entity,
    RUVIA_REDIS_PREFIX("bad"),
    RUVIA_REQUIRED_FIELD(id, std::string, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(a, std::string, RUVIA_REDIS_FIELD("same")),
    RUVIA_REQUIRED_FIELD(b, std::string, RUVIA_REDIS_FIELD("same")));

RUVIA_MODEL(bad_reserved_redis_field_entity,
    RUVIA_REDIS_PREFIX("bad"),
    RUVIA_REQUIRED_FIELD(id, std::string, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(a, std::string, RUVIA_REDIS_FIELD("__ruvia_shadow")));

template <ruvia::fixed_string prefix>
RUVIA_TEMPLATE_MODEL(namespaced_hash, namespaced_hash<prefix>, ruvia::redis_prefix_option<prefix>, RUVIA_REQUIRED_FIELD(id, std::string, RUVIA_PK, RUVIA_REDIS_TAG));

[[nodiscard]] test_redis_user make_user(std::string_view id = "u-1") {
    test_redis_user u;
    u.set<"id">(id).set<"name">("Alice").set<"active">(true).set<"role">("admin").set<"age">(32).set<"score">(4.5);
    return u;
}

[[nodiscard]] std::vector<std::string> args_of(const ruvia::redis_compiled_command& cmd) {
    const auto s = cmd.arguments();
    return {s.begin(), s.end()};
}

[[nodiscard]] std::string sha1_hex(std::string_view text) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    std::size_t size = 0;
    if (EVP_Q_digest(nullptr, "SHA1", nullptr, text.data(), text.size(), digest.data(), &size) != 1) {
        throw std::runtime_error("test SHA1 digest failed");
    }
    std::string hex;
    hex.reserve(size * 2);
    for (std::size_t i = 0; i < size; ++i) {
        hex.push_back("0123456789abcdef"[digest[i] >> 4]);
        hex.push_back("0123456789abcdef"[digest[i] & 0x0F]);
    }
    return hex;
}

template <typename t>
concept can_move_args = requires(t cmd) { std::move(cmd).arguments(); };
static_assert(!can_move_args<ruvia::redis_compiled_command>);
static_assert(!std::is_constructible_v<ruvia::redis_order_term, std::string_view, ruvia::order_direction>);
static_assert(ruvia::redis_key_prefix<redis_query_user>() == "query-user" && ruvia::redis_key_prefix<test_redis_user>() == "users");
static_assert(ruvia::redis_index_name<redis_query_user>() == "query-user:idx" && ruvia::redis_index_name<redis_custom_index_and_field_user>() == "idx_custom_users");
static_assert(ruvia::redis_entity<test_redis_user> && ruvia::redis_entity<test_redis_unsigned_pk_user> && ruvia::redis_entity<test_redis_signed_pk_user> && ruvia::redis_entity<redis_custom_index_and_field_user> && !ruvia::redis_entity<int>);
static_assert(!ruvia::redis_entity<bad_float_tag_entity> && !ruvia::redis_entity<bad_sortable_unindexed_entity> && !ruvia::redis_entity<bad_duplicate_redis_field_entity> && !ruvia::redis_entity<bad_reserved_redis_field_entity>);
static_assert(std::is_copy_constructible_v<ruvia::redis_repository<test_redis_user>> && std::is_nothrow_move_constructible_v<ruvia::redis_repository<test_redis_user>>);

template <typename r, typename id, typename e>
concept can_upd = requires(const r& repo, const id& i, const e& ch) { repo.update_by_id(i, ch); };
template <typename r, typename id>
concept can_del = requires(const r& repo, const id& i) { repo.delete_by_id(i); };
template <typename r, typename id>
concept can_exp = requires(const r& repo, const id& i, std::chrono::seconds t) { repo.expire_by_id(i, t); };
template <typename r, typename id>
concept can_ttl = requires(const r& repo, const id& i) { repo.ttl_by_id(i); };

using text_r = ruvia::redis_repository<test_redis_user>;
using u_r = ruvia::redis_repository<test_redis_unsigned_pk_user>;
using s_r = ruvia::redis_repository<test_redis_signed_pk_user>;
static_assert(can_upd<text_r, const char*, test_redis_user> && can_upd<text_r, std::string_view, test_redis_user> && can_del<text_r, std::string> && can_exp<text_r, std::string_view> && can_ttl<text_r, std::string_view>);
static_assert(!can_upd<text_r, int, test_redis_user> && !can_upd<text_r, bool, test_redis_user> && !can_upd<text_r, double, test_redis_user> && !can_upd<text_r, std::nullptr_t, test_redis_user> && !can_del<text_r, int> && !can_exp<text_r, std::nullptr_t> && !can_ttl<text_r, double>);
static_assert(can_upd<u_r, std::uint64_t, test_redis_unsigned_pk_user> && can_del<u_r, int> && can_exp<s_r, std::int64_t> && can_ttl<s_r, int>);
static_assert(!can_upd<u_r, bool, test_redis_unsigned_pk_user> && !can_upd<u_r, double, test_redis_unsigned_pk_user> && !can_upd<u_r, std::string_view, test_redis_unsigned_pk_user> && !can_del<u_r, const char*> && !can_exp<u_r, std::nullptr_t> && !can_ttl<u_r, std::string_view>);
static_assert(!can_upd<s_r, bool, test_redis_signed_pk_user> && !can_del<s_r, std::string_view> && !can_exp<s_r, double> && !can_ttl<s_r, const char*>);

enum class account_tier : std::uint8_t { free,
    pro,
    enterprise };

RUVIA_ENUM(account_tier, RUVIA_ENUM_VALUE(account_tier::free, "free"), RUVIA_ENUM_VALUE(account_tier::pro, "pro"), RUVIA_ENUM_VALUE(account_tier::enterprise, "enterprise"));
RUVIA_MODEL(surface_redis_account,
    RUVIA_REDIS_PREFIX("acct"),
    RUVIA_REQUIRED_FIELD(id, ruvia::uuid, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(handle, std::string, RUVIA_REDIS_TAG),
    RUVIA_REQUIRED_FIELD(tier, account_tier),
    RUVIA_REQUIRED_FIELD(credits, std::int64_t, RUVIA_REDIS_NUMERIC),
    RUVIA_OPTIONAL_FIELD(note, std::string, RUVIA_NULLABLE));
RUVIA_MODEL(surface_redis_patch_dto, RUVIA_OPTIONAL_FIELD(credits, std::int64_t), RUVIA_OPTIONAL_FIELD(note, std::string, RUVIA_NULLABLE));
RUVIA_MODEL(surface_redis_dto, RUVIA_REQUIRED_FIELD(id, ruvia::uuid), RUVIA_REQUIRED_FIELD(handle, std::string), RUVIA_REQUIRED_FIELD(tier, account_tier), RUVIA_REQUIRED_FIELD(credits, std::int64_t), RUVIA_OPTIONAL_FIELD(note, std::string, RUVIA_NULLABLE));

}  // namespace

TEST(Ruvia, redis_connect_and_script_caching_contracts) {
    using namespace std::chrono_literals;
    for (const bool auth : {false, true}) {
        scripted_redis_peer peer({":1\r\n"});
        auto cfg = ruvia::test::redis_peer_config(peer.port());
        auth ? (void)(cfg.password_ = "test") : (void)(cfg.database_ = 1);
        ruvia::worker_pool pool({.worker_count_ = 1});
        ruvia::redis_client client(pool.worker(0), cfg);
        pool.start();
        pool.worker(0).submit([](ruvia::redis_client& c) -> ruvia::task<void> {
            co_await expect_redis_error(c.connect(), ruvia::backend_error_code::protocol_error);
            co_await c.shutdown();
        }(client))
            .take_value()
            .take_value();
        pool.join();
        peer.join();
    }

    const std::string key(160, 'k'), arg("a\0b", 3);
    for (const auto& [cached, pad] : {std::pair{true, 32U * 1024U}, std::pair{false, 32U * 1024U}, std::pair{false, 0U}}) {
        std::string src = (pad ? ("--" + std::string(pad, 's') + "\n") : "") + "return {KEYS[1], ARGV[1]}";
        const auto cmds = with_scripted_redis(cached ? std::vector<std::string>{":7\r\n"} : std::vector<std::string>{"-NOSCRIPT No matching script.\r\n", ":7\r\n"}, [&](ruvia::redis_client& c) -> ruvia::task<void> {
            auto op = [&] {
                std::string body(src), k(key), a(arg);
                const ruvia::redis_script script(body);
                body.assign("mutated");
                const std::array<std::string_view, 1> keys{k};
                const std::array<std::string_view, 6> args{a, "", "c\r\nd", "3", "4", "5"};
                return c.executor().eval_script(script, keys, args);
            }();
            EXPECT_EQ((co_await std::move(op)).integer(), 7);
        });
        ASSERT_EQ(cmds.size(), cached ? 1U : 2U);
        EXPECT_EQ(cmds[0], (std::vector<std::string>{"EVALSHA", sha1_hex(src), "1", key, arg, "", "c\r\nd", "3", "4", "5"}));
        if (!cached) {
            EXPECT_EQ(cmds[1], (std::vector<std::string>{"EVAL", src, "1", key, arg, "", "c\r\nd", "3", "4", "5"}));
        }
    }

    EXPECT_EQ(with_scripted_redis({"-NOSCRIPTING application error\r\n"}, [](ruvia::redis_client& c) -> ruvia::task<void> {
        const auto r = co_await c.executor().eval_script(ruvia::redis_script("return 1"));
        EXPECT_TRUE(r.is_error() && r.error() == "NOSCRIPTING application error");
    }).size(),
        1U);

    const std::string noscript = "-NOSCRIPT No matching script. Please use EVAL.\r\n";
    for (const bool cached : {true, false}) {
        const auto cmds = with_scripted_redis(cached ? std::vector<std::string>{":1\r\n", ":1\r\n"} : std::vector<std::string>{noscript, ":1\r\n", noscript, ":1\r\n"}, [](ruvia::redis_client& c) -> ruvia::task<void> {
            const auto repo = c.executor().repository<test_redis_user>();
            const auto copy = repo;
            const auto u = make_user();
            EXPECT_EQ((co_await repo.insert(u)).affected_entities(), 1U);
            EXPECT_EQ((co_await copy.remove(u)).affected_entities(), 1U);
        });
        const std::size_t stride = cached ? 1 : 2;
        ASSERT_EQ(cmds.size(), 2 * stride);
        for (std::size_t op = 0; op < 2; ++op) {
            const auto& sha = cmds[op * stride];
            EXPECT_TRUE(sha.size() >= 4U && sha[0] == "EVALSHA" && sha[1].size() == 40U && sha[2] == "1" && sha[3].ends_with(":u-1"));
            if (!cached) {
                const auto& ev = cmds[op * stride + 1];
                EXPECT_TRUE(ev.size() == sha.size() && ev[0] == "EVAL" && sha1_hex(ev[1]) == sha[1] && std::equal(ev.begin() + 2, ev.end(), sha.begin() + 2, sha.end()));
            }
        }
        EXPECT_NE(cmds[0][1], cmds[stride][1]);
    }

    for (const bool remove : {false, true}) {
        decltype(auto) io = ruvia::test::new_test_io_context();
        ruvia::worker_attachment worker(io);
        scripted_redis_peer peer({noscript, ":1\r\n"}, 650ms);
        auto cfg = ruvia::test::redis_peer_config(peer.port());
        cfg.command_timeout_ = std::nullopt;
        ruvia::redis_client client(worker.worker(), cfg);
        ruvia::test::drive_backend_client(worker, client, [remove](ruvia::redis_client& c) -> ruvia::task<void> {
            const auto repo = c.executor().with_options({.timeout_ = 1s}).repository<test_redis_user>();
            const auto u = make_user();
            co_await expect_redis_error(remove ? repo.remove(u) : repo.insert(u), ruvia::backend_error_code::timeout);
        });
        peer.stop();
        EXPECT_TRUE(peer.commands().size() == 2U && peer.commands()[0][0] == "EVALSHA" && peer.commands()[1][0] == "EVAL");
    }
}

TEST(Ruvia, redis_repository_insert_paging_expired_docs_and_wildcards) {
    const std::string id(160, 'i'), name(160, 'n');
    const auto ins = with_scripted_redis({":1\r\n"}, [&](ruvia::redis_client& c) -> ruvia::task<void> {
        const auto repo = c.executor().repository<test_redis_user>();
        std::optional<test_redis_user> in;
        in.emplace();
        in->set<"id">(id).set<"name">(name).set<"active">(true).set<"role">("admin");
        auto pending = repo.insert(*in);
        in.reset();
        EXPECT_EQ((co_await std::move(pending)).affected_entities(), 1U);
    });
    EXPECT_TRUE(ins.size() == 1U && std::ranges::find(ins[0], id) != ins[0].end() && std::ranges::find(ins[0], name) != ins[0].end());

    for (const bool paged : {false, true}) {
        const auto cmds = with_scripted_redis({"*1\r\n:150\r\n"}, [paged](ruvia::redis_client& c) -> ruvia::task<void> {
            ruvia::redis_find_options opts;
            if (paged) {
                opts.limit_ = ruvia::redis_find_default_limit;
            }
            EXPECT_TRUE((co_await c.executor().repository<test_redis_user>().find(opts)).empty());
        });
        EXPECT_TRUE(cmds.size() == 1U && cmds[0].size() >= 6U && cmds[0][0] == "FT.SEARCH" && cmds[0][3] == "LIMIT" && cmds[0][4] == "0" && cmds[0][5] == "100");
    }

    const std::string exp = "*3\r\n:1\r\n$7\r\nusers:1\r\n$-1\r\n";
    (void)with_scripted_redis({exp, exp, exp}, [](ruvia::redis_client& c) -> ruvia::task<void> {
        const auto repo = c.executor().repository<test_redis_user>();
        const auto [rows, cnt] = co_await repo.find_and_count();
        EXPECT_TRUE((co_await repo.find()).empty());
        EXPECT_FALSE((co_await repo.find_first({})).has_value());
        EXPECT_TRUE(rows.empty() && cnt == 1U);
    });

    const auto wc = with_scripted_redis({"*1\r\n:0\r\n", "*1\r\n:0\r\n", "*1\r\n:0\r\n"}, [&](ruvia::redis_client& c) -> ruvia::task<void> {
        const auto repo = c.executor().repository<test_redis_text_user>();
        EXPECT_TRUE((co_await repo.find({.where_ = ruvia::redis_column<test_redis_text_user, "name">().starts_with("foo bar")})).empty());
        EXPECT_TRUE((co_await repo.find({.where_ = ruvia::redis_column<test_redis_text_user, "name">().starts_with(" foo ")})).empty());
        EXPECT_TRUE((co_await repo.find({.where_ = ruvia::redis_column<test_redis_text_user, "name">().contains("a?b c")})).empty());
        EXPECT_THROW((void)repo.find({.where_ = ruvia::redis_column<test_redis_text_user, "name">().starts_with("   ")}), std::invalid_argument);
    });
    EXPECT_TRUE(wc.size() == 3U && wc[0][2] == "@name:(foo* bar*)" && wc[1][2] == "@name:foo*" && wc[2][2] == "@name:(*a\\?b* *c*)");

    (void)with_scripted_redis({"*4\r\n$2\r\nid\r\n$3\r\nu-1\r\n$4\r\nname\r\n:42\r\n", "*2\r\n$3\r\nu-1\r\n:42\r\n", "*2\r\n$0\r\n\r\n$5\r\nAlice\r\n"}, [](ruvia::redis_client& c) -> ruvia::task<void> {
        const auto repo = c.executor().repository<test_redis_user>();
        co_await expect_redis_error(repo.find_by_id("u-1"), ruvia::backend_error_code::protocol_error);
        co_await expect_redis_error(repo.find_by_id("u-1", {"id", "name"}), ruvia::backend_error_code::protocol_error);
        co_await expect_redis_error(repo.find_by_id("u-1", {"id", "name"}), ruvia::backend_error_code::protocol_error);
    });

    // Updating an entity with no dirty non-PK fields still checks key existence on Redis:
    // returns 0 when missing and 1 when present.
    const auto upd_cmds = with_scripted_redis({":0\r\n", ":2\r\n"}, [](ruvia::redis_client& c) -> ruvia::task<void> {
        const auto repo = c.executor().repository<test_redis_user>();
        test_redis_user pk_only, unset_dirty;
        pk_only.set<"id">("u-missing");
        unset_dirty.set<"id">("u-existing");
        unset_dirty.clear_dirty();
        unset_dirty.mark_dirty<"name">();
        EXPECT_EQ((co_await repo.update(pk_only)).affected_entities(), 0U);
        EXPECT_EQ((co_await repo.update(unset_dirty)).affected_entities(), 1U);
        co_await c.shutdown();
        EXPECT_THROW((void)repo.update(pk_only), std::logic_error);
    });
    ASSERT_EQ(upd_cmds.size(), 2U);
    EXPECT_EQ(upd_cmds[0][0], "EVALSHA");
    EXPECT_EQ(upd_cmds[1][0], "EVALSHA");
}

TEST(Ruvia, redis_repository_index_requires_simple_ok) {
    (void)with_scripted_redis({"$2\r\nOK\r\n", "$2\r\nOK\r\n", "-ERR no such index\r\n"}, [](ruvia::redis_client& client) -> ruvia::task<void> {
        const auto repo = client.executor().repository<test_redis_user>();
        co_await expect_redis_error(repo.create_index(), ruvia::backend_error_code::protocol_error);
        co_await expect_redis_error(repo.drop_index(), ruvia::backend_error_code::protocol_error);
        co_await expect_redis_error(repo.drop_index(), ruvia::backend_error_code::command_failed);
    });
}

TEST(Ruvia, redis_repository_resp3_rejects_ambiguous_counts_and_documents) {
    const std::string expired = "%2\r\n+id\r\n+users:1\r\n+extra_attributes\r\n_\r\n";
    std::vector<std::string> replies{
        "%1\r\n+proto\r\n:3\r\n",
        "%2\r\n+total_results\r\n:0\r\n+total_results\r\n:1\r\n",
        "%2\r\n+total_results\r\n:0\r\n+results\r\n*1\r\n" + expired,
        "%2\r\n+total_results\r\n:1\r\n+results\r\n*1\r\n%3\r\n+id\r\n+users:1\r\n+id\r\n+users:2\r\n+extra_attributes\r\n_\r\n",
        "%2\r\n+total_results\r\n:1\r\n+results\r\n*1\r\n" + expired,
    };
    (void)with_scripted_redis(std::move(replies), [](ruvia::redis_client& c) -> ruvia::task<void> {
        const auto repo = c.executor().repository<test_redis_user>();
        co_await expect_redis_error(repo.count(), ruvia::backend_error_code::protocol_error);
        co_await expect_redis_error(repo.find(), ruvia::backend_error_code::protocol_error);
        co_await expect_redis_error(repo.find(), ruvia::backend_error_code::protocol_error);
        const auto [rows, count] = co_await repo.find_and_count();
        EXPECT_TRUE(rows.empty());
        EXPECT_EQ(count, 1U);
    }, ruvia::redis_protocol_version::resp3);
}

TEST(Ruvia, redis_repository_cancellation_contracts) {
    {
        decltype(auto) io = ruvia::test::new_test_io_context();
        ruvia::worker_attachment worker(io);
        ruvia::test::with_connected_redis_client(worker, {}, [](ruvia::redis_client& client) -> ruvia::task<void> {
            ruvia::stop_source cancel;
            cancel.request_stop();
            const auto repo = client.executor().with_options({.stop_token_ = cancel.token()}).repository<test_redis_user>();
            const std::string id(2048, 'i');
            for (int i = 0; i < 16; ++i) {
                co_await expect_redis_error(repo.exists({.where_ = ruvia::redis_column<test_redis_user, "name">() == id}), ruvia::backend_error_code::cancelled);
            }
            std::optional<test_redis_user> in;
            in.emplace();
            in->set<"id">(std::string(160, 'i')).set<"name">(std::string(160, 'n')).set<"active">(true);
            auto pending = repo.insert(*in);
            in.reset();
            co_await expect_redis_error(std::move(pending), ruvia::backend_error_code::cancelled);
        });
    }
    scripted_redis_peer peer({":1\r\n"});
    peer.hold_next_reply();
    auto cfg = ruvia::test::redis_peer_config(peer.port());
    cfg.command_timeout_ = std::nullopt;
    ruvia::worker_pool pool({.worker_count_ = 1});
    ruvia::redis_client client(pool.worker(0), cfg);
    ruvia::stop_source cancel;
    pool.start();
    auto op = pool.worker(0).submit([](ruvia::redis_client& c, ruvia::stop_token tok) -> ruvia::task<void> {
        co_await c.connect();
        co_await expect_redis_error(c.executor().with_options({.stop_token_ = std::move(tok)}).repository<test_redis_user>().delete_by_id("u-1"), ruvia::backend_error_code::cancelled);
        co_await c.shutdown();
    }(client, cancel.token()))
                  .take_value();
    peer.wait_for_received(1);
    cancel.request_stop();
    std::move(op).take_value();
    peer.stop();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_repository_pre_io_input_validation) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::worker_attachment worker(io);
    ruvia::test::with_connected_redis_client(worker, {}, [](ruvia::redis_client& client) -> ruvia::task<void> {
        const auto repo = client.executor().repository<test_redis_user>();
        test_redis_user missing_id;
        missing_id.set<"name">("Alice").set<"active">(true);
        EXPECT_THROW((void)repo.insert(missing_id), std::invalid_argument);
        EXPECT_THROW((void)repo.insert(make_user(), {.ttl_ = std::chrono::milliseconds(0)}), std::invalid_argument);
        EXPECT_THROW((void)repo.insert(make_user(), {.ttl_ = std::chrono::milliseconds(10), .persist_ = true}), std::invalid_argument);
        EXPECT_THROW((void)repo.find_first({.where_ = ruvia::redis_column<test_redis_user, "id">() == ""}), std::invalid_argument);
        EXPECT_THROW((void)repo.find_by_id("u-1", {"name", "name"}), std::invalid_argument);
        EXPECT_THROW((void)repo.exists({.order_ = ruvia::redis_column<test_redis_user, "role">().asc()}), std::invalid_argument);
        EXPECT_THROW((void)repo.page(0, 10), std::invalid_argument);
        EXPECT_THROW((void)repo.page(1, 0), std::invalid_argument);
        EXPECT_THROW((void)repo.page((std::numeric_limits<std::uint64_t>::max)(), 2), std::invalid_argument);
        for (const auto bad : {(std::numeric_limits<std::int64_t>::min)(), (std::numeric_limits<std::int64_t>::min)() + 5, std::int64_t{-1}}) {
            EXPECT_THROW((void)repo.find_first({.limit_ = bad}), std::invalid_argument);
            EXPECT_THROW((void)repo.count({.offset_ = bad}), std::invalid_argument);
        }
        for (const auto bad : {static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)()) + 1, (std::numeric_limits<std::uint64_t>::max)()}) {
            EXPECT_THROW((void)repo.find_first({.limit_ = bad}), std::invalid_argument);
            EXPECT_THROW((void)repo.count({.offset_ = bad}), std::invalid_argument);
        }
        for (const double nf : {std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()}) {
            auto u = make_user();
            u.set<"score">(nf);
            EXPECT_THROW((void)repo.insert(u), std::invalid_argument);
            EXPECT_THROW((void)repo.update(u), std::invalid_argument);
        }
        const auto idx_repo = client.executor().repository<test_redis_indexed_pk_user>();
        EXPECT_THROW((void)idx_repo.find({.where_ = ruvia::redis_column<test_redis_indexed_pk_user, "age">() == true}), std::invalid_argument);
        EXPECT_THROW((void)idx_repo.find({.where_ = ruvia::redis_column<test_redis_indexed_pk_user, "age">().in({true, false})}), std::invalid_argument);
        EXPECT_THROW((void)idx_repo.find({.where_ = ruvia::redis_column<test_redis_indexed_pk_user, "id">() == ""}), std::invalid_argument);
        EXPECT_THROW((void)idx_repo.find({.where_ = ruvia::redis_column<test_redis_indexed_pk_user, "id">().in({"u-1", ""})}), std::invalid_argument);

        const auto u_repo = client.executor().repository<test_redis_unsigned_pk_user>();
        test_redis_unsigned_pk_user uc;
        uc.set<"name">("Alice");
        EXPECT_THROW((void)u_repo.find_first({.where_ = ruvia::redis_column<test_redis_unsigned_pk_user, "id">() == -1}), std::invalid_argument);
        EXPECT_THROW((void)u_repo.find_first({.where_ = ruvia::redis_column<test_redis_unsigned_pk_user, "id">() == -1.0}), std::invalid_argument);
        EXPECT_THROW((void)u_repo.update_by_id(-1, uc), std::invalid_argument);

        const auto s_repo = client.executor().repository<test_redis_signed_pk_user>();
        test_redis_signed_pk_user sc;
        sc.set<"name">("Bob");
        EXPECT_THROW((void)s_repo.find_first({.where_ = ruvia::redis_column<test_redis_signed_pk_user, "id">() == (std::numeric_limits<std::uint64_t>::max)()}), std::invalid_argument);
        EXPECT_THROW((void)s_repo.update_by_id((std::numeric_limits<std::uint64_t>::max)(), sc), std::invalid_argument);
        co_return;
    });
}

TEST(Ruvia, redis_declarative_search_and_predicate_compilation) {
    const auto prefix_of = []<ruvia::fixed_string p>() {
        return args_of(ruvia::compile_redis_create_index<namespaced_hash<p>>())[6];
    };
    const std::array prefixes{prefix_of.operator()<"ns">(), prefix_of.operator()<"ns:">(), prefix_of.operator()<"ns:child">(), prefix_of.operator()<"ns%3Achild">()};
    for (std::size_t i = 0; i < prefixes.size(); ++i) {
        for (std::size_t j = 0; j < prefixes.size(); ++j) {
            if (i != j) {
                EXPECT_FALSE(prefixes[i].starts_with(prefixes[j]));
            }
        }
    }

    const auto single = ruvia::redis_column<redis_signed_pk_entity, "id">() == std::int64_t{1};
    EXPECT_EQ(args_of(ruvia::compile_redis_find<redis_signed_pk_entity>({.where_ = single}))[2], "@id:[1 1]");
    for (const bool use_or : {false, true}) {
        auto pred = single;
        use_or ? (void)pred.or_where(pred) : (void)pred.and_where(pred);
        EXPECT_EQ(args_of(ruvia::compile_redis_find<redis_signed_pk_entity>({.where_ = pred}))[2], use_or ? "(@id:[1 1]|@id:[1 1])" : "(@id:[1 1] @id:[1 1])");
    }

    constexpr auto text_age = ruvia::redis_column<redis_text_query_user, "age">();
    constexpr auto text_email = ruvia::redis_column<redis_text_query_user, "email">();
    auto group = text_age.between(18, 65) || !(text_email.matches(" \talpha \n") && text_age.in({21, 42}));
    const auto copy = group;
    group.and_where(group);
    EXPECT_EQ(args_of(ruvia::compile_redis_find<redis_text_query_user>({.where_ = (text_age == 7) && copy}))[2], "(@age:[7 7] (@age:[18 65]|-((@email:(alpha) (@age:[21 21]|@age:[42 42])))))");
    const auto orig = args_of(ruvia::compile_redis_find<redis_text_query_user>({.where_ = copy}))[2];
    EXPECT_EQ(args_of(ruvia::compile_redis_find<redis_text_query_user>({.where_ = group}))[2], "(" + orig + " " + orig + ")");

    constexpr auto age = ruvia::redis_column<redis_query_user, "age">();
    constexpr auto email = ruvia::redis_column<redis_query_user, "email">();
    EXPECT_EQ(args_of(ruvia::compile_redis_find<redis_query_user>({.where_ = !(email == "alice@example.com")}))[2], "-(@__ruvia_tag_email:{x616c696365406578616d706c652e636f6d})");
    EXPECT_THROW((void)!ruvia::redis_predicate{}, std::invalid_argument);
    EXPECT_EQ(args_of(ruvia::compile_redis_find<redis_query_user>({.where_ = email == ""}))[2], "@__ruvia_tag_email:{x}");
    EXPECT_EQ(args_of(ruvia::compile_redis_find<redis_query_user>({.where_ = email.is_null()}))[2], "ismissing(@__ruvia_tag_email)");

    const auto owned_args = args_of([&] {
        std::string bin("a|{ }\0", 6);
        const ruvia::redis_find_options opts{.where_ = (email == bin) && age.between(18, 65) && age.in({21, 42}), .order_ = email.desc(), .offset_ = 2, .limit_ = 3};
        bin.assign("changed");
        return ruvia::compile_redis_find<redis_query_user>(opts);
    }());
    EXPECT_TRUE(owned_args.size() == 11U && owned_args[1] == "query-user:idx" && owned_args[2] == "((@__ruvia_tag_email:{x617c7b207d00} @age:[18 65]) (@age:[21 21]|@age:[42 42]))" && owned_args[4] == "2" && owned_args[5] == "3" && owned_args[7] == "__ruvia_sort_email" && owned_args[8] == "DESC");

    EXPECT_EQ(args_of(ruvia::compile_redis_find<test_redis_unsigned_tag_pk_user>({.where_ = ruvia::redis_column<test_redis_unsigned_tag_pk_user, "id">() == std::uint64_t{18446744073709551615ULL}}))[2], "@__ruvia_tag_id:{x3138343436373434303733373039353531363135}");
    EXPECT_THROW((void)ruvia::compile_redis_find<redis_query_user>({.where_ = ruvia::redis_column<redis_query_user, "id">() == "id"}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::compile_redis_find<redis_query_user>({.where_ = ruvia::redis_column<redis_signed_pk_entity, "id">() == 1}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::compile_redis_find<redis_query_user>({.where_ = age == true}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::compile_redis_find<redis_query_user>({.where_ = age == std::uint64_t{9007199254740992}}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::compile_redis_find<redis_query_user>({.order_ = age.asc()}, ruvia::redis_search_mode::count), std::invalid_argument);
    EXPECT_THROW((void)ruvia::compile_redis_find<redis_query_user>({.order_ = age.asc()}), std::invalid_argument);
    constexpr std::array<ruvia::borrowed_text, 2> dup{"email", "email"};
    EXPECT_THROW((void)ruvia::compile_redis_find<redis_query_user>({.select_ = dup}, ruvia::redis_search_mode::count), std::invalid_argument);
    EXPECT_THROW((void)ruvia::compile_redis_create_index<redis_unindexed_query_user>(), std::invalid_argument);

    for (const auto mode : {ruvia::redis_search_mode::rows, ruvia::redis_search_mode::first, ruvia::redis_search_mode::count}) {
        const auto p = args_of(ruvia::compile_redis_find<redis_query_user>({.order_ = email.asc(), .offset_ = 9, .limit_ = 0}, mode));
        EXPECT_TRUE(p.size() >= 6U && p[3] == "LIMIT" && p[4] == "0" && p[5] == "0");
    }
    const auto cnt = args_of(ruvia::compile_redis_find<redis_query_user>({.offset_ = 9, .limit_ = 4}, ruvia::redis_search_mode::count));
    EXPECT_TRUE(cnt[4] == "0" && cnt[5] == "0");

    EXPECT_EQ(args_of(ruvia::compile_redis_create_index<redis_email_only_query_user>()), (std::vector<std::string>{"FT.CREATE", "query-user:idx", "ON", "HASH", "PREFIX", "1", "query-user:", "SCHEMA", "__ruvia_tag_email", "TAG", "CASESENSITIVE", "INDEXMISSING", "email", "AS", "__ruvia_sort_email", "TAG", "SORTABLE", "NOINDEX"}));
    EXPECT_EQ(args_of(ruvia::compile_redis_drop_index<redis_email_only_query_user>()), (std::vector<std::string>{"FT.DROPINDEX", "query-user:idx"}));

    // Declarative RUVIA_REDIS_INDEX + RUVIA_REDIS_FIELD mapping.
    EXPECT_EQ(args_of(ruvia::compile_redis_create_index<redis_custom_index_and_field_user>()), (std::vector<std::string>{"FT.CREATE", "idx_custom_users", "ON", "HASH", "PREFIX", "1", "custom_users:", "SCHEMA", "__ruvia_tag_name", "TAG", "CASESENSITIVE", "INDEXMISSING", "name", "AS", "__ruvia_sort_name", "TAG", "SORTABLE", "NOINDEX", "age", "NUMERIC"}));
    EXPECT_EQ(args_of(ruvia::compile_redis_drop_index<redis_custom_index_and_field_user>()), (std::vector<std::string>{"FT.DROPINDEX", "idx_custom_users"}));
    EXPECT_EQ(args_of(ruvia::compile_redis_drop_index<redis_custom_index_and_field_user>("idx_override")), (std::vector<std::string>{"FT.DROPINDEX", "idx_override"}));
    const auto custom_find = args_of(ruvia::compile_redis_find<redis_custom_index_and_field_user>({
        .where_ = (ruvia::redis_column<redis_custom_index_and_field_user, "full_name">() == "Ada") && (ruvia::redis_column<redis_custom_index_and_field_user, "years">() >= 18),
        .order_ = ruvia::redis_column<redis_custom_index_and_field_user, "full_name">().asc(),
    }));
    ASSERT_GE(custom_find.size(), 9U);
    EXPECT_EQ(custom_find[1], "idx_custom_users");
    EXPECT_EQ(custom_find[2], "(@__ruvia_tag_name:{x416461} @age:[18 +inf])");
    EXPECT_EQ(custom_find[7], "__ruvia_sort_name");
}

TEST(Ruvia, redis_entity_state_overflow_error_and_interop) {
    numeric_redis_entity num;
    num.set<"id">(7);
    EXPECT_THROW(num.set<"id">(static_cast<std::int64_t>((std::numeric_limits<std::int32_t>::max)()) + 1), std::out_of_range);
    EXPECT_EQ(num.get<"id">(), 7);
    constexpr auto oversized = (std::numeric_limits<double>::max)();
    for (int st = 0; st < 3; ++st) {
        if (st == 1) {
            num.set_null<"score">();
        } else if (st == 2) {
            num.set<"score">(1.5);
        }
        EXPECT_THROW(num.set<"score">(oversized), std::out_of_range);
        EXPECT_TRUE(num.is_present<"score">() == (st != 0) && num.is_null<"score">() == (st == 1) && (st != 2 || (num.has_value<"score">() && num.get<"score">() == 1.5F)));
    }
    num.set<"id">(static_cast<std::int64_t>((std::numeric_limits<std::int32_t>::min)()));
    EXPECT_EQ(num.get<"id">(), (std::numeric_limits<std::int32_t>::min)());

    test_redis_user u;
    EXPECT_FALSE(u.is_present<"id">());
    EXPECT_FALSE(u.is_null<"id">());
    EXPECT_THROW((void)u.get<"id">(), std::logic_error);
    u.set<"id">(std::string(120, 'i')).set<"name">(std::string(120, 'n')).set<"active">(true).set<"age">(32);
    u.set_null<"age">();
    EXPECT_TRUE(u.is_present<"age">());
    EXPECT_TRUE(u.is_null<"age">());
    EXPECT_FALSE(u.has_value<"age">());
    EXPECT_EQ(u.try_get<"age">(), nullptr);
    EXPECT_THROW((void)u.get<"age">(), std::logic_error);
    u.reset<"age">();
    EXPECT_TRUE(!u.is_present<"age">() && !u.is_null<"age">() && !u.has_value<"age">());
    test_redis_user moved(std::move(u));
    u.set<"id">("reused").set<"name">("other");
    EXPECT_TRUE(moved.get<"id">().size() == 120U && moved.get<"name">().size() == 120U && moved.get<"active">());

    const ruvia::redis_error timeout(ruvia::backend_error_code::timeout, "redis timed out"), cancelled(ruvia::backend_error_code::cancelled, "redis cancelled"), cmd(ruvia::backend_error_code::command_failed, "WRONGTYPE");
    EXPECT_TRUE(timeout.code() == std::errc::timed_out && cancelled.code() == std::errc::operation_canceled && cmd.code() != std::errc::io_error && std::string_view(timeout.what()).find("redis timed out") != std::string_view::npos);
    EXPECT_EQ(timeout.kind(), ruvia::redis_error_kind::timeout);
    EXPECT_EQ(cmd.kind(), ruvia::redis_error_kind::wrong_type);
    EXPECT_EQ(cmd.server_prefix(), "WRONGTYPE");
    for (const auto* e : {&timeout, &cancelled, &cmd}) {
        try {
            throw *e;
        } catch (const std::system_error& caught) {
            EXPECT_EQ(caught.code(), e->code());
        }
    }

    surface_redis_account acct;
    const ruvia::uuid uid("018f3b5c-7d8e-7000-8000-010203040506");
    acct.set<"id">(uid).set<"handle">("alice").set<"tier">(account_tier::pro).set<"credits">(100).set<"note">("vip");
    auto cloned = acct.clone();
    auto patch = ruvia::parse_json<surface_redis_patch_dto>(R"({"credits":250,"note":null})");
    ASSERT_TRUE(patch);
    ruvia::apply_patch(cloned, std::move(*patch));
    EXPECT_TRUE(cloned.get<"credits">() == 250 && cloned.is_null<"note">() && acct.has_value<"note">() && acct.get<"note">() == "vip" && ruvia::to_json(cloned) == R"({"id":"018f3b5c-7d8e-7000-8000-010203040506","handle":"alice","tier":"pro","credits":250,"note":null})");
    const auto dto = ruvia::project_fields<surface_redis_dto>(cloned);
    EXPECT_TRUE(dto.get<"id">() == uid && dto.get<"tier">() == account_tier::pro && dto.get<"credits">() == 250 && dto.is_null<"note">());

    const std::vector<std::string> handles{"alice", "bob"};
    const std::vector<std::int64_t> tiers{100, 250};
    EXPECT_FALSE(args_of(ruvia::compile_redis_find<surface_redis_account>({.where_ = ruvia::redis_column<surface_redis_account, "handle">().in(handles) && ruvia::redis_column<surface_redis_account, "credits">().not_in(tiers)})).empty());
}

TEST(Ruvia, redis_repository_by_id_enforces_pk_types_and_wire_keys) {
    using namespace std::chrono_literals;
    {
        decltype(auto) io = ruvia::test::new_test_io_context();
        ruvia::worker_attachment worker(io);
        ruvia::test::with_connected_redis_client(worker, {}, [&](ruvia::redis_client& client) -> ruvia::task<void> {
            const auto text_repo = client.executor().repository<test_redis_user>();
            const auto u_repo = client.executor().repository<test_redis_unsigned_pk_user>();
            const auto s_repo = client.executor().repository<test_redis_signed_pk_user>();
            test_redis_user tc;
            tc.set<"name">("Alice");
            test_redis_unsigned_pk_user uc;
            uc.set<"name">("Bob");
            test_redis_signed_pk_user sc;
            sc.set<"name">("Carol");
            for (const char* bad : {"", static_cast<const char*>(nullptr)}) {
                EXPECT_THROW((void)text_repo.update_by_id(bad, tc), std::invalid_argument);
                EXPECT_THROW((void)text_repo.delete_by_id(bad), std::invalid_argument);
                EXPECT_THROW((void)text_repo.expire_by_id(bad, 30s), std::invalid_argument);
                EXPECT_THROW((void)text_repo.ttl_by_id(bad), std::invalid_argument);
            }
            EXPECT_THROW((void)text_repo.expire_by_id("u-1", 0s), std::invalid_argument);
            EXPECT_THROW((void)text_repo.expire_by_id("u-1", -1s), std::invalid_argument);
            EXPECT_THROW((void)u_repo.update_by_id(-1, uc), std::invalid_argument);
            EXPECT_THROW((void)u_repo.delete_by_id(-1), std::invalid_argument);
            EXPECT_THROW((void)u_repo.expire_by_id(-1, 30s), std::invalid_argument);
            EXPECT_THROW((void)u_repo.ttl_by_id(-1), std::invalid_argument);
            constexpr auto big = (std::numeric_limits<std::uint64_t>::max)();
            EXPECT_THROW((void)s_repo.update_by_id(big, sc), std::invalid_argument);
            EXPECT_THROW((void)s_repo.delete_by_id(big), std::invalid_argument);
            EXPECT_THROW((void)s_repo.expire_by_id(big, 30s), std::invalid_argument);
            EXPECT_THROW((void)s_repo.ttl_by_id(big), std::invalid_argument);
            co_return;
        });
    }
    const auto text_cmds = with_scripted_redis({":1\r\n", ":1\r\n", ":1234\r\n", ":1\r\n"}, [](ruvia::redis_client& c) -> ruvia::task<void> {
        const auto repo = c.executor().repository<test_redis_user>();
        test_redis_user ch;
        ch.set<"name">("Alice");
        EXPECT_EQ((co_await repo.update_by_id("u-1", ch)).affected_entities(), 1U);
        EXPECT_TRUE(co_await repo.expire_by_id("u-1", 30s));
        const auto ttl = co_await repo.ttl_by_id("u-1");
        EXPECT_TRUE(ttl.state() == ruvia::redis_ttl_state::expiring && ttl.remaining() == 1234ms);
        EXPECT_EQ((co_await repo.delete_by_id("u-1")).affected_entities(), 1U);
    });
    EXPECT_TRUE(text_cmds.size() == 4U && text_cmds[0][0] == "EVALSHA" && text_cmds[0][3] == "users:u-1" && text_cmds[1] == (std::vector<std::string>{"EXPIRE", "users:u-1", "30"}) && text_cmds[2] == (std::vector<std::string>{"PTTL", "users:u-1"}) && text_cmds[3][0] == "EVALSHA" && text_cmds[3][3] == "users:u-1");
    const auto u_cmds = with_scripted_redis({":1\r\n", ":1\r\n"}, [&](ruvia::redis_client& c) -> ruvia::task<void> {
        const auto repo = c.executor().repository<test_redis_unsigned_pk_user>();
        EXPECT_TRUE(co_await repo.expire_by_id(42U, 60s));
        EXPECT_EQ((co_await repo.delete_by_id(42U)).affected_entities(), 1U);
    });
    EXPECT_TRUE(u_cmds.size() == 2U && u_cmds[0] == (std::vector<std::string>{"EXPIRE", "upk_users:42", "60"}) && u_cmds[1][0] == "EVALSHA" && u_cmds[1][3] == "upk_users:42");
}

TEST(Ruvia, redis_repository_live_colliding_legacy_ids_have_isolated_reads_writes_and_search) {
    using parent = namespaced_hash<"ruvia-isolation">;
    using child = namespaced_hash<"ruvia-isolation:child">;
    with_live_redis_repository([&](ruvia::redis_client& c) -> ruvia::task<void> {
        const auto parents = c.executor().repository<parent>();
        const auto children = c.executor().repository<child>();
        co_await parents.create_index();
        co_await children.create_index();
        parent p;
        p.set<"id">("child:42");
        child ch;
        ch.set<"id">("42");
        EXPECT_EQ((co_await parents.insert(p)).affected_entities(), 1U);
        EXPECT_EQ((co_await children.insert(ch)).affected_entities(), 1U);
        auto search = [&] {
            return c.executor().repository<parent>().find_and_count();
        }();
        const auto [rows, count] = co_await std::move(search);
        EXPECT_TRUE(count == 1U && rows.size() == 1U && rows.front().get<"id">() == "child:42");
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
    with_live_redis_repository([&](ruvia::redis_client& c) -> ruvia::task<void> {
        constexpr std::string_view id = "茶-🍵", name = "Étagère 東京", next_name = "Récolte 台北";
        constexpr double score = -0.12345678912345678;
        const auto repo = c.executor().repository<test_redis_user>();
        co_await repo.create_index();
        auto u = make_user(id);
        u.set<"name">(name).set<"role">("").set<"score">(score);
        test_redis_user dup, ch;
        dup.set<"id">(id).set<"name">(next_name);
        ch.set<"name">(next_name).set_null<"role">();
        EXPECT_EQ((co_await repo.insert(u, {.ttl_ = 5min})).affected_entities(), 1U);
        EXPECT_EQ((co_await repo.insert(dup, {.persist_ = true})).affected_entities(), 0U);
        EXPECT_EQ((co_await repo.ttl_by_id(id)).state(), ruvia::redis_ttl_state::expiring);
        const auto orig = co_await repo.find_first({.where_ = (ruvia::redis_column<test_redis_user, "name">() == name) && (ruvia::redis_column<test_redis_user, "score">() == score)});
        EXPECT_TRUE(orig && orig->get<"id">() == id && orig->has_value<"score">() && orig->get<"score">() == score && orig->has_value<"role">() && orig->get<"role">().empty());
        EXPECT_EQ((co_await repo.update_by_id(id, ch)).affected_entities(), 1U);
        const auto upd = co_await repo.find_first({.where_ = (ruvia::redis_column<test_redis_user, "name">() == next_name) && ruvia::redis_column<test_redis_user, "role">().is_null()});
        EXPECT_TRUE(upd && upd->get<"name">() == next_name && upd->has_value<"score">() && upd->get<"score">() == score && upd->is_null<"role">());
        EXPECT_EQ((co_await repo.delete_by_id(id)).affected_entities(), 1U);
        EXPECT_EQ((co_await repo.update_by_id(id, ch)).affected_entities(), 0U);
        co_await repo.drop_index();
    });
}

TEST(Ruvia, redis_repository_live_projection_owns_order_and_checks_hidden_identity) {
    with_live_redis_repository([](ruvia::redis_client& c) -> ruvia::task<void> {
        constexpr std::string_view id("a\0b", 3);
        const auto ex = c.executor();
        const auto repo = ex.repository<redis_projection_row>();
        redis_projection_row row;
        row.set<"id">(id).set<"name">("Ada");
        EXPECT_EQ((co_await repo.insert(row)).affected_entities(), 1U);
        const auto projected = co_await [&] {
            std::string f = "name";
            const std::array<ruvia::borrowed_text, 2> proj{"score", f};
            return repo.find_first({.select_ = proj, .where_ = ruvia::redis_column<redis_projection_row, "id">() == id});
        }();
        constexpr std::array<std::string_view, 2> explicit_key{"score", "id"};
        constexpr std::array<std::string_view, 1> name_only{"name"};
        const auto keyed = co_await repo.find_by_id(id, explicit_key);
        EXPECT_TRUE(projected && !projected->is_present<"id">() && projected->is_null<"score">() && projected->get<"name">() == "Ada" && !projected->is_dirty<"name">() && keyed && keyed->get<"id">() == id && !keyed->is_present<"name">());
        const auto key = std::string("projection:").append(id);
        (void)co_await ex.hset(key, "id", "different");
        co_await expect_redis_error(repo.find_by_id(id, name_only), ruvia::backend_error_code::protocol_error);
        (void)co_await ex.del(key);
        EXPECT_FALSE((co_await repo.find_by_id(id, name_only)).has_value());
        EXPECT_FALSE((co_await repo.find_by_id(id, explicit_key)).has_value());
    });
}

TEST(Ruvia, redis_repository_live_sorted_pages_reflect_native_hash_update) {
    with_live_redis_repository([&](ruvia::redis_client& c) -> ruvia::task<void> {
        constexpr auto role = ruvia::redis_column<redis_search_page_row, "role">();
        constexpr auto team_role = ruvia::redis_column<redis_search_page_row, "Role">();
        constexpr auto score = ruvia::redis_column<redis_search_page_row, "score">();
        const auto ex = c.executor();
        const auto repo = ex.repository<redis_search_page_row>();
        co_await repo.create_index();
        constexpr std::array<std::string_view, 5> ids{"z", "a", "b", "c", "d"};
        constexpr std::array<std::optional<std::string_view>, 5> roles{"Editor", "", std::nullopt, "Owner", "Editor"};
        constexpr std::string_view old_name = "Original name retained in first search", new_name = "Updated name returned by next search";
        for (std::size_t i = 0; i < ids.size(); ++i) {
            redis_search_page_row r;
            r.set<"id">(ids[i]).set<"name">(old_name).set<"Role">(i == 4 ? "Guests" : "Members").set<"score">(static_cast<double>(i + 1));
            if (roles[i]) {
                r.set<"role">(*roles[i]);
            }
            EXPECT_EQ((co_await repo.insert(r)).affected_entities(), 1U);
        }
        for (const bool asc : {true, false}) {
            for (std::size_t off = 0; off < 4; ++off) {
                const auto [page, cnt] = co_await repo.find_and_count({.where_ = team_role == "Members", .order_ = asc ? score.asc() : score.desc(), .offset_ = off, .limit_ = 1});
                const auto idx = asc ? off : 3 - off;
                EXPECT_TRUE(cnt == 4U && page.size() == 1U && page[0].get<"id">() == ids[idx] && page[0].get<"Role">() == "Members" && page[0].get<"score">() == static_cast<double>(idx + 1) && (roles[idx] ? (page[0].has_value<"role">() && page[0].get<"role">() == *roles[idx]) : page[0].is_null<"role">()));
            }
        }
        const auto page1 = co_await repo.page(1, 2, {.where_ = team_role == "Members", .order_ = score.asc()});
        EXPECT_TRUE(page1.total_ == 4U && page1.page_ == 1U && page1.page_size_ == 2U && page1.total_pages() == 2U && !page1.has_prev() && page1.has_next() && page1.items_.size() == 2U && page1.items_[0].get<"id">() == "z" && page1.items_[1].get<"id">() == "a");
        const auto page2 = co_await repo.page(2, 2, {.where_ = team_role == "Members", .order_ = score.asc()});
        EXPECT_TRUE(page2.total_ == 4U && page2.page_ == 2U && page2.has_prev() && !page2.has_next() && page2.items_.size() == 2U && page2.items_[0].get<"id">() == "b" && page2.items_[1].get<"id">() == "c");
        const auto sorted = co_await repo.find({.where_ = (team_role == "Members") && role.is_not_null(), .order_ = role.asc(), .offset_ = 1, .limit_ = 1});
        const auto [empty_r, empty_c] = co_await repo.find_and_count({.where_ = role == "", .order_ = role.asc(), .limit_ = 1});
        const auto [null_r, null_c] = co_await repo.find_and_count({.where_ = role.is_null(), .limit_ = 1});
        EXPECT_TRUE(sorted.size() == 1U && sorted[0].get<"id">() == "z" && sorted[0].has_value<"role">() && sorted[0].get<"role">() == "Editor" && empty_c == 1U && empty_r[0].get<"id">() == "a" && empty_r[0].has_value<"role">() && empty_r[0].get<"role">().empty() && null_c == 1U && null_r[0].get<"id">() == "b" && null_r[0].is_null<"role">());
        EXPECT_EQ(co_await ex.hset("search-page:a", "score", "6.5", "name", new_name), 0);
        const auto first = co_await repo.find_first({.order_ = score.desc()});
        EXPECT_EQ(co_await repo.count({.where_ = score == 2.0}), 0U);
        EXPECT_EQ(co_await repo.count({.where_ = score == 6.5}), 1U);
        EXPECT_TRUE(first && first->get<"id">() == "a" && first->get<"name">() == new_name && first->get<"score">() == 6.5 && empty_r[0].get<"name">() == old_name && empty_r[0].get<"score">() == 2.0);
        for (const auto id : ids) {
            EXPECT_EQ((co_await repo.delete_by_id(id)).affected_entities(), 1U);
        }
        co_await repo.drop_index();
    });
}

TEST(Ruvia, redis_repository_live_tag_predicates_match_whole_binary_values) {
    with_live_redis_repository([](ruvia::redis_client& c) -> ruvia::task<void> {
        using row_type = nullable_redis_text;
        const auto search = c.executor().repository<row_type>();
        const auto unindexed = c.executor().repository<unindexed_nullable_redis_text>();
        co_await search.create_index();
        constexpr auto col = ruvia::redis_column<row_type, "text">();
        const std::string pfx(4000, 'a');
        std::string bytes;
        for (unsigned b = 0; b < 256; ++b) {
            bytes.push_back(static_cast<char>(b));
        }
        const std::vector<std::string> values{"red,Blue", "red", "red,blue", "  red  ", "", bytes, pfx, pfx + 'b', pfx + 'c'};
        for (std::size_t i = 0; i <= values.size(); ++i) {
            row_type r;
            r.set<"id">(static_cast<std::int64_t>(i));
            if (i < values.size()) {
                r.set<"text">(values[i]);
            }
            EXPECT_EQ((co_await search.insert(r)).affected_entities(), 1U);
        }
        constexpr std::array<ruvia::borrowed_text, 2> proj{"id", "text"};
        for (std::size_t i = 0; i < values.size(); ++i) {
            const auto [rows, cnt] = co_await search.find_and_count({.select_ = proj, .where_ = col == values[i]});
            EXPECT_TRUE(cnt == 1U && rows.size() == 1U && rows[0].get<"id">() == static_cast<std::int64_t>(i) && rows[0].has_value<"text">() && rows[0].get<"text">() == values[i]) << i;
        }
        const std::array<std::string_view, 2> inc{values[0], values.back()};
        EXPECT_FALSE(co_await search.exists({.where_ = col == "Blue"}));
        EXPECT_EQ(co_await search.count({.where_ = col != "red"}), values.size() - 1);
        EXPECT_EQ(co_await search.count({.where_ = col.in(std::span<const std::string_view>(inc))}), 2U);
        EXPECT_EQ(co_await search.count({.where_ = col.not_in(std::span<const std::string_view>(inc))}), values.size() - 2);
        EXPECT_EQ(co_await search.count({.where_ = col.is_null()}), 1U);
        row_type ch;
        ch.set_null<"text">();
        EXPECT_EQ((co_await search.update_by_id(0, ch)).affected_entities(), 1U);
        EXPECT_FALSE(co_await search.exists({.where_ = col == values[0]}));
        EXPECT_EQ(co_await search.count({.where_ = col.is_null()}), 2U);
        ch.set<"text">(bytes);
        EXPECT_EQ((co_await search.update_by_id(0, ch)).affected_entities(), 1U);
        EXPECT_EQ(co_await search.count({.where_ = col == bytes}), 2U);
        // Unindexed writes must not emit __ruvia_tag_* shadow fields.
        unindexed_nullable_redis_text plain_row;
        plain_row.set<"id">(9999).set<"text">("plain");
        EXPECT_EQ((co_await unindexed.insert(plain_row)).affected_entities(), 1U);
        const auto raw_fields = co_await c.executor().hget_all(unindexed.entity_key(9999));
        for (const auto& entry : raw_fields) {
            EXPECT_FALSE(entry.key().starts_with("__ruvia_tag_")) << entry.key();
        }
        EXPECT_EQ((co_await unindexed.delete_by_id(9999)).affected_entities(), 1U);
        for (std::size_t i = 0; i <= values.size(); ++i) {
            EXPECT_EQ((co_await search.delete_by_id(static_cast<std::int64_t>(i))).affected_entities(), 1U);
        }
        co_await search.drop_index();
    });
}

TEST(Ruvia, redis_repository_live_float_score_matches_its_exact_widened_value) {
    with_live_redis_repository([](ruvia::redis_client& c) -> ruvia::task<void> {
        const auto repo = c.executor().repository<numeric_redis_entity>();
        co_await repo.create_index();
        constexpr float score = 0.1F;
        constexpr double widened = static_cast<double>(score);
        constexpr auto col = ruvia::redis_column<numeric_redis_entity, "score">();
        numeric_redis_entity row;
        row.set<"id">(1).set<"score">(score);
        EXPECT_EQ((co_await repo.insert(row)).affected_entities(), 1U);
        EXPECT_EQ(co_await repo.count({.where_ = col == score}), 1U);
        EXPECT_EQ(co_await repo.count({.where_ = col < widened}), 0U);
        EXPECT_EQ(co_await repo.count({.where_ = col == 0.1}), 0U);
        EXPECT_EQ(co_await repo.count({.where_ = col.between(widened, widened)}), 1U);
        const auto proj = co_await repo.find_first({.where_ = col == widened, .order_ = col.asc()});
        EXPECT_TRUE(proj && proj->has_value<"score">() && proj->get<"score">() == score);
        EXPECT_EQ((co_await repo.delete_by_id(1)).affected_entities(), 1U);
        co_await repo.drop_index();
    });
}

}  // namespace redis_repository_core_tests
