#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "db_test_harness.h"
#include "ruvia/db_executor.h"
#ifdef RUVIA_ENABLE_POSTGRESQL
#include "ruvia/db_pg_query.h"
#include "ruvia/db_pg_repository.h"
#endif
#include "ruvia/db_query.h"
#include "ruvia/db_repository.h"
#include "ruvia/stop_token.h"
#include "web/db/repository_test_support.h"
#include "worker_task_fixture.h"

namespace db_repository_test {
using namespace ruvia;
namespace testing = ::ruvia::test;
RUVIA_DB_PROJECTION(entity_with_rank, RUVIA_DB_COLUMN(id, std::int64_t), RUVIA_DB_COLUMN(name, std::string), RUVIA_DB_COLUMN(rank, std::int64_t));

struct live_basket;
struct live_entry;
RUVIA_DB_ENTITY(live_basket, "repo_live_baskets", db_column<"tenant", std::int64_t, db_column_options{.primary_key_ = true}>, db_column<"id", std::int64_t, db_column_options{.primary_key_ = true}>, db_column<"label", std::string, db_column_options{.nullable_ = true}>, db_one_to_many<"entries", live_entry, "basket">);
RUVIA_DB_ENTITY(live_entry, "repo_live_entries", db_column<"tenant", std::int64_t, db_column_options{.primary_key_ = true}>, db_column<"id", std::int64_t, db_column_options{.primary_key_ = true}>, db_column<"basket_id", std::int64_t, db_column_options{.nullable_ = true}>, db_column<"rank", std::int64_t>, db_many_to_one<"basket", live_basket, db_join_column<"tenant", "tenant">, db_join_column<"basket_id", "id">>);
RUVIA_DB_PROJECTION(live_basket_card, RUVIA_DB_COLUMN(id, std::int64_t), RUVIA_DB_COLUMN(label, std::string, db_column_options{.nullable_ = true}));

// Declared through the public CRTP hosts only, without RUVIA_DB_* macros.
struct composed_basket;
struct composed_entry;
struct composed_basket final : db_entity_base<composed_basket, "repo_live_baskets", db_column<"tenant", std::int64_t, db_column_options{.primary_key_ = true}>, db_column<"id", std::int64_t, db_column_options{.primary_key_ = true}>, db_column<"label", std::string, db_column_options{.nullable_ = true}>, db_one_to_many<"entries", composed_entry, "basket">> {};
struct composed_entry final : db_entity_base<composed_entry, "repo_live_entries", db_column<"tenant", std::int64_t, db_column_options{.primary_key_ = true}>, db_column<"id", std::int64_t, db_column_options{.primary_key_ = true}>, db_column<"basket_id", std::int64_t, db_column_options{.nullable_ = true}>, db_column<"rank", std::int64_t>, db_many_to_one<"basket", composed_basket, db_join_column<"tenant", "tenant">, db_join_column<"basket_id", "id">>> {};
struct composed_card final : db_projection_base<composed_card, db_column<"id", std::int64_t>, db_column<"label", std::string, db_column_options{.nullable_ = true}>> {};

class repository_live_test : public ::testing::TestWithParam<db_driver> {
protected:
    void SetUp() override {
        config_.driver_ = GetParam();
        const auto env = config_.driver_ == db_driver::postgresql ? "REPO_PG_PORT" : "REPO_MARIA_PORT";
        const auto port = test::backend_port(env);
        if (!port) {
            GTEST_SKIP() << "Set " << env << " to the local repository integration database port";
        }
        config_.port_ = port_number(*port);
    }

    template <typename callback_type>
    void exercise(callback_type&& callback) {
        test::run_db_client(config_, {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
            auto db = connected.executor();
            (void)co_await db.execute("CREATE TEMPORARY TABLE repo_live_baskets (tenant BIGINT NOT NULL, id BIGINT NOT NULL, label VARCHAR(32), PRIMARY KEY (tenant, id))");
            (void)co_await db.execute("CREATE TEMPORARY TABLE repo_live_entries (tenant BIGINT NOT NULL, id BIGINT NOT NULL, basket_id BIGINT, rank BIGINT NOT NULL, PRIMARY KEY (tenant, id))");
            (void)co_await db.execute("INSERT INTO repo_live_baskets VALUES (2,2,'two-two'), (1,2,''), (2,1,'two-one'), (1,1,NULL)");
            (void)co_await db.execute("INSERT INTO repo_live_entries VALUES (2,12,1,90), (1,10,1,15), (2,10,1,15), (1,12,1,70), (2,7,2,4), (2,99,NULL,99)");
            co_await callback(connected);
        });
    }

private:
    db_config config_{.username_ = "ruvia", .password_ = "ruvia", .tls_ = {.mode_ = client_tls_mode::disabled}, .database_ = "ruvia"};
};

TEST_P(repository_live_test, maps_projection_and_composite_parent_child_graph) {
    exercise([](db_client& client) -> task<void> {
        auto baskets = client.executor().repository<live_basket>();
        auto cards = baskets.query_builder("b");
        cards.select({"id", "label"}).order_by(live_basket::column<"tenant">()).add_order_by(live_basket::column<"id">());
        const auto projected = co_await cards.get_many<live_basket_card>();
        EXPECT_EQ(projected.size(), 4u);
        if (projected.size() == 4) {
            EXPECT_TRUE(projected[0].is_null<"label">());
            EXPECT_EQ(projected[1].get<"label">(), "");
            EXPECT_EQ(projected[2].get<"label">(), "two-one");
        }
        cards.where(live_basket::column<"tenant">() == 77);
        EXPECT_FALSE((co_await cards.get_first<live_basket_card>()).has_value());

        auto graph = baskets.query_builder("b");
        graph.left_join_and_select("entries", "e")
            .left_join_and_select("e.basket", "owner")
            .order_by(live_basket::column<"tenant">())
            .add_order_by(live_basket::column<"id">())
            .add_order_by(live_entry::column<"id">("e"));
        const auto joined = co_await graph.get_many();
        EXPECT_EQ(joined.size(), 4u);
        if (joined.size() == 4) {
            EXPECT_EQ(joined[0].get<"entries">().size(), 2u);
            EXPECT_TRUE(joined[1].get<"entries">().empty());
            const auto& nested = joined[2].get<"entries">();
            EXPECT_EQ(nested.size(), 2u);
            if (!nested.empty()) {
                EXPECT_EQ(nested[0].get<"basket">().get<"label">(), "two-one");
            }
        }

        auto orphan = client.executor().repository<live_entry>().query_builder("e");
        orphan.left_join_and_select("basket", "b").where(live_entry::column<"basket_id">().is_null());
        const auto no_basket = co_await orphan.get_first();
        EXPECT_TRUE(no_basket.has_value());
        if (no_basket) {
            EXPECT_TRUE(no_basket->is_null<"basket">());
        }
    });
}

TEST_P(repository_live_test, select_in_rejects_cached_transactions_before_returning_a_task) {
    exercise([](db_client& client) -> task<void> {
        co_await client.executor().in_transaction([](db_transaction& transaction) -> task<void> {
            auto query = transaction.repository<live_basket>().query_builder();
            query.with<"entries">().cache({.id_ = "transaction-preload"});
            EXPECT_THROW((void)query.get_many(), std::logic_error);
            EXPECT_THROW((void)query.get_first(), std::logic_error);
            EXPECT_THROW((void)query.get_raw_and_entities(), std::logic_error);
            EXPECT_THROW((void)query.get_many_and_count(), std::logic_error);
            co_await transaction.rollback();
        });
    });
}

TEST_P(repository_live_test, select_in_cancellation_releases_the_operation_and_transaction_reads_stay_local) {
    exercise([](db_client& client) -> task<void> {
        const auto db = client.executor();
        stop_source stop;
        auto pending = db.with_options({.stop_token_ = stop.token()}).repository<live_basket>().find<"entries">();
        stop.request_stop();
        bool cancelled = false;
        try {
            (void)co_await std::move(pending);
        } catch (const db_error& error) {
            cancelled = error.code() == backend_error_code::cancelled;
        }
        EXPECT_TRUE(cancelled);

        co_await db.in_transaction([](db_transaction& transaction) -> task<void> {
            (void)co_await transaction.execute("INSERT INTO repo_live_entries VALUES (1,14,2,9)");
            const auto basket = co_await transaction.with_options({}).repository<live_basket>().find_first<"entries">({.where_ = (live_basket::column<"tenant">() == 1) && (live_basket::column<"id">() == 2)});
            EXPECT_TRUE(basket && basket->get<"entries">().size() == 1 && basket->get<"entries">()[0].get<"id">() == 14);
            co_await transaction.rollback();
        });
        EXPECT_EQ(co_await db.repository<live_entry>().count(), 6u);
    });
}

TEST_P(repository_live_test, select_in_invalid_suffix_preserves_the_previous_graph) {
    exercise([](db_client& client) -> task<void> {
        auto query = client.executor().repository<live_basket>().query_builder();
        query.where(live_basket::column<"tenant">() == 2).order_by(live_basket::column<"id">());
        EXPECT_THROW(query.with_relations({"entries.unknown"}), std::invalid_argument);
        const auto first = co_await query.get_first();
        EXPECT_TRUE(first && !first->is_set<"entries">());

        query.with_relations({"entries"});
        EXPECT_THROW(query.with_relations({"entries.basket", "missing"}), std::invalid_argument);
        auto pending = query.get_raw_and_entities();
        query.with<"entries.basket">().limit(0);
        const auto [baskets, raw] = co_await std::move(pending);
        EXPECT_EQ(raw.size(), 2u);
        EXPECT_EQ(baskets.size(), 2u);
        if (!baskets.empty()) {
            const auto& entries = baskets[0].get<"entries">();
            EXPECT_EQ(entries.size(), 2u);
            EXPECT_TRUE(!entries.empty() && !entries[0].is_set<"basket">());
        }
    });
}

TEST_P(repository_live_test, select_in_groups_composite_keys_across_batches_and_owns_nested_results) {
    exercise([](db_client& client) -> task<void> {
        const auto db = client.executor();
        std::vector<live_basket> baskets(501);
        std::vector<live_entry> entries(501);
        for (std::size_t i = 0; i < baskets.size(); ++i) {
            const auto id = static_cast<std::int64_t>(i);
            baskets[i].set<"tenant">(3).set<"id">(id).set<"label">("batch");
            entries[i].set<"tenant">(3).set<"id">(id).set<"basket_id">(id).set<"rank">(1);
        }
        (void)co_await db.repository<live_basket>().insert(baskets);
        (void)co_await db.repository<live_entry>().insert(entries);
        auto query = db.repository<live_entry>().query_builder();
        query.with<"basket.entries">().order_by(live_entry::column<"tenant">()).add_order_by(live_entry::column<"id">());
        auto [rows, count] = co_await query.get_many_and_count();
        EXPECT_EQ(count, 507u);
        EXPECT_EQ(rows.size(), 507u);
        if (rows.size() != 507) {
            co_return;
        }
        EXPECT_TRUE(rows[5].is_null<"basket">());
        for (const auto& row : rows) {
            if (row.is_null<"basket_id">()) {
                continue;
            }
            const auto& owner = row.get<"basket">();
            EXPECT_EQ(owner.get<"tenant">(), row.get<"tenant">());
            EXPECT_EQ(owner.get<"id">(), row.get<"basket_id">());
            const auto& children = owner.get<"entries">();
            EXPECT_TRUE(std::ranges::any_of(children, [&](const live_entry& child) {
                return child.get<"id">() == row.get<"id">() && child.get<"tenant">() == row.get<"tenant">();
            }));
        }
        rows[0].mutable_relation<"basket">().set<"label">("changed");
        EXPECT_TRUE(rows[1].get<"basket">().is_null<"label">());
    });
}

using live_membership = db_join_table<"repo_live_links", db_join_columns<db_join_column<"basket_tenant", "tenant">, db_join_column<"basket_id", "id">>, db_join_columns<db_join_column<"label_id", "id">>>;
struct tagged_basket;
RUVIA_DB_ENTITY(live_label, "repo_live_labels", db_column<"id", std::int64_t, db_column_options{.primary_key_ = true}>, db_column<"__ruvia_m2m_0", std::string>, db_column<"__ruvia_column_0", std::int64_t, db_column_options{.nullable_ = true, .delete_date_ = true}>, db_many_to_many<"baskets", tagged_basket, db_inverse<"labels">>);
RUVIA_DB_ENTITY(tagged_basket, "repo_live_baskets", db_column<"tenant", std::int64_t, db_column_options{.primary_key_ = true}>, db_column<"id", std::int64_t, db_column_options{.primary_key_ = true}>, db_many_to_many<"labels", live_label, live_membership>);

TEST_P(repository_live_test, select_in_junction_keys_do_not_shadow_target_columns) {
    exercise([](db_client& client) -> task<void> {
        const auto db = client.executor();
        (void)co_await db.execute("CREATE TEMPORARY TABLE repo_live_labels (id BIGINT PRIMARY KEY, __ruvia_m2m_0 VARCHAR(32), __ruvia_column_0 BIGINT)");
        (void)co_await db.execute("CREATE TEMPORARY TABLE repo_live_links (basket_tenant BIGINT, basket_id BIGINT, label_id BIGINT)");
        (void)co_await db.execute("INSERT INTO repo_live_labels VALUES (1,'active',NULL), (2,'removed',1)");
        (void)co_await db.execute("INSERT INTO repo_live_links VALUES (1,1,2), (1,1,1), (2,1,1)");
        auto query = db.repository<tagged_basket>().query_builder();
        query.with<"labels.baskets">().where(tagged_basket::column<"id">() == 1).order_by(tagged_basket::column<"tenant">());
        auto rows = co_await query.get_many();
        EXPECT_EQ(rows.size(), 2u);
        for (const auto& basket : rows) {
            const auto& labels = basket.get<"labels">();
            EXPECT_EQ(labels.size(), 1u);
            if (!labels.empty()) {
                EXPECT_EQ(labels[0].get<"__ruvia_m2m_0">(), "active");
                EXPECT_EQ(labels[0].get<"baskets">().size(), 2u);
            }
        }
        const auto first = co_await query.with_deleted().get_first();
        EXPECT_TRUE(first && first->get<"labels">().size() == 2);
        if (first && first->get<"labels">().size() == 2) {
            EXPECT_EQ(first->get<"labels">()[1].get<"__ruvia_m2m_0">(), "removed");
        }
    });
}

TEST_P(repository_live_test, composite_page_sorts_by_joined_rank_and_keeps_children) {
    exercise([](db_client& client) -> task<void> {
        auto page = client.executor().repository<live_basket>().query_builder("b");
        page.left_join_and_select("entries", "e")
            .order_by(live_entry::column<"rank">("e").asc(db_nulls_order::last))
            .add_order_by(live_entry::column<"id">("e"))
            .offset(1)
            .limit(2);
        const auto [baskets, count] = co_await page.get_many_and_count();
        EXPECT_EQ(count, 4u);
        EXPECT_EQ(baskets.size(), 2u);
        if (baskets.size() == 2) {
            EXPECT_EQ(baskets[0].get<"tenant">(), 1);
            EXPECT_EQ(baskets[1].get<"tenant">(), 2);
            for (const auto& basket : baskets) {
                EXPECT_EQ(basket.get<"id">(), 1);
                EXPECT_EQ(basket.get<"entries">().size(), 2u);
            }
        }
        page.offset(3).limit(std::nullopt);
        const auto [entities, raw] = co_await page.get_raw_and_entities();
        EXPECT_EQ(entities.size(), 1u);
        EXPECT_EQ(raw.size(), 1u);
        if (!entities.empty()) {
            EXPECT_EQ(entities[0].get<"tenant">(), 1);
            EXPECT_EQ(entities[0].get<"id">(), 2);
            EXPECT_TRUE(entities[0].get<"entries">().empty());
        }
    });
}

TEST_P(repository_live_test, macro_free_entity_hosts_write_and_load_relation_graphs) {
    if (GetParam() != db_driver::postgresql) {
        GTEST_SKIP() << "the declaration path is dialect independent";
    }
    exercise([](db_client& client) -> task<void> {
        auto baskets = client.executor().repository<composed_basket>();
        composed_basket created;
        created.set<"tenant">(3).set<"id">(1).set<"label">("three-one");
        EXPECT_EQ((co_await baskets.insert(created)).affected_rows(), 1u);

        auto graph = baskets.query_builder("b");
        graph.left_join_and_select("entries", "e")
            .left_join_and_select("e.basket", "owner")
            .where(composed_basket::column<"tenant">() == 2)
            .order_by(composed_basket::column<"id">())
            .add_order_by(composed_entry::column<"id">("e"));
        const auto joined = co_await graph.get_many();
        EXPECT_EQ(joined.size(), 2u);
        if (joined.size() == 2) {
            const auto& entries = joined[0].get<"entries">();
            EXPECT_EQ(entries.size(), 2u);
            for (const auto& entry : entries) {
                EXPECT_EQ(entry.get<"basket">().get<"label">(), "two-one");
            }
            EXPECT_EQ(joined[1].get<"entries">().size(), 1u);
        }

        auto cards = baskets.query_builder("b");
        cards.select({"id", "label"}).where(composed_basket::column<"tenant">() == 3);
        const auto card = co_await cards.get_first<composed_card>();
        EXPECT_TRUE(card.has_value());
        if (card) {
            EXPECT_EQ(card->get<"label">(), "three-one");
        }
    });
}

TEST_P(repository_live_test, page_orders_by_unqualified_root_output_column) {
    exercise([](db_client& client) -> task<void> {
        auto page = client.executor().repository<live_basket>().query_builder("b");
        page.left_join_and_select("entries", "e").offset(1).limit(1);
        for (const auto nulls : {db_nulls_order::default_, db_nulls_order::last}) {
            page.order_by(db_expr::column("id").asc(nulls));
            const auto baskets = co_await page.get_many();
            EXPECT_EQ(baskets.size(), 1u);
            if (!baskets.empty()) {
                EXPECT_EQ(baskets[0].get<"tenant">(), 2);
                EXPECT_EQ(baskets[0].get<"id">(), 1);
                EXPECT_EQ(baskets[0].get<"entries">().size(), 2u);
            }
        }
    });
}

TEST_P(repository_live_test, unordered_relation_page_uses_the_complete_primary_key) {
    exercise([](db_client& client) -> task<void> {
        auto page = client.executor().repository<live_basket>().query_builder("b");
        page.left_join_and_select("entries", "e").offset(2).limit(1);
        const auto baskets = co_await page.get_many();
        EXPECT_EQ(baskets.size(), 1u);
        if (!baskets.empty()) {
            EXPECT_EQ(baskets[0].get<"tenant">(), 2);
            EXPECT_EQ(baskets[0].get<"id">(), 1);
            EXPECT_EQ(baskets[0].get<"entries">().size(), 2u);
        }
    });
}

TEST_P(repository_live_test, first_and_scalar_respect_page_bounds) {
    exercise([](db_client& client) -> task<void> {
        auto baskets = client.executor().repository<live_basket>();
        auto query = baskets.query_builder("b");
        query.order_by(live_basket::column<"tenant">()).add_order_by(live_basket::column<"id">()).offset(1).limit(0);
        EXPECT_TRUE((co_await query.get_many()).empty());
        EXPECT_FALSE((co_await query.get_first()).has_value());
        EXPECT_FALSE((co_await baskets.find_first({.offset_ = 1, .limit_ = 0})).has_value());
        query.limit(2);
        const auto first = co_await query.get_first();
        EXPECT_TRUE(first.has_value());
        if (first) {
            EXPECT_EQ(first->get<"tenant">(), 1);
            EXPECT_EQ(first->get<"id">(), 2);
        }

        query.select({"id"}).limit(0);
        EXPECT_FALSE((co_await query.get_scalar<std::int64_t>()).has_value());
        query.limit(2);
        EXPECT_EQ(co_await query.get_scalar<std::int64_t>(), std::optional<std::int64_t>(2));

        auto graph = baskets.query_builder("b");
        graph.left_join_and_select("entries", "e")
            .order_by(live_basket::column<"tenant">())
            .add_order_by(live_basket::column<"id">())
            .offset(2)
            .limit(0);
        EXPECT_TRUE((co_await graph.get_many()).empty());
        EXPECT_FALSE((co_await graph.get_first()).has_value());
        graph.limit(2);
        const auto first_with_entries = co_await graph.get_first();
        EXPECT_TRUE(first_with_entries.has_value());
        if (first_with_entries) {
            EXPECT_EQ(first_with_entries->get<"tenant">(), 2);
            EXPECT_EQ(first_with_entries->get<"id">(), 1);
            EXPECT_EQ(first_with_entries->get<"entries">().size(), 2u);
        }
    });
}

#ifdef RUVIA_ENABLE_POSTGRESQL
RUVIA_DB_ENTITY(live_saved_item, "repo_live_saved_items", db_column<"tenant", std::int64_t, db_column_options{.primary_key_ = true}>, db_column<"id", std::int64_t, db_column_options{.primary_key_ = true}>, db_column<"label", std::string>, db_column<"revision", std::int64_t, db_column_options{.version_ = true}>, db_column<"label_size", std::int64_t, db_column_options{.generated_type_ = db_generated_type::stored}>);

TEST_P(repository_live_test, save_returns_existing_and_new_rows_for_composite_keys_without_changes) {
    if (GetParam() != db_driver::postgresql) {
        GTEST_SKIP() << "PostgreSQL conflict UPDATE and RETURNING";
    }
    exercise([](db_client& client) -> task<void> {
        auto db = client.executor();
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE repo_live_saved_items (tenant BIGINT DEFAULT 1, id BIGINT GENERATED BY DEFAULT AS IDENTITY, "
            "label TEXT NOT NULL DEFAULT 'default', revision BIGINT NOT NULL DEFAULT 1, "
            "label_size BIGINT GENERATED ALWAYS AS (length(label)) STORED, PRIMARY KEY (tenant, id))");
        auto repo = db.repository<live_saved_item>();
        const auto key = [](std::int64_t tenant) {
            live_saved_item item;
            item.set<"tenant">(tenant).set<"id">(9);
            return item;
        };

        const std::array<borrowed_text, 2> pk_target{"tenant", "id"};
        const std::array no_op_update{
            live_saved_item::column<"tenant">().set(live_saved_item::column<"tenant">().to_expr()),
            live_saved_item::column<"revision">().set(live_saved_item::column<"revision">().to_expr()),
        };
        const db_conflict_options upsert_returning_all{.conflict_target_ = pk_target, .update_set_ = no_op_update};

        const auto from_defaults = co_await repo.insert_builder(live_saved_item{}).on_conflict(upsert_returning_all).returning().get_first();
        EXPECT_TRUE(from_defaults.has_value());
        if (!from_defaults.has_value()) {
            co_return;
        }
        EXPECT_EQ(from_defaults->get<"tenant">(), 1);
        EXPECT_EQ(from_defaults->get<"id">(), 1);
        EXPECT_EQ(from_defaults->get<"label">(), "default");
        EXPECT_EQ(from_defaults->get<"label_size">(), 7);

        auto original = key(3);
        original.set<"label">("kept");
        EXPECT_EQ((co_await repo.insert(original)).affected_rows(), 1u);
        const std::array mixed{key(4), key(3)};
        const auto rows = co_await repo.insert_builder(mixed).on_conflict(upsert_returning_all).returning().get_many();
        EXPECT_EQ(rows.size(), 2u);
        bool existing = false;
        bool inserted = false;
        for (const auto& row : rows) {
            EXPECT_EQ(row.get<"id">(), 9);
            EXPECT_EQ(row.get<"revision">(), 1);
            if (row.get<"tenant">() == 3) {
                existing = true;
                EXPECT_EQ(row.get<"label">(), "kept");
                EXPECT_EQ(row.get<"label_size">(), 4);
            } else {
                inserted = true;
                EXPECT_EQ(row.get<"tenant">(), 4);
                EXPECT_EQ(row.get<"label">(), "default");
                EXPECT_EQ(row.get<"label_size">(), 7);
            }
        }
        EXPECT_TRUE(existing);
        EXPECT_TRUE(inserted);

        const auto saved = co_await repo.insert_builder(key(3)).on_conflict(upsert_returning_all).returning().get_first();
        EXPECT_TRUE(saved.has_value());
        if (!saved.has_value()) {
            co_return;
        }
        EXPECT_EQ(saved->get<"label">(), "kept");
        EXPECT_EQ(saved->get<"label_size">(), 4);
        EXPECT_EQ(saved->get<"revision">(), 1);
        EXPECT_EQ((co_await repo.upsert(key(3), {"tenant", "id"})).affected_rows(), 0u);

        const std::array duplicates{key(3), key(3)};
        try {
            (void)co_await repo.insert_builder(duplicates).on_conflict(upsert_returning_all).returning().get_many();
            ADD_FAILURE() << "A conflict UPDATE cannot affect the same row twice";
        } catch (const db_error& error) {
            EXPECT_EQ(error.sqlstate(), std::optional<std::string_view>("21000"));
        }
    });
}

TEST_P(repository_live_test, typed_returning_preserves_aliases_and_nulls_across_transactions) {
    if (GetParam() != db_driver::postgresql) {
        GTEST_SKIP() << "PostgreSQL supports RETURNING on INSERT, UPDATE, and DELETE";
    }
    exercise([](db_client& client) -> task<void> {
        auto db = client.executor();
        constexpr fixed_string insert =
            "INSERT INTO repo_live_baskets (tenant, id, label) VALUES (8, $1, $2) "
            "ON CONFLICT DO NOTHING RETURNING id AS \"ItemId\", label AS \"ItemLabel\"";
        constexpr fixed_string update =
            "UPDATE repo_live_baskets SET label = $2 WHERE tenant = 8 AND id = $1 "
            "RETURNING id AS \"ItemId\", label AS \"ItemLabel\"";
        constexpr fixed_string remove =
            "DELETE FROM repo_live_baskets WHERE tenant = 8 AND id = $1 "
            "RETURNING id AS \"ItemId\", label AS \"ItemLabel\"";
        const auto expect_returning = [](const db_rows& rows, std::optional<std::int64_t> id, std::optional<std::string_view> label = {}) {
            const auto columns = rows.column_names();
            ASSERT_EQ(columns.size(), 2u);
            EXPECT_EQ(columns[0], "ItemId");
            EXPECT_EQ(columns[1], "ItemLabel");
            ASSERT_EQ(rows.size(), id ? 1u : 0u);
            if (id) {
                const auto& row = rows.front();
                EXPECT_EQ(row.at("ItemId").as<std::int64_t>(), id);
                EXPECT_EQ(row.at("ItemLabel").is_null(), !label.has_value());
                EXPECT_EQ(row.at("ItemLabel").as<std::string_view>(), label);
            }
        };
        for (const std::int64_t id : {1, 2}) {
            co_await db.in_transaction([&](db_transaction& transaction) -> task<void> {
                expect_returning(co_await transaction.query<insert, db_driver::postgresql>(id, ""), id, "");
                expect_returning(co_await transaction.query<insert, db_driver::postgresql>(id, "ignored"), std::nullopt);
                expect_returning(co_await transaction.query<update, db_driver::postgresql>(id + 10, nullptr), std::nullopt);
                expect_returning(co_await transaction.query<update, db_driver::postgresql>(id, nullptr), id);
                expect_returning(co_await transaction.query<remove, db_driver::postgresql>(id), id);
                expect_returning(co_await transaction.query<remove, db_driver::postgresql>(id), std::nullopt);
                expect_returning(co_await transaction.query<insert, db_driver::postgresql>(id, nullptr), id);
                if (id == 1) {
                    co_await transaction.commit();
                } else {
                    co_await transaction.rollback();
                }
            });
        }
        expect_returning(co_await db.query<"SELECT id AS \"ItemId\", label AS \"ItemLabel\" FROM repo_live_baskets WHERE tenant = 8", db_driver::postgresql>(), 1);
    });
}
#endif

INSTANTIATE_TEST_SUITE_P(database, repository_live_test, ::testing::ValuesIn(test::database_drivers),
    [](const auto& param_info) {
        return param_info.param == db_driver::postgresql ? "PostgreSQL" : "MariaDB";
    });

TEST(Ruvia, db_repository_projects_computed_dto_and_owns_expression_sources) {
    test::with_connected_db_client(test::database_drivers.front(), [&](db_client& client) -> task<void> {
        auto repository = client.executor().repository<entity_type>();
        for (int i = 0; i < 8; ++i) {
            {
                auto builder = repository.query_builder("i");
                {
                    auto label = db_expr::call("concat", {db_expr::table_column("i", "name"), db_expr::value(std::string(200, 'x'))});
                    const db_order_term window_order[]{{db_expr::table_column("i", "id")}};
                    auto rank = db_expr::call("row_number").over({.order_by_ = window_order});
                    builder.select({{"id"}, {"label", label}, {"rank", rank}});
                }
                const auto statement = builder.compile();
                EXPECT_TRUE(statement.sql().find(test::database_drivers.front() == db_driver::postgresql ? "\"row_number\"() OVER (ORDER BY" : "row_number() OVER (ORDER BY") != std::string_view::npos);
                EXPECT_EQ(statement.params().size(), std::size_t{1});
                auto many = builder.get_many<item_summary>();
                auto one = builder.get_first<item_summary>();
                auto page = builder.get_many_and_count<item_summary>();
                EXPECT_TRUE(testing::throws_on([&] {
                    (void)builder.get_many();
                }));
            }
        }
        auto partial = repository.query_builder();
        partial.select({{"name"}});
        auto result_value = partial.get_many();
        EXPECT_TRUE(testing::throws_on([&] {
            partial.select({{"missing"}});
        }));
        EXPECT_TRUE(testing::throws_on([&] {
            partial.select({{"id"}, {"id"}});
        }));
        co_return;
    });
}

TEST(Ruvia, db_repository_write_validation_and_cte_rules_are_entry_point_independent) {
    test::with_connected_db_client(test::database_drivers.front(), [&](db_client& client) -> task<void> {
        auto items = client.executor().repository<entity_type>();
        const auto condition = entity_type::column<"id">() == 1;
        const entity_type empty_changes;
        auto builder = items.update_builder();
        EXPECT_TRUE(testing::throws_on([&] {
            builder.set(empty_changes);
        }));
        EXPECT_TRUE(testing::throws_on([&] {
            builder.set(std::span<const db_assignment>{});
        }));
        EXPECT_TRUE(testing::throws_on([&] {
            (void)items.update(condition, empty_changes);
        }));
        EXPECT_TRUE(testing::throws_on([&] {
            (void)items.update(condition, std::span<const db_assignment>{});
        }));

        auto parents = client.executor().repository<parent>();
        auto hydrated = parents.query_builder("p");
        hydrated.left_join_and_select("children", "c");
        auto read_source = parents.query_builder("read");
        hydrated.with("read_source", read_source);
        auto mutation = parents.delete_builder();
        mutation.where(parent::column<"id">() == 1).returning();
        auto nested = parents.query_builder("changed");
        nested.with("deleted", mutation).from_cte("deleted");
        EXPECT_TRUE(testing::throws_on([&] {
            hydrated.with("mutation", mutation);
        }));
        EXPECT_TRUE(testing::throws_on([&] {
            hydrated.with("mutation", mutation.query());
        }));
        EXPECT_TRUE(testing::throws_on([&] {
            hydrated.with("nested", nested);
        }));
        co_return;
    });
}

TEST(Ruvia, db_repository_wildcard_projection_preserves_unknown_cte_columns_and_dialects) {
    test::with_connected_db_client(test::database_drivers.front(), [&](db_client& client) -> task<void> {
        auto repository = client.executor().repository<entity_type>();
        auto builder = repository.query_builder("samples");
        {
            db_query source;
            source.select(db_selection::star()).from("measurements");
            std::string qualifier("samples");
            builder.with("samples", source).from_cte("samples").select({db_selection::star(qualifier), db_expr::value(5).as("rank")});
            qualifier.assign("destroyed");
        }
        const auto postgres = builder.query().compile(db_driver::postgresql);
        EXPECT_EQ(postgres.sql(), "WITH \"samples\" AS (SELECT * FROM \"measurements\") SELECT \"samples\".*, $1 AS \"rank\" FROM \"samples\" AS \"samples\"");
        EXPECT_EQ(postgres.params().size(), std::size_t{1});
        const auto maria = builder.query().compile(db_driver::mariadb);
        EXPECT_EQ(maria.sql(), "WITH `samples` AS (SELECT * FROM `measurements`) SELECT `samples`.*, ? AS `rank` FROM `samples` AS `samples`");
        EXPECT_EQ(maria.params().size(), std::size_t{1});
        EXPECT_TRUE(testing::throws_on([&] {
            builder.add_select(db_expr::value(6), "rank");
        }));
        EXPECT_TRUE(testing::throws_on([&] {
            builder.select({db_selection{}});
        }));
        EXPECT_TRUE(testing::throws_on([&] {
            builder.select({db_expr::value(1).as("")});
        }));
        const auto unchanged = builder.query().compile(db_driver::postgresql);
        EXPECT_EQ(unchanged.sql(), postgres.sql());

        auto appended = repository.query_builder("s");
        appended.select({db_selection::star("s")}).add_select(db_expr::value(9), "rank");
        const auto added = appended.query().compile(db_driver::postgresql);
        EXPECT_EQ(added.sql(), "SELECT \"s\".*, $1 AS \"rank\" FROM \"items\" AS \"s\"");
        appended.select({db_expr::value(1).as("rank")}).add_select({db_selection::star("s")});
        const auto appended_wildcard = appended.query().compile(db_driver::postgresql);
        EXPECT_EQ(appended_wildcard.sql(), "SELECT $1 AS \"rank\", \"s\".* FROM \"items\" AS \"s\"");
        auto archive = repository.insert_builder();
        archive.insert_from({"id", "name"}, builder);
        EXPECT_TRUE(testing::throws_on([&] {
            archive.insert_from({"id", "unknown"}, builder);
        }));
        const auto inserted = archive.query().compile(db_driver::postgresql);
        EXPECT_TRUE(inserted.sql().find("INSERT INTO \"items\" (\"id\", \"name\")") != std::string_view::npos);
        EXPECT_TRUE(inserted.sql().find("SELECT \"samples\".*, $1 AS \"rank\"") != std::string_view::npos);
        co_return;
    });
}

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_repository_scalar_results_own_text_across_reads_and_returning) {
    const std::string first(192, 'a');
    const std::string second(256, 'b');
    test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.column_ = std::string("name"), .rows_ = std::vector<std::string>({std::string(first)})}, {.column_ = std::string("name"), .rows_ = std::vector<std::string>({std::string(first), std::string(second)})}, {.column_ = std::string("name"), .rows_ = std::vector<std::string>({std::string(second)}), .command_ = std::string("UPDATE 1")}, {.column_ = std::string("name"), .rows_ = std::vector<std::string>({std::string(second), std::string(first)}), .command_ = std::string("DELETE 2")}, {.column_ = std::string("name"), .rows_ = std::vector<std::string>({std::string("raw")})}, {.column_ = std::string("name"), .rows_ = std::vector<std::string>()}}));
    test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
        auto repository = connected.executor().repository<entity_type>();
        auto read = repository.query_builder("i");
        read.select({"name"});
        const auto one = co_await read.get_scalar<std::string>();
        const auto many = co_await read.get_scalars<model_string>();
        auto update = repository.update_builder();
        update.set(entity_type::column<"name">().set(second)).where(entity_type::column<"id">() == 1).returning({"name"});
        const auto returned_one = co_await update.get_scalar<model_string>();
        auto remove = repository.delete_builder();
        remove.where(entity_type::column<"id">() > 0).returning({"name"});
        const auto returned_many = co_await remove.get_scalars<std::string>();
        {
            const auto raw = co_await read.get_raw_many();
            EXPECT_EQ(raw.size(), std::size_t{1});
            if (!raw.empty()) {
                EXPECT_EQ(raw.front().at("name").as<std::string_view>().value_or(""), "raw");
            }
        }
        EXPECT_TRUE(!(co_await read.get_scalar<std::string>()).has_value());
        // Each mapped query has released its raw rows, and later queries have
        // reused the connection. All mapped strings must still own their data.
        EXPECT_TRUE(one.has_value());
        if (one) {
            EXPECT_EQ(std::string_view(*one), first);
        }
        EXPECT_EQ(many.size(), std::size_t{2});
        if (many.size() == 2) {
            EXPECT_EQ(many[0].view(), first);
            EXPECT_EQ(many[1].view(), second);
        }
        EXPECT_TRUE(returned_one.has_value());
        if (returned_one) {
            EXPECT_EQ(returned_one->view(), second);
        }
        EXPECT_EQ(returned_many.size(), std::size_t{2});
        if (returned_many.size() == 2) {
            EXPECT_EQ(std::string_view(returned_many[0]), second);
            EXPECT_EQ(std::string_view(returned_many[1]), first);
        }
    });
}

using nullable_text_array = std::vector<std::optional<std::string>>;
RUVIA_DB_ENTITY(array_entity, "array_items", db_column<"id", std::int64_t, db_column_options{.primary_key_ = true}>, db_column<"values", nullable_text_array>);
RUVIA_DB_PROJECTION(array_projection, db_column<"values", std::vector<std::optional<model_string>>>);

TEST(Ruvia, db_repository_array_results_own_tokens_in_scalars_entities_and_projections) {
    const std::string long_text(256, 'x');
    const auto array_text = std::string("{\"") + long_text + "\",NULL,\"NULL\",\"comma,quote\\\"slash\\\\\",\"\"}";
    test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.column_ = std::string("values"), .rows_ = std::vector<std::string>({std::string(array_text)})}, {.column_ = std::string("values"), .rows_ = std::vector<std::string>({std::string(array_text), std::string("{}")})}, {.column_ = std::string("values"), .rows_ = std::vector<std::string>({std::string(array_text)}), .command_ = std::string("UPDATE 1")}, {.column_ = std::string("values"), .rows_ = std::vector<std::string>({std::string(array_text), std::string("{}")}), .command_ = std::string("DELETE 2")}, {.column_ = std::string("values"), .rows_ = std::vector<std::string>({std::string(array_text)})}, {.column_ = std::string("values"), .rows_ = std::vector<std::string>({std::string(array_text)})}, {.column_ = std::string("values"), .rows_ = std::vector<std::string>({std::string(array_text)})}}));
    test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
        auto repository = connected.executor().repository<array_entity>();
        auto read = repository.query_builder("a");
        read.select({"values"});
        const auto one = co_await read.get_scalar<nullable_text_array>();
        const auto many = co_await read.get_scalars<nullable_text_array>();
        auto update = repository.update_builder();
        update.set(array_entity::column<"id">().set(2)).where(array_entity::column<"id">() == 1).returning({"values"});
        const auto returned_one = co_await update.get_scalar<nullable_text_array>();
        auto remove = repository.delete_builder();
        remove.where(array_entity::column<"id">() > 0).returning({"values"});
        const auto returned_many = co_await remove.get_scalars<nullable_text_array>();
        const auto entity = co_await read.get_first();
        const auto projection = co_await read.get_first<array_projection>();
        bool rejected_null = false;
        try {
            (void)co_await read.get_scalar<std::vector<std::string>>();
        } catch (const conversion_error& error) {
            rejected_null = error.code() == conversion_error::code_type::invalid_format;
        }
        EXPECT_TRUE(rejected_null);
        const auto check_array = [&](const nullable_text_array& values) {
            EXPECT_EQ(values.size(), std::size_t{5});
            if (values.size() == 5) {
                EXPECT_TRUE(values[0].has_value());
                EXPECT_TRUE(!values[1].has_value());
                EXPECT_TRUE(values[2].has_value());
                EXPECT_TRUE(values[3].has_value());
                EXPECT_TRUE(values[4].has_value());
                if (values[0] && values[2] && values[3] && values[4]) {
                    EXPECT_EQ(std::string_view(*values[0]), long_text);
                    EXPECT_EQ(*values[2], "NULL");
                    EXPECT_EQ(*values[3], "comma,quote\"slash\\");
                    EXPECT_TRUE(values[4]->empty());
                }
            }
        };
        EXPECT_TRUE(one.has_value());
        if (one) {
            check_array(*one);
        }
        EXPECT_EQ(many.size(), std::size_t{2});
        if (many.size() == 2) {
            check_array(many[0]);
            EXPECT_TRUE(many[1].empty());
        }
        EXPECT_TRUE(returned_one.has_value());
        if (returned_one) {
            check_array(*returned_one);
        }
        EXPECT_EQ(returned_many.size(), std::size_t{2});
        if (returned_many.size() == 2) {
            check_array(returned_many[0]);
            EXPECT_TRUE(returned_many[1].empty());
        }
        EXPECT_TRUE(entity.has_value());
        if (entity) {
            check_array(entity->get<"values">());
        }
        EXPECT_TRUE(projection.has_value());
        if (projection) {
            const auto& values = projection->get<"values">();
            EXPECT_EQ(values.size(), std::size_t{5});
            if (values.size() == 5) {
                EXPECT_TRUE(values[0].has_value());
                EXPECT_TRUE(!values[1].has_value());
                if (values[0]) {
                    EXPECT_EQ(values[0]->view(), long_text);
                }
            }
        }
    });
}

TEST(Ruvia, db_repository_wildcards_decode_result_names_and_reject_ambiguous_mapped_columns) {
    using reply = test::backend_startup_peer::postgres_reply;
    test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::idle, std::vector<reply>({reply{.columns_ = std::vector<std::string>({"name", "rank", "unmapped"}), .values_ = std::vector<std::vector<std::string>>({std::vector<std::string>({"Ada", "7", "extra"})})}, reply{.columns_ = std::vector<std::string>({"name", "rank", "unmapped"}), .values_ = std::vector<std::vector<std::string>>({std::vector<std::string>({"Grace", "8", "raw"})})}, reply{.columns_ = std::vector<std::string>({"id", "name", "rank"}), .values_ = std::vector<std::vector<std::string>>({std::vector<std::string>({"9", "Linus", "6"})})}, reply{.columns_ = std::vector<std::string>({"name"}), .values_ = std::vector<std::vector<std::string>>({std::vector<std::string>({"missing rank"})})}, reply{.columns_ = std::vector<std::string>({"name", "name", "rank"}), .values_ = std::vector<std::vector<std::string>>({std::vector<std::string>({"first", "second", "7"})})}, reply{.columns_ = std::vector<std::string>({"name", "rank"})}}));
    test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
        auto repository = connected.executor().repository<entity_type>();
        auto make_projection = [&] {
            db_query source;
            source.select(db_selection::star()).from("measurements");
            auto builder = repository.query_builder("samples");
            builder.with("samples", source).from_cte("samples").select({db_selection::star("samples")});
            builder.add_select(db_expr::value(7), "rank");
            return builder;
        };
        auto operation = [&] {
            auto builder = make_projection();
            return builder.get_many<entity_with_rank>();
        }();
        const auto many = co_await std::move(operation);
        EXPECT_EQ(many.size(), std::size_t{1});
        if (!many.empty()) {
            EXPECT_TRUE(!many[0].is_set<"id">());
            EXPECT_EQ(many[0].get<"name">(), "Ada");
            EXPECT_EQ(many[0].get<"rank">(), std::int64_t{7});
        }
        auto builder = make_projection();
        const auto [entities, raw] = co_await builder.get_raw_and_entities();
        EXPECT_EQ(entities.size(), std::size_t{1});
        EXPECT_EQ(raw.size(), std::size_t{1});
        if (!entities.empty() && !raw.empty()) {
            EXPECT_EQ(entities[0].get<"name">(), "Grace");
            EXPECT_TRUE(!entities[0].is_set<"id">());
            EXPECT_EQ(raw[0].at("unmapped").raw_text().value_or(""), "raw");
            EXPECT_EQ(raw[0].at("rank").as<std::int64_t>().value_or(0), std::int64_t{8});
        }
        auto returned_operation = [&] {
            auto remove = repository.delete_builder("d");
            remove.where(entity_type::column<"id">() == 9).returning({db_selection::star("d"), db_expr::value(6).as("rank")});
            return remove.get_first<entity_with_rank>();
        }();
        const auto returned = co_await std::move(returned_operation);
        EXPECT_TRUE(returned.has_value());
        if (returned) {
            EXPECT_EQ(returned->get<"id">(), std::int64_t{9});
            EXPECT_EQ(returned->get<"name">(), "Linus");
            EXPECT_EQ(returned->get<"rank">(), std::int64_t{6});
        }
        bool missing = false;
        try {
            (void)co_await builder.get_first<entity_with_rank>();
        } catch (const conversion_error& error) {
            missing = error.code() == conversion_error::code_type::missing_column;
        }
        EXPECT_TRUE(missing);
        bool ambiguous = false;
        try {
            (void)co_await builder.get_many<entity_with_rank>();
        } catch (const conversion_error& error) {
            ambiguous = error.code() == conversion_error::code_type::invalid_format;
        }
        EXPECT_TRUE(ambiguous);
        EXPECT_TRUE(!(co_await builder.get_first<entity_with_rank>()).has_value());
    });
}

TEST(Ruvia, db_repository_consumes_selected_projection_rows_and_owns_selection) {
    test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.column_ = std::string("label"), .rows_ = std::vector<std::string>({std::string("Ada")})}, {.column_ = std::string("label"), .rows_ = std::vector<std::string>({std::string("Grace"), std::string("Linus")})}, {.column_ = std::string("label"), .rows_ = std::vector<std::string>()}}));
    test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
        auto repository = connected.executor().repository<entity_type>();
        auto one_operation = [&] {
            auto builder = repository.query_builder("i");
            builder.select({{"label", db_expr::table_column("i", "name")}});
            return builder.get_first<item_summary>();
        }();
        const auto one = co_await std::move(one_operation);
        EXPECT_TRUE(one.has_value());
        if (one) {
            EXPECT_EQ(one->get<"label">(), "Ada");
            EXPECT_TRUE(!one->is_set<"id">());
            EXPECT_TRUE(!one->is_set<"rank">());
        }
        auto many_operation = [&] {
            auto builder = repository.query_builder("i");
            builder.select({{"label", db_expr::table_column("i", "name")}});
            return builder.get_many<item_summary>();
        }();
        const auto many = co_await std::move(many_operation);
        EXPECT_EQ(many.size(), std::size_t{2});
        if (many.size() == 2) {
            EXPECT_EQ(many[0].get<"label">(), "Grace");
            EXPECT_EQ(many[1].get<"label">(), "Linus");
            for (const auto& row : many) {
                EXPECT_TRUE(!row.is_set<"id">());
                EXPECT_TRUE(!row.is_set<"rank">());
            }
        }
        auto builder = repository.query_builder("i");
        builder.select({{"label", db_expr::table_column("i", "name")}});
        const auto empty = co_await builder.get_first<item_summary>();
        EXPECT_TRUE(!empty.has_value());
    });
}

TEST(Ruvia, db_repository_add_select_maps_computed_dto_columns_and_rejects_duplicate_names) {
    test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.column_ = std::string("id"), .rows_ = std::vector<std::string>({std::string("7")})}, {.column_ = std::string("id"), .rows_ = std::vector<std::string>()}}));
    test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
        auto repository = connected.executor().repository<entity_type>();

        auto explicit_qb = repository.query_builder("i");
        explicit_qb.select({"id"}).add_select(entity_type::column<"name">("i"), "label");
        EXPECT_TRUE(testing::throws_on([&] {
            explicit_qb.add_select({"id"});
        }));
        EXPECT_TRUE(testing::throws_on([&] {
            explicit_qb.add_select(db_expr::value(1), "label");
        }));
        EXPECT_TRUE(testing::throws_on([&] {
            (void)explicit_qb.get_many();
        }));
        bool missing_label = false;
        try {
            (void)co_await explicit_qb.get_first<item_summary>();
        } catch (const conversion_error& error) {
            missing_label = error.code() == conversion_error::code_type::missing_column;
        }
        EXPECT_TRUE(missing_label);

        auto default_qb = repository.query_builder("i");
        EXPECT_TRUE(testing::throws_on([&] {
            default_qb.add_select({"id"});
        }));
        default_qb.add_select(db_expr::value(5), "rank");
        EXPECT_TRUE(testing::throws_on([&] {
            default_qb.add_select(db_expr::value(6), "rank");
        }));
        EXPECT_TRUE(testing::throws_on([&] {
            (void)default_qb.get_many();
        }));
        const auto many = co_await default_qb.get_many<entity_with_rank>();
        EXPECT_TRUE(many.empty());
    });
}

TEST(Ruvia, db_repository_relation_query_reports_missing_mapped_columns_as_conversion_error) {
    test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.column_ = std::string("id"), .rows_ = std::vector<std::string>({std::string("1")})}}));
    test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
        auto builder = connected.executor().repository<parent>().query_builder("p");
        builder.inner_join_and_select("children", "c");
        bool missing = false;
        try {
            (void)co_await builder.get_many();
        } catch (const conversion_error& error) {
            missing = error.code() == conversion_error::code_type::missing_column;
        }
        EXPECT_TRUE(missing);
    });
}

TEST(Ruvia, db_repository_raw_and_entities_pages_roots_and_keeps_all_joined_rows) {
    using peer_type = test::backend_startup_peer;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<peer_type::postgres_reply>{{
                                                                                               .columns_ = {"id", "__ruvia_column_0", "__ruvia_column_1"},
                                                                                               .values_ = {{"42", "101", "42"}, {"42", "102", "42"}},
                                                                                           }});
    test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [](db_client& connected) -> task<void> {
        auto builder = connected.executor().repository<parent>().query_builder("p");
        builder.left_join_and_select("children", "c")
            .where(parent::column<"id">() >= 7)
            .order_by(db_expr::table_column("c", "id").asc(db_nulls_order::last))
            .offset(3)
            .limit(2);
        const auto [entities, raw] = co_await builder.get_raw_and_entities();
        EXPECT_EQ(entities.size(), std::size_t{1});
        EXPECT_EQ(raw.size(), std::size_t{2});
        if (entities.size() == 1) {
            EXPECT_EQ(entities[0].get<"id">(), 42);
            EXPECT_TRUE(entities[0].is_set<"children">());
            if (entities[0].is_set<"children">()) {
                const auto& children = entities[0].get<"children">();
                EXPECT_EQ(children.size(), std::size_t{2});
                if (children.size() == 2) {
                    EXPECT_EQ(children[0].get<"id">(), 101);
                    EXPECT_EQ(children[1].get<"id">(), 102);
                }
            }
        }
        if (raw.size() == 2) {
            EXPECT_EQ(raw[0].at("__ruvia_column_0").raw_text(), "101");
            EXPECT_EQ(raw[1].at("__ruvia_column_0").raw_text(), "102");
        }
    });
    const auto parses = peer.postgres_parses();
    ASSERT_EQ(parses.size(), std::size_t{1});
    EXPECT_NE(parses[0].sql_.find(R"("row_number"() OVER (PARTITION BY "p"."id" ORDER BY "c"."id" ASC NULLS LAST))"), std::string::npos);
    EXPECT_NE(parses[0].sql_.find(" LIMIT $5 OFFSET $6"), std::string::npos);
    EXPECT_EQ(parses[0].parameter_values_, (std::vector<std::optional<std::string>>{"7", "1", "7", "1", "2", "3"}));
}

TEST(Ruvia, db_repository_relation_joins_validate_source_and_target_aliases) {
    test::with_connected_db_client(db_driver::postgresql, [&](db_client& client) -> task<void> {
        auto parents = client.executor().repository<parent>();
        auto qb = parents.query_builder("p");
        EXPECT_TRUE(testing::throws_on([&] {
            qb.left_join("bogus.children", "c");
        }));
        EXPECT_TRUE(testing::throws_on([&] {
            qb.inner_join("bogus.children", "c");
        }));
        EXPECT_TRUE(testing::throws_on([&] {
            qb.left_join("children", "p");
        }));
        qb.left_join("p.children", "c");
        EXPECT_TRUE(testing::throws_on([&] {
            qb.inner_join("children", "c");
        }));
        const auto statement = qb.compile();
        EXPECT_EQ(statement.sql(), R"(SELECT "p"."id" FROM "parents" AS "p" LEFT JOIN "children" AS "c" ON ("p"."id" = "c"."parent_id"))");
        co_return;
    });
}

TEST(Ruvia, db_repository_relation_path_rejects_alias_and_relation_name_ambiguity) {
    test::with_connected_db_client(db_driver::postgresql, [&](db_client& client) -> task<void> {
        auto qb = client.executor().repository<parent>().query_builder("p");
        qb.left_join_and_select("children", "c");
        qb.left_join_and_select("c.parent", "children");
        // "children" is both a root relation and the alias of children.parent.
        EXPECT_TRUE(testing::throws_on([&] {
            qb.left_join_and_select("children.children", "grandchildren");
        }));
        // An alias that names no root relation still resolves through the alias.
        qb.left_join_and_select("c.parent.children", "siblings");

        // A root alias that also names a root relation is ambiguous too.
        auto shadowed = client.executor().repository<parent>().query_builder("children");
        EXPECT_TRUE(testing::throws_on([&] {
            shadowed.left_join_and_select("children.parent", "owner");
        }));
        co_return;
    });
}

TEST(Ruvia, db_repository_update_builder_owns_complex_conditions_and_cross_table_source) {
    test::with_connected_db_client(db_driver::postgresql, [&](db_client& client) -> task<void> {
        auto repository = client.executor().repository<entity_type>();
        auto update = repository.update_builder("i");
        {
            pg_write_query_builder(update).update_from<entity_type>("incoming");
            update.set(entity_type::column<"name">().set(db_expr::table_column("incoming", "name"))).where(db_expr::table_column("i", "id") == db_expr::table_column("incoming", "id")).and_where(db_expr::table_column("i", "name").is_distinct_from(db_expr::table_column("incoming", "name"))).returning({{"id"}, {"label", db_expr::table_column("i", "name")}});
        }
        const auto statement = update.compile();
        EXPECT_EQ(statement.sql(), "UPDATE \"items\" AS \"i\" SET \"name\" = \"incoming\".\"name\" FROM \"items\" AS \"incoming\" WHERE ((\"i\".\"id\" = \"incoming\".\"id\") AND (\"i\".\"name\" IS DISTINCT FROM \"incoming\".\"name\")) RETURNING \"i\".\"id\" AS \"id\", \"i\".\"name\" AS \"label\"");
        auto mapped = update.get_many<item_summary>();
        EXPECT_TRUE(testing::throws_on([&] {
            (void)update.execute();
        }));
        entity_type patch;
        patch.set<"name">("next");
        const auto condition = db_expr::column("name").is_distinct_from("next");
        auto ordinary = repository.update(condition, patch);
        auto returned = repository.update_builder().set(patch).where(condition).returning().get_many();
        auto expression_update = repository.update(condition, {{"name", db_expr::value("next")}});
        EXPECT_TRUE(testing::throws_on([&] {
            (void)repository.update(db_predicate{}, patch);
        }));
        auto unbounded = repository.update_builder();
        unbounded.set(patch);
        EXPECT_TRUE(testing::throws_on([&] {
            (void)unbounded.compile();
        }));
        auto predicate = repository.update_builder("target");
        predicate.set(patch).where(entity_type::column<"id">() == 7);
        const auto predicate_statement = predicate.compile();
        EXPECT_TRUE(predicate_statement.sql().find("\"target\".\"id\"") != std::string_view::npos);
        auto derived = repository.update_builder("i");
        {
            auto source_query = repository.query_builder("s");
            source_query.where(entity_type::column<"id">() > 3);
            pg_write_query_builder(derived).update_from(source_query, "incoming");
            derived.set(entity_type::column<"name">().set(db_expr::table_column("incoming", "name"))).where(db_expr::table_column("i", "id") == db_expr::table_column("incoming", "id"));
        }
        const auto derived_statement = derived.compile();
        EXPECT_TRUE(derived_statement.sql().find("FROM (SELECT \"s\".\"id\", \"s\".\"name\" FROM \"items\" AS \"s\" WHERE (\"s\".\"id\" > $1)) AS \"incoming\"") != std::string_view::npos);
        auto inserted = repository.insert_builder(patch);
        inserted.returning();
        const auto insert_statement = inserted.compile();
        EXPECT_EQ(insert_statement.sql(), "INSERT INTO \"items\" (\"name\") VALUES ($1) RETURNING \"items\".\"id\", \"items\".\"name\"");
        auto removed = repository.delete_builder("old");
        removed.where(entity_type::column<"id">() == 9).returning();
        auto outer = repository.query_builder("removed");
        outer.with("removed", removed).from_cte("removed");
        const auto deletion = outer.compile();
        EXPECT_TRUE(deletion.sql().find("WITH \"removed\" AS (DELETE FROM \"items\" AS \"old\" WHERE (\"old\".\"id\" = $1) RETURNING") == 0);
        co_return;
    });
}

RUVIA_DB_ENTITY(archive_type, "archive", db_column<"id", std::int64_t>, db_column<"name", std::string>);

TEST(Ruvia, db_repository_write_ctes_claim_and_persist_in_one_statement) {
    test::with_connected_db_client(db_driver::postgresql, [&](db_client& client) -> task<void> {
        auto repository = client.executor().repository<entity_type>();
        auto archive = client.executor().repository<archive_type>();
        for (int i = 0; i < 8; ++i) {
            {
                auto insert = archive.insert_builder();
                {
                    auto candidates = repository.query_builder("c");
                    candidates.where(entity_type::column<"name">() == "pending").order_by(entity_type::column<"id">().asc()).limit(10).lock({.mode_ = db_row_lock::update, .skip_locked_ = true});
                    auto claim = repository.update_builder("t");
                    pg_write_query_builder(claim).update_from_cte("candidates", "c");
                    claim.set(entity_type::column<"name">().set(db_expr::value(std::string(300, 'x')))).where(db_expr::table_column("t", "id") == db_expr::table_column("c", "id")).returning();
                    auto claimed = repository.query_builder("claimed");
                    claimed.from_cte("claimed");
                    insert.with("candidates", candidates).with("claimed", claim).insert_from({"id", "name"}, claimed).returning();
                    auto read = repository.query_builder("result");
                    read.with("candidates", candidates).with("claimed", claim).from_cte("claimed");
                    EXPECT_TRUE(testing::throws_on([&] {
                        (void)read.get_many_and_count();
                    }));
                    EXPECT_TRUE(testing::throws_on([&] {
                        (void)read.get_count();
                    }));
                    EXPECT_TRUE(testing::throws_on([&] {
                        (void)read.subquery();
                    }));
                    auto result_value = read.get_many();
                    auto invalid = archive.insert_builder();
                    EXPECT_TRUE(testing::throws_on([&] {
                        invalid.insert_from({"id"}, claimed);
                    }));
                    EXPECT_TRUE(testing::throws_on([&] {
                        invalid.insert_from({"id", "unknown"}, claimed);
                    }));
                }
                const auto statement = insert.compile();
                EXPECT_TRUE(statement.sql().find("WITH \"candidates\" AS (SELECT") == 0);
                EXPECT_TRUE(statement.sql().find("FOR UPDATE SKIP LOCKED") != std::string_view::npos);
                EXPECT_TRUE(statement.sql().find("\"claimed\" AS (UPDATE \"items\" AS \"t\"") != std::string_view::npos);
                EXPECT_TRUE(statement.sql().find("INSERT INTO \"archive\" (\"id\", \"name\") SELECT \"claimed\".\"id\", \"claimed\".\"name\" FROM \"claimed\" AS \"claimed\" RETURNING \"archive\".\"id\", \"archive\".\"name\"") != std::string_view::npos);
                EXPECT_EQ(statement.params().size(), std::size_t{3});
                auto operation = insert.get_many();
            }
        }
        co_return;
    });
}

TEST(Ruvia, db_repository_write_builder_cancelled_operations_release_input_snapshots) {
    test::with_connected_db_client(db_driver::postgresql, [&](db_client& client) -> task<void> {
        stop_source stop;
        stop.request_stop();
        auto repository = client.executor().with_options({.stop_token_ = stop.token()}).repository<entity_type>();
        for (int i = 0; i < 8; ++i) {
            bool cancelled = false;
            auto exercise = [&]() -> task<void> {
                auto operation = [&] {
                    auto update = repository.update_builder();
                    update.set(entity_type::column<"name">().set(db_expr::value(std::string(400, 'v')))).where(db_expr::column("id").is_distinct_from(1)).returning();
                    auto outer = repository.query_builder("updated");
                    outer.with("updated", update).from_cte("updated");
                    return outer.get_many();
                }();
                try {
                    auto result_value = co_await std::move(operation);
                } catch (const db_error& error) {
                    cancelled = error.code() == backend_error_code::cancelled;
                }
            };
            co_await exercise();
            EXPECT_TRUE(cancelled);
        }
        co_return;
    });
}

TEST(Ruvia, db_repository_imports_raw_correlated_query_joins_and_writer_parameters) {
    test::with_connected_db_client(db_driver::postgresql, [&](db_client& client) -> task<void> {
        auto repository = client.executor().repository<entity_type>();
        auto read = repository.query_builder("i");
        auto write = repository.update_builder("i");
        pg_write_query_builder(write).update_from_cte("incoming", "n");
        write.set(entity_type::column<"name">().set("changed")).where(entity_type::column<"id">() > 8);
        {
            db_query cte;
            cte.values({db_expr::value(2)});
            const borrowed_text cte_columns[]{"floor"};
            read.with("bounds", cte, {.columns_ = cte_columns});
            db_query source;
            source.select(db_expr::table_column("s", "id")).from("samples", "s").where(db_expr::table_column("s", "owner_id") == db_expr::table_column("i", "id")).and_where(db_expr::table_column("s", "score") > 3);
            const pg_source_column columns[]{{.name_ = "sample_id"}};
            const auto on = (entity_type::column<"id">() == db_expr::table_column("matched", "sample_id")) && (db_expr::table_column("matched", "sample_id") > 5);
            pg_query_builder(read).join(pg_join_type::left, source, "matched", on, {.lateral_ = true, .columns_ = columns});
            const borrowed_text incoming_columns[]{"id"};
            write.with("incoming", cte, {.columns_ = incoming_columns});
            db_query writer_source;
            writer_source.select(db_expr::table_column("s", "id")).from("samples", "s").where(db_expr::table_column("s", "owner_id") == db_expr::table_column("n", "id")).and_where(db_expr::table_column("s", "score") > 3);
            const auto writer_on = (db_expr::table_column("n", "id") == db_expr::table_column("matched", "sample_id")) && (db_expr::table_column("matched", "sample_id") > 5);
            pg_write_query_builder(write).join(pg_join_type::inner, writer_source, "matched", writer_on, {.lateral_ = true, .columns_ = columns});
            source.where(db_expr::value(false));
        }
        const auto statement = read.compile();
        EXPECT_EQ(statement.sql(), "WITH \"bounds\" (\"floor\") AS (VALUES ($1)) SELECT \"i\".\"id\", \"i\".\"name\" FROM \"items\" AS \"i\" LEFT JOIN LATERAL (SELECT \"s\".\"id\" FROM \"samples\" AS \"s\" WHERE ((\"s\".\"owner_id\" = \"i\".\"id\") AND (\"s\".\"score\" > $2))) AS \"matched\" (\"sample_id\") ON ((\"i\".\"id\" = \"matched\".\"sample_id\") AND (\"matched\".\"sample_id\" > $3))");
        EXPECT_EQ(statement.params().size(), std::size_t{3});
        const auto update = write.compile();
        EXPECT_TRUE(update.sql().find("SET \"name\" = $2 FROM \"incoming\" AS \"n\" INNER JOIN LATERAL (SELECT") != std::string_view::npos);
        EXPECT_TRUE(update.sql().find("\"s\".\"score\" > $3") != std::string_view::npos);
        EXPECT_TRUE(update.sql().find("\"matched\".\"sample_id\" > $4") != std::string_view::npos);
        EXPECT_TRUE(update.sql().find("WHERE (\"i\".\"id\" > $5)") != std::string_view::npos);
        EXPECT_EQ(update.params().size(), std::size_t{5});
        EXPECT_TRUE(testing::throws_on([&] {
            (void)read.query().compile(db_driver::mariadb);
        }));

        db_query plain;
        plain.select(db_expr::value(11));
        auto inner = repository.query_builder("root");
        inner.inner_join(plain, "v", entity_type::column<"id">() > 1);
        const auto inner_statement = inner.compile();
        EXPECT_EQ(inner_statement.sql(), "SELECT \"root\".\"id\", \"root\".\"name\" FROM \"items\" AS \"root\" INNER JOIN (SELECT $1) AS \"v\" ON (\"root\".\"id\" > $2)");
        EXPECT_TRUE(testing::throws_on([&] {
            inner.join(db_join_type::left, plain, "");
        }));
        db_query dml;
        dml.delete_from("samples").returning({db_expr::column("id")});
        EXPECT_TRUE(testing::throws_on([&] {
            inner.left_join(dml, "bad");
        }));
        co_return;
    });
}

TEST(Ruvia, db_repository_public_query_views_compose_all_writes_into_owned_query_ctes) {
    test::with_connected_db_client(db_driver::postgresql, [&](db_client& client) -> task<void> {
        auto repository = client.executor().repository<entity_type>();
        db_query outer;
        {
            entity_type entity;
            entity.set<"id">(1);
            entity.set<"name">("new");
            auto insert = repository.insert_builder(entity);
            insert.returning({"id"});
            outer.with("inserted", insert.query());
            entity.set<"name">("mutated");
            insert.values(entity);

            auto update = repository.update_builder("u");
            update.set(entity_type::column<"name">().set("updated")).where(entity_type::column<"id">() == 2).returning({db_selection::star("u"), db_expr::value(6).as("rank")});
            outer.with("updated", std::as_const(update).query());
            auto remove = repository.delete_builder("d");
            remove.where(entity_type::column<"id">() == 3).returning({"id"});
            outer.with("removed", remove.query());
            auto upsert = repository.insert_builder(entity);
            const borrowed_text conflicts[]{"id"};
            upsert.on_conflict({.conflict_target_ = conflicts}).returning({"id"});
            outer.with("upserted", upsert.query());

            auto unbounded = repository.delete_builder();
            EXPECT_TRUE(testing::throws_on([&] {
                outer.with("unsafe", unbounded.query());
            }));
            EXPECT_TRUE(testing::throws_on([&] {
                (void)entity_type::column<"id">().in(remove);
            }));
            EXPECT_TRUE(testing::throws_on([&] {
                (void)entity_type::column<"id">().not_in(remove);
            }));
            db_values_builder alternatives({"id"});
            alternatives.row({db_expr::value(4)});
            db_query membership;
            membership.select(db_selection::star()).from("items").where(entity_type::column<"id">().in(alternatives) && entity_type::column<"id">().not_in(alternatives));
            const auto values_membership = membership.compile(db_driver::postgresql);
            EXPECT_EQ(values_membership.sql(), "SELECT * FROM \"items\" WHERE ((\"items\".\"id\" IN (VALUES ($1))) AND (\"items\".\"id\" NOT IN (VALUES ($2))))");
            EXPECT_EQ(values_membership.params().size(), std::size_t{2});
            auto ids = repository.query_builder("ids");
            ids.select({"id"}).where(entity_type::column<"id">() > 4);
            outer.select(db_selection::star("updated")).from("updated").where(entity_type::column<"id">("updated").in(ids) && entity_type::column<"id">("updated").not_in(ids));
        }
        const auto statement = outer.compile(db_driver::postgresql);
        EXPECT_EQ(statement.sql(),
            "WITH \"inserted\" AS (INSERT INTO \"items\" (\"id\", \"name\") VALUES ($1, $2) RETURNING \"items\".\"id\" AS \"id\"), "
            "\"updated\" AS (UPDATE \"items\" AS \"u\" SET \"name\" = $3 WHERE (\"u\".\"id\" = $4) RETURNING \"u\".*, $5 AS \"rank\"), "
            "\"removed\" AS (DELETE FROM \"items\" AS \"d\" WHERE (\"d\".\"id\" = $6) RETURNING \"d\".\"id\" AS \"id\"), "
            "\"upserted\" AS (INSERT INTO \"items\" (\"id\", \"name\") VALUES ($7, $8) ON CONFLICT (\"id\") DO UPDATE SET \"name\" = excluded.\"name\" RETURNING \"items\".\"id\" AS \"id\") "
            "SELECT \"updated\".* FROM \"updated\" WHERE ((\"updated\".\"id\" IN (SELECT \"ids\".\"id\" AS \"id\" FROM \"items\" AS \"ids\" WHERE (\"ids\".\"id\" > $9))) AND (\"updated\".\"id\" NOT IN (SELECT \"ids\".\"id\" AS \"id\" FROM \"items\" AS \"ids\" WHERE (\"ids\".\"id\" > $10))))");
        EXPECT_EQ(statement.params().size(), std::size_t{10});
        const auto literal = outer.compile(db_driver::postgresql, db_parameter_mode::literal);
        EXPECT_TRUE(literal.sql().find("VALUES (1, E'new')") != std::string_view::npos);
        EXPECT_TRUE(literal.sql().find("VALUES (1, E'mutated')") != std::string_view::npos);
        EXPECT_TRUE(literal.sql().find("SET \"name\" = E'updated'") != std::string_view::npos);
        EXPECT_TRUE(literal.params().empty());
        co_return;
    });
}

TEST(Ruvia, db_repository_composes_entity_joins_lateral_cte_and_grouped_queries) {
    test::with_connected_db_client(db_driver::postgresql, [&](db_client& client) -> task<void> {
        auto repository = client.executor().repository<entity_type>();
        auto builder = repository.query_builder("i");
        {
            auto source_value = repository.query_builder("s");
            source_value.where(entity_type::column<"id">() > 4);
            source_value.select({{"id"}});
            pg_query_builder(builder).with("recent", source_value, {.materialization_ = pg_materialization::materialized});
            builder.join_cte(db_join_type::inner, "recent", "r", db_expr::table_column("i", "id") == db_expr::table_column("r", "id"));
            auto correlated = repository.query_builder("c");
            correlated.where(db_expr::table_column("c", "id") == db_expr::table_column("i", "id")).limit(1);
            pg_query_builder(builder).join(pg_join_type::left, correlated, "l", db_expr::value(true).is_true(), {.lateral_ = true});
            builder.join<entity_type>(db_join_type::cross, "other");
            builder.select({{"id"}, {"rank", db_expr::aggregate("count", {db_expr::star()})}});
            builder.group_by({db_expr::table_column("i", "id")}).having(db_expr::aggregate("count", {db_expr::star()}) > 1);
            builder.and_where(source_value.exists());
            builder.and_where(entity_type::column<"id">().in(source_value));
        }
        const auto statement = builder.compile();
        EXPECT_TRUE(statement.sql().find("WITH \"recent\" AS MATERIALIZED") != std::string_view::npos);
        EXPECT_TRUE(statement.sql().find("LEFT JOIN LATERAL") != std::string_view::npos);
        EXPECT_TRUE(statement.sql().find("CROSS JOIN \"items\" AS \"other\"") != std::string_view::npos);
        EXPECT_TRUE(statement.sql().find("GROUP BY \"i\".\"id\" HAVING") != std::string_view::npos);
        EXPECT_TRUE(statement.sql().find("EXISTS (SELECT") != std::string_view::npos);
        EXPECT_TRUE(statement.sql().find(" IN (SELECT") != std::string_view::npos);
        auto operation = builder.get_many<item_summary>();
        co_return;
    });
}

TEST(Ruvia, db_repository_grouped_projection_reuses_imported_parameters) {
    test::with_connected_db_client(db_driver::postgresql, [&](db_client& client) -> task<void> {
        auto builder = client.executor().repository<entity_type>().query_builder("i");
        {
            db_query x;
            const auto bucket = (db_expr::table_column("i", "id") + 3).expression(x);
            builder.select({{"id", bucket}}).group_by({bucket});
            builder.having(db_expr(bucket) > 10);
        }
        const auto statement = builder.compile();
        EXPECT_EQ(statement.sql(), "SELECT (\"i\".\"id\" + $1) AS \"id\" FROM \"items\" AS \"i\" GROUP BY (\"i\".\"id\" + $1) HAVING ((\"i\".\"id\" + $1) > $2)");
        EXPECT_EQ(statement.params().size(), std::size_t{2});
        co_return;
    });
}

TEST(Ruvia, db_repository_expression_writes_own_sources_and_validate_returning) {
    test::with_connected_db_client(db_driver::postgresql, [&](db_client& client) -> task<void> {
        auto repository = client.executor().repository<entity_type>();
        entity_type entity;
        entity.set<"id">(8);
        entity.set<"name">("initial");
        EXPECT_TRUE(testing::throws_on([&] {
            auto bad = repository.insert_builder(entity);
            bad.returning();
            (void)bad.get_many<item_summary>();
        }));
        auto where = entity_type::column<"id">() == 8;
        for (int i = 0; i < 12; ++i) {
            {
                auto update = [&] {
                    const std::array changes{db_assignment{"name", db_expr::call("concat", {db_expr::column("name"), db_expr::value(std::string(400, 'z'))})}};
                    const std::array fields_value{db_selection{"id"}, db_selection{"label", db_expr::call("upper", {db_expr::column("name")})}};
                    auto builder = repository.update_builder();
                    builder.set(changes).where(where).returning(fields_value);
                    return builder.get_many<item_summary>();
                }();
                auto insert = repository.insert_builder(entity).returning().get_many();
                auto erase = repository.delete_builder().where(where).returning().get_many();
                auto plain_update = repository.update_builder().set(entity).where(where).returning().get_many();
                const std::array<borrowed_text, 1> conflict_paths{"id"};
                const db_assignment name_update{"name", db_expr::call("concat", {db_expr::excluded("name"), db_expr::value("suffix")})};
                const std::array<db_assignment, 2> duplicate_updates{name_update, name_update};
                db_conflict_options options{
                    .conflict_target_ = conflict_paths,
                    .update_set_ = std::span<const db_assignment>(duplicate_updates.data(), 1),
                    .update_where_ = db_expr::table_column("items", "id") > 0,
                    .skip_update_if_no_values_changed_ = true,
                };
                auto upsert = repository.insert_builder(entity).on_conflict(options).returning().get_many();
                auto direct_result = repository.update(where, {{"name", db_expr::value("replacement")}});
                EXPECT_TRUE(testing::throws_on([&] {
                    (void)repository.update(where, {{"missing", db_expr::value(1)}});
                }));
                auto repeated = repository.update(where, {{"id", db_expr::value(1)}, {"id", db_expr::value(2)}});
                auto repeated_builder = repository.update_builder();
                repeated_builder.set({{"id", db_expr::value(1)}, {"id", db_expr::value(2)}}).where(where);
                const auto repeated_sql = repeated_builder.query().compile(db_driver::postgresql, db_parameter_mode::literal);
                EXPECT_TRUE(repeated_sql.sql().find("SET \"id\" = 2") != std::string_view::npos);
                EXPECT_TRUE(repeated_sql.sql().find("SET \"id\" = 1") == std::string_view::npos);
                options.update_set_ = duplicate_updates;
                EXPECT_TRUE(testing::throws_on([&] {
                    (void)repository.upsert(entity, options);
                }));
            }
        }
        co_return;
    });
}
#endif

}  // namespace db_repository_test
