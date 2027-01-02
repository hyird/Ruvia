#include <array>
#include <chrono>
#include <cstdint>
#include <exception>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "db/cache_test_support.h"
#include "db_test_harness.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/db_client.h"
#include "ruvia/db_connection.h"
#include "ruvia/db_entity.h"
#include "ruvia/db_expr.h"
#include "ruvia/db_query.h"
#include "ruvia/db_query_cache_store.h"
#include "ruvia/db_repository.h"
#include "ruvia/db_schema.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_timer.h"
#ifdef RUVIA_ENABLE_POSTGRESQL
#include "ruvia/db_pg_listener.h"
#include "ruvia/db_pg_query.h"
#endif
#include "worker_task_fixture.h"

namespace new_sql_capabilities_test {
using namespace ruvia;

RUVIA_MODEL(page_item_entity,
    RUVIA_DB_TABLE("ruvia_page_items"),
    RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(title, std::string),
    RUVIA_REQUIRED_FIELD(note, std::string, RUVIA_NULLABLE));

TEST(NewSqlCapabilities, SchemaMediumLongTextAndMariaDbTableOptions) {
    db_table_definition table;
    table.name_ = "articles";
    table.columns_ = {
        db_schema_column{.name_ = "id", .type_ = {.data_type_ = db_data_type::big_int}, .primary_key_ = true},
        db_schema_column{.name_ = "summary", .type_ = {.data_type_ = db_data_type::medium_text}},
        db_schema_column{.name_ = "body", .type_ = {.data_type_ = db_data_type::long_text}},
    };
    table.dialect_options_ = db_mariadb_table_options{
        .engine_ = "InnoDB",
        .charset_ = "utf8mb4",
        .collate_ = "utf8mb4_unicode_ci",
    };

    db_schema maria_schema({.driver_ = db_driver::mariadb});
    maria_schema.create_table(table);
    const auto maria_migrations = maria_schema.compile("m1");
    ASSERT_EQ(maria_migrations.size(), 1U);
    const std::string maria_sql(maria_migrations[0].sql());
    EXPECT_NE(maria_sql.find("MEDIUMTEXT"), std::string::npos) << maria_sql;
    EXPECT_NE(maria_sql.find("LONGTEXT"), std::string::npos) << maria_sql;
    EXPECT_NE(maria_sql.find("ENGINE=InnoDB"), std::string::npos) << maria_sql;
    EXPECT_NE(maria_sql.find("DEFAULT CHARSET=utf8mb4"), std::string::npos) << maria_sql;
    EXPECT_NE(maria_sql.find("COLLATE=utf8mb4_unicode_ci"), std::string::npos) << maria_sql;

    db_schema pg_schema_fail({.driver_ = db_driver::postgresql});
    EXPECT_THROW(pg_schema_fail.create_table(table), std::invalid_argument);

    table.dialect_options_ = db_pg_table_options{.unlogged_ = true};
    db_schema maria_pg_opt_fail({.driver_ = db_driver::mariadb});
    EXPECT_THROW(maria_pg_opt_fail.create_table(table), std::invalid_argument);

    db_schema pg_unlogged_schema({.driver_ = db_driver::postgresql});
    pg_unlogged_schema.create_table(table);
    const auto pg_unlogged_migrations = pg_unlogged_schema.compile("m_unlogged");
    ASSERT_EQ(pg_unlogged_migrations.size(), 1U);
    EXPECT_NE(pg_unlogged_migrations[0].sql().find("CREATE UNLOGGED TABLE"), std::string_view::npos);

    table.dialect_options_ = std::monostate{};
    db_schema pg_schema({.driver_ = db_driver::postgresql});
    pg_schema.create_table(table);
    const auto pg_migrations = pg_schema.compile("m2");
    ASSERT_EQ(pg_migrations.size(), 1U);
    const std::string pg_sql(pg_migrations[0].sql());
    EXPECT_EQ(pg_sql.find("MEDIUMTEXT"), std::string::npos) << pg_sql;
    EXPECT_EQ(pg_sql.find("LONGTEXT"), std::string::npos) << pg_sql;
    EXPECT_NE(pg_sql.find("TEXT"), std::string::npos) << pg_sql;
}

TEST(NewSqlCapabilities, EntityOwnerTryGetAndGetOr) {
    page_item_entity item;
    EXPECT_EQ(item.try_get<"title">(), nullptr);
    EXPECT_EQ(item.get_or<"title">(std::string("fallback")), "fallback");
    EXPECT_EQ(item.try_get<"note">(), nullptr);
    EXPECT_EQ(item.get_or<"note">(std::string("none")), "none");

    item.set<"title">("hello");
    item.set_null<"note">();
    ASSERT_NE(item.try_get<"title">(), nullptr);
    EXPECT_EQ(*item.try_get<"title">(), "hello");
    EXPECT_EQ(item.get_or<"title">(std::string("fallback")), "hello");
    EXPECT_EQ(item.try_get<"note">(), nullptr);
    EXPECT_EQ(item.get_or<"note">(std::string("default_note")), "default_note");

    item.set<"note">("present");
    ASSERT_NE(item.try_get<"note">(), nullptr);
    EXPECT_EQ(*item.try_get<"note">(), "present");
}

TEST(NewSqlCapabilities, DbExprAllAnyAndInHelpers) {
    const std::array<db_predicate, 3> preds{
        db_predicate{},
        db_expr::column("status") == 1,
        db_expr::column("enabled") == true,
    };
    const auto combined_and = db_expr::all(preds);
    const auto combined_or = db_expr::any(preds);
    const std::array<db_value, 3> ids{db_value(std::int64_t{10}), db_value(std::int64_t{20}), db_value(std::int64_t{30})};
    const auto in_pred = db_expr::in(db_expr::column("id"), ids);

    db_query q;
    q.select({db_selection{"id"}}).from("items").where(combined_and && combined_or && in_pred);
    const auto compiled = q.compile(db_driver::postgresql);
    EXPECT_NE(compiled.sql().find("AND"), std::string::npos) << compiled.sql();
    EXPECT_NE(compiled.sql().find("OR"), std::string::npos) << compiled.sql();
    EXPECT_NE(compiled.sql().find("IN ($"), std::string::npos) << compiled.sql();
    EXPECT_EQ(compiled.params().size(), 7U);

    const std::array<db_predicate, 1> only_empty{db_predicate{}};
    EXPECT_TRUE(db_expr::all(only_empty).empty());
    EXPECT_TRUE(db_expr::any(only_empty).empty());
}

TEST(NewSqlCapabilities, DbClientTlsModeHasNoInsecureSkipVerify) {
    static_assert(!std::same_as<decltype(db_config{}.tls_), http_client_tls_config>);
    static_assert(std::same_as<decltype(db_config{}.tls_.mode_), client_tls_mode>);
}

struct hop_org_entity;
struct hop_author_entity;
struct hop_article_entity;

struct hop_org_entity final : model_base<hop_org_entity,
                                  RUVIA_DB_TABLE("orgs"),
                                  RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK),
                                  RUVIA_REQUIRED_FIELD(name, std::string),
                                  RUVIA_REQUIRED_FIELD(deleted_at, std::string, RUVIA_NULLABLE, RUVIA_DB_DELETED_AT)> {};

struct hop_author_entity final : model_base<hop_author_entity,
                                     RUVIA_DB_TABLE("authors"),
                                     RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK),
                                     RUVIA_REQUIRED_FIELD(org_id, std::int64_t),
                                     RUVIA_REQUIRED_FIELD(deleted_at, std::string, RUVIA_NULLABLE, RUVIA_DB_DELETED_AT),
                                     db_many_to_one<"org", hop_org_entity, db_join_column<"org_id", "id">>> {};

struct hop_article_entity final : model_base<hop_article_entity,
                                      RUVIA_DB_TABLE("articles"),
                                      RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK),
                                      RUVIA_REQUIRED_FIELD(author_id, std::int64_t),
                                      RUVIA_REQUIRED_FIELD(title, std::string),
                                      RUVIA_REQUIRED_FIELD(revision, std::int64_t, RUVIA_DB_VERSION),
                                      RUVIA_REQUIRED_FIELD(deleted_at, std::string, RUVIA_NULLABLE, RUVIA_DB_DELETED_AT),
                                      db_many_to_one<"author", hop_author_entity, db_join_column<"author_id", "id">>> {};

TEST(NewSqlCapabilities, OptimisticLockSoftDeleteCteHydrationAndMultiHopJoinCompilation) {
    test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::idle,
        {{.column_ = "", .command_ = "UPDATE 1"}});
    query_cache_test::run_cached_client(peer.config(), [&](db_client& client) -> task<void> {
        const auto cached = client.executor().with_cache().with_options({.timeout_ = std::chrono::seconds(5)}).with_statement_policy(db_statement_policy::unnamed_one_shot);
        EXPECT_EQ(cached.statement_policy(), db_statement_policy::unnamed_one_shot);
        EXPECT_TRUE(cached.worker().is_current());

        auto articles = client.executor().repository<hop_article_entity>();

        // 1. Multi-hop non-hydrated join (.left_join("author", "a").left_join("a.org", "o"))
        auto hop_q = articles.query_builder("art");
        hop_q.left_join("author", "a").left_join("a.org", "o").select({db_column<hop_article_entity, "id">("art").select(), db_column<hop_org_entity, "name">("o").as("org_name")});
        const auto hop_compiled = hop_q.compile();
        const auto hop_sql = hop_compiled.sql();
        EXPECT_NE(hop_sql.find(R"(LEFT JOIN "authors" AS "a" ON ("art"."author_id" = "a"."id"))"), std::string_view::npos) << hop_sql;
        EXPECT_NE(hop_sql.find(R"(LEFT JOIN "orgs" AS "o" ON ("a"."org_id" = "o"."id"))"), std::string_view::npos) << hop_sql;

        // 2. Hydrated join soft-delete filtering on target ON clause (and opt-out via with_deleted())
        auto hyd_q = articles.query_builder("art");
        hyd_q.left_join_and_select("author", "a");
        const auto hyd_active_compiled = hyd_q.compile();
        const auto hyd_active_sql = hyd_active_compiled.sql();
        EXPECT_NE(hyd_active_sql.find(R"("a"."deleted_at" IS NULL)"), std::string_view::npos) << hyd_active_sql;
        EXPECT_NE(hyd_active_sql.find(R"("art"."deleted_at" IS NULL)"), std::string_view::npos) << hyd_active_sql;
        hyd_q.with_deleted();
        const auto hyd_all_compiled = hyd_q.compile();
        const auto hyd_all_sql = hyd_all_compiled.sql();
        EXPECT_EQ(hyd_all_sql.find(R"(IS NULL)"), std::string_view::npos) << hyd_all_sql;

        // 3. CTE with("cte", qb) embeds soft-delete filter unless qb.with_deleted() was set
        auto cte_src = client.executor().repository<hop_org_entity>().query_builder("org_src");
        cte_src.select({"id"});
        auto cte_outer = articles.query_builder("art");
        cte_outer.with("active_orgs", cte_src);
        const auto cte_compiled = cte_outer.compile();
        const auto cte_sql = cte_compiled.sql();
        EXPECT_NE(cte_sql.find(R"("org_src"."deleted_at" IS NULL)"), std::string_view::npos) << cte_sql;

        // 4. Optimistic locking: repo.update(entity) requires loaded version and appends WHERE ... AND revision = $...
        hop_article_entity missing_rev;
        missing_rev.set<"id">(7).set<"title">("draft");
        EXPECT_THROW((void)articles.update(missing_rev), std::invalid_argument);

        hop_article_entity loaded;
        loaded.set<"id">(7).set<"revision">(3).clear_dirty().set<"title">("published");
        const auto updated = co_await articles.update(loaded);
        EXPECT_EQ(updated.affected_rows(), 1U);
    });
    const auto parses = peer.postgres_parses();
    ASSERT_EQ(parses.size(), 1U);
    EXPECT_NE(parses[0].sql_.find(R"(WHERE (("id" = $)"), std::string::npos) << parses[0].sql_;
    EXPECT_NE(parses[0].sql_.find(R"(AND ("revision" = $)"), std::string::npos) << parses[0].sql_;
    EXPECT_NE(parses[0].sql_.find(R"("revision" = ("articles"."revision" + $)"), std::string::npos) << parses[0].sql_;
}

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(NewSqlCapabilities, PgUnnestBatchSqlFormatting) {
    pg_unnest_batch batch;
    EXPECT_TRUE(batch.empty());
    EXPECT_THROW((void)batch.unnest_sql(), std::logic_error);

    const std::array<std::int64_t, 2> ids{101, 102};
    const std::array<db_value, 2> names{db_value(std::string_view("a\"b\\c")), db_value(nullptr)};
    batch.add_column("id", "bigint", std::span<const std::int64_t>(ids));
    batch.add_column("name", "text", std::span<const db_value>(names));

    EXPECT_EQ(batch.row_count(), 2U);
    EXPECT_EQ(batch.column_count(), 2U);
    EXPECT_EQ(batch.params().size(), 2U);
    EXPECT_EQ(batch.params()[0].text(), "{101,102}");
    EXPECT_EQ(batch.params()[1].text(), "{\"a\\\"b\\\\c\",NULL}");

    const std::array<borrowed_text, 1> conflict_cols{"id"};
    const auto insert_stmt = batch.compile_insert("metrics", {
                                                                 .on_conflict_ = ruvia::db_do_nothing{.target_ = ruvia::db_conflict_columns(conflict_cols)},
                                                                 .returning_columns_ = {"id"},
                                                             });
    EXPECT_EQ(insert_stmt.sql(),
        "INSERT INTO \"metrics\" (\"id\", \"name\") SELECT \"id\", \"name\" FROM unnest($1::bigint[], $2::text[]) AS t(\"id\", \"name\") ON CONFLICT (\"id\") DO NOTHING RETURNING \"id\"");
    EXPECT_EQ(insert_stmt.params().size(), 2U);

    const auto upsert_sql = batch.insert_into_sql("metrics", {
                                                                 .on_conflict_ = ruvia::db_do_update{.target_ = ruvia::db_conflict_columns(conflict_cols)},
                                                                 .returning_all_ = true,
                                                             });
    EXPECT_EQ(upsert_sql,
        "INSERT INTO \"metrics\" (\"id\", \"name\") SELECT \"id\", \"name\" FROM unnest($1::bigint[], $2::text[]) AS t(\"id\", \"name\") ON CONFLICT (\"id\") DO UPDATE SET \"name\" = EXCLUDED.\"name\" RETURNING *");

    db_updates updates;
    updates.set("name", db_expr::null()).excluded("id");
    const auto mixed = batch.insert_into_sql("metrics", {.on_conflict_ = db_do_update{db_conflict_columns{conflict_cols}, {.updates_ = updates}}});
    EXPECT_TRUE(mixed.ends_with(R"(DO UPDATE SET "name" = NULL, "id" = EXCLUDED."id")"));
    updates.excluded("name");
    EXPECT_THROW((void)batch.insert_into_sql("metrics", {.on_conflict_ = db_do_update{db_conflict_columns{conflict_cols}, {.updates_ = updates}}}), std::invalid_argument);

    const std::array<borrowed_text, 2> all_cols{"id", "name"};
    EXPECT_THROW((void)batch.insert_into_sql("metrics", {.on_conflict_ = ruvia::db_do_update{.target_ = ruvia::db_conflict_columns(all_cols)}}), std::invalid_argument);
    EXPECT_THROW((void)batch.insert_into_sql("metrics", {.returning_all_ = true, .returning_columns_ = {"id"}}), std::invalid_argument);

    const std::array<std::int64_t, 3> wrong_len{1, 2, 3};
    EXPECT_THROW((void)batch.add_column("bad", "bigint", std::span<const std::int64_t>(wrong_len)), std::invalid_argument);
}

// PQfinish closes the socket; PostgreSQL may still be dropping the old
// session's temporary tables before releasing its locks. A bounded lock
// acquisition synchronizes with that cleanup without polling or sleeping.
constexpr std::string_view session_lock_probe =
    "SELECT pg_backend_pid() AS pid, current_setting('application_name') AS app "
    "FROM pg_advisory_xact_lock(hashtextextended($1::text, 0))";

TEST(NewSqlCapabilities, LivePostgresRowTryGetPageUnnestSessionAndListener) {
    const auto config = test::live_db_config("QUERY_PG_PORT", db_driver::postgresql, 1);
    if (!config) {
        GTEST_SKIP() << "Set QUERY_PG_PORT to run live PostgreSQL capability tests";
    }

    decltype(auto) io = test::new_test_io_context();
    worker_attachment attachment(io, {.queue_capacity_ = 16});
    db_client client(attachment.worker(), *config);
    pg_listener listener(attachment.worker(), *config);

    test::drive_backend_client(attachment, client, [&](db_client& ready) -> task<void> {
        const auto db = ready.executor();

        // 1. db_row::try_get / get_or
        auto row_res = co_await db.query("SELECT 42::bigint AS num, NULL::text AS empty_txt, 1 AS dup, 2 AS dup");
        auto transferred = std::move(row_res);
        EXPECT_TRUE(row_res.empty());
        EXPECT_THROW((void)row_res.front(), std::out_of_range);
        row_res = std::move(transferred);
        EXPECT_TRUE(transferred.empty());
        EXPECT_EQ(transferred.begin(), transferred.end());
        EXPECT_EQ(row_res.size(), 1U);
        if (row_res.size() == 1U) {
            const auto row = row_res[0];
            EXPECT_EQ(row.try_get<std::int64_t>(0), std::optional<std::int64_t>(42));
            EXPECT_FALSE(row.try_get<std::string>(1).has_value());
            EXPECT_FALSE(row.try_get<std::int64_t>(99).has_value());
            EXPECT_EQ(row.get_or<std::string>("empty_txt", "fallback"), "fallback");
            EXPECT_EQ(row.get_or<std::int64_t>("missing", 7), 7);
            EXPECT_THROW((void)row.try_get<std::int64_t>("dup"), std::invalid_argument);
        }

        // 2. pg_unnest_batch + db_repository::page
        (void)co_await db.execute("CREATE TEMPORARY TABLE ruvia_page_items (id BIGINT PRIMARY KEY, title TEXT NOT NULL, note TEXT)");

        pg_unnest_batch batch;
        const std::array<std::int64_t, 5> ids{1, 2, 3, 4, 5};
        const std::array<db_value, 5> titles{
            db_value("item-1"), db_value("item-2"), db_value("item-3"), db_value("item-4"), db_value("item-5")
        };
        const std::array<db_value, 5> notes{
            db_value("n1"), db_value(nullptr), db_value("n3"), db_value("n4"), db_value("n5")
        };
        batch.add_column("id", "bigint", std::span<const std::int64_t>(ids));
        batch.add_column("title", "text", std::span<const db_value>(titles));
        batch.add_column("note", "text", std::span<const db_value>(notes));

        const auto inserted = co_await db.execute(batch.insert_into_sql("ruvia_page_items"), batch.params());
        EXPECT_EQ(inserted.affected_rows(), 5U);

        auto repo = db.repository<page_item_entity>();
        const std::array<db_order_term, 1> order{db_expr::column("id").asc()};
        const auto p1 = co_await repo.page(1, 2, {.order_ = order});
        EXPECT_EQ(p1.total_, 5U);
        EXPECT_EQ(p1.page_, 1U);
        EXPECT_EQ(p1.page_size_, 2U);
        EXPECT_EQ(p1.total_pages(), 3U);
        EXPECT_FALSE(p1.has_prev());
        EXPECT_TRUE(p1.has_next());
        EXPECT_EQ(p1.items_.size(), 2U);
        if (p1.items_.size() == 2U) {
            EXPECT_EQ(p1.items_[0].get<"id">(), 1);
            EXPECT_EQ(p1.items_[1].get<"id">(), 2);
        }

        const auto p3 = co_await repo.page(3, 2, {.order_ = order});
        EXPECT_EQ(p3.total_, 5U);
        EXPECT_TRUE(p3.has_prev());
        EXPECT_FALSE(p3.has_next());
        EXPECT_EQ(p3.items_.size(), 1U);
        if (p3.items_.size() == 1U) {
            EXPECT_EQ(p3.items_[0].get<"id">(), 5);
        }

        // 3. db_executor::in_connection + pg_advisory_lock (non-transactional, retires physical connection)
        const auto lock_key = test::isolated_name("ruvia_session_lock");
        std::optional<db_connection> escaped;
        const std::int32_t session_pid = co_await db.in_connection([&](db_connection& session) -> task<std::int32_t> {
            // Confirm no open transaction
            const auto xid_rows = co_await session.query("SELECT pg_current_xact_id_if_assigned() IS NULL AS no_tx, pg_backend_pid() AS pid");
            EXPECT_EQ(xid_rows[0].get_or<bool>("no_tx", false), true);
            const auto pid = xid_rows[0].at("pid").as<std::int32_t>().value();

            // Session-level SET + session advisory lock persist across statements
            (void)co_await session.execute("SET application_name = 'ruvia_session_test'");
            EXPECT_TRUE(co_await pg_try_advisory_lock(session, lock_key));
            escaped.emplace(session.with_options({}));

            // SQL error does not kill the non-transactional session
            bool caught_sql_err = false;
            try {
                (void)co_await session.query("SELECT 1 / 0");
            } catch (const db_error& err) {
                caught_sql_err = (err.code() == backend_error_code::command_failed);
            }
            EXPECT_TRUE(caught_sql_err);
            EXPECT_TRUE(session.active());

            const auto app_rows = co_await session.query("SHOW application_name");
            EXPECT_EQ(app_rows[0].get_or<std::string>(0, ""), "ruvia_session_test");
            co_return pid;
        });

        // After in_connection returns, the 1-slot pool must have closed & retired that connection
        EXPECT_THROW((void)escaped.value().query("SELECT 1"), std::logic_error);
        const auto after_rows = co_await db.with_options({.timeout_ = std::chrono::seconds(5)}).query(session_lock_probe, lock_key);
        EXPECT_NE(after_rows[0].at("pid").as<std::int32_t>().value(), session_pid);
        EXPECT_NE(after_rows[0].at("app").as<std::string>().value(), "ruvia_session_test");

        // 4. pg_listener live LISTEN / NOTIFY
        const auto channel = test::isolated_name("ruvia_test_events");
        co_await listener.connect();
        EXPECT_TRUE(listener.connected());
        co_await listener.listen(channel);

        co_await pg_notify(db, channel, "payload-1");
        // A command round trip on the listener reads the notification into
        // libpq before the cancelled receive attempts to dequeue it.
        co_await listener.listen(channel);
        stop_source cancelled;
        cancelled.request_stop();
        try {
            (void)co_await listener.receive({.stop_token_ = cancelled.token()});
            ADD_FAILURE() << "pre-cancelled receive consumed a notification";
        } catch (const db_error& error) {
            EXPECT_EQ(error.code(), backend_error_code::cancelled);
        }
        const auto received = co_await listener.receive({.timeout_ = std::chrono::seconds(5)});
        EXPECT_TRUE(received.has_value());
        if (received) {
            EXPECT_EQ(received->channel_, channel);
            EXPECT_EQ(received->payload_, "payload-1");
            EXPECT_GT(received->backend_pid_, 0);
        }

        bool finished = false;
        const auto wait_for_close = [&listener, &finished]() -> task<void> {
            const auto result = co_await listener.receive({.timeout_ = std::chrono::seconds(5)});
            EXPECT_FALSE(result.has_value());
            finished = true;
        };
        task_group group(ready.worker());
        group.spawn(wait_for_close());
        EXPECT_FALSE(finished);
        listener.close();
        co_await group.join();
        EXPECT_TRUE(finished);
        EXPECT_FALSE(listener.connected());
    });
}

TEST(NewSqlCapabilities, PgListenerColdTasksRetireWithOwner) {
    test::run_on_loop([](const worker_ref& loop) -> task<void> {
        const db_config config{.driver_ = db_driver::postgresql, .tls_ = {.mode_ = client_tls_mode::disabled}};
        std::optional<pg_listener> listener(std::in_place, loop, config);
        const auto channel = test::isolated_name("ruvia_cold");
        std::array operations{listener->connect(), listener->listen(channel), listener->unlisten(channel), listener->unlisten_all()};
        auto receive = listener->receive();
        listener.reset();

        EXPECT_FALSE((co_await std::move(receive)).has_value());
        for (auto& operation : operations) {
            try {
                co_await std::move(operation);
                ADD_FAILURE() << "operation reopened a retired listener";
            } catch (const db_error& error) {
                EXPECT_EQ(error.code(), backend_error_code::closing);
            }
        }
    });
}

TEST(NewSqlCapabilities, PgListenerTlsPreparationHonorsCancellationAndDeadline) {
    const test::scoped_temp_directory directory;
    const db_config config{
        .driver_ = db_driver::postgresql,
        .tls_ = {.mode_ = client_tls_mode::verify_identity, .options_ = {.trust_ = ruvia::tls_ca_file{.path_ = directory.path() / "missing-ca.pem"}}},
    };
    const auto exercise = [&config](const worker_ref& loop, const worker_ref& worker) -> task<void> {
        for (const bool cancel : {true, false}) {
            // Hold the only offload thread until the TLS read is cancelled or
            // expires. The missing CA must not turn that outcome into a generic
            // connection failure when preparation joins the read.
            pg_listener listener(loop, config);
            std::promise<void> release;
            const auto posted = worker.blocking_pool()->post([gate = release.get_future()] {
                gate.wait();
            });
            EXPECT_TRUE(posted.accepted());
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
            worker_timer_registration timer;
            if (!cancel) {
                if (!timer.schedule(worker, deadline, [&release](worker_timer_status) noexcept {
                    release.set_value();
                })) {
                    throw std::logic_error("worker stopped before scheduling TLS preparation gate release");
                }
            }
            task_group group(worker);
            operation_options options{.stop_token_ = group.token()};
            if (!cancel) {
                options.timeout_ = operation_timeout(deadline);
            }
            group.spawn(listener.connect(std::move(options)));
            if (cancel) {
                group.request_stop();
                release.set_value();
            }
            try {
                co_await group.join();
                ADD_FAILURE() << "interrupted TLS setup opened a session";
            } catch (const db_error& error) {
                EXPECT_EQ(error.code(), cancel ? backend_error_code::cancelled : backend_error_code::timeout);
            }
            EXPECT_FALSE(listener.connected());
        }
    };
    test::run_on_loop(exercise, {.queue_capacity_ = 8, .blocking_pool_ = blocking_pool_options{.thread_count_ = 1}});
}

TEST(NewSqlCapabilities, PgListenerReceiveCancellationAndConfiguredReadDeadline) {
    test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false);
    auto config = peer.config();
    config.read_timeout_ = std::chrono::milliseconds(250);
    test::run_on_loop([&config](const worker_ref& loop, const worker_ref& worker) -> task<void> {
        pg_listener listener(loop, config);
        co_await listener.connect();
        task_group group(worker);
        constexpr auto timeout = std::chrono::milliseconds(50);
        const auto wait = [&listener, &group, timeout]() -> task<void> {
            (void)co_await listener.receive({.timeout_ = timeout, .stop_token_ = group.token()});
        };
        group.spawn(wait());
        group.request_stop();
        // Keep the cancelled socket completion queued until the operation
        // deadline also expires. Cancellation must still win on resume.
        std::this_thread::sleep_for(timeout);
        try {
            co_await group.join();
            ADD_FAILURE() << "receive ignored cancellation";
        } catch (const db_error& error) {
            EXPECT_EQ(error.code(), backend_error_code::cancelled);
        }
        EXPECT_TRUE(listener.connected());

        // No operation deadline: only read_timeout_ can produce timeout.
        worker_timer_registration watchdog;
        EXPECT_TRUE(watchdog.schedule(worker, std::chrono::steady_clock::now() + std::chrono::seconds(5), [&listener](worker_timer_status) noexcept {
            listener.close();
        }));
        try {
            (void)co_await listener.receive();
            ADD_FAILURE() << "silent listener missed the configured read deadline";
        } catch (const db_error& error) {
            EXPECT_EQ(error.code(), backend_error_code::timeout);
            EXPECT_EQ(error.kind(), db_error_kind::statement_timeout);
        }
        EXPECT_TRUE(listener.connected());
    });
}

TEST(NewSqlCapabilities, PgListenerUndrainedCommandRequiresReconnect) {
    using reply = test::backend_startup_peer::postgres_reply;
    test::backend_startup_peer peer(std::vector<std::vector<reply>>{
        {{.column_ = "", .command_ = "LISTEN", .deferred_ = true}},
        {{.column_ = "", .command_ = "LISTEN"}, {.column_ = "", .error_ = "rejected"}, {.column_ = "", .command_ = "UNLISTEN", .deferred_ = true}},
    });
    test::run_on_loop([&peer](const worker_ref& loop, const worker_ref& worker) -> task<void> {
        const auto channel = test::isolated_name("ruvia_interrupt");
        pg_listener listener(loop, peer.config());
        co_await listener.connect();
        stop_source stopped;
        stopped.request_stop();
        try {
            co_await listener.listen(channel, {.stop_token_ = stopped.token()});
            ADD_FAILURE() << "pre-cancelled LISTEN was sent";
        } catch (const db_error& error) {
            EXPECT_EQ(error.code(), backend_error_code::cancelled);
        }
        EXPECT_TRUE(listener.connected());

        task_group group(worker);
        group.spawn(listener.listen(channel, {.timeout_ = std::chrono::seconds(5), .stop_token_ = group.token()}));
        group.request_stop();
        try {
            co_await group.join();
            ADD_FAILURE() << "LISTEN completed without a server reply";
        } catch (const db_error& error) {
            EXPECT_EQ(error.code(), backend_error_code::cancelled);
        }
        EXPECT_FALSE(listener.connected());

        co_await listener.connect();
        co_await listener.listen(channel, {.timeout_ = std::chrono::seconds(5)});
        try {
            co_await listener.unlisten(channel, {.timeout_ = std::chrono::seconds(5)});
            ADD_FAILURE() << "server rejection did not reach the caller";
        } catch (const db_error& error) {
            EXPECT_EQ(error.code(), backend_error_code::command_failed);
        }
        EXPECT_TRUE(listener.connected());
        try {
            co_await listener.unlisten_all({.timeout_ = std::chrono::milliseconds(100)});
            ADD_FAILURE() << "UNLISTEN completed without a server reply";
        } catch (const db_error& error) {
            EXPECT_EQ(error.code(), backend_error_code::timeout);
        }
        EXPECT_FALSE(listener.connected());
    });
}

TEST(NewSqlCapabilities, PgListenerForeignCloseCancelAndWorkerStop) {
    enum class stage : std::uint8_t {
        connect,
        command,
        receive,
        close,
        cancel,
    };
    const auto channel = test::isolated_name("ruvia_stop");
    for (const auto current : {stage::connect, stage::command, stage::receive, stage::close, stage::cancel}) {
        SCOPED_TRACE(static_cast<int>(current));
        test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, current == stage::connect);
        decltype(auto) io = test::new_test_io_context();
        worker_attachment attachment(io, {.queue_capacity_ = 8});
        const auto loop = attachment.worker();
        pg_listener listener(loop, peer.config());
        std::promise<void> suspended;
        auto started = suspended.get_future();
        stop_source stop;
        const auto exercise = [current, &channel, &listener, &suspended, &stop]() -> task<void> {
            if (current != stage::connect) {
                co_await listener.connect();
            }
            const auto receive = [&listener, &stop]() -> task<void> {
                EXPECT_FALSE((co_await listener.receive({.stop_token_ = stop.token()})).has_value());
            };
            task_group group(listener.worker());
            switch (current) {
                case stage::connect:
                    group.spawn(listener.connect());
                    break;
                case stage::command:
                    group.spawn(listener.listen(channel));
                    break;
                case stage::receive:
                case stage::close:
                case stage::cancel:
                    group.spawn(receive());
                    break;
            }
            // spawn runs the child to its first suspension. The peer withholds
            // authentication or the command reply and never sends NOTIFY.
            suspended.set_value();
            try {
                co_await group.join();
                EXPECT_TRUE(current == stage::receive || current == stage::close);
            } catch (const db_error& error) {
                if (current == stage::cancel) {
                    EXPECT_EQ(error.code(), backend_error_code::cancelled);
                    EXPECT_TRUE(listener.connected());
                } else {
                    EXPECT_TRUE(current == stage::connect || current == stage::command);
                    EXPECT_EQ(error.code(), backend_error_code::closing);
                }
            }
        };
        auto root = loop.submit(exercise()).take_value();
        std::jthread runner([&attachment] {
            attachment.run();
        });
        EXPECT_EQ(started.wait_for(std::chrono::seconds(5)), std::future_status::ready);
        if (current == stage::close || current == stage::cancel) {
            if (current == stage::close) {
                listener.close();
            } else {
                stop.request_stop();
            }
            EXPECT_TRUE(root.wait_for(std::chrono::seconds(5)));
        }
        attachment.request_stop();
        runner.join();
        std::move(root).take_value();
        EXPECT_FALSE(listener.connected());
        EXPECT_FALSE(attachment.valid());
    }
}
#endif

// db_connection and db_transaction are lightweight copyable handles; ownership
// of the underlying lease remains with in_connection / in_transaction.
static_assert(std::is_copy_constructible_v<db_connection> && std::is_move_constructible_v<db_connection>);
static_assert(std::is_copy_constructible_v<db_transaction> && std::is_move_constructible_v<db_transaction>);

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(NewSqlCapabilities, LiveSessionExceptionRevokesBorrowersAndReleasesLock) {
    const auto config = test::live_db_config("QUERY_PG_PORT", db_driver::postgresql, 1);
    if (!config) {
        GTEST_SKIP() << "Set QUERY_PG_PORT to run live session tests";
    }
    test::run_db_client(*config, {.queue_capacity_ = 8}, [](db_client& ready) -> task<void> {
        const auto db = ready.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        const auto key = test::isolated_name("ruvia_session_exception");
        std::optional<db_connection> escaped_conn;
        std::optional<db_pipeline> batch;
        std::optional<task<db_rows>> cold;
        std::int32_t session_pid{};
        const auto fail = [&escaped_conn, &batch, &cold, &key, &session_pid](db_connection& session) -> task<void> {
            escaped_conn.emplace(session);
            co_await pg_advisory_lock(*escaped_conn, key);
            const auto identity = co_await session.query("SELECT pg_backend_pid()");
            session_pid = identity.front().at(0).as<std::int32_t>().value();
            batch.emplace(session.pipeline());
            batch->query("SELECT 1");
            cold.emplace(session.query("SELECT 2"));
            throw std::domain_error("session callback failed");
        };
        EXPECT_THROW(co_await db.in_connection(fail), std::domain_error);
        EXPECT_THROW((void)pg_advisory_unlock(escaped_conn.value(), key), std::logic_error);
        EXPECT_TRUE(batch.value().empty());
        EXPECT_THROW((void)batch.value().flush(), std::logic_error);
        EXPECT_THROW((void)co_await std::move(cold.value()), std::logic_error);
        const auto rows = co_await db.query(session_lock_probe, key);
        EXPECT_NE(rows.front().at("pid").as<std::int32_t>().value(), session_pid);
    });
}

TEST(NewSqlCapabilities, LiveSessionInvalidatesCommittedButNotRejectedWrites) {
    const auto config = test::live_db_config("QUERY_PG_PORT", db_driver::postgresql, 1);
    if (!config) {
        GTEST_SKIP() << "Set QUERY_PG_PORT to run live session cache tests";
    }
    decltype(auto) io = test::new_test_io_context();
    worker_attachment attachment(io);
    db_client writer(attachment.worker(), *config);
    db_client client(attachment.worker(), *config, std::make_shared<query_cache_test::memory_query_cache_store>(), {});
    test::drive_backend_client(attachment, writer, [&client](db_client& connected) -> task<void> {
        const auto outside = connected.executor();
        const auto first = test::isolated_name("ruvia_session_committed");
        const auto second = test::isolated_name("ruvia_session_rejected");
        (void)co_await outside.execute("CREATE TABLE " + first + " AS SELECT 'old'::text AS v");
        std::exception_ptr failure;
        try {
            (void)co_await outside.execute("CREATE TABLE " + second + " AS SELECT 'cached'::text AS v");
            auto check = [&outside, &first, &second](db_client& ready) -> task<void> {
                const auto db = ready.executor();
                const auto cached = db.with_cache({.duration_ = query_cache_test::cache_lifetime});
                db_query changed, untouched;
                changed.select(db_expr::column("v")).from(first);
                untouched.select(db_expr::column("v")).from(second);
                EXPECT_EQ(query_cache_test::first_cell_str(co_await cached.query(changed)), "old");
                EXPECT_EQ(query_cache_test::first_cell_str(co_await cached.query(untouched)), "cached");
                (void)co_await outside.execute("UPDATE " + second + " SET v = 'outside'");

                co_await db.in_connection([&first, &second](db_connection& session) -> task<void> {
                    (void)co_await session.execute("UPDATE " + first + " SET v = 'new'");
                    EXPECT_THROW((void)co_await session.execute("UPDATE " + second + " SET v = $1", std::string_view("x\0y", 3)), std::invalid_argument);
                    EXPECT_THROW((void)co_await session.execute("UPDATE " + second + " SET v = (1 / 0)::text"), db_error);
                    (void)co_await session.query("SELECT 1");
                });
                EXPECT_EQ(query_cache_test::first_cell_str(co_await cached.query(changed)), "new");
                EXPECT_EQ(query_cache_test::first_cell_str(co_await cached.query(untouched)), "cached");
                EXPECT_EQ(query_cache_test::first_cell_str(co_await db.query(untouched)), "outside");

                co_await db.in_transaction([&first, &second](db_transaction& tx) -> task<void> {
                    (void)co_await tx.execute("UPDATE " + first + " SET v = 'committed'");
                    co_await tx.savepoint("recover");
                    EXPECT_THROW((void)co_await tx.execute("UPDATE " + second + " SET v = $1", std::string_view("x\0y", 3)), std::invalid_argument);
                    EXPECT_THROW((void)co_await tx.execute("UPDATE " + second + " SET v = (1 / 0)::text"), db_error);
                    co_await tx.rollback_to_savepoint("recover");
                });
                EXPECT_EQ(query_cache_test::first_cell_str(co_await cached.query(changed)), "committed");
                EXPECT_EQ(query_cache_test::first_cell_str(co_await cached.query(untouched)), "cached");

                co_await db.in_connection([&first](db_connection& session) -> task<void> {
                    (void)co_await session.execute("BEGIN");
                    EXPECT_THROW((void)co_await session.query("UPDATE " + first + " SET v = 'chained'"), std::invalid_argument);
                    EXPECT_THROW((void)co_await session.query("COMMIT AND CHAIN"), std::invalid_argument);
                    (void)co_await session.execute("ROLLBACK");
                });
                EXPECT_EQ(query_cache_test::first_cell_str(co_await cached.query(changed)), "chained");

                stop_source stop;
                try {
                    co_await db.in_connection([&first, &stop](db_connection& session) -> task<void> {
                        EXPECT_THROW((void)co_await session.query("UPDATE " + first + " SET v = 'delivered'"), std::invalid_argument);
                        stop.request_stop();
                    }, {.stop_token_ = stop.token()});
                    ADD_FAILURE() << "Idle cancellation escaped the session";
                } catch (const db_error& error) {
                    EXPECT_EQ(error.code(), backend_error_code::cancelled);
                }
                EXPECT_EQ(query_cache_test::first_cell_str(co_await cached.query(changed)), "delivered");
            };
            co_await test::exercise_backend_client(client, check);
        } catch (...) {
            failure = std::current_exception();
        }
        (void)co_await outside.execute("DROP TABLE IF EXISTS " + first + ", " + second);
        if (failure) {
            std::rethrow_exception(failure);
        }
    });
}
#endif

TEST(NewSqlCapabilities, LiveTransactionRevokesColdOperationsOnCommitAndRollback) {
    bool exercised = false;
    for (const auto driver : test::database_drivers) {
        const auto config = test::live_db_config(driver == db_driver::postgresql ? "QUERY_PG_PORT" : "QUERY_MARIA_PORT", driver, 1);
        if (!config) {
            continue;
        }
        exercised = true;
        test::run_db_client(*config, {.queue_capacity_ = 8}, [](db_client& ready) -> task<void> {
            const auto db = ready.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            std::optional<task<db_rows>> query;
            std::optional<task<void>> finish;
            co_await db.in_transaction([&query](db_transaction& tx) -> task<void> {
                query.emplace(tx.query("SELECT 1"));
                co_return;
            });
            EXPECT_THROW((void)co_await std::move(query.value()), std::logic_error);
            const auto fail = [&finish](db_transaction& tx) -> task<void> {
                finish.emplace(tx.commit());
                throw std::domain_error("transaction callback failed");
            };
            EXPECT_THROW(co_await db.in_transaction(fail), std::domain_error);
            EXPECT_THROW(co_await std::move(finish.value()), std::logic_error);
            const auto rows = co_await db.query("SELECT 42");
            EXPECT_EQ(rows.front().at(0).as<std::int32_t>(), 42);
        });
    }
    if (!exercised) {
        GTEST_SKIP() << "Set QUERY_PG_PORT or QUERY_MARIA_PORT to run live transaction tests";
    }
}

TEST(NewSqlCapabilities, LiveChainedTransactionCannotRecoverAtAnEarlierSavepoint) {
    bool exercised = false;
    for (const auto driver : test::database_drivers) {
        const auto config = test::live_db_config(driver == db_driver::postgresql ? "QUERY_PG_PORT" : "QUERY_MARIA_PORT", driver, 1);
        if (!config) {
            continue;
        }
        exercised = true;
        test::run_db_client(*config, {.queue_capacity_ = 8}, [driver](db_client& ready) -> task<void> {
            const auto db = ready.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            const auto check_boundary = [&db](const char* boundary) -> task<void> {
                for (const bool batch : {false, true}) {
                    for (const bool wrong_shape : {false, true}) {
                        co_await db.in_transaction([boundary, batch, wrong_shape](db_transaction& tx) -> task<void> {
                            co_await tx.savepoint("old_scope");
                            if (wrong_shape) {
                                if (batch) {
                                    EXPECT_THROW((void)co_await tx.pipeline().query(boundary).flush(), std::invalid_argument);
                                } else {
                                    EXPECT_THROW((void)co_await tx.query(boundary), std::invalid_argument);
                                }
                            } else {
                                if (batch) {
                                    (void)co_await tx.pipeline().execute(boundary).flush();
                                } else {
                                    (void)co_await tx.execute(boundary);
                                }
                                EXPECT_THROW((void)co_await tx.query("SELECT * FROM"), db_error);
                            }
                            EXPECT_FALSE(tx.active());
                        });
                    }
                }
            };
            co_await check_boundary("COMMIT AND CHAIN");
            co_await check_boundary("ROLLBACK WORK AND CHAIN");
            if (driver == db_driver::mariadb) {
                co_await check_boundary("SET STATEMENT max_statement_time=5 FOR COMMIT AND CHAIN");
                co_await check_boundary("/*M! COMMIT AND CHAIN */");
                co_await check_boundary("ROLLBACK WORK /*M! AND CHAIN */");
                co_await check_boundary("EXECUTE IMMEDIATE 'COMMIT AND CHAIN'");
            }
            const auto rows = co_await db.query("SELECT 42");
            EXPECT_EQ(rows.front().at(0).as<std::int32_t>(), 42);
        });
    }
    if (!exercised) {
        GTEST_SKIP() << "Set QUERY_PG_PORT or QUERY_MARIA_PORT to run live transaction tests";
    }
}

TEST(NewSqlCapabilities, LiveIdleTransactionCancellationDiscardsConnection) {
    bool exercised = false;
    for (const auto driver : test::database_drivers) {
        const auto config = test::live_db_config(driver == db_driver::postgresql ? "QUERY_PG_PORT" : "QUERY_MARIA_PORT", driver, 1);
        if (!config) {
            continue;
        }
        exercised = true;
        test::run_db_client(*config, {.queue_capacity_ = 8}, [driver](db_client& ready) -> task<void> {
            const auto db = ready.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            const std::string_view sql = driver == db_driver::postgresql ? "SELECT pg_backend_pid()" : "SELECT CONNECTION_ID()";
            stop_source stop;
            std::optional<std::uint64_t> previous;
            try {
                co_await db.with_options({.stop_token_ = stop.token()}).in_transaction([sql, &previous, &stop](db_transaction& tx) -> task<void> {
                    const auto rows = co_await tx.query(sql);
                    previous = rows.front().at(0).as<std::uint64_t>();
                    stop.request_stop();
                });
                ADD_FAILURE() << "Cancelled transaction committed";
            } catch (const db_error& error) {
                EXPECT_EQ(error.code(), backend_error_code::cancelled);
            }
            const auto rows = co_await db.query(sql);
            const auto current = rows.front().at(0).as<std::uint64_t>();
            EXPECT_TRUE(previous && current && *previous != *current);
        });
    }
    if (!exercised) {
        GTEST_SKIP() << "Set QUERY_PG_PORT or QUERY_MARIA_PORT to run live transaction tests";
    }
}

TEST(NewSqlCapabilities, LiveTransactionDoesNotReplayCommittedWrites) {
    bool exercised = false;
    for (const auto driver : test::database_drivers) {
        const auto config = test::live_db_config(driver == db_driver::postgresql ? "QUERY_PG_PORT" : "QUERY_MARIA_PORT", driver, 1);
        if (!config) {
            continue;
        }
        exercised = true;
        test::run_db_client(*config, {.queue_capacity_ = 8}, [driver](db_client& ready) -> task<void> {
            const auto db = ready.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            const auto table = test::isolated_name("ruvia_tx_retry");
            (void)co_await db.execute("CREATE TABLE " + table + " (v INT)");
            std::exception_ptr failure;
            try {
                enum class boundary { explicit_commit,
                    statement,
                    pipeline,
                    chained_statement,
                    chained_pipeline,
                    restart,
                    opaque_statement,
                    opaque_pipeline,
                    dynamic_statement };
                for (const auto mode : {boundary::explicit_commit, boundary::statement, boundary::pipeline, boundary::chained_statement, boundary::chained_pipeline, boundary::restart, boundary::opaque_statement, boundary::opaque_pipeline, boundary::dynamic_statement}) {
                    if (driver != db_driver::mariadb && (mode == boundary::restart || mode == boundary::opaque_statement || mode == boundary::opaque_pipeline || mode == boundary::dynamic_statement)) {
                        continue;
                    }
                    SCOPED_TRACE(static_cast<int>(mode));
                    const auto write = [driver, mode, &table](db_transaction& tx) -> task<void> {
                        (void)co_await tx.execute("INSERT INTO " + table + " VALUES (1)");
                        if (mode == boundary::explicit_commit) {
                            co_await tx.commit();
                        } else if (mode == boundary::statement) {
                            (void)co_await tx.execute(driver == db_driver::mariadb ? "ALTER TABLE " + table + " COMMENT = 'committed'" : "COMMIT");
                        } else if (mode == boundary::chained_statement) {
                            (void)co_await tx.execute("COMMIT AND CHAIN");
                        } else if (mode == boundary::restart) {
                            (void)co_await tx.execute("START /* restart */ TRANSACTION");
                        } else if (mode == boundary::opaque_statement) {
                            (void)co_await tx.execute("/*M! COMMIT AND CHAIN */");
                        } else if (mode == boundary::opaque_pipeline) {
                            (void)co_await tx.pipeline().execute("/*! COMMIT AND CHAIN */").flush();
                        } else if (mode == boundary::dynamic_statement) {
                            (void)co_await tx.execute("EXECUTE IMMEDIATE 'COMMIT AND CHAIN'");
                        } else {
                            (void)co_await tx.pipeline().execute(mode == boundary::pipeline ? "COMMIT" : "COMMIT AND CHAIN").flush();
                        }
                        throw db_error(backend_error_code::command_failed, driver, "late conflict", {.kind_ = db_error_kind::serialization_failure});
                    };
                    try {
                        co_await db.in_transaction(write, {.max_retries_ = 1});
                        ADD_FAILURE() << "Lost callback failure";
                    } catch (const db_error& error) {
                        EXPECT_EQ(error.kind(), db_error_kind::serialization_failure);
                    }
                    EXPECT_EQ((co_await db.query("SELECT v FROM " + table)).size(), 1U);
                    (void)co_await db.execute("DELETE FROM " + table);
                }
            } catch (...) {
                failure = std::current_exception();
            }
            (void)co_await db.execute("DROP TABLE " + table);
            if (failure) {
                std::rethrow_exception(failure);
            }
        });
    }
    if (!exercised) {
        GTEST_SKIP() << "Set QUERY_PG_PORT or QUERY_MARIA_PORT to run live transaction tests";
    }
}

TEST(NewSqlCapabilities, LiveExpiredStreamOperationRetiresBufferedResult) {
    bool exercised = false;
    for (const auto driver : test::database_drivers) {
        const auto config = test::live_db_config(driver == db_driver::postgresql ? "QUERY_PG_PORT" : "QUERY_MARIA_PORT", driver, 1);
        if (!config) {
            continue;
        }
        exercised = true;
        test::run_db_client(*config, {.queue_capacity_ = 8}, [](db_client& ready) -> task<void> {
            const auto db = ready.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            const operation_options expired{.timeout_ = operation_timeout(std::chrono::steady_clock::now())};
            for (const bool close : {false, true}) {
                auto stream = co_await db.query_stream("SELECT 42");
                try {
                    if (close) {
                        co_await stream.close(expired);
                    } else {
                        (void)co_await stream.read(expired);
                    }
                    ADD_FAILURE() << "An expired stream operation succeeded";
                } catch (const db_error& error) {
                    EXPECT_EQ(error.code(), backend_error_code::timeout);
                }
                EXPECT_FALSE(stream.active());
                co_await stream.close();
                const auto rows = co_await db.query("SELECT 7");
                EXPECT_EQ(rows.front().at(0).as<std::int32_t>(), 7);
            }
        });
    }
    if (!exercised) {
        GTEST_SKIP() << "Set QUERY_PG_PORT or QUERY_MARIA_PORT to run live stream tests";
    }
}

TEST(NewSqlCapabilities, LiveSessionTimeoutCoversIdleTimeAndPreventsLateWrites) {
    bool exercised = false;
    for (const auto driver : test::database_drivers) {
        const auto config = test::live_db_config(driver == db_driver::postgresql ? "QUERY_PG_PORT" : "QUERY_MARIA_PORT", driver, 1);
        if (!config) {
            continue;
        }
        exercised = true;
        test::run_db_client(*config, {.queue_capacity_ = 8}, [](db_client& ready) -> task<void> {
            const auto db = ready.executor();
            const auto table = test::isolated_name("ruvia_session_deadline");
            (void)co_await db.execute("CREATE TABLE " + table + " (v INT)");
            std::exception_ptr failure;
            try {
                bool entered = false;
                try {
                    co_await db.in_connection([&entered, &table, &ready](db_connection& session) -> task<void> {
                        entered = true;
                        const auto view = session.with_options({.timeout_ = std::chrono::seconds(5)});
                        auto late = view.execute("INSERT INTO " + table + " VALUES (1)");
                        (void)co_await sleep_for(ready.worker(), std::chrono::milliseconds(150));
                        (void)co_await std::move(late);
                    }, {.timeout_ = std::chrono::milliseconds(100)});
                    ADD_FAILURE() << "Session restarted its relative deadline";
                } catch (const db_error& error) {
                    EXPECT_TRUE(entered);
                    EXPECT_EQ(error.code(), backend_error_code::timeout);
                }
                EXPECT_TRUE((co_await db.query("SELECT v FROM " + table)).empty());
            } catch (...) {
                failure = std::current_exception();
            }
            (void)co_await db.execute("DROP TABLE " + table);
            if (failure) {
                std::rethrow_exception(failure);
            }
        });
    }
    if (!exercised) {
        GTEST_SKIP() << "Set QUERY_PG_PORT or QUERY_MARIA_PORT to run live session deadline tests";
    }
}

#ifdef RUVIA_ENABLE_MARIADB
TEST(NewSqlCapabilities, LiveMariaDbSessionIsolatesConnectionState) {
    const auto config = test::live_db_config("QUERY_MARIA_PORT", db_driver::mariadb, 1);
    if (!config) {
        GTEST_SKIP() << "Set QUERY_MARIA_PORT to run live MariaDB session tests";
    }

    test::run_db_client(*config, {.queue_capacity_ = 8}, [&](db_client& ready) -> task<void> {
        const auto db = ready.executor();
        const auto session_conn_id = co_await db.in_connection([&](db_connection& session) -> task<std::uint64_t> {
            const auto tx_rows = co_await session.query("SELECT @@in_transaction AS in_tx, CONNECTION_ID() AS cid");
            EXPECT_EQ(tx_rows[0].get_or<std::int64_t>("in_tx", -1), 0);
            const auto cid = tx_rows[0].at("cid").as<std::uint64_t>().value();
            (void)co_await session.execute("SET @ruvia_sess_var = 42");
            const auto var_rows = co_await session.query("SELECT @ruvia_sess_var AS val");
            EXPECT_EQ(var_rows[0].try_get<std::int64_t>("val"), std::optional<std::int64_t>(42));
            co_return cid;
        });

        const auto after_rows = co_await db.query("SELECT CONNECTION_ID() AS cid, @ruvia_sess_var AS val");
        EXPECT_NE(after_rows[0].at("cid").as<std::uint64_t>().value(), session_conn_id);
        EXPECT_FALSE(after_rows[0].try_get<std::int64_t>("val").has_value());
    });
}
#endif

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(NewSqlCapabilities, LivePostgreSqlStreamStartErrorAndWriteInvalidation) {
    const auto config = test::live_db_config("QUERY_PG_PORT", db_driver::postgresql, 1);
    if (!config) {
        GTEST_SKIP() << "Set QUERY_PG_PORT to run live PostgreSQL stream tests";
    }

    decltype(auto) io = test::new_test_io_context();
    worker_attachment attachment(io, {.queue_capacity_ = 16});
    auto store = make_memory_query_cache_store();
    db_client client(attachment.worker(), *config, store, {.duration_ = std::chrono::seconds(60)});

    test::drive_backend_client(attachment, client, [&](db_client& ready) -> task<void> {
        const auto db = ready.executor();
        const auto table = test::isolated_name("ruvia_stream_cache");
        (void)co_await db.execute("CREATE TABLE " + table + " (id BIGINT PRIMARY KEY, val TEXT NOT NULL)");
        std::exception_ptr failure;
        try {
            (void)co_await db.execute("INSERT INTO " + table + " (id, val) VALUES (1, 'before')");

            // 1. SQL error is reported immediately on query_stream() rather than deferred to read(),
            //    and the slot remains reusable afterward.
            bool failed_on_start = false;
            try {
                (void)co_await db.query_stream("SELECT * FROM nonexistent_table_ruvia_stream_check");
            } catch (const db_error& error) {
                failed_on_start = (error.code() == backend_error_code::command_failed);
            }
            EXPECT_TRUE(failed_on_start);

            // 2. Non-row-producing DML is rejected immediately on query_stream().
            bool rejected_non_row = false;
            try {
                (void)co_await db.query_stream("UPDATE " + table + " SET val = 'nope' WHERE id = 999");
            } catch (const std::invalid_argument&) {
                rejected_non_row = true;
            }
            EXPECT_TRUE(rejected_non_row);

            // 3. Cached read followed by streaming UPDATE ... RETURNING invalidates cache after stream finishes.
            db_query cached_q;
            cached_q.select(db_expr::column("val")).from(table).where(db_expr::column("id") == 1);
            const auto r1 = co_await db.with_cache({}).query(cached_q);
            EXPECT_EQ(r1[0].at("val").as<std::string>().value(), "before");

            auto stream = co_await db.query_stream("UPDATE " + table + " SET val = 'after' WHERE id = 1 RETURNING val");
            const auto row = co_await stream.read();
            EXPECT_TRUE(row.has_value());
            if (row.has_value()) {
                EXPECT_EQ(row->at("val").as<std::string>().value(), "after");
            }
            EXPECT_FALSE((co_await stream.read()).has_value());

            const auto r2 = co_await db.with_cache({}).query(cached_q);
            EXPECT_EQ(r2[0].at("val").as<std::string>().value(), "after");
        } catch (...) {
            failure = std::current_exception();
        }
        (void)co_await db.execute("DROP TABLE " + table);
        if (failure) {
            std::rethrow_exception(failure);
        }
    });
}

TEST(NewSqlCapabilities, PgListenBindsExecutorConfigScopeAndBoundsReceive) {
    test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::reaccept, {}, 5);
    auto config = peer.config();
    config.read_timeout_ = std::nullopt;
    test::run_on_loop([&config](const worker_ref& loop, const worker_ref& worker) -> task<void> {
        db_client client(loop, config);
        co_await client.connect();
        const auto db = client.executor();

        // Unbounded pg_listen() when stop_token is no longer stoppable and no timeout is set is rejected (matching redis.subscription()).
        stop_token unstoppable;
        {
            stop_source dead;
            unstoppable = dead.token();
        }
        EXPECT_THROW((void)pg_listen(db, {.stop_token_ = unstoppable}), std::invalid_argument);

        // Standalone pg_listener::receive() without stop_token, operation timeout, or read_timeout_ is rejected.
        {
            pg_listener standalone(loop, config);
            co_await standalone.connect();
            EXPECT_THROW((void)co_await standalone.receive(), std::invalid_argument);
            standalone.close();
        }

        // A bound stop ends the stream even when it also cancels the current read.
        for (const bool same_token : {false, true}) {
            stop_source bound_stop;
            auto listener = pg_listen(db, {.stop_token_ = bound_stop.token()});
            co_await listener.connect();
            task_group group(worker);
            bool ended_cleanly = false;
            const auto wait_receive = [&listener, &ended_cleanly, &bound_stop, same_token]() -> task<void> {
                const auto msg = co_await listener.receive({.stop_token_ = same_token ? bound_stop.token() : stop_token{}});
                ended_cleanly = !msg.has_value();
            };
            group.spawn(wait_receive());
            bound_stop.request_stop();
            co_await group.join();
            EXPECT_TRUE(ended_cleanly);
            EXPECT_FALSE(listener.connected());
        }

        // Expiring the db_client capability scope retires pg_listen() listeners cleanly.
        {
            stop_source bound_stop;
            auto listener = pg_listen(db, {.stop_token_ = bound_stop.token()});
            co_await listener.connect();
            EXPECT_TRUE(listener.connected());
            co_await client.shutdown();
            EXPECT_FALSE(listener.connected());
            EXPECT_FALSE((co_await listener.receive()).has_value());
            try {
                co_await listener.connect();
                ADD_FAILURE() << "expired pg_listen reopened";
            } catch (const db_error& err) {
                EXPECT_EQ(err.code(), backend_error_code::closing);
            }
        }
    });
}
#endif

}  // namespace new_sql_capabilities_test
