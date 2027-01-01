#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "db_test_harness.h"
#include "ruvia/db_client.h"
#ifdef RUVIA_ENABLE_POSTGRESQL
#include "ruvia/db_pg_query.h"
#include "ruvia/db_pg_repository.h"
#endif
#include "db/repository_test_support.h"
#include "ruvia/db_query.h"
#include "ruvia/db_repository.h"
#include "ruvia/decimal_text.h"
#include "ruvia/model_containers.h"

#ifdef RUVIA_ENABLE_POSTGRESQL
namespace {
[[nodiscard]] std::string pg_be_u64(std::uint64_t v) {
    std::string out(8, '\0');
    for (std::size_t i = 0; i < 8; ++i) {
        out[i] = static_cast<char>((v >> (56U - i * 8U)) & 0xffU);
    }
    return out;
}
[[nodiscard]] std::string pg_be_i64(std::int64_t v) {
    return pg_be_u64(static_cast<std::uint64_t>(v));
}
[[nodiscard]] std::string pg_be_f64(double v) {
    return pg_be_u64(std::bit_cast<std::uint64_t>(v));
}
}  // namespace
#endif

namespace db_repository_test {
using namespace ruvia;

RUVIA_MODEL(nullable_entity_type, RUVIA_DB_TABLE("nullable_items"), RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK), RUVIA_REQUIRED_FIELD(name, std::string, RUVIA_NULLABLE));
RUVIA_MODEL(computed_entity_type, RUVIA_DB_TABLE("computed_items"), RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK), RUVIA_REQUIRED_FIELD(name, std::string), RUVIA_REQUIRED_FIELD(name_length, std::int64_t, RUVIA_DB_GENERATED(db_generated_type::stored)));
RUVIA_MODEL(composite_entity_type, RUVIA_DB_TABLE("composite_items"), RUVIA_REQUIRED_FIELD(tenant_id, std::int64_t, RUVIA_PK), RUVIA_REQUIRED_FIELD(item_id, std::int64_t, RUVIA_PK), RUVIA_REQUIRED_FIELD(name, std::string), RUVIA_REQUIRED_FIELD(revision, std::int64_t));
RUVIA_MODEL(numeric_array_entity, RUVIA_DB_TABLE("numeric_arrays"), RUVIA_REQUIRED_FIELD(samples, model_array<decimal>, RUVIA_DB_TYPE(db_data_type::numeric)));
RUVIA_MODEL(double_array_entity, RUVIA_DB_TABLE("double_arrays"), RUVIA_REQUIRED_FIELD(samples, model_array<double>, RUVIA_DB_TYPE(db_data_type::numeric)));
RUVIA_MODEL(key_only_type, RUVIA_DB_TABLE("keys"), RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK));
#ifdef RUVIA_ENABLE_POSTGRESQL
RUVIA_MODEL(role_entity, RUVIA_DB_TABLE("roles"), RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK), RUVIA_REQUIRED_FIELD(name, std::string));
RUVIA_MODEL(user_role_entity, RUVIA_DB_TABLE("user_roles"), RUVIA_REQUIRED_FIELD(user_id, std::int64_t, RUVIA_PK), RUVIA_REQUIRED_FIELD(role_id, std::int64_t, RUVIA_PK));
RUVIA_MODEL(trigger_populated_entity, RUVIA_DB_TABLE("devices"), RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK), RUVIA_REQUIRED_FIELD(name, std::string, RUVIA_NULLABLE), RUVIA_REQUIRED_FIELD(revision, std::int64_t), RUVIA_REQUIRED_FIELD(protocol_address, std::string, RUVIA_READ_ONLY), RUVIA_REQUIRED_FIELD(updated_at, std::string));
RUVIA_MODEL(soft_entity, RUVIA_DB_TABLE("articles"), RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK), RUVIA_REQUIRED_FIELD(title, std::string), RUVIA_REQUIRED_FIELD(views, std::int64_t), RUVIA_REQUIRED_FIELD(revision, std::int64_t, RUVIA_DB_VERSION), RUVIA_REQUIRED_FIELD(updated_at, std::string, RUVIA_DB_UPDATED_AT), RUVIA_REQUIRED_FIELD(deleted_at, std::string, RUVIA_NULLABLE, RUVIA_DB_DELETED_AT));
RUVIA_MODEL(aliased_col_entity, RUVIA_DB_TABLE("typed_items"), RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK), RUVIA_REQUIRED_FIELD(type_, std::string, RUVIA_DB_COLUMN("type")));
RUVIA_MODEL(int_array_entity, RUVIA_DB_TABLE("array_records"), RUVIA_REQUIRED_FIELD(values, model_array<int>));
#endif

// Compile-time contracts: typed field references, builder lifetime safety, dialect isolation, noexcept.
namespace compile_time_contracts {
template <typename t>
concept orders_by_text = requires(t& b) { b.order_by("id"); };
template <typename t>
concept adds_order_by_text = requires(t& b) { b.add_order_by("id"); };
template <typename t>
concept sets_by_text = requires(t& b) { b.set("name", "x"); };
template <typename t>
concept increments_by_text = requires(const t& r) { r.increment(db_predicate{}, "id", 1); };
template <typename t>
concept assignable_field = requires(const t& f) { f.set(std::string("x")); };
template <typename t>
concept incrementable_field = requires(const t& f) { f.increment(1); };
using repo_t = decltype(std::declval<const db_executor&>().repository<entity_type>());
static_assert(!orders_by_text<decltype(std::declval<repo_t&>().query_builder())>);
static_assert(!adds_order_by_text<decltype(std::declval<repo_t&>().query_builder())>);
static_assert(!sets_by_text<decltype(std::declval<repo_t&>().update_builder())>);
static_assert(!increments_by_text<repo_t>);
#ifdef RUVIA_ENABLE_POSTGRESQL
static_assert(!assignable_field<decltype(db_column<trigger_populated_entity, "protocol_address">())>);
#endif
static_assert(!incrementable_field<decltype(db_column<computed_entity_type, "name_length">())>);
static_assert(!incrementable_field<decltype(db_column<entity_type, "name">())>);
static_assert(incrementable_field<decltype(db_column<entity_type, "id">())>);

template <typename e>
concept accepts_direct_query = requires(e&& exec, const db_query& q) {
    { std::forward<e>(exec).query(q) } -> std::same_as<task<db_rows>>;
    { std::forward<e>(exec).execute(q) } -> std::same_as<task<db_exec_result>>;
    { std::forward<e>(exec).query_and_count(q, q) } -> std::same_as<task<std::pair<db_rows, std::uint64_t>>>;
};
static_assert(accepts_direct_query<const db_executor&> && accepts_direct_query<db_executor>);
static_assert(accepts_direct_query<db_transaction&> && accepts_direct_query<const db_transaction&> && accepts_direct_query<db_transaction>);
static_assert(accepts_direct_query<db_connection&> && accepts_direct_query<const db_connection&> && accepts_direct_query<db_connection>);

template <typename t>
concept find_accepts_select = requires(t&& c) { db_find_options{.select_ = std::forward<t>(c)}; };
template <typename t>
concept find_accepts_order = requires(t&& o) { db_find_options{.order_ = std::forward<t>(o)}; };
template <typename t>
concept conflict_accepts_target = requires(t&& c) { db_conflict_columns{std::forward<t>(c)}; };
template <typename t>
concept explicit_target_upsert = requires(const repo_t& repo, const entity_type& input, t options) { repo.upsert(input, "id", options); };
static_assert(explicit_target_upsert<db_conflict_update> && !explicit_target_upsert<db_conflict_options>);
template <typename t>
concept window_accepts_partition = requires(t&& p) { db_window_options{.partition_by_ = std::forward<t>(p)}; };
static_assert(find_accepts_select<const std::vector<db_selection>&> && !find_accepts_select<std::vector<db_selection>> && !find_accepts_select<std::array<db_selection, 1>>);
static_assert(find_accepts_order<const std::array<db_order_term, 1>&> && !find_accepts_order<const std::array<borrowed_text, 1>&>);
static_assert(conflict_accepts_target<const std::vector<borrowed_text>&> && !conflict_accepts_target<std::vector<borrowed_text>> && !conflict_accepts_target<std::array<borrowed_text, 1>>);
static_assert(window_accepts_partition<const std::vector<db_expr>&> && !window_accepts_partition<std::vector<db_expr>> && !window_accepts_partition<std::array<db_expr, 1>>);

template <typename r>
concept rows_rvalue_reserve = requires(r x) { std::move(x).reserve(1); };
template <typename r, typename e>
concept rows_rvalue_push = requires(r x, e v) { std::move(x).push_back(std::move(v)); };
template <typename c>
concept cache_const_clear = requires(const c& x) { x.clear(); };
template <typename ex, typename p, typename sql = std::string_view>
concept cmd_query = requires(ex& e, const sql& s, p v) { e.query(s, v); };
template <typename ex, typename p, typename sql = std::string_view>
concept cmd_exec = requires(ex& e, const sql& s, p v) { e.execute(s, v); };
template <typename ex, typename p>
concept cmd_stream = requires(ex& e, std::string_view s, p v) { e.query_stream(s, v); };
static_assert(!rows_rvalue_reserve<model_array<entity_type>> && !rows_rvalue_push<model_array<entity_type>, entity_type>);
static_assert(cache_const_clear<db_query_result_cache>);
static_assert(cmd_query<const db_command_set<db_executor>, std::span<const db_value>>);
static_assert(!cmd_query<const db_command_set<db_executor>, std::initializer_list<db_value>> && !cmd_exec<const db_command_set<db_executor>, std::initializer_list<db_value>>);
static_assert(!cmd_query<db_executor, db_statement_policy> && !cmd_exec<db_executor, db_statement_policy> && !cmd_stream<db_executor, db_statement_policy>);
static_assert(!cmd_query<db_cached_executor, db_statement_policy, db_query> && !cmd_exec<db_transaction, db_statement_policy, db_query>);
static_assert(cmd_query<db_pipeline, db_statement_policy> && cmd_exec<db_pipeline, db_statement_policy, db_query>);

using field_ref = db_field_reference<entity_type, "id">;
static_assert(std::default_initializable<field_ref> && std::constructible_from<field_ref, borrowed_text> && !std::convertible_to<borrowed_text, field_ref>);

using read_b = db_query_builder<entity_type>;
using write_b = db_write_query_builder<entity_type>;
template <typename t>
concept selects_result_cache = requires(t& x) { x.with_cache(db_cache_options{}); };
template <typename t>
concept embeds_result_cache = requires(t& x) { x.cache(db_cache_options{}); } || requires(t& x) { x.cache_; };
template <typename t>
concept streams_rows = requires(t& x) { x.stream(); };
template <typename t>
concept creates_pipeline = requires(t& x) { x.pipeline(); };
using tx_repo_type = decltype(std::declval<const db_transaction&>().repository<entity_type>());
using conn_repo_type = decltype(std::declval<const db_connection&>().repository<entity_type>());
using cached_repo_type = decltype(std::declval<const db_executor&>().with_cache().repository<entity_type>());
using tx_read = decltype(std::declval<tx_repo_type&>().query_builder());
using cached_read = decltype(std::declval<cached_repo_type&>().query_builder());
static_assert(selects_result_cache<db_executor> && !selects_result_cache<db_transaction> && !selects_result_cache<db_connection> && !selects_result_cache<db_pipeline>);
static_assert(!creates_pipeline<db_cached_executor>);
static_assert(!embeds_result_cache<db_query> && !embeds_result_cache<db_find_options> && !embeds_result_cache<read_b>);
static_assert(!selects_result_cache<tx_repo_type> && !selects_result_cache<tx_read> && !embeds_result_cache<tx_read>);
static_assert(std::same_as<tx_repo_type, db_repository<entity_type>> && std::same_as<conn_repo_type, db_repository<entity_type>> && std::same_as<cached_repo_type, db_repository<entity_type>>);
static_assert(streams_rows<read_b>);
template <typename b>
concept borrows_val_cols = requires(b&& x) { std::forward<b>(x).row({}).columns(); };
template <typename b>
concept borrows_val_q = requires(b&& x) { { std::forward<b>(x).row({}).query() } -> std::same_as<const db_query&>; };
template <typename b>
concept exposes_unfiltered_read_q = requires(const b& x) { x.query(); };
template <typename b>
concept borrows_write_q = requires(b&& x) { { std::forward<b>(x).where(db_column<entity_type, "id">() == 1).returning().query() } -> std::same_as<const db_query&>; };
static_assert(borrows_val_cols<db_values_builder&> && !borrows_val_cols<db_values_builder>);
static_assert(borrows_val_q<db_values_builder&> && !borrows_val_q<db_values_builder>);
static_assert(!exposes_unfiltered_read_q<read_b>);
static_assert(borrows_write_q<write_b&> && !borrows_write_q<write_b>);
static_assert(requires {
    { db_values_builder({"id"}).row({db_expr::value(1)}).take_query() } -> std::same_as<db_query>;
    { db_values_builder({"id"}).row({db_expr::value(1)}).take_columns() } -> std::same_as<std::vector<std::string>>;
});
static_assert(requires(read_b&& r, write_b&& w) {
    { std::move(r).select({"id"}).limit(1) } -> std::same_as<read_b&&>;
    { std::move(w).where(db_column<entity_type, "id">() == 1).returning() } -> std::same_as<write_b&&>;
});
static_assert(std::is_nothrow_copy_constructible_v<db_error> && std::is_nothrow_move_constructible_v<db_error> && std::is_nothrow_copy_assignable_v<db_error> && std::is_nothrow_move_assignable_v<db_error>);
static_assert(std::is_nothrow_copy_constructible_v<conversion_error> && std::is_nothrow_move_constructible_v<conversion_error>);
static_assert(noexcept(std::declval<db_values_builder&&>().take_query()));

#ifdef RUVIA_ENABLE_POSTGRESQL
template <typename b>
concept borrows_pg_q = requires(b&& x) { { std::forward<b>(x).from("items").distinct_on({db_expr::column("id")}).query() } -> std::same_as<const db_query&>; };
static_assert(borrows_pg_q<pg_query&> && !borrows_pg_q<pg_query>);
using pg_tx_read = decltype(pg_query_builder(std::declval<tx_read&>()).builder());
static_assert(!embeds_result_cache<pg_query> && !embeds_result_cache<pg_tx_read>);
static_assert(std::same_as<pg_tx_read, tx_read&>);
static_assert(std::derived_from<pg_field_reference<entity_type, "name">, db_field_reference<entity_type, "name">>);
static_assert(requires { { pg_query{}.select({db_expr::column("id")}).from("items").limit(1).take_query() } -> std::same_as<db_query>; });

template <typename b>
concept has_pg_read = requires(b& x, const db_expr& e) { x.from_function(e, "f"); } || requires(b& x, const db_expr& e) { x.join_function(pg_join_type::inner, e, "f"); } || requires(b& x, const db_expr& e) { x.distinct_on({e}); };
template <typename b>
concept has_pg_write = requires(b& x) { x.update_from_cte("c", "a"); } || requires(b& x) { x.delete_using_cte("c", "a"); } || requires(b& x) { x.template update_from<entity_type>("s"); } || requires(b& x) { x.template delete_using<entity_type>("s"); };
static_assert(!has_pg_read<read_b> && has_pg_read<pg_query_builder<entity_type>> && !std::is_constructible_v<pg_query_builder<entity_type>, read_b&&>);
static_assert(!has_pg_write<write_b> && has_pg_write<pg_write_query_builder<entity_type>> && !std::is_constructible_v<pg_write_query_builder<entity_type>, write_b&&>);
#endif
}  // namespace compile_time_contracts

void check_repository_builders_sync(db_driver driver, db_client& client) {
    auto repo = client.executor().repository<entity_type>();
    const bool is_pg = driver == db_driver::postgresql;

    // 1. Predicate binding, ordering, locking, relation join, and driver-specific upsert/returning validation.
    auto qb = repo.query_builder("i");
    qb.where(db_column<entity_type, "id">() >= 1).and_where(db_column<entity_type, "name">().is_not_null()).or_where(db_column<entity_type, "id">() == 2).order_by(db_column<entity_type, "name">().desc(db_nulls_order::last)).add_order_by(db_column<entity_type, "id">().asc(db_nulls_order::first)).offset(2).limit(3);
    const auto qb_s = qb.compile();
    EXPECT_NE(qb_s.sql().find(is_pg ? R"(ORDER BY "i"."name" DESC NULLS LAST, "i"."id" ASC NULLS FIRST)" : "LIMIT ? OFFSET ?"), std::string_view::npos);
    EXPECT_EQ(qb_s.params().size(), 4U);

    auto locked = repo.query_builder("i");
    if (is_pg) {
#ifdef RUVIA_ENABLE_POSTGRESQL
        const borrowed_text tables[]{"i"};
        pg_query_builder(locked).lock({.mode_ = pg_row_lock::share, .wait_ = db_row_lock_wait::nowait, .tables_ = tables});
#endif
    } else {
        locked.lock({.mode_ = db_row_lock::share, .wait_ = db_row_lock_wait::nowait});
    }
    const auto lock_s = locked.compile();
    EXPECT_NE(lock_s.sql().find(is_pg ? R"(FOR SHARE OF "i" NOWAIT)" : "LOCK IN SHARE MODE"), std::string_view::npos);

    entity_type input;
    input.set<"id">(1).set<"name">("Ada");
    const std::array<borrowed_text, 1> keys{"id"}, bad_cols{"missing"};
    db_updates upd_cols;
    upd_cols.excluded("name");
    const db_conflict_options upsert_opts = is_pg ? db_conflict_options{db_do_update{db_conflict_columns{keys}}} : db_conflict_options{db_any_unique_key{}};
    const auto upsert_sql = repo.insert_builder(input).on_conflict(upsert_opts).returning().compile();
    EXPECT_NE(upsert_sql.sql().find(is_pg ? R"(ON CONFLICT ("id") DO UPDATE SET "name" = excluded."name")" : "ON DUPLICATE KEY UPDATE `name` = VALUES(`name`)"), std::string_view::npos);
    auto upd_ret = repo.update_builder();
    upd_ret.where(db_column<entity_type, "id">() == 1).set({db_column<entity_type, "name">().set("next")}).returning({{"id"}});
    if (is_pg) {
        (void)upd_ret.get_first();
        const auto conditional = repo.insert_builder(input).on_conflict(db_do_update{db_conflict_columns{keys, db_column<entity_type, "name">().is_not_null()}, {.updates_ = upd_cols, .skip_update_if_no_values_changed_ = true}}).compile();
        EXPECT_NE(conditional.sql().find(R"(ON CONFLICT ("id") WHERE )"), std::string_view::npos);
        EXPECT_NE(conditional.sql().find(" IS DISTINCT FROM "), std::string_view::npos);
        EXPECT_THROW((void)repo.upsert(input, db_any_unique_key{}), std::invalid_argument);
        key_only_type ko;
        ko.set<"id">(1);
        const auto key_only = client.executor().repository<key_only_type>().insert_builder(ko).on_conflict(db_do_update{db_conflict_columns{keys}}).compile();
        EXPECT_NE(key_only.sql().find(R"(ON CONFLICT ("id") DO NOTHING)"), std::string_view::npos);
        EXPECT_THROW((void)client.executor().repository<key_only_type>().upsert(ko, "id", {.update_where_ = db_column<key_only_type, "id">() > 0}), std::invalid_argument);
    } else {
        EXPECT_THROW((void)upd_ret.get_first(), std::exception);
        const auto targeted = repo.insert_builder(input).on_conflict(db_do_update{db_conflict_columns{keys}}).returning().compile();
        EXPECT_EQ(targeted.sql(), upsert_sql.sql());
        EXPECT_THROW((void)repo.upsert(input, db_do_update{db_conflict_constraint{"items_pkey"}}), std::invalid_argument);
        EXPECT_THROW((void)repo.upsert(input, db_do_nothing{}), std::invalid_argument);
        EXPECT_THROW((void)repo.upsert(input, "id", {.skip_update_if_no_values_changed_ = true}), std::invalid_argument);
        EXPECT_THROW((void)repo.upsert(input, db_do_update{db_conflict_columns{keys, db_column<entity_type, "name">().is_not_null()}}), std::invalid_argument);
        key_only_type ko;
        ko.set<"id">(1);
        EXPECT_THROW((void)client.executor().repository<key_only_type>().upsert(ko, db_any_unique_key{}), std::invalid_argument);
    }
    EXPECT_THROW((void)repo.upsert(input, bad_cols), std::invalid_argument);
    db_updates bad_updates;
    bad_updates.excluded("missing");
    EXPECT_THROW((void)repo.upsert(input, "id", {.updates_ = bad_updates}), std::invalid_argument);
    upd_cols.set("name", db_expr::value("duplicate"));
    EXPECT_THROW((void)repo.upsert(input, "id", {.updates_ = upd_cols}), std::invalid_argument);

    if (driver != test::database_drivers.front()) {
        return;
    }

    // 2. Unbounded/missing-PK/computed-only writes, sparse/default batches, and insert_from vs values exclusion.
    entity_type no_pk;
    no_pk.set<"name">("new");
    EXPECT_THROW((void)repo.update({}, no_pk), std::exception);
    EXPECT_THROW((void)repo.delete_by({}), std::exception);
    EXPECT_THROW((void)repo.remove(no_pk), std::exception);
    EXPECT_THROW((void)repo.update({}, {db_column<entity_type, "id">().increment(1)}), std::exception);
    std::array<entity_type, 2> bad_batch;
    bad_batch[0].set<"id">(1).set<"name">("a");
    bad_batch[1].set<"id">(2);
    EXPECT_THROW((void)repo.upsert(bad_batch, upsert_opts), std::invalid_argument);

    auto comp_repo = client.executor().repository<computed_entity_type>();
    computed_entity_type comp_only;
    comp_only.set<"name_length">(3);
    EXPECT_THROW((void)comp_repo.update(db_column<computed_entity_type, "id">() == 1, comp_only), std::exception);
    comp_only.set<"id">(1);
    db_updates comp_cols;
    comp_cols.excluded("name_length");
    EXPECT_THROW((void)comp_repo.upsert(comp_only, "id", {.updates_ = comp_cols}), std::invalid_argument);

    auto composite_repo = client.executor().repository<composite_entity_type>();
    composite_entity_type partial_pk;
    partial_pk.set<"tenant_id">(10);
    EXPECT_THROW((void)composite_repo.remove(partial_pk), std::exception);
    partial_pk.set<"item_id">(20);
    (void)composite_repo.remove(partial_pk);

    std::array<entity_type, 2> defs;
    EXPECT_THROW((void)repo.insert(std::span<const entity_type>(defs)), std::exception);
    std::array<entity_type, 2> sparse;
    sparse[0].set<"id">(17);
    sparse[1].set<"name">("second");
    auto batch = repo.insert_builder(std::span<const entity_type>(sparse));
    auto appended = repo.insert_builder(sparse[0]);
    appended.values(sparse[1]);
    for (const auto d : {db_driver::postgresql, db_driver::mariadb}) {
        const auto b_s = batch.query().compile(d, db_parameter_mode::literal);
        const auto a_s = appended.query().compile(d, db_parameter_mode::literal);
        EXPECT_EQ(a_s.sql(), b_s.sql());
    }

    // Default-only insert atomicity & insert_from / values mutual exclusion.
    auto def_ins = repo.insert_builder(entity_type{});
    const auto def_before = def_ins.query().compile(db_driver::postgresql, db_parameter_mode::literal);
    EXPECT_EQ(def_before.sql(), R"(INSERT INTO "items" DEFAULT VALUES)");
    EXPECT_THROW(def_ins.values(std::span<const entity_type>{}), std::exception);
    EXPECT_THROW(def_ins.values(entity_type{}), std::exception);
    const auto def_after = def_ins.query().compile(db_driver::postgresql, db_parameter_mode::literal);
    EXPECT_EQ(def_after.sql(), def_before.sql());

    auto src_qb = repo.query_builder();
    src_qb.select({"id"});
    auto sel_ins = repo.insert_builder();
    sel_ins.insert_from({"id"}, src_qb);
    EXPECT_THROW(def_ins.insert_from({"id"}, src_qb), std::exception);
    EXPECT_THROW(sel_ins.values(input), std::exception);

    // 3. Numeric array decimal/double precision + non-finite rejection atomicity + batch set suffix atomicity.
    auto num_repo = client.executor().repository<numeric_array_entity>();
    for (const auto v : {decimal("1.000000000000000000000000001"), decimal("9999999999999999999999999999"), decimal("-9999999999999999999999999999")}) {
        numeric_array_entity ne;
        ne.ensure<"samples">().push_back(v);
        const auto ne_ins = num_repo.insert_builder(ne);
        const auto st = ne_ins.query().compile(db_driver::postgresql, db_parameter_mode::literal);
        const auto open = st.sql().find('{'), close = st.sql().find('}', open);
        EXPECT_TRUE(open != std::string_view::npos && close != std::string_view::npos);
        if (open != std::string_view::npos && close != std::string_view::npos) {
            EXPECT_EQ(decimal(st.sql().substr(open + 1, close - open - 1)), v);
        }
    }
    auto dbl_repo = client.executor().repository<double_array_entity>();
    for (const auto v : {std::nextafter(1.0, 2.0), (std::numeric_limits<double>::max)(), std::numeric_limits<double>::lowest()}) {
        double_array_entity de;
        de.ensure<"samples">().push_back(v);
        const auto de_ins = dbl_repo.insert_builder(de);
        const auto st = de_ins.query().compile(db_driver::postgresql, db_parameter_mode::literal);
        const auto open = st.sql().find('{'), close = st.sql().find('}', open);
        EXPECT_TRUE(open != std::string_view::npos && close != std::string_view::npos);
        if (open != std::string_view::npos && close != std::string_view::npos) {
            EXPECT_EQ(parse_finite_float<double>(st.sql().substr(open + 1, close - open - 1)), v);
        }
    }
    double_array_entity good_ne;
    good_ne.ensure<"samples">().push_back(2.0);
    auto ne_b = dbl_repo.insert_builder(good_ne);
    const auto ne_before = ne_b.query().compile(db_driver::postgresql, db_parameter_mode::literal);
    for (const auto bad : {std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()}) {
        model_array<double> bad_samples;
        bad_samples.push_back(1.0);
        bad_samples.push_back(bad);
        good_ne.set<"samples">(std::move(bad_samples));
        EXPECT_THROW(ne_b.values(good_ne), std::invalid_argument);
        const auto ne_after = ne_b.query().compile(db_driver::postgresql, db_parameter_mode::literal);
        EXPECT_EQ(ne_after.sql(), ne_before.sql());
    }

    auto atom_u = comp_repo.update_builder("i");
    atom_u.set(db_column<computed_entity_type, "name">().set("original")).where(db_column<computed_entity_type, "id">() == 7);
    const auto u_before = atom_u.query().compile(db_driver::postgresql, db_parameter_mode::literal);
    for (const auto& bad : std::array{db_assignment{"unknown", db_expr::value(9)}, db_assignment{"name_length", db_expr::value(9)}, db_assignment{"name", db_expr{}}}) {
        const db_assignment batch_set[]{{"name", db_expr::value("nope")}, {"id", db_expr::value(99)}, bad};
        EXPECT_THROW(atom_u.set(std::span<const db_assignment>(batch_set)), std::exception);
        const auto u_after = atom_u.query().compile(db_driver::postgresql, db_parameter_mode::literal);
        EXPECT_EQ(u_after.sql(), u_before.sql());
    }
}

TEST(Ruvia, db_repository_builders_validation_batches_atomicity_and_upsert_rules) {
    for (const auto driver : test::database_drivers) {
        test::with_connected_db_client(driver, [driver](db_client& client) -> task<void> {
            check_repository_builders_sync(driver, client);
            co_return;
        });
    }
}

TEST(Ruvia, db_entity_rows_statement_take_and_error_contracts) {
    model_array<entity_type> rows;
    rows.reserve(1);
    entity_type row;
    std::string name(160, 'n');
    const char* const name_ptr = name.data();
    row.set<"id">(7).set<"name">(std::move(name));
    rows.push_back(std::move(row));
    const auto* const vec_ptr = &rows[0];
    auto taken_rows = std::move(rows).take_items();
    EXPECT_TRUE(rows.empty());
    ASSERT_EQ(taken_rows.size(), 1U);
    EXPECT_EQ(&taken_rows[0], vec_ptr);
    const std::string taken_name = std::move(taken_rows[0]).take<"name">();
    EXPECT_EQ(taken_name.data(), name_ptr);
    EXPECT_FALSE(taken_rows[0].is_present<"name">());

    db_query q;
    q.select(db_expr::column("id")).from("items").where(db_expr::column("name") == db_expr::value(std::string(160, 'p')));
    auto compiled = q.compile(db_driver::postgresql);
    const char* const sql_ptr = compiled.sql().data();
    const auto* const params_ptr = compiled.params().data();
    const std::string taken_sql = std::move(compiled).take_sql();
    const auto taken_params = std::move(compiled).take_params();
    EXPECT_EQ(taken_sql.data(), sql_ptr);
    EXPECT_EQ(taken_params.data(), params_ptr);
    EXPECT_TRUE(compiled.sql().empty() && compiled.params().empty());

    const db_error err(backend_error_code::command_failed, db_driver::postgresql, "dup", {.vendor_code_ = 23505, .sqlstate_ = "23505", .constraint_name_ = "users_email_key"});
    const db_error copy(err);
    EXPECT_TRUE(copy.driver() == db_driver::postgresql && copy.vendor_code() == 23505 && copy.sqlstate() == "23505" && copy.constraint_name() == "users_email_key");
    const db_error plain(backend_error_code::timeout, db_driver::mariadb, "timed out");
    EXPECT_FALSE(plain.sqlstate().has_value() || plain.constraint_name().has_value());

    const auto vq = db_values_builder({"id", "name"}).row({db_expr::value(1), db_expr::value("alice")}).take_query();
#ifdef RUVIA_ENABLE_POSTGRESQL
    const auto vc = vq.compile(db_driver::postgresql);
    EXPECT_NE(vc.sql().find("VALUES"), std::string_view::npos);
#else
    (void)vq;
#endif
}

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_repository_pg_typed_joins_read_only_soft_delete_and_lifecycle) {
    using peer_type = test::backend_startup_peer;
    std::vector<peer_type::postgres_reply> replies(6, peer_type::postgres_reply{.column_ = "", .command_ = "UPDATE 1"});
    replies.push_back(peer_type::postgres_reply{.columns_ = {"id", "title", "views", "revision", "updated_at", "deleted_at"}, .values_ = {}});
    replies.push_back(peer_type::postgres_reply{.column_ = "", .command_ = "DELETE 1"});
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::move(replies));
    test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [](db_client& client) -> task<void> {
        // 1. Typed joins, DISTINCT ON, read-only column omitted on write & included on RETURNING, UPDATE FROM / DELETE USING.
        auto roles = client.executor().repository<role_entity>();
        auto rq = roles.query_builder("r");
        rq.join<user_role_entity>(db_join_type::inner, "ur", db_column<user_role_entity, "role_id">() == db_column<role_entity, "id">()).where(db_column<user_role_entity, "user_id">("ur") == 42).order_by(db_column<role_entity, "id">()).add_order_by(db_column<user_role_entity, "role_id">("ur"), order_direction::desc);
        pg_query_builder(rq).distinct_on({db_column<role_entity, "id">()});
        const auto rq_s = rq.compile();
        EXPECT_NE(rq_s.sql().find(R"(SELECT DISTINCT ON ("r"."id"))"), std::string_view::npos);

        auto devs = client.executor().repository<trigger_populated_entity>();
        trigger_populated_entity dev;
        dev.set<"id">(1).set<"name">("s1").set<"revision">(1).set<"protocol_address">("ignored").set<"updated_at">("now");
        const borrowed_text pk[]{"id"};
        auto ins_dev = devs.insert_builder(dev);
        ins_dev.on_conflict(db_do_update{db_conflict_columns{pk}, {.skip_update_if_no_values_changed_ = true}}).returning();
        const auto ins_s = ins_dev.compile();
        EXPECT_EQ(ins_s.sql().find(R"(protocol_address") VALUES)"), std::string_view::npos);
        EXPECT_NE(ins_s.sql().find(R"(RETURNING "devices"."id", "devices"."name", "devices"."revision", "devices"."protocol_address", "devices"."updated_at")"), std::string_view::npos);

        auto del_u = devs.delete_builder("d");
        pg_write_query_builder(del_u).delete_using<role_entity>("r");
        del_u.join_cte(db_join_type::inner, "expired", "e", db_column<role_entity, "id">("r") == db_column<role_entity, "id">("e")).where(db_column<trigger_populated_entity, "id">() == db_column<role_entity, "id">("r")).returning({{"id"}});
        const auto del_s = del_u.compile();
        EXPECT_NE(del_s.sql().find(R"(DELETE FROM "devices" AS "d" USING "roles" AS "r" INNER JOIN "expired" AS "e")"), std::string_view::npos);

        // 2. Soft-delete filter propagation into EXISTS and IN/NOT IN subqueries & with_deleted() opt-out;
        //    RUVIA_DB_COLUMN("type") SQL mapping; pg_column portable methods without .field(); conflict lifecycle stamping.
        auto articles = client.executor().repository<soft_entity>();
        auto live_a = articles.query_builder("s");
        live_a.select({"id"}).where(db_column<soft_entity, "views">() > 0);
        auto p_live = client.executor().repository<parent>().query_builder("p");
        p_live.where(live_a.exists());
        const auto pl_s = p_live.compile();
        EXPECT_NE(pl_s.sql().find(R"(("s"."deleted_at" IS NULL))"), std::string_view::npos);
        auto p_in = client.executor().repository<parent>().query_builder("p");
        p_in.where(db_column<parent, "id">().in(live_a));
        const auto pin_s = p_in.compile();
        EXPECT_NE(pin_s.sql().find(R"(("s"."deleted_at" IS NULL))"), std::string_view::npos);
        auto p_not_in = client.executor().repository<parent>().query_builder("p");
        p_not_in.where(db_column<parent, "id">().not_in(live_a));
        const auto pnin_s = p_not_in.compile();
        EXPECT_NE(pnin_s.sql().find(R"(("s"."deleted_at" IS NULL))"), std::string_view::npos);
        live_a.with_deleted();
        auto p_any = client.executor().repository<parent>().query_builder("p");
        p_any.where(live_a.exists());
        const auto pa_s = p_any.compile();
        EXPECT_EQ(pa_s.sql().find("deleted_at"), std::string_view::npos);
        auto p_in_all = client.executor().repository<parent>().query_builder("p");
        p_in_all.where(db_column<parent, "id">().in(live_a));
        const auto p_in_all_s = p_in_all.compile();
        EXPECT_EQ(p_in_all_s.sql().find("deleted_at"), std::string_view::npos);

        // RUVIA_DB_COLUMN("type") maps C++ field `type_` to SQL column `"type"`.
        auto typed_repo = client.executor().repository<aliased_col_entity>();
        const auto typed_sql = typed_repo.query_builder("t").where(db_column<aliased_col_entity, "type_">() == "sensor").compile();
        EXPECT_NE(typed_sql.sql().find(R"("t"."type" = $1)"), std::string_view::npos);
        EXPECT_EQ(typed_sql.sql().find("type_"), std::string_view::npos);
        // pg_column inherits db_field_reference portable methods directly without .field().
        const auto pg_col = pg_column<aliased_col_entity, "type_">();
        const auto pg_col_sql = typed_repo.query_builder("t").where((pg_col == "sensor") && pg_col.ilike("s%")).order_by(pg_col.asc()).compile();
        EXPECT_NE(pg_col_sql.sql().find(R"(("t"."type" = $1))"), std::string_view::npos);
        EXPECT_NE(pg_col_sql.sql().find(R"(ILIKE)"), std::string_view::npos);

        // 3. Wire verification: all 6 write entry points stamp updated_at & bump revision unless caller assigns it,
        //    plus find_by_id() and delete_by_id() on single-PK entities.
        const auto row = db_column<soft_entity, "id">() == 1;
        (void)co_await articles.restore(row);
        (void)co_await articles.soft_delete(row);
        (void)co_await articles.update(row, {db_column<soft_entity, "views">().increment(1)});
        const std::array assigns{db_column<soft_entity, "views">().set(5)};
        (void)co_await articles.update(row, std::span<const db_assignment>(assigns));
        soft_entity item;
        item.set<"id">(1).set<"views">(7);
        (void)co_await articles.upsert(item, pk);
        item.set<"title">("draft");
        db_updates custom;
        custom.set("views", db_expr::null());
        const auto inferred = articles.insert_builder(item).on_conflict(db_do_update{db_conflict_columns{pk}, {.updates_ = custom}}).compile();
        EXPECT_NE(inferred.sql().find(R"(SET "views" = NULL, "title" = excluded."title", "updated_at" = "now"())"), std::string_view::npos);
        custom.excluded("revision");
        const auto explicit_updates = articles.insert_builder(item).on_conflict(db_do_update{db_conflict_columns{pk}, {.updates_ = custom}}).compile();
        EXPECT_TRUE(explicit_updates.sql().ends_with(R"(SET "views" = NULL, "revision" = excluded."revision", "updated_at" = "now"())"));
        soft_entity explicit_rev;
        explicit_rev.set<"revision">(42);
        (void)co_await articles.update(row, explicit_rev);
        (void)co_await articles.find_by_id(std::int64_t{99});
        (void)co_await articles.delete_by_id(std::int64_t{99});
    });
    const auto stmts = peer.postgres_parses();
    ASSERT_EQ(stmts.size(), 8U);
    for (std::size_t i = 0; i < 6U; ++i) {
        EXPECT_NE(stmts[i].sql_.find(R"("updated_at" = "now"())"), std::string::npos);
        EXPECT_EQ(stmts[i].sql_.find(R"("revision" = ("articles"."revision" + $)") != std::string::npos, i + 1 < 6U);
    }
    EXPECT_NE(stmts[5].sql_.find(R"("revision" = $)"), std::string::npos);
    EXPECT_NE(stmts[6].sql_.find(R"(WHERE (("articles"."id" = $1) AND ("articles"."deleted_at" IS NULL)) LIMIT $2)"), std::string::npos) << stmts[6].sql_;
    EXPECT_NE(stmts[7].sql_.find(R"(DELETE FROM "articles" WHERE ("articles"."id" = $1))"), std::string::npos);
}

TEST(Ruvia, db_repository_pg_wire_parameters_array_bounds_and_result_columns) {
    using peer_type = test::backend_startup_peer;
    struct arr_case {
        std::string_view text;
        std::vector<int> vals;
    };
    const std::array valid_arr{
        arr_case{"{7,8,9}", {7, 8, 9}},
        arr_case{"[0:2]={7,8,9}", {7, 8, 9}},
        arr_case{"[0:0]={7}", {7}},
        arr_case{"[-3:-1]={9,7,8}", {9, 7, 8}},
        arr_case{"[2:4]={8,9,7}", {8, 9, 7}},
        arr_case{"[-2147483648:-2147483647]={7,8}", {7, 8}},
        arr_case{"[2147483645:2147483646]={8,9}", {8, 9}},
        arr_case{"{}", {}},
    };
    const std::array invalid_arr{
        "[0:2]={7,8}",
        "[-3:-1]={7,8,9,10}",
        "[2:1]={7}",
        "[0:1]={}",
        "[-2147483649:-2147483648]={7,8}",
        "[2147483647:2147483648]={7,8}",
        "[2147483647:2147483647]={7}",
        "[-2147483648:2147483647]={7}",
        "[-2147483648:-1]={7}",
        "[:1]={7}",
        "[0:]={7}",
        "[0:0]{7}",
        "[0:0]x={7}",
        "[0:1][0:1]={{7,8},{9,10}}",
        "{{7,8},{9,10}}",
        R"({  "})",
        R"({"7"8})",
        R"({7\})",
        "{7, }",
        "[1:3]={7}",
        "[0:2147483646]={7}",
    };

    std::vector<peer_type::postgres_reply> replies{
        {.rows_ = {"raw"}},
        {.rows_ = {"compiled"}},
        {.rows_ = {"first"}},
        {.rows_ = {"second"}},
    };
    for (const auto& c : valid_arr) {
        replies.push_back({.column_ = "values", .type_ = 1007, .rows_ = {std::string(c.text)}});
    }
    for (const auto s : invalid_arr) {
        replies.push_back({.column_ = "values", .type_ = 1007, .rows_ = {s}});
    }
    replies.push_back({.column_ = "values", .type_ = 1007, .rows_ = {"[0:2147483646]={7}"}});
    replies.push_back({.column_ = "values", .type_ = 1007, .rows_ = {"{21,22}"}});
    replies.push_back({.columns_ = {"id", "name", "name"}, .values_ = {{"1", "first", "second"}}});
    replies.push_back({.columns_ = {"name", "id"}, .values_ = {{"third", "3"}}});

    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::move(replies));
    test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
        auto exec = connected.executor();
        // 1. Binary OIDs (int8/float8/bool/untyped text), json_build_object casts, lazy input ownership & NUL rejection.
        const std::array<db_value, 4> p0{db_value{5}, db_value{5.0}, db_value{true}, db_value{"text"}};
        (void)co_await exec.query("SELECT $1, $2, $3, $4", std::span<const db_value>(p0));
        auto lazy_q = [&] {
            db_query q;
            q.select(db_expr::call("json_build_object", {db_expr::value("k"), db_expr::value(5)})).from("records");
            return exec.query(q);
        }();
        (void)co_await std::move(lazy_q);
        auto lazy_p = [&] {
            const std::array<char, 4> unterm{'a', 'b', 'c', '!'};
            const std::string long_val(256, 'x');
            const std::array ps{db_value{std::string_view(unterm.data(), 3)}, db_value{long_val}, db_value{std::string_view{}}, db_value{nullptr}, db_value{false}, db_value{-7}, db_value{std::uint64_t{18446744073709551615ULL}}, db_value{1.5}};
            return exec.query("SELECT $1, $2, $3, $4, $5, $6, $7, $8", ps);
        }();
        (void)co_await std::move(lazy_p);
        const std::string nul_txt("a\0b", 3);
        const std::array bad_p{db_value{std::string_view(nul_txt)}};
        EXPECT_THROW((void)co_await exec.query("SELECT $1", bad_p), std::invalid_argument);
        const std::array next_p{db_value{"next"}, db_value{9}};
        (void)co_await exec.query("SELECT $1, $2", next_p);

        // 2. PG array bounds decoding + bounded allocation on get_scalar + recovery.
        auto arr_repo = exec.repository<int_array_entity>();
        for (const auto& c : valid_arr) {
            const auto rows = co_await arr_repo.find();
            EXPECT_TRUE(rows.size() == 1U && std::ranges::equal(rows[0].get<"values">(), c.vals));
        }
        for (const auto s : invalid_arr) {
            SCOPED_TRACE(s);
            try {
                (void)co_await arr_repo.find();
                ADD_FAILURE();
            } catch (const conversion_error& e) {
                EXPECT_EQ(e.code(), conversion_error::code_type::invalid_format);
            }
        }
        try {
            (void)co_await arr_repo.query_builder().get_scalar<std::vector<int>>();
            ADD_FAILURE();
        } catch (const conversion_error& e) {
            EXPECT_EQ(e.code(), conversion_error::code_type::invalid_format);
        }
        const auto ok_arr = co_await arr_repo.query_builder().get_scalar<std::vector<int>>();
        EXPECT_TRUE(ok_arr && std::ranges::equal(*ok_arr, std::array{21, 22}));

        // 3. Repeated mapped result column rejected as invalid_format without wildcards; subsequent query succeeds.
        auto ent_repo = exec.repository<entity_type>();
        try {
            (void)co_await ent_repo.find();
            ADD_FAILURE();
        } catch (const conversion_error& e) {
            EXPECT_EQ(e.code(), conversion_error::code_type::invalid_format);
        }
        const auto ok_ent = co_await ent_repo.find();
        EXPECT_TRUE(ok_ent.size() == 1U && ok_ent[0].get<"id">() == 3 && ok_ent[0].get<"name">() == "third");
    });

    const auto parses = peer.postgres_parses();
    ASSERT_GE(parses.size(), 4U);
    EXPECT_EQ(parses[0].parameter_types_, (std::vector<std::uint32_t>{20, 701, 16, 0}));
    EXPECT_EQ(parses[0].parameter_values_, (std::vector<std::optional<std::string>>{pg_be_i64(5), pg_be_f64(5.0), std::string("\x01", 1), "text"}));
    EXPECT_EQ(parses[1].sql_, R"(SELECT "json_build_object"($1::text, $2::int8) FROM "records")");
    EXPECT_EQ(parses[1].parameter_types_, (std::vector<std::uint32_t>{0, 20}));
    EXPECT_EQ(parses[2].parameter_values_, (std::vector<std::optional<std::string>>{"abc", std::string(256, 'x'), "", std::nullopt, std::string("\x00", 1), pg_be_i64(-7), "18446744073709551615", pg_be_f64(1.5)}));
    EXPECT_EQ(parses[3].parameter_values_, (std::vector<std::optional<std::string>>{"next", pg_be_i64(9)}));
}

task<std::string> run_shared_repo_query(const db_repository<entity_type>& repo, std::int64_t id) {
    auto b = repo.query_builder();
    b.where(db_column<entity_type, "id">() == id);
    const auto rows = co_await b.get_raw_many();
    co_return rows.empty() ? std::string{} : std::string(rows.front()[std::size_t{0}].raw_text().value_or(""));
}

TEST(Ruvia, db_repository_pg_shared_runner_policy_and_templated_relations) {
    using peer_type = test::backend_startup_peer;
    const auto ent_row = [](char st) {
        return peer_type::postgres_reply{.status_ = st, .columns_ = {"id", "name"}, .values_ = {{"1", "alpha"}}};
    };
    const auto cnt_row = [](char st) {
        return peer_type::postgres_reply{.column_ = "count", .rows_ = {"1"}, .status_ = st};
    };
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
        {
            {.rows_ = {"from-executor"}},
            ent_row('I'),
            cnt_row('I'),
            ent_row('I'),
            cnt_row('I'),
            ent_row('I'),
            cnt_row('I'),
            {.column_ = "", .command_ = "BEGIN", .status_ = 'T'},
            {.rows_ = {"from-tx"}, .status_ = 'T'},
            {.rows_ = {"from-tx-opts"}, .status_ = 'T'},
            ent_row('T'),
            cnt_row('T'),
            ent_row('T'),
            cnt_row('T'),
            ent_row('T'),
            cnt_row('T'),
            {.column_ = "", .command_ = "COMMIT"},
            {.columns_ = {"id"}, .values_ = {{"7"}}},
            {.columns_ = {"id", "parent_id"}, .values_ = {{"70", "7"}, {"71", "7"}}},
            {.columns_ = {"id"}, .values_ = {{"7"}}},
            {.column_ = "count", .rows_ = {"1"}},
            {.columns_ = {"id", "parent_id"}, .values_ = {{"70", "7"}}},
            {.column_ = "", .command_ = "TRUNCATE TABLE"},
        });
    test::run_db_client(peer.config(), {}, [](db_client& connected) -> task<void> {
        const auto exec = connected.executor();
        EXPECT_EQ(co_await run_shared_repo_query(exec.repository<entity_type>(), 1), "from-executor");

        const auto one_shot = exec.with_statement_policy(db_statement_policy::unnamed_one_shot);
        for (int i = 0; i < 3; ++i) {
            const auto [rows, total] = co_await one_shot.repository<entity_type>().find_and_count();
            EXPECT_TRUE(rows.size() == 1U && total == 1U);
        }

        co_await exec.in_transaction([](db_transaction& tx) -> task<void> {
            const auto tx_repo = tx.repository<entity_type>();
            const auto tx_opts = tx.with_options({.timeout_ = std::chrono::seconds(5)}).repository<entity_type>();
            const auto tx_os = tx.with_statement_policy(db_statement_policy::unnamed_one_shot).repository<entity_type>();
            auto owner = std::move(tx);
            EXPECT_EQ(co_await run_shared_repo_query(tx_repo, 2), "from-tx");
            EXPECT_EQ(co_await run_shared_repo_query(tx_opts, 3), "from-tx-opts");
            for (int i = 0; i < 3; ++i) {
                const auto [rows, total] = co_await tx_os.find_and_count();
                EXPECT_TRUE(rows.size() == 1U && total == 1U);
            }
            co_await owner.commit();
            EXPECT_THROW((void)tx_opts.find(), std::logic_error);
            entity_type clean;
            clean.set<"id">(1).set<"name">("alpha");
            clean.clear_dirty();
            EXPECT_THROW((void)tx_repo.update(clean), std::logic_error);
        });

        const auto p_repo = exec.repository<parent>();
        auto parents = p_repo.query_builder();
        parents.preload(db_relation<parent, "children">());
        const auto first = co_await parents.get_first();
        EXPECT_TRUE(first && first->get<"id">() == 7 && first->get<"children">().size() == 2U);
        const auto [rows, total] = co_await parents.get_many_and_count();
        EXPECT_TRUE(total == 1U && rows.size() == 1U && rows[0].get<"children">().size() == 1U);
        (void)co_await p_repo.truncate();
    });
    // 1 shared + 6 pooled one-shot + BEGIN + 1 tx shared prepare + 0 reused tx_opts + 6 tx one-shot + COMMIT + 6 preload/truncate = 22 parses.
    EXPECT_EQ(peer.postgres_parses().size(), 22U);
}
#endif

#ifdef RUVIA_ENABLE_MARIADB
TEST(Ruvia, db_repository_relation_decoder_deduplicates_binary_single_pk_rows) {
    using peer_type = test::backend_startup_peer;
    constexpr std::uint8_t type_longlong = 8;
    const auto le_i64 = [](std::int64_t v) {
        const auto bits = static_cast<std::uint64_t>(v);
        std::string out(8, '\0');
        for (std::size_t i = 0; i < 8; ++i) {
            out[i] = static_cast<char>((bits >> (i * 8U)) & 0xffU);
        }
        return out;
    };
    constexpr std::int64_t pa = 1000000000000000001LL, pb = 1000000000000000002LL;
    constexpr std::int64_t ca1 = 2000000000000000001LL, ca2 = 2000000000000000002LL, cb1 = 2000000000000000003LL, cb2 = 2000000000000000004LL;
    using bin_row = std::vector<std::optional<std::string>>;
    peer_type peer(
        std::vector<peer_type::maria_reply>{{
            .columns_ = {{.name_ = "id", .type_ = type_longlong, .length_ = 20}, {.name_ = "__ruvia_column_0", .type_ = type_longlong, .length_ = 20}, {.name_ = "__ruvia_column_1", .type_ = type_longlong, .length_ = 20}},
            .binary_rows_ = {bin_row{le_i64(pa), le_i64(ca1), le_i64(pa)}, bin_row{le_i64(pb), le_i64(cb1), le_i64(pb)}, bin_row{le_i64(pa), le_i64(ca2), le_i64(pa)}, bin_row{le_i64(pb), le_i64(cb2), le_i64(pb)}},
        }},
        peer_type::after_startup::idle);
    auto cfg = peer.config(db_driver::mariadb);
    cfg.username_ = "test";
    test::run_db_client(cfg, {}, [](db_client& connected) -> task<void> {
        auto b = connected.executor().repository<parent>().query_builder();
        b.left_join_and_select("children", "c").where(db_column<parent, "id">() >= std::int64_t{0});
        const auto roots = co_await b.get_many();
        EXPECT_EQ(roots.size(), 2U);
        if (roots.size() == 2U) {
            EXPECT_TRUE(roots[0].get<"id">() == pa && roots[0].get<"children">().size() == 2U && roots[0].get<"children">()[0].get<"id">() == ca1 && roots[0].get<"children">()[1].get<"id">() == ca2);
            EXPECT_TRUE(roots[1].get<"id">() == pb && roots[1].get<"children">().size() == 2U && roots[1].get<"children">()[0].get<"id">() == cb1 && roots[1].get<"children">()[1].get<"id">() == cb2);
        }
    });
}
#endif

}  // namespace db_repository_test
