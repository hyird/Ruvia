#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/context.h"
#include "ruvia/entity_storage.h"
#include "ruvia/event_loop.h"
#include "ruvia/model_json.h"
#include "ruvia/test_app.h"
#include "worker_task_fixture.h"

#ifdef RUVIA_ENABLE_DATABASE
#include "ruvia/db_entity.h"
#include "ruvia/db_entity_codec.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_query.h"
#include "ruvia/db_repository.h"
#endif

#ifdef RUVIA_ENABLE_REDIS
#include "ruvia/redis_executor.h"
#include "ruvia/redis_orm.h"
#endif

namespace db_public_api_surface_test {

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

template <typename fn_type>
bool throws_invalid(fn_type&& fn) {
    try {
        std::forward<fn_type>(fn)();
    } catch (const std::invalid_argument&) {
        return true;
    }
    return false;
}

#ifdef RUVIA_ENABLE_DATABASE
RUVIA_DB_ENTITY(
    surface_department_entity,
    "departments",
    RUVIA_DB_COLUMN(id, std::int64_t, {.primary_key_ = true}),
    RUVIA_DB_COLUMN(title, std::string))

RUVIA_DB_ENTITY(
    surface_account_entity,
    "accounts",
    RUVIA_DB_COLUMN(id, ruvia::uuid, {.primary_key_ = true}),
    RUVIA_DB_COLUMN(department_id, std::int64_t, {.nullable_ = true}),
    RUVIA_DB_COLUMN(handle, std::string),
    RUVIA_DB_COLUMN(tier, account_tier),
    RUVIA_DB_COLUMN(balance, ruvia::decimal),
    RUVIA_DB_COLUMN(joined_on, ruvia::civil_date),
    RUVIA_DB_COLUMN(updated_at, ruvia::utc_microseconds),
    RUVIA_DB_COLUMN(avatar, ruvia::bytes, {.nullable_ = true}),
    RUVIA_DB_COLUMN(metadata, std::string, {.data_type_ = ruvia::db_data_type::jsonb, .nullable_ = true}),
    RUVIA_DB_COLUMN(tags, std::vector<std::string>),
    RUVIA_DB_COLUMN(audit_seq, std::int64_t, {.read_only_ = true}),
    RUVIA_DB_MANY_TO_ONE(department, surface_department_entity, RUVIA_DB_JOIN_COLUMN(department_id, id)))

RUVIA_DB_PROJECTION(
    surface_account_summary,
    RUVIA_DB_COLUMN(handle, std::string),
    RUVIA_DB_COLUMN(balance, ruvia::decimal))

RUVIA_MODEL(
    surface_department_dto,
    RUVIA_REQUIRED_FIELD(id, std::int64_t),
    RUVIA_REQUIRED_FIELD(title, ruvia::string));

RUVIA_MODEL(
    surface_account_patch_dto,
    RUVIA_OPTIONAL_FIELD(handle, ruvia::string),
    RUVIA_OPTIONAL_FIELD(tier, account_tier),
    RUVIA_OPTIONAL_FIELD(balance, ruvia::decimal),
    RUVIA_OPTIONAL_FIELD(avatar, ruvia::bytes, RUVIA_NULLABLE),
    RUVIA_OPTIONAL_FIELD(metadata, ruvia::json_object, RUVIA_NULLABLE),
    RUVIA_OPTIONAL_FIELD(tags, ruvia::array<ruvia::string>),
    RUVIA_OPTIONAL_FIELD(audit_seq, std::int64_t));

RUVIA_MODEL(
    surface_account_dto,
    RUVIA_REQUIRED_FIELD(id, ruvia::uuid),
    RUVIA_REQUIRED_FIELD(handle, ruvia::string),
    RUVIA_REQUIRED_FIELD(tier, account_tier),
    RUVIA_REQUIRED_FIELD(balance, ruvia::decimal),
    RUVIA_REQUIRED_FIELD(joined_on, ruvia::civil_date),
    RUVIA_REQUIRED_FIELD(updated_at, ruvia::utc_microseconds),
    RUVIA_OPTIONAL_FIELD(avatar, ruvia::bytes, RUVIA_NULLABLE),
    RUVIA_OPTIONAL_FIELD(metadata, ruvia::json_object, RUVIA_NULLABLE),
    RUVIA_REQUIRED_FIELD(tags, ruvia::array<ruvia::string>),
    RUVIA_OPTIONAL_FIELD(department, surface_department_dto, RUVIA_NULLABLE));

RUVIA_MODEL(
    bad_null_patch,
    RUVIA_OPTIONAL_FIELD(balance, ruvia::decimal),
    RUVIA_OPTIONAL_FIELD(handle, ruvia::string, RUVIA_NULLABLE));
#endif

#ifdef RUVIA_ENABLE_REDIS
RUVIA_REDIS_ENTITY(
    surface_redis_account,
    "acct",
    RUVIA_REDIS_COLUMN(id, ruvia::uuid, {.primary_key_ = true}),
    RUVIA_REDIS_COLUMN(handle, std::string),
    RUVIA_REDIS_COLUMN(tier, account_tier),
    RUVIA_REDIS_COLUMN(credits, std::int64_t),
    RUVIA_REDIS_COLUMN(note, std::string, {.nullable_ = true}))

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
#endif

}  // namespace db_public_api_surface_test

#ifdef RUVIA_ENABLE_REDIS
TEST(Ruvia, client_tls_rejects_unsafe_outgoing_record_limits) {
    using namespace db_public_api_surface_test;
    const auto rejects = [](std::uint64_t limit) {
        ruvia::redis_config config;
        config.host_ = "example.com";
        config.tls_.max_outgoing_records_ = limit;
        return throws_invalid([&config] {
            ruvia::use_redis(ruvia::app(), {.alias_ = "tls-record-limit", .config_ = std::move(config)});
        });
    };
    EXPECT_TRUE(rejects(0));
    EXPECT_TRUE(rejects((std::uint64_t{1} << 23) + 1));
}

// An engaged CA or identity path must name a file: an empty one is a mistake,
// never a fallback to the system trust store or to no client certificate.
TEST(Ruvia, client_tls_rejects_empty_file_paths) {
    using namespace db_public_api_surface_test;
    const auto rejects = [](ruvia::client_tls_config tls) {
        ruvia::redis_config config;
        config.host_ = "example.com";
        config.tls_ = std::move(tls);
        return throws_invalid([&config] {
            ruvia::use_redis(ruvia::app(), {.alias_ = "tls-empty-path", .config_ = std::move(config)});
        });
    };
    EXPECT_TRUE(rejects({.ca_file_ = std::filesystem::path{}}));
    EXPECT_TRUE(rejects({.identity_ = ruvia::tls_identity_config{.certificate_chain_file_ = "client.pem"}}));
    EXPECT_TRUE(rejects({.identity_ = ruvia::tls_identity_config{.private_key_file_ = "client.key"}}));
}

TEST(Ruvia, redis_client_tls_constructor_defers_credential_io_until_connect) {
    auto& io = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(io);
    ruvia::test::tls_identity identity("localhost");
    ruvia::redis_config config{.host_ = "127.0.0.1", .port_ = 6379};
    config.tls_.ca_file_ = identity.ca_file_.parent_path() / "absent-client-ca.pem";
    ruvia::redis_client client(attachment.loop(), config);
    ruvia::test::run_worker_tasks(attachment, [&]() -> ruvia::task<void> {
        bool failed = false;
        try {
            co_await client.connect();
        } catch (const std::system_error&) {
            failed = true;
        }
        EXPECT_TRUE(failed);
        co_await client.shutdown();
    }());
}

TEST(Ruvia, redis_entity_interop) {
    using namespace db_public_api_surface_test;

    surface_redis_account acct;
    const ruvia::uuid uid("018f3b5c-7d8e-7000-8000-010203040506");
    acct.set<"id">(uid).set<"handle">("alice").set<"tier">(account_tier::pro).set<"credits">(100).set<"note">("vip");

    auto cloned = acct.clone();
    auto patch = ruvia::parse_json<surface_redis_patch_dto>(R"({"credits":250,"note":null})").take_value();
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
}
#endif

#if defined(RUVIA_ENABLE_DATABASE) || defined(RUVIA_ENABLE_REDIS)
TEST(Ruvia, context_rejects_unconfigured_worker_clients_consistently) {
    const auto response = ruvia::test::with_context(ruvia::test_request::get("/capabilities"), [&](ruvia::context& context_value) -> ruvia::task<void> {
#ifdef RUVIA_ENABLE_DATABASE
        bool database_rejected = false;
        try {
            static_cast<void>(ruvia::db(context_value));
        } catch (const ruvia::db_error& error) {
            database_rejected = error.code() == ruvia::backend_error_code::not_configured;
        }
        EXPECT_TRUE(database_rejected);
#endif

#ifdef RUVIA_ENABLE_REDIS
        bool redis_rejected = false;
        try {
            static_cast<void>(ruvia::redis(context_value));
        } catch (const ruvia::redis_error& error) {
            redis_rejected = error.code() == ruvia::backend_error_code::not_configured;
        }
        EXPECT_TRUE(redis_rejected);
#endif
        co_return;
    });
    (void)response;
}
#endif

#ifdef RUVIA_ENABLE_DATABASE
TEST(Ruvia, orm_rich_types_json_serialization_transactional_patch_and_field_comparisons) {
    using namespace db_public_api_surface_test;

    const ruvia::uuid id("018f3b5c-7d8e-7000-8000-aabbccddeeff");
    const ruvia::decimal bal("12345.67");
    const ruvia::civil_date joined{std::chrono::year{2026}, std::chrono::month{5}, std::chrono::day{19}};
    const ruvia::utc_microseconds updated = std::chrono::sys_days{joined} + std::chrono::hours{12} + std::chrono::microseconds{500};
    const std::array<std::byte, 3> raw_avatar{std::byte{0x01}, std::byte{0x02}, std::byte{0xff}};

    surface_account_entity entity;
    entity.set<"id">(id)
        .set<"department_id">(7)
        .set<"handle">("bob")
        .set<"tier">(account_tier::pro)
        .set<"balance">(bal)
        .set<"joined_on">(joined)
        .set<"updated_at">(updated)
        .set<"avatar">(ruvia::byte_view(raw_avatar))
        .set<"metadata">(R"({"theme":"dark","beta":true})")
        .set<"tags">(std::vector<std::string>{"core", "http"})
        .set<"audit_seq">(99);

    auto& dept = entity.emplace_relation<"department">();
    dept.set<"id">(7).set<"title">("Platform");

    surface_account_entity cloned = entity.clone();
    EXPECT_EQ(cloned.get<"department">().get<"title">(), "Platform");

    const std::string json_out = ruvia::to_json(cloned);
    EXPECT_NE(json_out.find(R"("metadata":{"theme":"dark","beta":true})"), std::string_view::npos);
    EXPECT_NE(json_out.find(R"("department":{"id":7,"title":"Platform"})"), std::string_view::npos);
    EXPECT_NE(json_out.find(R"("balance":"12345.67")"), std::string_view::npos);

    ruvia::entity_rows<surface_account_summary> summaries;
    surface_account_summary sum;
    sum.set<"handle">("bob").set<"balance">(bal);
    summaries.push_back(std::move(sum));
    EXPECT_EQ(ruvia::to_json(summaries), R"([{"handle":"bob","balance":"12345.67"}])");

    std::string long_unpatched_handle(128, 'h');
    cloned.set<"handle">(long_unpatched_handle);
    const char* const handle_ptr_before = cloned.get<"handle">().data();
    const auto* const dept_ptr_before = &cloned.get<"department">();

    auto failing_patch = ruvia::parse_json<bad_null_patch>(R"({"balance":"999.99","handle":null})").take_value();
    EXPECT_THROW(ruvia::apply_model_patch(cloned, failing_patch), std::invalid_argument);
    EXPECT_EQ(cloned.get<"balance">(), bal);
    EXPECT_EQ(cloned.get<"handle">(), long_unpatched_handle);
    EXPECT_EQ(cloned.get<"handle">().data(), handle_ptr_before);
    EXPECT_EQ(&cloned.get<"department">(), dept_ptr_before);

    auto valid_patch = ruvia::parse_json<surface_account_patch_dto>(R"({"tier":"enterprise","avatar":null,"metadata":{"theme":"light"},"tags":["v2"],"audit_seq":555})").take_value();
    ruvia::apply_model_patch(cloned, valid_patch);
    EXPECT_EQ(cloned.get<"handle">().data(), handle_ptr_before);
    EXPECT_EQ(&cloned.get<"department">(), dept_ptr_before);
    EXPECT_EQ(cloned.get<"tier">(), account_tier::enterprise);
    EXPECT_TRUE(cloned.is_null<"avatar">());
    EXPECT_EQ(cloned.get<"metadata">(), R"({"theme":"light"})");
    EXPECT_EQ(cloned.get<"tags">(), (std::vector<std::string>{"v2"}));
    EXPECT_EQ(cloned.get<"audit_seq">(), 99);

    const auto dto = ruvia::from_entity<surface_account_dto>(cloned);
    EXPECT_EQ(dto.get<"id">(), id);
    EXPECT_EQ(dto.get<"tier">(), account_tier::enterprise);
    EXPECT_TRUE(dto.is_null<"avatar">());
    ASSERT_TRUE(dto.has_value<"metadata">());
    const auto theme_lookup = dto.get<"metadata">()->get<ruvia::string>("theme");
    ASSERT_TRUE(theme_lookup.value().has_value());
    EXPECT_EQ(theme_lookup.value()->view(), "light");
    ASSERT_TRUE(dto.has_value<"department">());
    EXPECT_EQ(dto.get<"department">()->get<"title">().view(), "Platform");

    constexpr auto handle_col = surface_account_entity::column<"handle">("a");
    constexpr auto dept_fk = surface_account_entity::column<"department_id">("a");
    constexpr auto dept_pk = surface_department_entity::column<"id">("d");
    constexpr auto avatar_col = surface_account_entity::column<"avatar">("a");

    ruvia::db_query q;
    q.select({handle_col.select()})
        .from("accounts", "a")
        .where((handle_col == "bob") && (dept_fk == dept_pk) && (avatar_col != ruvia::byte_view(raw_avatar)));

#ifdef RUVIA_ENABLE_POSTGRESQL
    const auto pg_compiled = q.compile(ruvia::db_driver::postgresql);
    EXPECT_NE(pg_compiled.sql().find(R"("a"."handle" = $1)"), std::string_view::npos);
    EXPECT_NE(pg_compiled.sql().find(R"("a"."department_id" = "d"."id")"), std::string_view::npos);
    ASSERT_EQ(pg_compiled.params().size(), std::size_t{2});
    EXPECT_EQ(pg_compiled.params()[1].type(), ruvia::db_value_type::bytes);

    ruvia::db_query bin_lit;
    bin_lit.select({ruvia::db_expr::value(ruvia::byte_view(raw_avatar)).as("raw")});
    const auto pg_lit_stmt = bin_lit.compile(ruvia::db_driver::postgresql, ruvia::db_parameter_mode::literal);
    EXPECT_NE(pg_lit_stmt.sql().find(R"('\x0102ff'::bytea)"), std::string_view::npos);
#endif
#ifdef RUVIA_ENABLE_MARIADB
    ruvia::db_query maria_lit;
    maria_lit.select({ruvia::db_expr::value(ruvia::byte_view(raw_avatar)).as("raw")});
    const auto maria_lit_stmt = maria_lit.compile(ruvia::db_driver::mariadb, ruvia::db_parameter_mode::literal);
    EXPECT_NE(maria_lit_stmt.sql().find("X'0102ff'"), std::string_view::npos);
#endif
}
#endif
