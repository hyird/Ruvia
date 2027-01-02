#include <algorithm>
#include <array>
#include <barrier>
#include <bit>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <asio/buffer.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "db_test_harness.h"
#include "route_test_state.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/context.h"
#include "ruvia/db_client.h"
#include "ruvia/db_entity.h"
#include "ruvia/db_entity_codec.h"
#include "ruvia/db_installer.h"
#ifdef RUVIA_ENABLE_POSTGRESQL
#include "ruvia/db_pg_query.h"
#endif
#include "ruvia/data_common.h"
#include "ruvia/db_pipeline.h"
#include "ruvia/db_query.h"
#include "ruvia/db_repository.h"
#include "ruvia/http_date.h"
#include "ruvia/http_server.h"
#include "ruvia/json_builder.h"
#include "ruvia/model_json.h"
#ifdef RUVIA_ENABLE_REDIS
#include "ruvia/redis_entity.h"
#endif
#include "ruvia/route_handler.h"
#include "ruvia/router.h"
#include "ruvia/routes.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_combinators.h"
#include "ruvia/task_group.h"
#include "ruvia/test_app.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_signal.h"
#include "worker_task_fixture.h"

namespace db_entity_interop_test {

enum class account_tier : std::uint8_t { free,
    pro,
    enterprise };
RUVIA_ENUM(account_tier, RUVIA_ENUM_VALUE(account_tier::free, "free"), RUVIA_ENUM_VALUE(account_tier::pro, "pro"), RUVIA_ENUM_VALUE(account_tier::enterprise, "enterprise"));

struct surface_account_entity;
RUVIA_MODEL(
    surface_department_entity,
    RUVIA_DB_TABLE("departments"),
    RUVIA_OPTIONAL_FIELD(id, std::int64_t, RUVIA_PK),
    RUVIA_OPTIONAL_FIELD(title, std::string),
    RUVIA_DB_ONE_TO_MANY(accounts, surface_account_entity, department));
RUVIA_MODEL(
    surface_account_entity,
    RUVIA_DB_TABLE("accounts"),
    RUVIA_OPTIONAL_FIELD(id, ruvia::uuid, RUVIA_PK),
    RUVIA_OPTIONAL_FIELD(department_id, std::int64_t, RUVIA_NULLABLE),
    RUVIA_OPTIONAL_FIELD(handle, std::string),
    RUVIA_OPTIONAL_FIELD(tier, account_tier),
    RUVIA_OPTIONAL_FIELD(balance, ruvia::decimal),
    RUVIA_OPTIONAL_FIELD(joined_on, ruvia::civil_date),
    RUVIA_OPTIONAL_FIELD(updated_at, ruvia::utc_microseconds),
    RUVIA_OPTIONAL_FIELD(avatar, std::vector<std::byte>, RUVIA_NULLABLE),
    RUVIA_OPTIONAL_FIELD(metadata, std::string, RUVIA_DB_TYPE(ruvia::db_data_type::jsonb), RUVIA_RAW_JSON, RUVIA_NULLABLE),
    RUVIA_OPTIONAL_FIELD(tags, ruvia::model_array<std::string>),
    RUVIA_OPTIONAL_FIELD(display, std::string),
    RUVIA_OPTIONAL_FIELD(limits, ruvia::model_array<std::int32_t>),
    RUVIA_OPTIONAL_FIELD(flags, ruvia::model_array<bool>),
    RUVIA_OPTIONAL_FIELD(audit_seq, std::int64_t, RUVIA_READ_ONLY),
    RUVIA_DB_MANY_TO_ONE(department, surface_department_entity, RUVIA_DB_JOIN_COLUMN(department_id, id)));
RUVIA_MODEL(surface_account_summary, RUVIA_REQUIRED_FIELD(handle, std::string), RUVIA_REQUIRED_FIELD(balance, ruvia::decimal));
RUVIA_MODEL(surface_department_dto, RUVIA_REQUIRED_FIELD(id, std::int64_t), RUVIA_REQUIRED_FIELD(title, std::string));
RUVIA_MODEL(surface_department_output, RUVIA_OPTIONAL_FIELD(id, std::int64_t), RUVIA_OPTIONAL_FIELD(title, ruvia::model_string_view));
RUVIA_MODEL(surface_account_patch_dto, RUVIA_OPTIONAL_FIELD(handle, std::string), RUVIA_OPTIONAL_FIELD(tier, account_tier), RUVIA_OPTIONAL_FIELD(balance, ruvia::decimal), RUVIA_OPTIONAL_FIELD(avatar, std::vector<std::byte>, RUVIA_NULLABLE), RUVIA_OPTIONAL_FIELD(metadata, ruvia::json_object, RUVIA_NULLABLE), RUVIA_OPTIONAL_FIELD(tags, ruvia::model_array<std::string>), RUVIA_OPTIONAL_FIELD(audit_seq, std::int64_t));
RUVIA_MODEL(surface_account_dto, RUVIA_REQUIRED_FIELD(id, ruvia::uuid), RUVIA_REQUIRED_FIELD(handle, std::string), RUVIA_REQUIRED_FIELD(tier, account_tier), RUVIA_REQUIRED_FIELD(balance, ruvia::decimal), RUVIA_REQUIRED_FIELD(joined_on, ruvia::civil_date), RUVIA_REQUIRED_FIELD(updated_at, ruvia::utc_microseconds), RUVIA_OPTIONAL_FIELD(avatar, std::vector<std::byte>, RUVIA_NULLABLE), RUVIA_OPTIONAL_FIELD(metadata, ruvia::json_object, RUVIA_NULLABLE), RUVIA_REQUIRED_FIELD(tags, ruvia::model_array<std::string>), RUVIA_OPTIONAL_FIELD(department, surface_department_dto, RUVIA_NULLABLE));
RUVIA_MODEL(bad_null_patch, RUVIA_OPTIONAL_FIELD(balance, ruvia::decimal), RUVIA_OPTIONAL_FIELD(handle, std::string, RUVIA_NULLABLE));
RUVIA_MODEL(account_transfer,
    RUVIA_REQUIRED_FIELD(handle, std::string),
    RUVIA_OPTIONAL_FIELD(display, std::string),
    RUVIA_OPTIONAL_FIELD(avatar, std::vector<std::byte>, RUVIA_NULLABLE),
    RUVIA_OPTIONAL_FIELD(metadata, ruvia::json_value, RUVIA_NULLABLE),
    RUVIA_OPTIONAL_FIELD(tags, ruvia::model_array<std::string>),
    RUVIA_OPTIONAL_FIELD(limits, ruvia::model_array<std::int32_t>),
    RUVIA_OPTIONAL_FIELD(flags, ruvia::model_array<bool>),
    RUVIA_OPTIONAL_FIELD(audit_seq, std::int64_t),
    RUVIA_OPTIONAL_FIELD(department, surface_department_dto, RUVIA_NULLABLE));
RUVIA_MODEL(department_transfer, RUVIA_REQUIRED_FIELD(accounts, ruvia::model_array<account_transfer>));
RUVIA_MODEL(checked_account_patch, RUVIA_REQUIRED_FIELD(handle, std::string), RUVIA_REQUIRED_FIELD(department_id, std::uint64_t));
RUVIA_MODEL(account_metadata, RUVIA_REQUIRED_FIELD(metadata, ruvia::json_object));
RUVIA_MODEL(account_output,
    RUVIA_REQUIRED_FIELD(handle, ruvia::model_string_view),
    RUVIA_OPTIONAL_FIELD(display, ruvia::model_string_view),
    RUVIA_OPTIONAL_FIELD(metadata, ruvia::json_object_view, RUVIA_NULLABLE),
    RUVIA_OPTIONAL_FIELD(tags, std::span<const std::string>),
    RUVIA_OPTIONAL_FIELD(department, surface_department_output, RUVIA_NULLABLE));
RUVIA_MODEL(department_output, RUVIA_REQUIRED_FIELD(accounts, ruvia::model_array<account_output>));
using limits_pair = std::span<const std::int32_t, 2>;
RUVIA_MODEL(limits_output, RUVIA_REQUIRED_FIELD(limits, limits_pair));
using borrowed_account_view = ruvia::model_projection_view<surface_account_entity, surface_account_entity>;
RUVIA_MODEL(account_page, RUVIA_REQUIRED_FIELD(data, std::span<const surface_account_entity>), RUVIA_OPTIONAL_FIELD(current, borrowed_account_view));
template <typename value_type>
RUVIA_TEMPLATE_MODEL(data_response, data_response<value_type>, RUVIA_REQUIRED_FIELD(data, value_type));
using account_rows = ruvia::model_array<surface_account_entity>;
using projected_account = ruvia::model_projection<account_output, surface_account_entity>;
using projected_account_view = ruvia::model_projection_view<account_output, surface_account_entity>;
using projected_account_rows_view = ruvia::model_projection_view<account_output, account_rows>;

template <typename source_type>
concept can_borrow_account = requires(source_type&& value) { ruvia::project_fields_view<account_output>(std::forward<source_type>(value)); };
template <typename source_type>
concept can_embed_rows = requires(account_page& page, source_type&& value) { page.set<"data">(std::forward<source_type>(value)); };
template <typename value_type>
concept can_set_department = requires(surface_account_entity& acc, value_type&& v) { acc.set<"department">(std::forward<value_type>(v)); };
static_assert(!can_set_department<surface_department_entity> && !can_set_department<int> && !can_set_department<std::string>);
static_assert(!ruvia::model_input_field<account_output> && !ruvia::model_input_field<account_page>);
static_assert(can_borrow_account<surface_account_entity&> && !can_borrow_account<surface_account_entity> && !can_borrow_account<const surface_account_entity>);
static_assert(!std::constructible_from<borrowed_account_view, surface_account_entity&&>);
static_assert(can_embed_rows<const account_rows&> && !can_embed_rows<account_rows>);
static_assert(!std::constructible_from<projected_account, const surface_account_entity&>);
static_assert(!ruvia::valid_http_handler_return<account_page> && !ruvia::valid_http_handler_return<ruvia::task<department_output>>);
static_assert(ruvia::valid_http_handler_return<projected_account> && !ruvia::model_input_field<projected_account>);
static_assert(!ruvia::valid_http_handler_return<projected_account_view> && !ruvia::valid_http_handler_return<data_response<projected_account_rows_view>>);
static_assert(!std::constructible_from<projected_account_view, surface_account_entity&&> && !std::constructible_from<projected_account_rows_view, account_rows&&>);
static_assert(ruvia::valid_http_handler_return<data_response<account_rows>>);

#ifdef RUVIA_ENABLE_REDIS
RUVIA_MODEL(
    unified_profile_model,
    ruvia::validated,
    RUVIA_DB_TABLE("unified_profiles"),
    RUVIA_REDIS_PREFIX("unified:profile:"),
    RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(handle, std::string),
    RUVIA_OPTIONAL_FIELD(email, std::string, RUVIA_NULLABLE),
    RUVIA_REQUIRED_FIELD(score, std::int32_t),
    RUVIA_REQUIRED_FIELD(tier, account_tier),
    RUVIA_OPTIONAL_FIELD(revision, std::int64_t, RUVIA_READ_ONLY));
void validate(const unified_profile_model& m, ruvia::validator& v) {
    v.field<"id">(m).min(1, "id must be positive");
    v.field<"handle">(m).not_empty("handle required").max_chars(32, "handle too long");
    v.field<"email">(m).email("invalid email");
    v.field<"score">(m).min(0, "score non-negative").max(100, "score capped");
}

RUVIA_MODEL(
    unified_profile_patch,
    ruvia::validated,
    RUVIA_OPTIONAL_FIELD(handle, std::string),
    RUVIA_OPTIONAL_FIELD(email, std::string, RUVIA_NULLABLE),
    RUVIA_OPTIONAL_FIELD(score, std::int32_t),
    RUVIA_OPTIONAL_FIELD(revision, std::int64_t));
void validate(const unified_profile_patch& m, ruvia::validator& v) {
    v.field<"handle">(m).not_empty("handle required");
    v.field<"email">(m).email("invalid email");
    v.field<"score">(m).min(0, "score non-negative").max(100, "score capped");
}
RUVIA_MODEL(
    unified_profile_public,
    RUVIA_REQUIRED_FIELD(id, std::int64_t),
    RUVIA_REQUIRED_FIELD(handle, ruvia::model_string_view),
    RUVIA_REQUIRED_FIELD(tier, account_tier));
RUVIA_MODEL(
    unified_profile_summary,
    RUVIA_REQUIRED_FIELD(id, std::int64_t),
    RUVIA_REQUIRED_FIELD(handle, std::string),
    RUVIA_OPTIONAL_FIELD(email, std::string, RUVIA_NULLABLE));

static_assert(ruvia::ruvia_model<unified_profile_model>);
static_assert(ruvia::model_input_field<unified_profile_model>);
static_assert(ruvia::db_entity<unified_profile_model> && ruvia::db_projection<unified_profile_model>);
static_assert(ruvia::redis_entity<unified_profile_model>);
static_assert(ruvia::db_table_name<unified_profile_model>() == "unified_profiles");
static_assert(ruvia::redis_key_prefix<unified_profile_model>() == "unified:profile:");
#endif

class account_view_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/account-view", &account_view_controller::immediate);
        r.get("/account-metadata", &account_view_controller::metadata);
        r.get("/account-metadata-async", &account_view_controller::deferred_metadata);
        r.get("/account-page", &account_view_controller::deferred);
        r.get("/account-public", &account_view_controller::projected);
    }

private:
    ruvia::http_response immediate(ruvia::buffered_context&) {
        surface_account_entity account;
        account.set<"handle">("local").set<"metadata">(R"({"enabled":true})");
        return ruvia::response::json(ruvia::project_fields_view<account_output>(account));
    }

    account_metadata metadata(ruvia::buffered_context&) {
        surface_account_entity local;
        local.set<"metadata">(R"({"plan":"owned after returning from the handler"})");
        return ruvia::project_fields_view<account_metadata>(local);
    }

    ruvia::task<account_metadata> deferred_metadata(ruvia::buffered_context& c) {
        auto result = metadata(c);
        co_await ruvia::yield(c.worker());
        co_return result;
    }

    ruvia::task<data_response<account_rows>> deferred(ruvia::buffered_context& c) {
        auto page = make_page();
        co_await ruvia::yield(c.worker());
        co_return page;
    }

    ruvia::task<projected_account> projected(ruvia::buffered_context& c) {
        auto result = [] {
            surface_account_entity local;
            local.set<"handle">("inline").set<"metadata">(R"({"n":1})").set<"audit_seq">(32);
            local.ensure<"department">().set<"title">("Ops");
            return ruvia::project_as<account_output>(std::move(local));
        }();
        co_await ruvia::yield(c.worker());
        co_return result;
    }

private:
    static data_response<account_rows> make_page() {
        account_rows rows;
        surface_account_entity account;
        account.set<"handle">("one").set_null<"metadata">();
        rows.push_back(std::move(account));
        data_response<account_rows> page;
        page.set<"data">(std::move(rows));
        return page;
    }
};

}  // namespace db_entity_interop_test

namespace {
using namespace ruvia;

template <typename r>
concept can_derive_db_options = requires(r&& x) { std::forward<r>(x).with_options(operation_options{}); };
template <typename r>
concept has_db_close = requires(r& x) { x.close(); };
struct sync_tx_fn final {
    int operator()(db_transaction&) const {
        return 1;
    }
};
struct sync_sp_fn final {
    int operator()() const {
        return 1;
    }
};
template <typename e, typename f, typename... options>
concept accepts_in_transaction = requires(const e& x, f fn, options... opts) { x.in_transaction(fn, opts...); };
template <typename t, typename f>
concept accepts_in_savepoint = requires(t& x, f fn) { x.in_savepoint("sp", fn); };

static_assert(can_derive_db_options<db_transaction&> && can_derive_db_options<const db_transaction&> && can_derive_db_options<db_transaction>);
static_assert(!has_db_close<db_client> && has_db_close<db_stream_result>);
static_assert(!accepts_in_transaction<db_executor, sync_tx_fn> && !accepts_in_savepoint<db_transaction, sync_sp_fn>);
using async_tx_fn = task<void> (*)(db_transaction&);
static_assert(accepts_in_transaction<db_executor, async_tx_fn, db_transaction_options>);
static_assert(!accepts_in_transaction<db_executor, async_tx_fn, operation_options>);
static_assert(!accepts_in_transaction<db_executor, async_tx_fn, db_transaction_options, operation_options>);

RUVIA_MODEL(ent_user, RUVIA_DB_TABLE("users"), RUVIA_REQUIRED_FIELD(id, int), RUVIA_OPTIONAL_FIELD(name, std::string, RUVIA_NULLABLE));
RUVIA_MODEL(user_patch,
    RUVIA_OPTIONAL_FIELD(id, int, RUVIA_INITIAL_VALUE(42)),
    RUVIA_OPTIONAL_FIELD(name, std::string, RUVIA_DEFAULT_VALUE("fallback"), RUVIA_NULLABLE));
RUVIA_MODEL(wide_numbers,
    RUVIA_OPTIONAL_FIELD(count, std::int64_t),
    RUVIA_OPTIONAL_FIELD(counts, model_array<std::int64_t>),
    RUVIA_OPTIONAL_FIELD(ratio, double),
    RUVIA_OPTIONAL_FIELD(ratios, model_array<double>));
RUVIA_MODEL(narrow_numbers, RUVIA_OPTIONAL_FIELD(count, std::uint8_t), RUVIA_OPTIONAL_FIELD(counts, model_array<std::uint8_t>), RUVIA_OPTIONAL_FIELD(ratio, float), RUVIA_OPTIONAL_FIELD(ratios, model_boxed_array<float>));
RUVIA_MODEL(floating_counts, RUVIA_REQUIRED_FIELD(count, double), RUVIA_REQUIRED_FIELD(counts, model_array<float>));
RUVIA_MODEL(ent_owned, RUVIA_DB_TABLE("owned"), RUVIA_REQUIRED_FIELD(text, std::string), RUVIA_REQUIRED_FIELD(values, model_array<std::optional<std::string>>));
RUVIA_MODEL(
    ent_numeric,
    RUVIA_DB_TABLE("numeric_input"),
    RUVIA_OPTIONAL_FIELD(signed_value, std::int32_t, RUVIA_NULLABLE),
    RUVIA_OPTIONAL_FIELD(unsigned_value, std::uint32_t, RUVIA_NULLABLE),
    RUVIA_OPTIONAL_FIELD(real_value, float, RUVIA_NULLABLE),
    RUVIA_OPTIONAL_FIELD(values, model_array<std::int32_t>),
    RUVIA_OPTIONAL_FIELD(optional_values, model_array<std::optional<std::int32_t>>),
    RUVIA_OPTIONAL_FIELD(real_values, model_array<float>));
RUVIA_MODEL(
    ent_numeric_wide_patch,
    RUVIA_OPTIONAL_FIELD(values, model_array<std::int64_t>),
    RUVIA_OPTIONAL_FIELD(optional_values, model_array<std::optional<std::int64_t>>),
    RUVIA_OPTIONAL_FIELD(real_values, model_array<double>));
#ifdef RUVIA_ENABLE_POSTGRESQL
RUVIA_MODEL(ent_text_rec, RUVIA_DB_TABLE("records"), RUVIA_REQUIRED_FIELD(v, std::string));
RUVIA_MODEL(ent_mapped_user, RUVIA_DB_TABLE("users"), RUVIA_REQUIRED_FIELD(id, int), RUVIA_REQUIRED_FIELD(name, std::string));
RUVIA_MODEL(
    ent_num_decode,
    RUVIA_DB_TABLE("numeric_decode"),
    RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(ratio, double),
    RUVIA_REQUIRED_FIELD(ratios, model_array<double>),
    RUVIA_REQUIRED_FIELD(counts, model_array<std::int64_t>));
using pg_text_array = std::vector<std::optional<std::string>>;
using pg_bigint_array = std::vector<std::int64_t>;
using pg_model_text_array = model_array<std::optional<std::string>>;
using pg_model_bigint_array = model_array<std::int64_t>;
RUVIA_MODEL(
    ent_pg_arrays,
    RUVIA_DB_TABLE("pg_array_round_trip"),
    RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK),
    RUVIA_OPTIONAL_FIELD(texts, pg_model_text_array, RUVIA_NULLABLE),
    RUVIA_REQUIRED_FIELD(numbers, pg_model_bigint_array));
#endif

template <typename result_type, typename source_type>
concept accepts_named_fallback = requires(const db_row& row, source_type&& value) {
    row.get_or<result_type>("missing", std::forward<source_type>(value));
};
template <typename result_type, typename source_type>
concept accepts_indexed_fallback = requires(const db_row& row, source_type&& value) {
    row.get_or<result_type>(0, std::forward<source_type>(value));
};

static_assert(!accepts_named_fallback<std::string_view, std::string>);
static_assert(!accepts_indexed_fallback<std::string_view, const std::string>);
static_assert(!accepts_named_fallback<byte_view, std::vector<std::byte>>);
static_assert(!accepts_indexed_fallback<byte_view, std::array<std::byte, 2>>);

TEST(Ruvia, db_row_missing_field_borrows_only_stable_defaults) {
    const db_row row;
    const std::string text{"a\0b", 3};
    const std::vector<std::byte> bytes{std::byte{0x17}, std::byte{0x42}};
    const auto name = row.get_or<std::string_view>("absent", text);
    const auto data = row.get_or<byte_view>(0, bytes);
    EXPECT_EQ(name, text);
    EXPECT_EQ(name.data(), text.data());
    EXPECT_EQ(data.data(), bytes.data());
    EXPECT_EQ(data.size(), bytes.size());
    EXPECT_EQ(row.get_or<std::string_view>(0, "literal"), "literal");
    EXPECT_EQ(row.get_or<std::string_view>(0, std::string_view(text)), text);
    EXPECT_EQ(row.get_or<byte_view>("missing", byte_view(bytes)).data(), bytes.data());
    EXPECT_EQ(row.get_or<std::string>(0, std::string("owned")), "owned");
}

TEST(Ruvia, db_entity_rvalue_transfer_reuses_payloads_and_outlives_both_sources) {
    using namespace db_entity_interop_test;
    const std::string handle(130, 'h'), display(150, 'd'), tag(140, 't');
    const auto text = R"({"handle":")" + handle + R"(","display":")" + display + R"(","avatar":"AQL/","metadata":{"active":true,"plan":"transfer"},"tags":[")" + tag + R"("],"limits":[3,9],"flags":[true,false],"audit_seq":41})";
    auto parsed = parse_json<account_transfer>(text);
    ASSERT_TRUE(parsed.has_value());
    const auto transferred = [](account_transfer patch) {
        const auto* name = patch.get<"handle">().data();
        const auto* label = patch.get<"display">().data();
        const auto* avatar = patch.get<"avatar">().data();
        const auto* raw = patch.get<"metadata">().view().data();
        const auto* first = patch.get<"tags">().front().data();
        const auto* limits = patch.get<"limits">().items().data();
        surface_account_entity account;
        account.set<"department_id">(11).set<"audit_seq">(42).clear_dirty();
        account.ensure<"department">().set<"id">(11).set<"title">(std::string(100, 'p'));
        const auto* title = account.get<"department">().get<"title">().data();
        apply_patch(account, std::move(patch));
        EXPECT_EQ(account.get<"handle">().data(), name);
        EXPECT_EQ(account.get<"display">().data(), label);
        EXPECT_EQ(account.get<"avatar">().data(), avatar);
        EXPECT_EQ(account.get<"metadata">().data(), raw);
        EXPECT_EQ(account.get<"tags">().front().data(), first);
        EXPECT_EQ(account.get<"limits">().items().data(), limits);
        EXPECT_EQ(account.get<"flags">(), model_array<bool>(std::vector<bool>{true, false}));
        EXPECT_FALSE(patch.has_value<"handle">());
        EXPECT_TRUE(account.is_dirty<"handle">() && !account.is_dirty<"audit_seq">());
        EXPECT_EQ(account.get<"audit_seq">(), 42);
        EXPECT_EQ(patch.get<"audit_seq">(), 41);

        const auto copy = project_fields<account_transfer>(account);
        EXPECT_NE(copy.get<"handle">().data(), name);
        EXPECT_NE(copy.get<"metadata">().view().data(), raw);
        auto result = project_fields<account_transfer>(std::move(account));
        EXPECT_EQ(result.get<"handle">().data(), name);
        EXPECT_EQ(result.get<"display">().data(), label);
        EXPECT_EQ(result.get<"avatar">().data(), avatar);
        EXPECT_EQ(result.get<"metadata">().view().data(), raw);
        EXPECT_EQ(result.get<"tags">().front().data(), first);
        EXPECT_EQ(result.get<"limits">().items().data(), limits);
        EXPECT_EQ(result.get<"department">().get<"title">().data(), title);
        EXPECT_FALSE(account.is_present<"handle">() || account.is_dirty<"handle">() || account.is_present<"department">());
        EXPECT_EQ(account.get<"department_id">(), 11);
        return result;
    }(std::move(*parsed));
    EXPECT_EQ(transferred.get<"handle">(), handle);
    EXPECT_EQ(transferred.get<"display">(), display);
    EXPECT_EQ(transferred.get<"tags">().front(), tag);
    EXPECT_EQ(transferred.get<"metadata">().get<bool>("active").take_value(), true);
    EXPECT_EQ(transferred.get<"department">().get<"title">(), std::string(100, 'p'));
    EXPECT_EQ(transferred.get<"avatar">().size(), 3U);
    EXPECT_EQ(transferred.get<"limits">().back(), 9);
    EXPECT_FALSE(transferred.get<"flags">().back());
}

TEST(Ruvia, db_model_patch_updates_only_fields_present_in_the_original_input) {
    ent_user target;
    target.set<"id">(7).set<"name">("original").clear_dirty();
    user_patch manual;
    manual.set_null<"name">();
    apply_patch(target, manual);
    EXPECT_EQ(target.get<"id">(), 7);
    EXPECT_TRUE(target.is_null<"name">() && target.is_dirty<"name">() && !target.is_dirty<"id">());
    target.set<"name">("original").clear_dirty();

    auto omitted = parse_json<user_patch>("{}");
    ASSERT_TRUE(omitted.has_value());
    ASSERT_TRUE(omitted->get<"name">() == "fallback" && !omitted->is_present<"name">());
    omitted->set<"id">(9);
    apply_patch(target, std::move(*omitted));
    EXPECT_EQ(target.get<"id">(), 9);
    EXPECT_EQ(target.get<"name">(), "original");
    EXPECT_TRUE(target.is_dirty<"id">() && !target.is_dirty<"name">());
    target.clear_dirty();

    auto supplied = parse_json<user_patch>(R"({"name":"input"})");
    ASSERT_TRUE(supplied.has_value());
    supplied->reset<"name">();
    apply_patch(target, *supplied);
    EXPECT_FALSE(target.is_dirty<"name">());
    supplied->set<"name">("normalized");
    apply_patch(target, *supplied);
    EXPECT_EQ(target.get<"name">(), "normalized");
    EXPECT_TRUE(target.is_dirty<"name">());
    target.clear_dirty();
    auto cleared = parse_json<user_patch>(R"({"name":null})");
    ASSERT_TRUE(cleared.has_value());
    apply_patch(target, std::move(*cleared));
    EXPECT_TRUE(target.is_null<"name">() && target.is_dirty<"name">());
    EXPECT_FALSE(target.is_dirty<"id">());

    // project_fields maps SQL NULL on non-RUVIA_NULLABLE optional fields to unset (or RUVIA_DEFAULT when declared).
    ent_user null_name_user;
    null_name_user.set<"id">(15).set_null<"name">();
    RUVIA_MODEL(user_optional_dto, RUVIA_REQUIRED_FIELD(id, std::int64_t), RUVIA_OPTIONAL_FIELD(name, std::string));
    RUVIA_MODEL(user_default_dto, RUVIA_REQUIRED_FIELD(id, std::int64_t), RUVIA_OPTIONAL_FIELD(name, std::string, RUVIA_DEFAULT_VALUE("guest")));
    const auto opt_dto = project_fields<user_optional_dto>(null_name_user);
    EXPECT_TRUE(opt_dto.get<"id">() == 15 && !opt_dto.has_value<"name">() && to_json(opt_dto) == R"({"id":15})");
    const auto def_dto = project_fields<user_default_dto>(null_name_user);
    EXPECT_TRUE(def_dto.get<"id">() == 15 && def_dto.get<"name">() == "guest");
}

TEST(Ruvia, db_entity_projection_checks_scalar_and_array_numeric_ranges_at_conversion) {
    const auto expect_range = [](auto convert) {
        EXPECT_THROW(convert(), std::out_of_range);
    };
    const auto check = [&](const wide_numbers& source) {
        expect_range([&] {
            (void)project_fields<narrow_numbers>(source);
        });
        expect_range([&] {
            (void)project_fields<narrow_numbers>(source.clone());
        });
        expect_range([&] {
            (void)project_fields_view<narrow_numbers>(source);
        });
        expect_range([&] {
            (void)to_json(project_as<narrow_numbers>(source.clone()));
        });
    };
    const auto maximum = (std::numeric_limits<double>::max)();
    wide_numbers numbers;
    for (const auto outside : {-1, 256}) {
        check(numbers.set<"count">(outside));
        check(numbers.reset<"count">().set<"counts">(model_array<std::int64_t>(std::vector<std::int64_t>{0, outside})));
        numbers.reset<"counts">();
    }
    for (const auto outside : {-maximum, maximum}) {
        check(numbers.set<"ratio">(outside));
        check(numbers.reset<"ratio">().set<"ratios">(model_array<double>(std::vector<double>{1, outside})));
        numbers.reset<"ratios">();
    }

    numbers.set<"count">(255)
        .set<"counts">(model_array<std::int64_t>(std::vector<std::int64_t>{0, 255}))
        .set<"ratio">(1.25)
        .set<"ratios">(model_array<double>(std::vector<double>{2.5, std::numeric_limits<double>::infinity()}));
    EXPECT_EQ(to_json(project_fields<narrow_numbers>(numbers)), R"({"count":255,"counts":[0,255],"ratio":1.25,"ratios":[2.5,null]})");
    const auto counts = project_fields<floating_counts>(std::move(numbers));
    EXPECT_EQ(counts.get<"count">(), 255.0);
    EXPECT_EQ(counts.get<"counts">().back(), 255.0F);
}

TEST(Ruvia, db_entity_rvalue_patch_rolls_back_earlier_moves_and_preserves_dirty_state) {
    using namespace db_entity_interop_test;
    surface_account_entity target;
    target.set<"handle">(std::string(96, 'a')).set_null<"department_id">().clear_dirty().set<"display">("dirty");
    const auto* before = target.get<"handle">().data();
    const auto* department = &target.ensure<"department">().set<"id">(13);
    // owns_model_address covers loaded extensions_ (relations), rejecting moving ancestor into child relation.
    EXPECT_THROW(target.ensure<"department">().ensure<"accounts">().push_back(std::move(target)), std::invalid_argument);
    auto bad = parse_json<checked_account_patch>(R"({"handle":"a replacement longer than the small string buffer","department_id":18446744073709551615})");
    ASSERT_TRUE(bad.has_value());
    EXPECT_THROW(apply_patch(target, std::move(*bad)), std::out_of_range);
    EXPECT_EQ(target.get<"handle">().data(), before);
    EXPECT_EQ(target.get<"handle">(), std::string(96, 'a'));
    EXPECT_EQ(&target.get<"department">(), department);
    EXPECT_TRUE(target.is_null<"department_id">() && target.is_dirty<"display">());
    EXPECT_FALSE(target.is_dirty<"handle">() || target.is_dirty<"department_id">());
    auto nullable = parse_json<surface_account_patch_dto>(R"({"avatar":null,"metadata":null})");
    ASSERT_TRUE(nullable.has_value());
    apply_patch(target, std::move(*nullable));
    EXPECT_TRUE(target.is_null<"avatar">() && target.is_dirty<"avatar">() && target.is_null<"metadata">());
    EXPECT_EQ(target.get<"handle">().data(), before);
}

TEST(Ruvia, db_entity_view_borrows_nested_text_spans_and_json_without_promoting_the_document) {
    using namespace db_entity_interop_test;
    surface_department_entity department;
    surface_account_entity account;
    model_array<std::string> init_tags;
    init_tags.emplace_back("net");
    init_tags.emplace_back("db");
    account.set<"handle">("inline").set<"display">(std::string(100, 'd')).set<"tags">(std::move(init_tags)).set<"metadata">(R"({"active":true,"plan":"nested"})").set_null<"department">();
    auto& accounts = department.ensure<"accounts">();
    accounts.push_back(std::move(account));
    const auto& row = accounts.front();
    {
        const auto result = project_fields_view<department_output>(department);
        const auto& item = result.get<"accounts">().front();
        EXPECT_EQ(item.get<"handle">().data(), row.get<"handle">().data());
        EXPECT_EQ(item.get<"display">().data(), row.get<"display">().data());
        EXPECT_EQ(item.get<"tags">().data(), row.get<"tags">().items().data());
        EXPECT_EQ(item.get<"metadata">().view().data(), row.get<"metadata">().data());
        const auto independent = project_fields_view<account_metadata>(row);
        EXPECT_NE(independent.get<"metadata">().view().data(), row.get<"metadata">().data());
        EXPECT_EQ(independent.get<"metadata">().view(), row.get<"metadata">());
        EXPECT_TRUE(item.is_null<"department">());
        EXPECT_EQ(item.get<"metadata">().get<bool>("active").take_value(), true);
    }
    const auto* raw = row.get<"metadata">().data();
    const auto owned = project_fields<department_transfer>(std::move(department));
    EXPECT_EQ(owned.get<"accounts">().front().get<"metadata">().view().data(), raw);
    EXPECT_TRUE(owned.get<"accounts">().front().is_null<"department">());
    EXPECT_FALSE(department.is_present<"accounts">());

    surface_account_entity partial;
    partial.set<"handle">("partial");
    const auto view = project_fields_view<account_output>(partial);
    EXPECT_EQ(to_json(view), R"({"handle":"partial"})");
    partial.set<"metadata">("[1,2]");
    EXPECT_THROW((void)project_fields_view<account_output>(partial), std::invalid_argument);
    partial.set<"metadata">("{");
    EXPECT_THROW((void)project_fields<account_transfer>(std::move(partial)), std::invalid_argument);

    surface_account_entity sized;
    sized.set<"limits">(model_array<std::int32_t>(std::vector<std::int32_t>{5}));
    EXPECT_THROW((void)project_fields_view<limits_output>(sized), std::out_of_range);
    sized.set<"limits">(model_array<std::int32_t>(std::vector<std::int32_t>{5, 7}));
    const auto pair = project_fields_view<limits_output>(sized);
    EXPECT_EQ(pair.get<"limits">().data(), sized.get<"limits">().items().data());
    EXPECT_EQ(to_json(pair), R"({"limits":[5,7]})");
}

TEST(Ruvia, db_entity_output_views_encode_rows_relations_and_raw_json_into_the_enclosing_document) {
    using namespace db_entity_interop_test;
    const auto document = [] {
        surface_account_entity account;
        account.set<"handle">("a\"b").set<"avatar">(std::vector<std::byte>{std::byte{0xff}}).set<"metadata">(R"(  {"ok":true}  )").set<"flags">(model_array<bool>(std::vector<bool>{false, true}));
        account.ensure<"department">().set<"title">("Ops");
        model_array<surface_account_entity> rows;
        rows.push_back(std::move(account));
        surface_account_entity other;
        other.set_null<"metadata">();
        rows.push_back(std::move(other));
        account_page response;
        response.set<"data">(rows).set<"current">(rows.back());
        EXPECT_EQ(response.get<"data">().data(), rows.data());
        EXPECT_EQ(&response.get<"current">().source(), &rows.back());
        std::string appended = "prefix:";
        append_json(appended, response);
        EXPECT_EQ(appended, R"(prefix:{"data":[{"handle":"a\"b","avatar":"/w==","metadata":{"ok":true},"flags":[false,true],"department":{"title":"Ops"}},{"metadata":null}],"current":{"metadata":null}})");
        mutable_json editable(response);
        EXPECT_EQ(editable.to_json_string(), std::string_view(appended).substr(7));
        if (auto* current = editable.find("current")) {
            current->set("handle", "updated");
            EXPECT_FALSE(rows.back().has_value<"handle">());
        } else {
            ADD_FAILURE() << "editable projection missing";
        }
        return json_value::from(response);
    }();
    const auto rows = document.get<model_array<json_object>>("data").take_value();
    ASSERT_TRUE(rows && rows->size() == 2U);
    const auto metadata = rows->front().get<json_object>("metadata").take_value();
    ASSERT_TRUE(metadata);
    EXPECT_EQ(metadata->get<bool>("ok").take_value(), true);
    EXPECT_EQ(document.view(), R"({"data":[{"handle":"a\"b","avatar":"/w==","metadata":{"ok":true},"flags":[false,true],"department":{"title":"Ops"}},{"metadata":null}],"current":{"metadata":null}})");
    surface_account_entity invalid;
    invalid.set<"metadata">("{} false");
    EXPECT_THROW((void)to_json(invalid), std::invalid_argument);
    EXPECT_THROW((void)json_value::from(invalid), std::invalid_argument);
    EXPECT_THROW((void)mutable_json(invalid), std::invalid_argument);

    // RUVIA_DB_TYPE(jsonb) without RUVIA_RAW_JSON encodes as a normal JSON string (decoupled).
    RUVIA_MODEL(sql_only_json_entity, RUVIA_DB_TABLE("sql_json"), RUVIA_REQUIRED_FIELD(payload, std::string, RUVIA_DB_TYPE(ruvia::db_data_type::jsonb)));
    sql_only_json_entity plain;
    plain.set<"payload">(R"({"a":1})");
    EXPECT_EQ(to_json(plain), R"({"payload":"{\"a\":1}"})");
}

TEST(Ruvia, db_entity_return_values_own_rows_and_only_project_selected_fields_at_encoding) {
    using namespace db_entity_interop_test;
    account_rows rows;
    for (const auto* name : {"ada", "lin"}) {
        surface_account_entity account;
        account.set<"handle">(name).set<"audit_seq">(99).set<"metadata">(R"({"n":2})");
        rows.push_back(std::move(account));
    }
    const auto* address = rows.data();
    data_response<account_rows> full;
    full.set<"data">(std::move(rows));
    EXPECT_EQ(full.get<"data">().data(), address);
    EXPECT_EQ(full, full.clone());
    EXPECT_EQ(mutable_json(full).to_json_string(), to_json(full));
    EXPECT_EQ(to_json(full), R"({"data":[{"handle":"ada","metadata":{"n":2},"audit_seq":99},{"handle":"lin","metadata":{"n":2},"audit_seq":99}]})");
    // Borrowed lvalue / span zero-copy projection without std::move:
    EXPECT_EQ(to_json(project_as<account_output>(full.get<"data">())), R"([{"handle":"ada","metadata":{"n":2}},{"handle":"lin","metadata":{"n":2}}])");
    EXPECT_EQ(to_json(project_as<account_output>(full.get<"data">().items().subspan(0, 1))), R"([{"handle":"ada","metadata":{"n":2}}])");
    data_response<projected_account_rows_view> borrowed_filtered;
    borrowed_filtered.set<"data">(full.get<"data">());
    EXPECT_EQ(to_json(borrowed_filtered), R"({"data":[{"handle":"ada","metadata":{"n":2}},{"handle":"lin","metadata":{"n":2}}]})");
    EXPECT_EQ(mutable_json(borrowed_filtered).to_json_string(), to_json(borrowed_filtered));

    data_response<model_projection<account_output, account_rows>> filtered;
    filtered.set<"data">(project_as<account_output>(std::move(full).take<"data">()));
    EXPECT_EQ(filtered.get<"data">().source().data(), address);
    EXPECT_FALSE(full.has_value<"data">());
    const auto result = json_value::from(filtered);
    EXPECT_EQ(result.view(), R"({"data":[{"handle":"ada","metadata":{"n":2}},{"handle":"lin","metadata":{"n":2}}]})");
    EXPECT_EQ(to_json(filtered.clone()), result.view());
    EXPECT_EQ(mutable_json(filtered).to_json_string(), result.view());
    filtered.set<"data">(account_rows{});
    EXPECT_EQ(to_json(filtered), R"({"data":[]})");

    surface_account_entity partial;
    partial.set<"metadata">("broken");
    const auto delayed = project_as<account_output>(std::move(partial));
    EXPECT_THROW((void)to_json(delayed), std::invalid_argument);
    data_response<surface_account_entity> single;
    single.set<"data">(surface_account_entity{}).ensure<"data">().set<"handle">("one");
    EXPECT_EQ(to_json(single), R"({"data":{"handle":"one"}})");
}

#ifdef RUVIA_ENABLE_REDIS
TEST(Ruvia, db_unified_model_combines_json_validation_sql_and_redis_end_to_end) {
    using namespace db_entity_interop_test;

    // 1. JSON parsing enforces declared validation rules and populates the unified model.
    const auto rejected = parse_json<unified_profile_model>(R"({"id":0,"handle":"","email":"not-an-email","score":101,"tier":"pro"})");
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.error().code(), model_parse_error::code_type::validation_failed);
    EXPECT_EQ(rejected.error().issues().size(), 4U);

    auto parsed = parse_json<unified_profile_model>(R"({"id":42,"handle":"ada","email":"ada@example.com","score":88,"tier":"pro","revision":1})");
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->get<"id">(), 42);
    EXPECT_EQ(parsed->get<"handle">(), "ada");
    EXPECT_EQ(parsed->get<"email">(), "ada@example.com");
    EXPECT_EQ(parsed->get<"score">(), 88);
    EXPECT_EQ(parsed->get<"tier">(), account_tier::pro);
    EXPECT_EQ(parsed->get<"revision">(), 1);
    EXPECT_EQ(to_json(*parsed), R"({"id":42,"handle":"ada","email":"ada@example.com","score":88,"tier":"pro","revision":1})");

    // 2. The exact same model works as a SQL db_entity and a Redis redis_entity.
    db_query q;
    q.select({db_column<unified_profile_model, "id">().select(), db_column<unified_profile_model, "handle">().select()})
        .from(db_table_name<unified_profile_model>())
        .where((db_column<unified_profile_model, "id">() == 42) && (db_column<unified_profile_model, "score">() >= 50));
#ifdef RUVIA_ENABLE_POSTGRESQL
    const auto stmt = q.compile(db_driver::postgresql);
    EXPECT_NE(stmt.sql().find(R"(FROM "unified_profiles")"), std::string_view::npos);
    EXPECT_EQ(stmt.params().size(), 2U);
#endif
    const auto rpred = (redis_column<unified_profile_model, "id">() == 42) && (redis_column<unified_profile_model, "score">().between(0, 100));
    EXPECT_FALSE(rpred.empty());
    EXPECT_EQ(redis_key_prefix<unified_profile_model>(), "unified:profile:");

    // 3. apply_patch updates present mutable fields and skips RUVIA_READ_ONLY.
    parsed->clear_dirty();
    auto patch = parse_json<unified_profile_patch>(R"({"handle":"grace","email":null,"score":95,"revision":999})");
    ASSERT_TRUE(patch.has_value());
    apply_patch(*parsed, std::move(*patch));
    EXPECT_EQ(parsed->get<"handle">(), "grace");
    EXPECT_TRUE(parsed->is_null<"email">() && parsed->is_dirty<"email">());
    EXPECT_EQ(parsed->get<"score">(), 95);
    EXPECT_EQ(parsed->get<"revision">(), 1);
    EXPECT_FALSE(parsed->is_dirty<"id">() || parsed->is_dirty<"revision">());

    // 4. project_fields and project_as (borrowed & owned) project from the unified model.
    const auto summary = project_fields<unified_profile_summary>(*parsed);
    EXPECT_EQ(summary.get<"id">(), 42);
    EXPECT_EQ(summary.get<"handle">(), "grace");
    EXPECT_TRUE(summary.is_null<"email">());
    EXPECT_EQ(to_json(project_as<unified_profile_public>(*parsed)), R"({"id":42,"handle":"grace","tier":"pro"})");
    const auto owned_projection = project_as<unified_profile_public>(parsed->clone());
    EXPECT_EQ(to_json(owned_projection), R"({"id":42,"handle":"grace","tier":"pro"})");
}
#endif

TEST(Ruvia, db_entity_http_views_survive_request_suspension_and_return_owned_responses) {
    using namespace db_entity_interop_test;
    test_app app;
    app.controller<account_view_controller>();
    const auto local = app.dispatch(test_request::get("/account-view"));
    EXPECT_EQ(local.body(), R"({"handle":"local","metadata":{"enabled":true}})");
    for (const auto* path : {"/account-metadata", "/account-metadata-async"}) {
        const auto response = app.dispatch(test_request::get(path));
        EXPECT_EQ(response.body(), R"({"metadata":{"plan":"owned after returning from the handler"}})");
    }
    const auto page = app.dispatch(test_request::get("/account-page"));
    EXPECT_EQ(page.status(), http_status::ok);
    EXPECT_EQ(page.header("Content-Type"), "application/json");
    EXPECT_EQ(page.body(), R"({"data":[{"handle":"one","metadata":null}]})");
    const auto projected = app.dispatch(test_request::get("/account-public"));
    EXPECT_EQ(projected.body(), R"({"handle":"inline","metadata":{"n":1},"department":{"title":"Ops"}})");
}

TEST(Ruvia, db_entity_state_numeric_overflow_json_patch_and_field_comparisons) {
    using namespace db_entity_interop_test;

    // 1. State tracking, scalar & array overflow preservation, representable boundaries, and ownership.
    ent_user u;
    EXPECT_FALSE(u.is_present<"id">());
    u.set<"id">(7).set_null<"name">();
    EXPECT_TRUE((std::as_const(u).get<"id">() == 7 && u.is_null<"name">() && db_table_name<ent_user>() == "users" && db_column<ent_user, "name">().name() == "name"));
    u.reset<"id">();
    EXPECT_FALSE(u.is_present<"id">());

    const auto hi_s = static_cast<std::int64_t>((std::numeric_limits<std::int32_t>::max)()) + 1;
    const auto lo_s = static_cast<std::int64_t>((std::numeric_limits<std::int32_t>::min)()) - 1;
    const auto hi_u = static_cast<std::uint64_t>((std::numeric_limits<std::uint32_t>::max)()) + 1;
    for (int st = 0; st != 3; ++st) {
        ent_numeric v;
        if (st == 1) {
            v.set_null<"signed_value">().set_null<"unsigned_value">().set_null<"real_value">();
        } else if (st == 2) {
            v.set<"signed_value">(7).set<"unsigned_value">(9).set<"real_value">(1.5);
        }
        EXPECT_THROW(v.set<"signed_value">(hi_s), std::out_of_range);
        EXPECT_THROW(v.set<"signed_value">(lo_s), std::out_of_range);
        EXPECT_THROW(v.set<"signed_value">((std::numeric_limits<std::uint64_t>::max)()), std::out_of_range);
        EXPECT_THROW(v.set<"unsigned_value">(-1), std::out_of_range);
        EXPECT_THROW(v.set<"unsigned_value">(hi_u), std::out_of_range);
        EXPECT_THROW(v.set<"real_value">((std::numeric_limits<double>::max)()), std::out_of_range);
        EXPECT_THROW(v.set<"real_value">(-(std::numeric_limits<double>::max)()), std::out_of_range);
        EXPECT_TRUE(v.is_present<"signed_value">() == (st != 0) && v.is_null<"signed_value">() == (st == 1));
        if (st == 2) {
            EXPECT_TRUE(v.get<"signed_value">() == 7 && v.get<"unsigned_value">() == 9U && v.get<"real_value">() == 1.5F);
        }
    }
    ent_numeric arr;
    arr.set<"values">(model_array<std::int32_t>(std::vector<std::int32_t>{11, 12}))
        .set<"optional_values">(model_array<std::optional<std::int32_t>>(std::vector<std::optional<std::int32_t>>{11, std::nullopt, 12}))
        .set<"real_values">(model_array<float>(std::vector<float>{1.5F, 2.5F}));
    {
        ent_numeric_wide_patch bad_values, bad_opt_values, bad_real_values;
        bad_values.set<"values">(model_array<std::int64_t>(std::vector<std::int64_t>{42, hi_s}));
        bad_opt_values.set<"optional_values">(model_array<std::optional<std::int64_t>>(std::vector<std::optional<std::int64_t>>{42, std::nullopt, hi_s}));
        bad_real_values.set<"real_values">(model_array<double>(std::vector<double>{0.5, (std::numeric_limits<double>::max)()}));
        EXPECT_THROW(apply_patch(arr, bad_values), std::out_of_range);
        EXPECT_THROW(apply_patch(arr, bad_opt_values), std::out_of_range);
        EXPECT_THROW(apply_patch(arr, bad_real_values), std::out_of_range);
    }
    EXPECT_TRUE(arr.get<"values">() == model_array<std::int32_t>(std::vector<std::int32_t>{11, 12}) && arr.get<"optional_values">().size() == 3U && arr.get<"real_values">() == model_array<float>(std::vector<float>{1.5F, 2.5F}));
    model_array<float> narrowed_reals;
    narrowed_reals.emplace_back(std::int64_t{-7});
    narrowed_reals.emplace_back(std::int64_t{9});
    arr.set<"signed_value">(static_cast<std::int64_t>((std::numeric_limits<std::int32_t>::min)()))
        .set<"signed_value">(static_cast<std::uint64_t>((std::numeric_limits<std::int32_t>::max)()))
        .set<"unsigned_value">(static_cast<std::uint64_t>((std::numeric_limits<std::uint32_t>::max)()))
        .set<"real_value">(std::numeric_limits<double>::infinity())
        .set<"real_values">(std::move(narrowed_reals));
    const auto ajson = to_json(arr);
    EXPECT_TRUE(arr.get<"signed_value">() == (std::numeric_limits<std::int32_t>::max)() && arr.get<"real_value">() == std::numeric_limits<float>::infinity() && ajson.find(R"("real_value":null)") != std::string::npos && ajson.find(R"("real_values":[-7,9])") != std::string::npos);

    ent_owned owned;
    {
        std::string txt(200, 'x');
        model_array<std::optional<std::string>> vals;
        vals.emplace_back(std::string(200, 'y'));
        vals.emplace_back(std::nullopt);
        owned.set<"text">(std::move(txt)).set<"values">(std::move(vals));
    }
    EXPECT_TRUE(owned.get<"text">() == std::string(200, 'x') && owned.get<"values">()[0] == std::string(200, 'y'));
    owned.reset<"text">().reset<"values">();
    EXPECT_FALSE(owned.is_present<"text">() || owned.is_present<"values">());

    // 2. Rich types JSON, clone, transactional patch rollback, DTO conversion, and field comparisons.
    const uuid id("018f3b5c-7d8e-7000-8000-aabbccddeeff");
    const decimal bal("12345.67");
    const civil_date joined{std::chrono::year{2026}, std::chrono::month{5}, std::chrono::day{19}};
    const utc_microseconds updated = std::chrono::sys_days{joined} + std::chrono::hours{12} + std::chrono::microseconds{500};
    const std::array<std::byte, 3> raw_av{std::byte{0x01}, std::byte{0x02}, std::byte{0xff}};
    surface_account_entity acc;
    model_array<std::string> init_tags;
    init_tags.emplace_back("core");
    init_tags.emplace_back("http");
    acc.set<"id">(id).set<"department_id">(7).set<"handle">("bob").set<"tier">(account_tier::pro).set<"balance">(bal).set<"joined_on">(joined).set<"updated_at">(updated).set<"avatar">(byte_view(raw_av)).set<"metadata">(R"({"theme":"dark","beta":true})").set<"tags">(std::move(init_tags)).set<"audit_seq">(99);
    acc.ensure<"department">().set<"id">(7).set<"title">("Platform");

    auto cloned = acc.clone();
    const auto json_out = to_json(cloned);
    for (const std::string_view tok : {R"("metadata":{"theme":"dark","beta":true})", R"("department":{"id":7,"title":"Platform"})", R"("balance":"12345.67")", R"("avatar":"AQL/")", R"("id":"018f3b5c-7d8e-7000-8000-aabbccddeeff")", R"("joined_on":"2026-05-19")", R"("updated_at":"2026-05-19T12:00:00.000500Z")"}) {
        EXPECT_NE(json_out.find(tok), std::string::npos) << tok;
    }
    model_array<surface_account_summary> summaries;
    surface_account_summary sum;
    sum.set<"handle">("bob").set<"balance">(bal);
    summaries.push_back(std::move(sum));
    EXPECT_EQ(to_json(summaries), R"([{"handle":"bob","balance":"12345.67"}])");

    cloned.set<"handle">(std::string(128, 'h'));
    const char* const hptr = cloned.get<"handle">().data();
    const auto* const dptr = &cloned.get<"department">();
    auto bad = parse_json<bad_null_patch>(R"({"balance":"999.99","handle":null})");
    ASSERT_TRUE(bad.has_value());
    EXPECT_THROW(apply_patch(cloned, *bad), std::invalid_argument);
    EXPECT_TRUE(cloned.get<"balance">() == bal && cloned.get<"handle">().data() == hptr && &cloned.get<"department">() == dptr);

    auto good = parse_json<surface_account_patch_dto>(R"({"tier":"enterprise","avatar":null,"metadata":{"theme":"light"},"tags":["v2"],"audit_seq":555})");
    ASSERT_TRUE(good.has_value());
    apply_patch(cloned, *good);
    EXPECT_TRUE(cloned.get<"handle">().data() == hptr && cloned.get<"tier">() == account_tier::enterprise && cloned.is_null<"avatar">() && cloned.get<"metadata">() == R"({"theme":"light"})" && cloned.get<"tags">().size() == 1U && cloned.get<"tags">().front() == "v2" && cloned.get<"audit_seq">() == 99);

    const auto dto = project_fields<surface_account_dto>(cloned);
    ASSERT_TRUE(dto.get<"id">() == id && dto.is_null<"avatar">() && dto.has_value<"metadata">() && dto.has_value<"department">());
    const auto theme = dto.get<"metadata">().get<std::string>("theme");
    EXPECT_TRUE(theme.value() == "light" && dto.get<"department">().get<"title">() == "Platform");

    db_query q, lit;
    q.select({db_column<surface_account_entity, "handle">("a").select()}).from("accounts", "a").where((db_column<surface_account_entity, "handle">("a") == "bob") && (db_column<surface_account_entity, "department_id">("a") == db_column<surface_department_entity, "id">("d")) && (db_column<surface_account_entity, "avatar">("a") != byte_view(raw_av)));
    lit.select({db_expr::value(byte_view(raw_av)).as("raw")});
#ifdef RUVIA_ENABLE_POSTGRESQL
    const auto pgc = q.compile(db_driver::postgresql), pgl = lit.compile(db_driver::postgresql, db_parameter_mode::literal);
    EXPECT_TRUE(pgc.sql().find(R"("a"."department_id" = "d"."id")") != std::string_view::npos && pgc.params().size() == 2U && pgc.params()[1].type() == db_value_type::bytes && pgl.sql() == R"(SELECT E'\\x0102ff'::bytea AS "raw")");
#endif
#ifdef RUVIA_ENABLE_MARIADB
    const auto ml = lit.compile(db_driver::mariadb, db_parameter_mode::literal);
    EXPECT_NE(ml.sql().find("X'0102ff'"), std::string_view::npos);
#endif
}

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_postgresql_live_arrays_intervals_and_cursors) {
    using namespace std::chrono;

    // 1. Live arrays & text[] fallback on RUVIA_PG_ARRAY_PORT.
    if (const auto cfg = test::live_db_config("RUVIA_PG_ARRAY_PORT", db_driver::postgresql)) {
        test::run_db_client(*cfg, {}, [](db_client& connected) -> task<void> {
            const auto db = connected.executor().with_options({.timeout_ = seconds(5)});
            co_await db.in_transaction([](db_transaction& tx) -> task<void> {
                (void)co_await tx.execute("CREATE TEMP TABLE pg_array_round_trip (id bigint PRIMARY KEY, texts text[], numbers bigint[] NOT NULL) ON COMMIT DROP");
                auto repo = tx.repository<ent_pg_arrays>();
                constexpr auto lo = (std::numeric_limits<std::int64_t>::min)(), hi = (std::numeric_limits<std::int64_t>::max)();
                const pg_text_array texts{std::nullopt, "NULL", "null", "", R"(a\"b)", R"(\\)", ",", "{text}", " \t "};
                const pg_bigint_array nums{lo, -4294967297LL, 4294967297LL, hi};
                pg_model_text_array model_texts;
                model_texts.reserve(texts.size());
                for (const auto& item : texts) {
                    if (item) {
                        model_texts.emplace_back(*item);
                    } else {
                        model_texts.emplace_back(std::nullopt);
                    }
                }
                const pg_model_bigint_array model_nums{std::vector<std::int64_t>(nums)};
                ent_pg_arrays row;
                row.set<"id">(lo).set<"texts">(model_texts).set<"numbers">(model_nums);
                EXPECT_EQ((co_await repo.insert(row)).affected_rows(), 1U);
                row.set<"id">(0).set<"texts">(pg_model_text_array{}).set<"numbers">(pg_model_bigint_array{});
                EXPECT_EQ((co_await repo.insert(row)).affected_rows(), 1U);
                row.set<"id">(hi).set_null<"texts">();
                EXPECT_EQ((co_await repo.insert(row)).affected_rows(), 1U);
                auto q = repo.query_builder();
                q.order_by(db_column<ent_pg_arrays, "id">().asc());
                const auto rows = co_await q.get_many();
                EXPECT_TRUE(rows.size() == 3U && rows[0].has_value<"texts">() && rows[0].get<"texts">() == model_texts && rows[0].get<"numbers">() == model_nums && rows[1].has_value<"texts">() && rows[1].get<"texts">().empty() && rows[2].is_null<"texts">());
                q.select({"id"});
                EXPECT_EQ(co_await q.get_scalars<std::int64_t>(), (std::vector<std::int64_t>{lo, 0, hi}));
                q.select({"numbers"});
                EXPECT_EQ(co_await q.get_scalars<pg_bigint_array>(), (std::vector<pg_bigint_array>{nums, {}, {}}));
                auto nq = repo.query_builder();
                nq.select({"texts"}).where(db_column<ent_pg_arrays, "id">() == hi);
                EXPECT_FALSE(co_await nq.get_scalar<pg_text_array>());
                const auto raw = co_await nq.get_raw_many();
                EXPECT_FALSE(decode_db_field<std::optional<pg_text_array>>(raw.front().at("texts")));
                EXPECT_THROW((void)decode_db_field<pg_text_array>(raw.front().at("texts")), conversion_error);
                co_await tx.commit();
            });
            constexpr std::string_view sql = "SELECT $1::text::text[] AS na, $1::text AS tf";
            const auto chk = [](const db_rows& r, const pg_text_array& e) {
                EXPECT_TRUE(r.size() == 1U && decode_db_field<pg_text_array>(r.front().at("na")) == e && decode_db_field<pg_text_array>(r.front().at("tf")) == e);
            };
            chk(co_await db.query(sql, "{ \tNuLl , \"NULL\" , \"\" , \"a,b\" , two words , \" \t \" , \\ lead\\  , end\\  , N\\uLl }"), {std::nullopt, "NULL", "", "a,b", "two words", " \t ", " lead ", "end ", "NuLl"});
            chk(co_await db.query(sql, " \n{ \t }\r "), {});
            for (const std::string_view lit : {"[0:1] \t=  {one,two}", "[-2:-1]=  {one,two}", "[+0:+1]={one,two}", "[+2] = \n{one,two}"}) {
                chk(co_await db.query(sql, lit), {"one", "two"});
            }
            const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", sql);
            EXPECT_TRUE(!plans.empty() && plans.front().at("executions").as<std::int64_t>().value_or(0) >= 2);
        });
    } else {
        GTEST_SKIP() << "Set RUVIA_PG_ARRAY_PORT";
    }

    // 2. Mixed-sign interval math across IntervalStyles on RUVIA_PG_PREPARED_PORT.
    if (const auto cfg = test::live_db_config("RUVIA_PG_PREPARED_PORT", db_driver::postgresql)) {
        constexpr std::string_view sel = "SELECT EXTRACT(EPOCH FROM $1::interval) AS secs, DATE '2024-01-31' + $1::interval AS shifted";
        const std::array samples{
            std::tuple{std::string_view("1 mon -2 days -3661.125 seconds"), decimal("2415538.875"), sys_days(year{2024} / 2 / 26) + hours{22} + minutes{58} + seconds{58} + milliseconds{875}},
            std::tuple{std::string_view("-1 mon +3 days +3661.875 seconds"), decimal("-2329138.125"), sys_days(year{2024} / 1 / 3) + hours{1} + minutes{1} + seconds{1} + milliseconds{875}},
        };
        test::run_db_client(*cfg, {}, [&](db_client& connected) -> task<void> {
            const auto db = connected.executor().with_options({.timeout_ = seconds(5)});
            (void)co_await db.execute("SET DateStyle = 'ISO, MDY'");
            (void)co_await db.execute("SET plan_cache_mode = 'force_generic_plan'");
            for (const std::string_view style : {"postgres", "postgres_verbose", "sql_standard", "iso_8601"}) {
                (void)co_await db.query("SELECT set_config('IntervalStyle', $1, false)", style);
                for (const auto& [in, s, sh] : samples) {
                    const auto r = co_await db.query(sel, in);
                    EXPECT_TRUE(r.size() == 1U && decode_db_field<decimal>(r.front().at("secs")) == s && decode_db_field<utc_microseconds>(r.front().at("shifted")) == sh);
                }
            }
            const auto plans = co_await db.query("SELECT generic_plans AS n FROM pg_prepared_statements WHERE statement = $1", sel);
            EXPECT_TRUE(!plans.empty() && plans.front().at("n").as<std::int64_t>().value_or(0) >= 6);
        });
    }

    // 3. Cursors (SCROLL / NO SCROLL, MOVE FORWARD/BACKWARD, empty/NULL fetch, overflow guard) on RUVIA_PG_CURSOR_PORT.
    if (const auto cfg = test::live_db_config("RUVIA_PG_CURSOR_PORT", db_driver::postgresql)) {
        test::run_db_client(*cfg, {}, [](db_client& connected) -> task<void> {
            constexpr std::string_view name = "Batch \"Cursor";
            constexpr auto max_cnt = static_cast<std::uint64_t>((std::numeric_limits<std::int32_t>::max)());
            const auto expect_vals = [](const db_rows& rows, std::initializer_list<int> vals) {
                EXPECT_EQ(rows.size(), vals.size());
                if (rows.size() == vals.size()) {
                    auto it = vals.begin();
                    for (const auto& r : rows) {
                        EXPECT_EQ(r.at("v").as<int>(), *it++);
                    }
                }
            };
            const auto db = connected.executor().with_options({.timeout_ = seconds(5)});
            co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
                for (const int base : {10, 20}) {
                    const std::array params{db_value(base), db_value(2)};
                    co_await pg_declare_cursor(tx, name, "SELECT $1::integer + s.i * EXTRACT(DAY FROM make_interval(\"days\" => $2::integer))::integer AS v FROM generate_series(0, 4) AS s(i) ORDER BY s.i", params, pg_cursor_scroll::scroll);
                    expect_vals(co_await pg_fetch_cursor(tx, name, 0), {});
                    expect_vals(co_await pg_fetch_cursor(tx, name, 2), {base, base + 2});
                    expect_vals(co_await pg_fetch_cursor(tx, name, 0), {base + 2});
                    EXPECT_EQ((co_await tx.execute("MOVE FORWARD 2 FROM \"Batch \"\"Cursor\"")).affected_rows(), 2U);
                    expect_vals(co_await pg_fetch_cursor(tx, name, 0), {base + 6});
                    EXPECT_THROW((void)pg_fetch_cursor(tx, name, max_cnt + 1), std::invalid_argument);
                    expect_vals(co_await pg_fetch_cursor(tx, name, max_cnt), {base + 8});
                    EXPECT_EQ((co_await tx.execute("MOVE BACKWARD 2 FROM \"Batch \"\"Cursor\"")).affected_rows(), 2U);
                    expect_vals(co_await pg_fetch_cursor(tx, name, 0), {base + 6});
                    co_await pg_close_cursor(tx, name);
                }
                co_await pg_declare_cursor(tx, name, "SELECT label, flag FROM (VALUES (1, ''::text, true), (2, NULL::text, false)) AS v(i, label, flag) ORDER BY i", std::span<const db_value>{}, pg_cursor_scroll::scroll);
                const auto e0 = co_await pg_fetch_cursor(tx, name, 0);
                EXPECT_TRUE(e0.empty() && std::ranges::equal(e0.column_names(), std::array<std::string_view, 2>{"label", "flag"}));
                const auto ch = co_await pg_fetch_cursor(tx, name, 2);
                EXPECT_TRUE(ch.size() == 2U && ch[0].at("label").raw_text() == "" && ch[1].at("label").is_null() && (co_await pg_fetch_cursor(tx, name, 0)).size() == 1U && (co_await pg_fetch_cursor(tx, name)).empty());
                co_await pg_close_cursor(tx, name);
                co_await tx.commit();
            });
            co_await db.in_transaction([&](db_transaction& fwd) -> task<void> {
                co_await pg_declare_cursor(fwd, name, "SELECT v FROM generate_series(1, 3) AS s(v) ORDER BY v");
                expect_vals(co_await pg_fetch_cursor(fwd, name), {1});
                (void)co_await fwd.execute("MOVE FORWARD 1 FROM \"Batch \"\"Cursor\"");
                expect_vals(co_await pg_fetch_cursor(fwd, name), {3});
                try {
                    (void)co_await fwd.execute("MOVE BACKWARD 1 FROM \"Batch \"\"Cursor\"");
                    ADD_FAILURE();
                } catch (const db_error& e) {
                    EXPECT_EQ(e.sqlstate(), "55000");
                }
                if (fwd.active()) {
                    co_await fwd.rollback();
                }
            });
        });
    }
}

TEST(Ruvia, db_postgresql_live_clock_precision_local_tz_and_repeatable_read_snapshot) {
    using namespace std::chrono;
    auto cfg = test::live_db_config("RUVIA_PG_TRANSACTION_PORT", db_driver::postgresql);
    if (!cfg) {
        GTEST_SKIP() << "Set RUVIA_PG_TRANSACTION_PORT to an isolated PostgreSQL instance (database, user and password: ruvia)";
    }
    cfg->command_timeout_ = seconds(5);
    decltype(auto) io = test::new_test_io_context();
    worker_attachment att(io);
    db_client writer_c(att.worker(), *cfg), reader_c(att.worker(), *cfg);
    test::drive_backend_client(att, writer_c, [&](db_client& cw) -> task<void> {
        const auto writer = cw.executor();
        const auto wp = co_await writer.query("SELECT pg_backend_pid() AS pid");
        const auto wpid = wp.front().at("pid").as<int>().value();
        const auto table = "public.ruvia_snapshot_" + std::to_string(wpid);
        (void)co_await writer.execute("CREATE TABLE " + table + " AS SELECT 10 AS value");
        auto run_reader = [&](db_client& cr) -> task<void> {
            const auto db = cr.executor();
            (void)co_await db.execute("SET DateStyle = 'ISO, MDY'");
            (void)co_await db.execute("SET TIME ZONE 'UTC'");
            (void)co_await db.execute("SET SESSION CHARACTERISTICS AS TRANSACTION ISOLATION LEVEL READ COMMITTED, READ WRITE");

            // 1. TIME(3)/TIMETZ(4) rounding + TIMESTAMPTZ SET LOCAL TIME ZONE.
            constexpr std::string_view clock_sql = "SELECT lc, zc, $1::date + lc AS plain, $1::date + zc AS zoned FROM (VALUES (0, time(3) '07:08:09.123550', timetz(4) '07:08:09.123550-00:00:30'), (1, time(3) '10:11:59.999600', timetz(4) '10:11:59.999960+00:00:30')) AS s(pos, lc, zc) ORDER BY pos";
            constexpr civil_date date = year{2024} / 2 / 29;
            constexpr auto day = sys_days{date};
            const auto chk_clk = [=](const db_row& r, std::size_t i) {
                EXPECT_EQ(r.at("lc").as<std::string>(), i == 0 ? "07:08:09.124" : "10:12:00");
                EXPECT_EQ(r.at("zc").as<std::string>(), i == 0 ? "07:08:09.1236-00:00:30" : "10:12:00+00:00:30");
                EXPECT_EQ(r.at("plain").as<utc_microseconds>(), i == 0 ? day + hours{7} + minutes{8} + seconds{9} + milliseconds{124} : day + hours{10} + minutes{12});
                EXPECT_EQ(r.at("zoned").as<utc_microseconds>(), i == 0 ? day + hours{7} + minutes{8} + seconds{39} + microseconds{123600} : day + hours{10} + minutes{11} + seconds{30});
            };
            for (int e = 0; e < 3; ++e) {
                const auto rows = co_await db.query(clock_sql, date);
                if (rows.size() == 2U) {
                    chk_clk(rows[0], 0);
                    chk_clk(rows[1], 1);
                }
            }
            auto st = co_await db.query_stream(clock_sql, date);
            for (std::size_t i = 0; i < 2; ++i) {
                const auto r = co_await st.read();
                EXPECT_TRUE(r.has_value());
                if (r) {
                    chk_clk(*r, i);
                }
            }
            EXPECT_FALSE(co_await st.read());

            constexpr std::string_view tz_sql = "SELECT $1::timestamptz AS b, $2::text::timestamptz AS o, $1::timestamptz::text AS bt, $2::text::timestamptz::text AS ot";
            constexpr auto modern = sys_days{year{2024} / 2 / 29} + microseconds{123456}, pre = utc_microseconds{} - microseconds{1};
            constexpr std::string_view pos = "2024-02-29 05:30:00.123456+05:30", neg = "1969-12-31 20:29:59.999999-03:30";
            const auto chk_tz = [](const db_rows& rows, utc_microseconds inst, std::string_view local) {
                const auto utc = format_rfc3339_utc(inst, rfc3339_subsecond_precision::microseconds);
                EXPECT_TRUE(rows.size() == 1U && rows.front().at("b").as<std::string>() == utc && rows.front().at("b").as<utc_microseconds>() == inst && rows.front().at("b").as<ruvia::utc_seconds>() == floor<seconds>(inst) && rows.front().at("o").as<utc_microseconds>() == inst && rows.front().at("bt").raw_text() == local && rows.front().at("ot").raw_text() == local);
            };
            chk_tz(co_await db.query(tz_sql, modern, pos), modern, "2024-02-29 00:00:00.123456+00");
            co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
                (void)co_await tx.execute("SET LOCAL TIME ZONE INTERVAL '+05:30' HOUR TO MINUTE");
                chk_tz(co_await tx.query(tz_sql, modern, pos), modern, pos);
                chk_tz(co_await tx.query(tz_sql, pre, neg), pre, "1970-01-01 05:29:59.999999+05:30");
                co_await tx.rollback();
            });
            co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
                (void)co_await tx.execute("SET LOCAL TIME ZONE INTERVAL '-03:30' HOUR TO MINUTE");
                chk_tz(co_await tx.query(tz_sql, pre, neg), pre, neg);
                co_await tx.commit();
            });
            chk_tz(co_await db.query(tz_sql, modern, pos), modern, "2024-02-29 00:00:00.123456+00");

            // 2. Read-only REPEATABLE READ snapshot survives savepoint release after concurrent commit.
            const auto rp = co_await db.query("SELECT pg_backend_pid() AS pid");
            const auto rpid = rp.front().at("pid").as<int>().value();
            EXPECT_NE(rpid, wpid);
            const auto sel = "SELECT value, pg_backend_pid() AS pid, current_setting('transaction_isolation') AS iso, current_setting('transaction_read_only') = 'on' AS ro FROM " + table;
            const auto upd = "UPDATE " + table + " SET value = $1";
            const auto chk_snap = [rpid](const db_rows& r, int v, std::string_view iso, bool ro) {
                EXPECT_TRUE(r.size() == 1U && r.front().at("value").as<int>() == v && r.front().at("pid").as<int>() == rpid && r.front().at("iso").as<std::string_view>() == iso && r.front().at("ro").as<bool>() == ro);
            };
            co_await db.in_transaction([&](db_transaction& snap) -> task<void> {
                chk_snap(co_await snap.query(sel), 10, "repeatable read", true);
                co_await snap.savepoint("before_write");
                try {
                    (void)co_await snap.execute(upd, 99);
                    ADD_FAILURE();
                } catch (const db_error& e) {
                    EXPECT_EQ(e.sqlstate(), "25006");
                }
                co_await snap.rollback_to_savepoint("before_write");
                co_await writer.in_transaction([&](db_transaction& ch) -> task<void> {
                    EXPECT_EQ((co_await ch.execute(upd, 20)).affected_rows(), 1U);
                    co_await ch.commit();
                });
                co_await snap.release_savepoint("before_write");
                chk_snap(co_await snap.query(sel), 10, "repeatable read", true);
                co_await snap.commit();
            }, {.isolation_ = db_transaction_isolation::repeatable_read, .access_mode_ = db_transaction_access_mode::read_only});
            co_await db.in_transaction([&](db_transaction& fresh) -> task<void> {
                chk_snap(co_await fresh.query(sel), 20, "read committed", false);
                (void)co_await fresh.execute(upd, 30);
                co_await fresh.rollback();
            });
            chk_snap(co_await db.query(sel), 20, "read committed", false);
        };
        std::exception_ptr failure;
        try {
            co_await test::exercise_backend_client(reader_c, run_reader);
        } catch (...) {
            failure = std::current_exception();
        }
        (void)co_await writer.execute("DROP TABLE " + table);
        if (failure) {
            std::rethrow_exception(failure);
        }
    });
}

TEST(Ruvia, db_postgresql_offline_decode_mapping_and_column_lookup_errors) {
    using peer_type = test::backend_startup_peer;
    const std::string long_name(128, 'n');
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
        {{.column_ = "val", .rows_ = {"nan"}}, {.column_ = "val", .rows_ = {"-infinity"}}, {.column_ = "val", .rows_ = {"999999999999999999999abc"}}, {.column_ = "val", .rows_ = {"999999999999999999999"}}, {.column_ = "ratios", .type_ = 1022, .rows_ = {"{nan}"}}, {.column_ = "counts", .type_ = 1016, .rows_ = {"{999999999999999999999abc}"}}, {.column_ = "counts", .type_ = 1016, .rows_ = {"{999999999999999999999}"}}, {.column_ = "val", .rows_ = {"9999-12-31 23:59:59.999999+00"}}, {.columns_ = {"name", "id", "ignored"}, .values_ = {{long_name, "7", "extra"}}}, {.column_ = "values", .rows_ = {R"({"comma,quote\"slash\\",NULL,"NULL"})"}}, {.rows_ = {""}, .null_rows_ = {true}}, {.column_ = "id", .rows_ = {"8"}}, {.columns_ = {"id", "id", "name"}, .values_ = {{"1", "2", "alice"}}}});
    test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
        const auto db = c.executor();
        const auto chk_err = [](auto fn, conversion_error::code_type code) {
            try {
                fn();
                ADD_FAILURE();
            } catch (const conversion_error& e) {
                EXPECT_EQ(e.code(), code);
            }
        };
        for (int i = 0; i < 2; ++i) {
            const auto r = co_await db.query("SELECT 1 AS val");
            chk_err([&] {
                (void)r.front().at("val").as<double>();
            }, conversion_error::code_type::invalid_format);
            chk_err([&] {
                (void)r.front().at("val").as<float>();
            }, conversion_error::code_type::invalid_format);
        }
        for (const auto code : {conversion_error::code_type::invalid_format, conversion_error::code_type::out_of_range}) {
            const auto r = co_await db.query("SELECT 1 AS val");
            chk_err([&] {
                (void)r.front().at("val").as<std::int64_t>();
            }, code);
        }
        auto repo = db.repository<ent_num_decode>();
        for (const auto& [col, code] : {std::pair{"ratios", conversion_error::code_type::invalid_format}, std::pair{"counts", conversion_error::code_type::invalid_format}, std::pair{"counts", conversion_error::code_type::out_of_range}}) {
            try {
                auto qb = repo.query_builder("n");
                qb.select({col});
                (void)co_await qb.get_many();
                ADD_FAILURE();
            } catch (const conversion_error& e) {
                EXPECT_EQ(e.code(), code);
            }
        }
        const auto ts_r = co_await db.query("SELECT 1 AS val");
        EXPECT_EQ(format_rfc3339_utc(*ts_r.front().at("val").as<utc_microseconds>(), rfc3339_subsecond_precision::microseconds), "9999-12-31T23:59:59.999999Z");
        std::optional<ent_mapped_user> owned;
        {
            const auto rows = co_await db.query("SELECT name, id, ignored FROM users");
            owned.emplace(decode_db_row<ent_mapped_user>(rows.front()));
            const auto dec = decode_db_rows<ent_mapped_user>(rows);
            EXPECT_EQ(dec[0].get<"name">(), long_name);
        }
        EXPECT_TRUE(owned->get<"id">() == 7 && owned->get<"name">() == long_name);
        const auto arr_r = co_await db.query("SELECT values FROM arrays");
        EXPECT_EQ(decode_db_field<pg_text_array>(arr_r.front().at("values")), (pg_text_array{R"(comma,quote"slash\)", std::nullopt, "NULL"}));
        const auto null_r = co_await db.query("SELECT NULL AS v");
        EXPECT_FALSE(decode_db_field<std::optional<std::string>>(null_r.front().at("v")));
        chk_err([&] {
            (void)decode_db_field<int>(null_r.front().at("v"));
        }, conversion_error::code_type::unexpected_null);
        const auto miss_r = co_await db.query("SELECT id FROM users");
        chk_err([&] {
            (void)decode_db_row<ent_mapped_user>(miss_r.front());
        }, conversion_error::code_type::missing_column);
        const auto dup_r = co_await db.query("SELECT id, id, name FROM users");
        const auto& row = dup_r.front();
        EXPECT_TRUE(row.find("name").status_ == unique_lookup_status::found && row.find("id").status_ == unique_lookup_status::repeated && row.find("missing").status_ == unique_lookup_status::absent);
        chk_err([&] {
            (void)decode_db_row<ent_mapped_user>(row);
        }, conversion_error::code_type::invalid_format);
    });
}
#endif

#ifdef RUVIA_ENABLE_MARIADB
TEST(Ruvia, db_mariadb_float_narrowing_and_savepoint_recovery) {
    using namespace std::chrono_literals;
    using peer_type = test::backend_startup_peer;

    // 1. Float narrowing rejects underflow, preserves subnormal & signed zero.
    {
        constexpr std::array vals{1e-300, -1e-300, 1e-45, 0.0, -0.0};
        peer_type::maria_reply prep{.columns_ = {{.type_ = 5, .length_ = 22}}};
        for (const auto v : vals) {
            const auto bits = std::bit_cast<std::uint64_t>(v);
            std::string b(8, '\0');
            for (std::size_t i = 0; i < 8; ++i) {
                b[i] = static_cast<char>((bits >> (8 * i)) & 0xff);
            }
            prep.binary_rows_.push_back({std::move(b)});
        }
        peer_type peer({{.rows_ = {"1e-300", "-1e-300", "1e-45", "0", "-0"}}, std::move(prep)}, peer_type::after_startup::idle);
        const auto chk = [](const db_rows& r) {
            EXPECT_EQ(r.size(), 5U);
            EXPECT_THROW((void)r[0][0].as<float>(), conversion_error);
            EXPECT_THROW((void)r[1][0].as<float>(), conversion_error);
            EXPECT_TRUE(r[2][0].as<float>() == std::numeric_limits<float>::denorm_min() && r[3][0].as<float>() == 0.0F && !std::signbit(*r[3][0].as<float>()) && r[4][0].as<float>() == 0.0F && std::signbit(*r[4][0].as<float>()));
        };
        test::run_db_client(peer.config(db_driver::mariadb), {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
            chk(co_await c.executor().query("SELECT v FROM reals"));
            chk(co_await c.executor().query("SELECT v FROM reals WHERE ? = 1", 1));
        });
    }

    // 2. ASCII & Unicode savepoint replacement, recovery probe (ended/open/dropped), moved tx, and shared timeout.
    const peer_type::maria_reply held{.column_ = "", .status_ = 3}, idle{.column_ = ""}, dup{.error_ = "dup", .code_ = 1062, .sql_state_ = "23000"};
    {
        peer_type peer({held, held, held, held, held, held, {.error_ = "missing", .code_ = 1146, .sql_state_ = "42S02"}, idle}, peer_type::after_startup::idle);
        test::run_db_client(peer.config(db_driver::mariadb), {}, [](db_client& c) -> task<void> {
            co_await c.executor().in_transaction([](db_transaction& tx) -> task<void> {
                co_await tx.savepoint("stage");
                co_await tx.savepoint("middle");
                co_await tx.savepoint("STAGE");
                co_await tx.release_savepoint("stage");
                co_await tx.release_savepoint("middle");
                EXPECT_THROW((void)co_await tx.query("SELECT * FROM missing"), db_error);
                EXPECT_FALSE(tx.active());
            });
        });
    }
    {
        const peer_type::maria_reply key{.rows_ = {"ÉTAPE"}, .status_ = 3};
        peer_type peer({held, key, held, key, held, key, held, dup, idle, {.rows_ = {"ok"}}}, peer_type::after_startup::idle);
        test::run_db_client(peer.config(db_driver::mariadb), {}, [](db_client& c) -> task<void> {
            co_await c.executor().in_transaction([](db_transaction& tx) -> task<void> {
                co_await tx.savepoint("étape");
                co_await tx.savepoint("ÉTAPE");
                co_await tx.release_savepoint("ÉTAPE");
                EXPECT_THROW((void)co_await tx.execute("INSERT INTO records VALUES (1)"), db_error);
                EXPECT_FALSE(tx.active());
            });
            const auto ok = co_await c.executor().query("SELECT v FROM records");
            EXPECT_EQ(ok.front().at("v").raw_text(), "ok");
        });
    }
    for (const auto open : std::array<std::optional<bool>, 3>{false, true, std::nullopt}) {
        const bool alive = open.value_or(false);
        std::vector<peer_type::maria_reply> reps{held, held, {.error_ = "Lock wait", .code_ = 1205, .sql_state_ = "HY000"}};
        reps.push_back(open ? peer_type::maria_reply{.rows_ = {alive ? "1" : "0"}, .status_ = alive ? held.status_ : idle.status_} : peer_type::maria_reply{.drop_ = true});
        if (alive) {
            reps.insert(reps.end(), {held, held, idle});
        }
        reps.push_back({.rows_ = {"42"}});
        peer_type peer(std::move(reps), peer_type::after_startup::reaccept);
        auto cfg = peer.config(db_driver::mariadb);
        cfg.acquire_timeout_ = 1s;
        test::run_db_client(cfg, {}, [alive](db_client& c) -> task<void> {
            co_await c.executor().in_transaction([alive](db_transaction& tx) -> task<void> {
                co_await tx.savepoint("stage");
                EXPECT_THROW((void)co_await tx.execute("UPDATE records SET v = 7 WHERE id = 1"), db_error);
                EXPECT_EQ(tx.active(), alive);
                if (alive) {
                    co_await tx.rollback_to_savepoint("stage");
                    co_await tx.release_savepoint("stage");
                    co_await tx.commit();
                }
            });
            const auto ok = co_await c.executor().query("SELECT 42 AS v");
            EXPECT_EQ(ok.front().at("v").as<int>(), 42);
        });
    }
    {
        peer_type peer({held, held, {.rows_ = {"42"}, .status_ = 3}, held, idle, held, held, dup, {.rows_ = {"1"}, .status_ = 3}, held, held, dup, idle}, peer_type::after_startup::idle);
        test::run_db_client(peer.config(db_driver::mariadb), {}, [](db_client& c) -> task<void> {
            co_await c.executor().in_transaction([](db_transaction& tx) -> task<void> {
                std::optional<db_transaction> moved;
                auto op = tx.in_savepoint("stage", [&moved]() -> task<int> {
                    const auto r = co_await moved->query("SELECT 42 AS v");
                    co_return r.front().at("v").as<int>().value();
                });
                moved.emplace(std::move(tx));
                EXPECT_EQ(co_await std::move(op), 42);
                co_await moved->commit();
            });
            co_await c.executor().in_transaction([](db_transaction& tx) -> task<void> {
                std::optional<db_transaction> moved;
                EXPECT_THROW(co_await tx.in_savepoint("stage", [&moved, &tx]() -> task<void> {
                    moved.emplace(std::move(tx));
                    (void)co_await moved->execute("INSERT INTO records VALUES (1)");
                }),
                    db_error);
                EXPECT_TRUE(moved->active());
                EXPECT_THROW((void)co_await moved->execute("INSERT INTO records VALUES (2)"), db_error);
                EXPECT_FALSE(moved->active());
            });
        });
    }
    {
        peer_type peer({held, {.rows_ = {"ÉTAPE"}, .status_ = 3, .hold_ = 1}, {.column_ = "", .status_ = 3, .hold_ = 2}, {.rows_ = {"clean"}}}, peer_type::after_startup::reaccept);
        test::run_db_client(peer.config(db_driver::mariadb), {}, [&](db_client& c) -> task<void> {
            co_await c.executor().in_transaction([&](db_transaction& tx) -> task<void> {
                task_group g(c.worker());
                g.spawn([](worker_ref w, peer_type& p) -> task<void> {
                    (void)co_await sleep_for(w, 650ms);
                    p.release_hold(1);
                    (void)co_await sleep_for(w, 700ms);
                    p.release_hold(2);
                }(c.worker(), peer));
                try {
                    co_await tx.savepoint("étape", {.timeout_ = 1s});
                    ADD_FAILURE();
                } catch (const db_error& e) {
                    EXPECT_EQ(e.code(), backend_error_code::timeout);
                }
                co_await g.join();
                EXPECT_FALSE(tx.active());
            });
            const auto clean = co_await c.executor().query("SELECT v FROM records");
            EXPECT_EQ(clean.front().at("v").raw_text(), "clean");
        });
    }
}
#endif

TEST(Ruvia, db_live_transaction_views_do_not_keep_an_abandoned_lease) {
    bool exercised = false;
    for (const auto driver : test::database_drivers) {
        const auto* variable = driver == db_driver::postgresql ? "RUVIA_PG_TRANSACTION_PORT" : "RUVIA_MARIA_PREPARED_PORT";
        const auto cfg = test::live_db_config(variable, driver);
        if (!cfg) {
            continue;
        }
        exercised = true;
        test::run_db_client(*cfg, {}, [](db_client& connected) -> task<void> {
            const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            (void)co_await db.execute("CREATE TEMPORARY TABLE transaction_view_test (v INTEGER NOT NULL)");
            std::optional<db_transaction> view;
            std::optional<detail::db_statement_runner> runner;
            EXPECT_THROW(
                co_await db.in_transaction([&view, &runner](db_transaction& tx) -> task<void> {
                view.emplace(tx.with_statement_policy(db_statement_policy::unnamed_one_shot));
                runner.emplace(tx);
                auto pending = view->execute("INSERT INTO transaction_view_test (v) VALUES (42)");
                auto moved = std::move(tx);
                EXPECT_THROW((void)tx.with_options({}), std::logic_error);
                EXPECT_EQ((co_await std::move(pending)).affected_rows(), 1U);
                const auto copy = *view;
                const auto rows = co_await copy.query("SELECT v FROM transaction_view_test");
                EXPECT_EQ(rows.front().at("v").as<int>(), 42);
                EXPECT_TRUE(moved.active());
                throw std::domain_error("rollback");
            }),
                std::domain_error);
            EXPECT_THROW((void)view->query("SELECT 1"), std::logic_error);
            EXPECT_THROW((void)view->with_options({}), std::logic_error);
            EXPECT_THROW((void)view->pipeline(), std::logic_error);
            EXPECT_THROW(runner->require_active(), std::logic_error);
            // The only slot is available again, and the uncommitted insert was rolled back.
            const auto rows = co_await db.query("SELECT v FROM transaction_view_test");
            EXPECT_TRUE(rows.empty());
        });
    }
    if (!exercised) {
        GTEST_SKIP() << "Set RUVIA_PG_TRANSACTION_PORT or RUVIA_MARIA_PREPARED_PORT";
    }
}

TEST(Ruvia, db_savepoint_out_of_order_exit_retires_the_transaction) {
    using peer_type = test::backend_startup_peer;
    for (const bool in_flight : {false, true}) {
#ifdef RUVIA_ENABLE_POSTGRESQL
        const peer_type::postgres_reply sp{.column_ = "", .command_ = "SAVEPOINT", .status_ = 'T'};
        auto child = sp;
        child.deferred_ = in_flight;
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, sp, child});
        const auto cfg = peer.config();
#else
        const peer_type::maria_reply sp{.column_ = "", .status_ = 3};
        auto child = sp;
        child.deferred_ = in_flight;
        peer_type peer({sp, sp, child}, peer_type::after_startup::idle);
        const auto cfg = peer.config(db_driver::mariadb);
#endif
        test::run_db_client(cfg, {}, [&peer, in_flight](db_client& c) -> task<void> {
            co_await c.executor().in_transaction([&peer, in_flight](db_transaction& tx) -> task<void> {
                task_group group(tx.worker());
                worker_signal entered(tx.worker());
                worker_signal resume(tx.worker());
                const auto child_scope = [&tx, &entered, &resume]() -> task<void> {
                    try {
                        co_await tx.in_savepoint("child", [&entered, &resume]() -> task<void> {
                            entered.notify();
                            co_await resume.wait();
                        });
                        ADD_FAILURE() << "Overlapping savepoint succeeded";
                    } catch (const std::logic_error&) {
                        entered.notify();
                        EXPECT_FALSE(tx.active());
                    } catch (...) {
                        entered.notify();
                        throw;
                    }
                };
                EXPECT_THROW(co_await tx.in_savepoint("parent", [&]() -> task<void> {
                    group.spawn(child_scope());
                    if (!in_flight) {
                        co_await entered.wait();
                    }
                }),
                    std::logic_error);
                peer.release_replies();
                resume.notify();
                co_await group.join();
                EXPECT_FALSE(tx.active());
            });
        });
    }
}

TEST(Ruvia, db_savepoint_exit_during_transaction_finish_discards_connection) {
    using peer_type = test::backend_startup_peer;
    for (const bool commit : {false, true}) {
#ifdef RUVIA_ENABLE_POSTGRESQL
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, {.column_ = "", .command_ = "SAVEPOINT", .status_ = 'T'}, {.column_ = "", .command_ = commit ? "COMMIT" : "ROLLBACK", .deferred_ = true}});
        const auto cfg = peer.config();
#else
        const peer_type::maria_reply open{.column_ = "", .status_ = 3};
        peer_type peer({open, open, {.column_ = "", .deferred_ = true}}, peer_type::after_startup::idle);
        const auto cfg = peer.config(db_driver::mariadb);
#endif
        blocking_pool waits({.thread_count_ = 1});
        try {
            test::run_db_client(cfg, {.queue_capacity_ = 8, .blocking_pool_ = &waits}, [&peer, commit](db_client& c) -> task<void> {
                co_await c.executor().in_transaction([&peer, commit](db_transaction& tx) -> task<void> {
                    task_group group(tx.worker());
                    const auto finish = [&tx, commit]() -> task<void> {
                        auto operation = commit ? tx.commit() : tx.rollback();
                        EXPECT_THROW(co_await std::move(operation), std::logic_error);
                    };
                    EXPECT_THROW(co_await tx.in_savepoint("parent", [&group, &finish]() -> task<void> {
                        group.spawn(finish());
                        co_return;
                    }),
                        std::logic_error);
                    peer.release_replies();
                    co_await group.join();
                    EXPECT_FALSE(tx.active());
                });
                const auto disconnected = co_await run_blocking(c.worker(), [&peer] {
                    peer.wait_for_disconnects();
                });
                disconnected.value();
            });
        } catch (...) {
            waits.join();
            throw;
        }
        waits.join();
    }
}

TEST(Ruvia, db_transaction_options_savepoint_cancel_and_deadlines) {
    using namespace std::chrono_literals;
    using peer_type = test::backend_startup_peer;

    // 1. Options validation, cold cancellation, and nested savepoint local cancellation.
    for (const auto driver : test::database_drivers) {
        test::with_connected_db_client(driver, [](db_client& c) -> task<void> {
            auto ex = c.executor();
            stop_source stop;
            stop.request_stop();
            const auto noop = [](db_transaction&) -> task<void> {
                co_return;
            };
            (void)ex.in_transaction(noop, {.isolation_ = db_transaction_isolation::serializable, .access_mode_ = db_transaction_access_mode::read_only});
            db_transaction_options opts{.isolation_ = db_transaction_isolation::repeatable_read, .access_mode_ = db_transaction_access_mode::read_only};
            auto op = ex.with_options({.stop_token_ = stop.token()}).in_transaction(noop, opts);
            opts.isolation_ = static_cast<db_transaction_isolation>(255);
            try {
                co_await std::move(op);
                ADD_FAILURE();
            } catch (const db_error& e) {
                EXPECT_EQ(e.code(), backend_error_code::cancelled);
            }
            EXPECT_THROW(co_await ex.in_transaction(noop, opts), std::invalid_argument);
            EXPECT_THROW((void)ex.in_transaction(noop, {.retry_base_delay_ = 0ms}), std::invalid_argument);
            EXPECT_THROW((void)ex.in_transaction(noop, {.retry_base_delay_ = 10ms, .retry_max_delay_ = 5ms}), std::invalid_argument);
        });
    }
    {
#ifdef RUVIA_ENABLE_POSTGRESQL
        const peer_type::postgres_reply sp{.column_ = "", .command_ = "SAVEPOINT", .status_ = 'T'}, rb{.column_ = "", .command_ = "ROLLBACK", .status_ = 'T'}, rel{.column_ = "", .command_ = "RELEASE", .status_ = 'T'};
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, sp, sp, rb, rel, rb, rel, {.rows_ = {"kept"}, .status_ = 'T'}, {.column_ = "", .command_ = "COMMIT"}});
        const auto cfg = peer.config();
#else
        const peer_type::maria_reply open{.column_ = "", .status_ = 3};
        peer_type peer({open, open, open, open, open, open, open, {.rows_ = {"kept"}, .status_ = 3}, {.column_ = ""}}, peer_type::after_startup::idle);
        const auto cfg = peer.config(db_driver::mariadb);
#endif
        test::run_db_client(cfg, {}, [](db_client& c) -> task<void> {
            co_await c.executor().in_transaction([](db_transaction& tx) -> task<void> {
                EXPECT_THROW((void)tx.in_savepoint("", []() -> task<void> {
                    co_return;
                }),
                    std::invalid_argument);
                stop_source pstop;
                try {
                    co_await tx.in_savepoint("parent", [&]() -> task<void> {
                        co_await tx.in_savepoint("child", [&]() -> task<void> {
                            pstop.request_stop();
                            (void)co_await tx.execute("UPDATE records SET v = 'x'");
                        });
                    }, {.stop_token_ = pstop.token()});
                    ADD_FAILURE();
                } catch (const db_error& e) {
                    EXPECT_EQ(e.code(), backend_error_code::cancelled);
                }
                const auto rows = co_await tx.query("SELECT v FROM records");
                EXPECT_TRUE(tx.active() && !rows.empty() && rows.front().at("v").raw_text() == "kept");
                co_await tx.commit();
            });
        });
    }

    // 2. Transaction & stream deadlines tighten inherited budgets and retire idle sessions.
    enum class step { begin,
        row,
        held,
        commit,
        stream };
    const auto make_peer = [](db_driver drv, std::initializer_list<step> steps) {
        if (drv == db_driver::postgresql) {
            std::vector<peer_type::postgres_reply> r;
            for (const auto s : steps) {
                r.push_back(s == step::begin ? peer_type::postgres_reply{.column_ = "", .command_ = "BEGIN", .status_ = 'T'} : s == step::row ? peer_type::postgres_reply{.rows_ = {"kept"}, .status_ = 'T'}
                        : s == step::held                                                                                                     ? peer_type::postgres_reply{.rows_ = {"late"}, .status_ = 'T', .deferred_ = true}
                        : s == step::commit                                                                                                   ? peer_type::postgres_reply{.column_ = "", .command_ = "COMMIT"}
                                                                                                                                              : peer_type::postgres_reply{.rows_ = {"first", "second"}, .command_ = "SELECT 2"});
            }
            return std::make_unique<peer_type>(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::move(r));
        }
        std::vector<peer_type::maria_reply> r;
        for (const auto s : steps) {
            r.push_back(s == step::begin ? peer_type::maria_reply{.column_ = "", .status_ = 3} : s == step::row ? peer_type::maria_reply{.rows_ = {"kept"}, .status_ = 3}
                    : s == step::held                                                                           ? peer_type::maria_reply{.rows_ = {"late"}, .status_ = 3, .deferred_ = true}
                    : s == step::commit                                                                         ? peer_type::maria_reply{.column_ = "", .status_ = 2}
                                                                                                                : peer_type::maria_reply{.rows_ = {"first", "second"}});
        }
        return std::make_unique<peer_type>(std::move(r), peer_type::after_startup::idle);
    };
    const auto drive = [](peer_type& p, db_driver drv, std::optional<timeout_duration> to, auto&& cb) {
        auto cfg = p.config(drv);
        cfg.transaction_timeout_ = to;
        blocking_pool waits({.thread_count_ = 1});
        try {
            test::run_db_client(cfg, {.queue_capacity_ = 8, .blocking_pool_ = &waits}, std::forward<decltype(cb)>(cb));
        } catch (...) {
            waits.join();
            throw;
        }
        waits.join();
    };
    const auto await_dc = [](const worker_ref& w, peer_type& p) -> task<void> {
        const auto waited = co_await run_blocking(w, [&p] {
            p.wait_for_disconnects();
        });
        waited.value();
    };

    for (const auto drv : test::database_drivers) {
        for (int route : {0, 1, 2}) {
            auto p = make_peer(drv, {step::begin, step::held});
            drive(*p, drv, 5s, [&](db_client& c) -> task<void> {
                co_await c.executor().with_options({.timeout_ = 200ms}).in_transaction([&](db_transaction& tx) -> task<void> {
                    const auto d = tx.with_options({.timeout_ = 100ms}).with_options({.timeout_ = 5s});
                    try {
                        if (route == 0) {
                            (void)co_await d.query("SELECT v FROM records");
                        } else if (route == 1) {
                            (void)co_await d.execute("UPDATE records SET v = 1");
                        } else {
                            co_await tx.commit({.timeout_ = 5s});
                        }
                        ADD_FAILURE();
                    } catch (const db_error& e) {
                        EXPECT_EQ(e.code(), backend_error_code::timeout);
                    }
                    EXPECT_FALSE(tx.active());
                });
                p->release_replies();
                co_await await_dc(c.worker(), *p);
            });
        }
        {
            auto p = make_peer(drv, {step::begin, step::held});
            drive(*p, drv, 5s, [&](db_client& c) -> task<void> {
                stop_source outer, local;
                co_await c.executor().with_options({.stop_token_ = outer.token()}).in_transaction([&](db_transaction& tx) -> task<void> {
                    task_group group(c.worker());
                    group.spawn([](task<db_rows> query) -> task<void> {
                        try {
                            (void)co_await std::move(query);
                            ADD_FAILURE() << "transaction cancellation was ignored";
                        } catch (const db_error& e) {
                            EXPECT_EQ(e.code(), backend_error_code::cancelled);
                        }
                    }(tx.with_options({.stop_token_ = local.token()}).query("SELECT v FROM records")));
                    outer.request_stop();
                    co_await group.join();
                    EXPECT_FALSE(local.stop_requested());
                    EXPECT_FALSE(tx.active());
                });
                p->release_replies();
                co_await await_dc(c.worker(), *p);
            });
        }
        for (const auto& [executor_deadline, empty_flush] : {std::pair{false, false}, std::pair{true, false}, std::pair{false, true}}) {
            auto p = make_peer(drv, {step::begin});
            drive(*p, drv, executor_deadline ? 5s : 100ms, [&](db_client& c) -> task<void> {
                co_await c.executor().with_options({.timeout_ = executor_deadline ? 100ms : 5s}).in_transaction([&](db_transaction& tx) -> task<void> {
                    co_await await_dc(c.worker(), *p);
                    try {
                        if (empty_flush) {
                            (void)co_await tx.pipeline().flush();
                        } else {
                            co_await tx.commit();
                        }
                        ADD_FAILURE() << "expired transaction accepted an operation";
                    } catch (const db_error& e) {
                        EXPECT_EQ(e.code(), backend_error_code::timeout);
                    }
                    EXPECT_FALSE(tx.active());
                });
            });
        }
        {
            auto p = make_peer(drv, {step::begin, step::held});
            drive(*p, drv, 400ms, [&](db_client& c) -> task<void> {
                co_await c.executor().in_transaction([&](db_transaction& tx) -> task<void> {
                    (void)co_await sleep_for(c.worker(), 200ms);
                    const auto t0 = std::chrono::steady_clock::now();
                    EXPECT_THROW((void)co_await tx.with_options({.timeout_ = 5s}).query("SELECT v FROM records"), db_error);
                    EXPECT_TRUE(std::chrono::steady_clock::now() - t0 < 400ms && !tx.active());
                });
                p->release_replies();
                co_await await_dc(c.worker(), *p);
            });
        }
        {
            auto p = make_peer(drv, {step::begin, step::row, step::commit});
            drive(*p, drv, std::nullopt, [](db_client& c) -> task<void> {
                co_await c.executor().in_transaction([&](db_transaction& tx) -> task<void> {
                    (void)co_await sleep_for(c.worker(), 200ms);
                    const auto r = co_await tx.query("SELECT v FROM records");
                    EXPECT_EQ(r.front().at("v").as<std::string_view>(), "kept");
                    co_await tx.commit();
                });
            });
            EXPECT_EQ(p->startups(), 1U);
        }
        for (const bool close_op : {false, true}) {
            auto p = make_peer(drv, {step::stream});
            drive(*p, drv, 100ms, [&](db_client& c) -> task<void> {
                auto st = co_await c.executor().query_stream("SELECT v FROM records");
                const auto f = co_await st.read();
                EXPECT_TRUE(f && f->at("v").as<std::string_view>() == "first");
                (void)co_await sleep_for(c.worker(), 250ms);
                co_await await_dc(c.worker(), *p);
                try {
                    if (close_op) {
                        co_await st.close();
                    } else {
                        (void)co_await st.read();
                    }
                    ADD_FAILURE();
                } catch (const db_error& e) {
                    EXPECT_EQ(e.code(), backend_error_code::timeout);
                }
                EXPECT_FALSE(st.active());
                co_await st.close();
            });
        }
    }
}

#ifdef RUVIA_ENABLE_POSTGRESQL
template <typename op_type>
task<void> expect_cancelled_pg(op_type op) {
    try {
        (void)co_await std::move(op);
        ADD_FAILURE();
    } catch (const db_error& e) {
        EXPECT_TRUE(e.driver() == db_driver::postgresql && e.code() == backend_error_code::cancelled);
    }
}

TEST(Ruvia, db_postgresql_cold_tx_stream_stop_token_and_client_lifecycle_races) {
    using peer_type = test::backend_startup_peer;

    // 1. Cold tx operations & concurrent await rejection; cold stream reads & stream read options.
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, {.rows_ = {"first"}, .status_ = 'T', .deferred_ = true}, {.rows_ = {"raw"}, .status_ = 'T'}, {.rows_ = {"mapped"}, .status_ = 'T'}, {.column_ = "", .command_ = "UPDATE 2", .status_ = 'T'}, {.rows_ = {"batch"}, .status_ = 'T'}, {.column_ = "", .command_ = "COMMIT"}});
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
            co_await c.executor().in_transaction([&](db_transaction& tx) -> task<void> {
                bool first_done = false;
                task_group g(c.worker());
                g.spawn([](db_transaction& t, bool& d) -> task<void> {
                    const auto r = co_await t.query("SELECT v FROM records");
                    d = r.size() == 1 && r.front().at("v").as<std::string_view>() == "first";
                }(tx, first_done));
                const auto view = tx.with_options({});
                auto qr = view.query("SELECT v FROM records");
                auto qm = tx.repository<ent_text_rec>().find();
                auto qe = view.execute("UPDATE records SET v = 'raw'");
                std::optional<task<std::vector<db_pipeline_result>>> batch;
                EXPECT_NO_THROW(batch.emplace(view.pipeline().query("SELECT v FROM records").flush()));
                auto qc = tx.commit();
                auto owner = std::move(tx);
                EXPECT_THROW((void)co_await view.query("SELECT v FROM records"), std::logic_error);
                EXPECT_THROW((void)co_await view.pipeline().flush(), std::logic_error);
                peer.release_replies();
                co_await g.join();
                const auto rr = co_await std::move(qr);
                const auto mr = co_await std::move(qm);
                EXPECT_TRUE(first_done && owner.active() && rr.front().at("v").as<std::string_view>() == "raw" && (co_await std::move(qe)).affected_rows() == 2U && mr[0].get<"v">() == "mapped");
                const auto results = co_await std::move(batch.value());
                EXPECT_EQ(results.at(0).rows().front().at("v").as<std::string_view>(), "batch");
                co_await std::move(qc);
                EXPECT_FALSE(owner.active());
                EXPECT_THROW((void)view.query("SELECT 1"), std::logic_error);
                EXPECT_THROW((void)view.repository<ent_text_rec>(), std::logic_error);
            });
        });
    }
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.rows_ = {"p0", "first", "second"}, .command_ = "SELECT 3", .deferred_ = true, .first_row_before_hold_ = true}});
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
            auto st = co_await c.executor().query_stream("SELECT v FROM records");
            EXPECT_EQ((co_await st.read())->at("v").as<std::string_view>(), "p0");
            bool done = false;
            task_group g(c.worker());
            g.spawn([](db_stream_result& s, bool& d) -> task<void> {
                const auto r = co_await s.read();
                d = r && r->at("v").as<std::string_view>() == "first";
            }(st, done));
            auto qrd = st.read();
            EXPECT_THROW((void)co_await st.read(), std::logic_error);
            peer.release_replies();
            co_await g.join();
            EXPECT_TRUE(done);
            const auto second = co_await std::move(qrd);
            EXPECT_TRUE(second && second->at("v").as<std::string_view>() == "second");
            EXPECT_FALSE(co_await st.read());
            EXPECT_FALSE(st.active());
        });
    }
    for (const bool cancel : {false, true}) {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.rows_ = {"first", "held"}, .command_ = "SELECT 2", .deferred_ = true, .first_row_before_hold_ = true}});
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
            auto st = co_await c.executor().query_stream("SELECT v FROM records");
            stop_source stopped, stop;
            stopped.request_stop();
            co_await expect_cancelled_pg(st.read({.stop_token_ = stopped.token()}));
            EXPECT_THROW((void)st.read({.timeout_ = std::chrono::milliseconds(0)}), std::invalid_argument);
            EXPECT_TRUE(st.active() && (co_await st.read())->at("v").as<std::string_view>() == "first");
            task_group g(c.worker());
            operation_options opts{.timeout_ = std::chrono::milliseconds(30)};
            if (cancel) {
                opts = {.stop_token_ = stop.token()};
                g.spawn([](worker_ref w, stop_source& s) -> task<void> {
                    (void)co_await sleep_for(w, std::chrono::milliseconds(30));
                    s.request_stop();
                }(c.worker(), stop));
            }
            try {
                (void)co_await st.read(std::move(opts));
                ADD_FAILURE();
            } catch (const db_error& e) {
                EXPECT_EQ(e.code(), cancel ? backend_error_code::cancelled : backend_error_code::timeout);
            }
            co_await g.join();
            EXPECT_FALSE(st.active());
        });
    }

    // 2. Pre-cancelled tx ops, server rollback on commit, scalar decode failure & pg_* helpers.
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept,
            {{.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, {.column_ = "", .command_ = "SAVEPOINT", .status_ = 'T'}, {.status_ = 'E', .error_ = "div0", .sql_state_ = "22012"}, {.column_ = "", .command_ = "ROLLBACK"}, {.column_ = "", .command_ = "ROLLBACK"}, {.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, {.rows_ = {"invalid-bool"}, .status_ = 'T'}, {.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, {.rows_ = {"t"}, .status_ = 'T'}, {.rows_ = {""}, .status_ = 'T'}, {.column_ = "", .command_ = "COMMIT"}});
        test::run_db_client(peer.config(), {}, [](db_client& c) -> task<void> {
            const auto db = c.executor();
            co_await db.in_transaction([](db_transaction& tx) -> task<void> {
                stop_source stop;
                operation_options opts{.stop_token_ = stop.token()};
                auto cold = tx.with_options(opts).query<"SELECT $1">(1);
                opts = {};
                stop.request_stop();
                co_await expect_cancelled_pg(std::move(cold));
                opts.stop_token_ = stop.token();
                const auto cmds = tx.with_options(opts);
                co_await expect_cancelled_pg(cmds.execute<"UPDATE records SET v = $1">(3));
                co_await expect_cancelled_pg(cmds.repository<ent_user>().find());
                co_await expect_cancelled_pg(tx.commit(opts));
                co_await expect_cancelled_pg(tx.savepoint("s", opts));
                co_await expect_cancelled_pg(pg_advisory_xact_lock(cmds, std::int64_t{1}));
                co_await expect_cancelled_pg(pg_notify(cmds, "events", ""));
                co_await expect_cancelled_pg(pg_declare_cursor(cmds, "c", "SELECT 1", std::span<const db_value>{}, pg_cursor_scroll::no_scroll));
                co_await tx.savepoint("stage");
                EXPECT_THROW((void)co_await tx.query("SELECT 1/0"), db_error);
                EXPECT_TRUE(tx.active());
                EXPECT_THROW(co_await tx.commit(), db_error);
                EXPECT_FALSE(tx.active());
            });
            co_await db.in_transaction([](db_transaction& tx) -> task<void> {
                EXPECT_THROW((void)co_await pg_try_advisory_xact_lock(tx, 7001), conversion_error);
                EXPECT_FALSE(tx.active());
            });
            std::optional<db_transaction> escaped_tx;
            co_await db.in_transaction([&escaped_tx](db_transaction& tx) -> task<void> {
                escaped_tx.emplace(tx.with_options({}));
                auto moved = std::move(tx);
                EXPECT_TRUE(co_await pg_try_advisory_xact_lock(*escaped_tx, 7001));
                EXPECT_THROW((void)pg_notify(*escaped_tx, "", "ready"), std::invalid_argument);
                co_await pg_notify(*escaped_tx, "iot_outbox_pending", "ready");
                co_await moved.commit();
            });
            EXPECT_THROW((void)pg_try_advisory_xact_lock(*escaped_tx, 7001), std::logic_error);
        });
    }

    // 3. Moved db_stream_result retains request stop token over explicit unstopped option.
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.rows_ = {"first", "held"}, .command_ = "SELECT 2", .deferred_ = true, .first_row_before_hold_ = true}});
        asio::io_context io;
        blocking_pool pool({.thread_count_ = 1});
        worker_attachment att(io, {.queue_capacity_ = 16, .blocking_pool_ = &pool});
        const auto worker = att.worker();
        db_client client(worker, peer.config());
        struct stream_probe final {
            worker_signal entered_;
            std::string first_row_;
            std::optional<std::error_code> observed_;
        } probe{worker_signal(worker), {}, {}};
        class stream_controller final {
        public:
            static void routes(ruvia::routes& r) {
                r.get("/stream", &stream_controller::read);
            }

        private:
            task<http_response> read(buffered_context& c) {
                auto& state = *c.state().get<stream_probe*>();
                stop_source uncancelled;
                auto stream = co_await db(c, "main").with_options({.stop_token_ = uncancelled.token()}).query_stream("SELECT v FROM records");
                auto moved = std::move(stream);
                if (const auto row = co_await moved.read()) {
                    state.first_row_ = row->at("v").as<std::string_view>().value_or("");
                }
                state.entered_.notify();
                try {
                    (void)co_await moved.read();
                } catch (const db_error& e) {
                    state.observed_ = e.code();
                }
                co_return response::text("done");
            }
        };
        asio::ip::tcp::acceptor acc(io, {asio::ip::address_v4::loopback(), 0});
        const auto port = acc.local_endpoint().port();
        asio::ip::tcp::socket psock(io);
        psock.connect(acc.local_endpoint());
        auto accepted = acc.accept();
        asio::write(psock, asio::buffer(std::string_view("GET /stream HTTP/1.1\r\nHost: localhost\r\n\r\n")));
        auto run = [&]() -> task<void> {
            co_await client.connect();
            router routes(worker);
            routes.install(bind_client(client, "main")).use(ruvia::test::provide_state{&probe}).controller<stream_controller>();
            routes.freeze();
            http_server server(worker, {.request_stream_ = [&](request_stream& rs) {
                return routes.dispatch(rs);
            }});
            co_await server.add_connection_service({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = port, .dispatch_ = http_dispatch::request_stream}});
            co_await server.start();
            co_await server.adopt({.address_ = "127.0.0.1", .port_ = port}, accepted.release());
            co_await probe.entered_.wait();
            co_await server.shutdown();
            peer.release_replies();
            co_await client.shutdown();
            att.request_stop();
        };
        auto root = worker.submit(run()).take_value();
        att.run();
        std::move(root).take_value();
        EXPECT_TRUE(probe.first_row_ == "first" && probe.observed_ == std::optional<std::error_code>(backend_error_code::cancelled));
    }

    // 4. Duplicate connect, concurrent request_stop/pool-stop, discarded cold connect, and shutdown waiters.
    const auto can_create = [](db_client& c) -> task<bool> {
        try {
            (void)c.executor().query("SELECT 1");
            co_return true;
        } catch (const std::logic_error&) {
            co_return false;
        }
    };
    for (const bool after_auth : {false, true}) {
        peer_type peer;
        worker_pool pool({.worker_count_ = 1});
        auto loop = pool.worker(0);
        db_client client(loop, peer.config());
        pool.start();
        auto first = loop.submit(client.connect()).take_value();
        peer.wait_for_startup();
        if (after_auth) {
            peer.authenticate();
            first.wait();
        }
        auto dup = loop.submit(client.connect()).take_value();
        dup.wait();
        if (!after_auth) {
            peer.authenticate();
            first.wait();
        }
        auto ready = loop.submit(can_create(client)).take_value();
        ready.wait();
        loop.submit(client.shutdown()).take_value().take_value();
        pool.join();
        std::move(first).take_value();
        EXPECT_THROW(std::move(dup).take_value(), std::logic_error);
        EXPECT_TRUE(std::move(ready).take_value());
    }
    for (int i = 0; i < 16; ++i) {
        worker_pool pool({.worker_count_ = 1});
        db_client client(pool.worker(0), {.driver_ = db_driver::postgresql});
        pool.start();
        std::barrier sync(2);
        std::thread closer([&] {
            sync.arrive_and_wait();
            client.request_stop();
        });
        sync.arrive_and_wait();
        pool.request_stop();
        closer.join();
        pool.join();
        EXPECT_FALSE(client.worker().accepting());
    }
    for (const bool use_run : {false, true}) {
        peer_type peer;
        asio::io_context io;
        worker_attachment att(io);
        db_client client(att.worker(), peer.config());
        bool cancelled = false;
        auto root = att.worker().submit([](db_client& c, bool& out) -> task<void> {
            try {
                co_await c.connect();
            } catch (const db_error& e) {
                out = e.code() == backend_error_code::closing;
            }
        }(client, cancelled))
                        .take_value();
        std::thread drv([&] {
            if (use_run) {
                att.run();
            } else {
                io.run();
            }
        });
        peer.wait_for_startup();
        att.request_stop();
        drv.join();
        std::move(root).take_value();
        EXPECT_TRUE(cancelled && !client.worker().accepting());
    }
    {
        peer_type peer;
        worker_pool pool({.worker_count_ = 1});
        auto loop = pool.worker(0);
        db_client client(loop, peer.config());
        pool.start();
        auto first = loop.submit(client.connect()).take_value();
        peer.wait_for_startup();
        auto c1 = loop.submit(client.shutdown()).take_value(), c2 = loop.submit(client.shutdown()).take_value();
        first.wait();
        c1.wait();
        c2.wait();
        auto ready = loop.submit(can_create(client)).take_value();
        ready.wait();
        pool.join();
        EXPECT_THROW(std::move(first).take_value(), db_error);
        std::move(c1).take_value();
        std::move(c2).take_value();
        EXPECT_FALSE(std::move(ready).take_value());
    }
}
#endif

}  // namespace
