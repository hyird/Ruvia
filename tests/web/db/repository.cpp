#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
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

#include "backend_client_fixture.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_pg.h"
#include "ruvia/db_query.h"
#include "ruvia/db_repository.h"
#include "ruvia/event_loop.h"
#include "ruvia/stop_token.h"
#include "worker_task_fixture.h"

#ifdef RUVIA_ENABLE_POSTGRESQL
namespace {

[[nodiscard]] std::string pg_be_u64(std::uint64_t value) {
    std::string out(8, '\0');
    for (std::size_t i = 0; i < 8; ++i) {
        out[i] = static_cast<char>((value >> (56U - i * 8U)) & 0xffU);
    }
    return out;
}

[[nodiscard]] std::string pg_be_i64(std::int64_t value) {
    return pg_be_u64(static_cast<std::uint64_t>(value));
}

[[nodiscard]] std::string pg_be_f64(double value) {
    return pg_be_u64(std::bit_cast<std::uint64_t>(value));
}

}  // namespace
#endif

namespace db_repository_test {
using namespace ruvia;
namespace testing = ::ruvia::test;
RUVIA_DB_ENTITY(entity_type, "items", db_column<"id", std::int64_t, db_column_options{.primary_key_ = true}>, db_column<"name", std::string>);
RUVIA_DB_ENTITY(nullable_entity_type, "nullable_items", db_column<"id", std::int64_t, db_column_options{.primary_key_ = true}>, db_column<"name", std::string, db_column_options{.nullable_ = true}>);
RUVIA_DB_ENTITY(computed_entity_type, "computed_items", db_column<"id", std::int64_t, db_column_options{.primary_key_ = true}>, db_column<"name", std::string>, db_column<"name_length", std::int64_t, db_column_options{.generated_type_ = db_generated_type::stored}>);
RUVIA_DB_ENTITY(composite_entity_type, "composite_items", db_column<"tenant_id", std::int64_t, db_column_options{.primary_key_ = true}>, db_column<"item_id", std::int64_t, db_column_options{.primary_key_ = true}>, db_column<"name", std::string>, db_column<"revision", std::int64_t>);
RUVIA_DB_ENTITY(numeric_array_entity, "numeric_arrays", db_column<"samples", std::vector<long double>, db_column_options{.data_type_ = db_data_type::numeric}>);

struct child;
struct parent;
RUVIA_DB_ENTITY(parent, "parents", db_column<"id", std::int64_t, db_column_options{.primary_key_ = true}>, db_one_to_many<"children", child, "parent">);
RUVIA_DB_ENTITY(child, "children", db_column<"id", std::int64_t, db_column_options{.primary_key_ = true}>, db_column<"parent_id", std::int64_t>, db_many_to_one<"parent", parent, db_join_column<"parent_id", "id">>);

struct repository_runtime final {
    decltype(test::new_test_io_context()) context_ = test::new_test_io_context();
    event_loop_attachment attachment_ = event_loop_attachment(context_, {.queue_capacity_ = 8});
};
db_config database_config() {
#ifdef RUVIA_ENABLE_POSTGRESQL
    return {.driver_ = db_driver::postgresql};
#else
    return {.driver_ = db_driver::mariadb};
#endif
}

RUVIA_DB_PROJECTION(item_summary, RUVIA_DB_COLUMN(id, std::int64_t), RUVIA_DB_COLUMN(label, std::string), RUVIA_DB_COLUMN(rank, std::int64_t));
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
        const auto* port_text = std::getenv(env);
        if (!port_text) {
            GTEST_SKIP() << "Set " << env << " to the local repository integration database port";
        }
        const std::string_view text(port_text);
        std::uint16_t port = 0;
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), port);
        ASSERT_EQ(error, std::errc{});
        ASSERT_TRUE(end == text.data() + text.size());
        ASSERT_NE(port, 0);
        config_.port_ = port_number(port);
    }

    template <typename callback_type>
    void exercise(callback_type&& callback) {
        repository_runtime runtime;
        db_client client(runtime.attachment_.loop(), config_);
        test::drive_backend_client(runtime.attachment_, client, [&](db_client& connected) -> task<void> {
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

constexpr db_driver live_drivers[]{
#ifdef RUVIA_ENABLE_POSTGRESQL
    db_driver::postgresql,
#endif
#ifdef RUVIA_ENABLE_MARIADB
    db_driver::mariadb,
#endif
};
INSTANTIATE_TEST_SUITE_P(database, repository_live_test, ::testing::ValuesIn(live_drivers),
    [](const auto& param_info) {
        return param_info.param == db_driver::postgresql ? "PostgreSQL" : "MariaDB";
    });

TEST(Ruvia, db_repository_projects_computed_dto_and_owns_expression_sources) {
    repository_runtime runtime;
    test::with_connected_db_client(runtime.attachment_, database_config(), [&](db_client& client) -> task<void> {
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
                EXPECT_TRUE(statement.sql().find(database_config().driver_ == db_driver::postgresql ? "\"row_number\"() OVER (ORDER BY" : "row_number() OVER (ORDER BY") != std::string_view::npos);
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
    repository_runtime runtime;
    test::with_connected_db_client(runtime.attachment_, database_config(), [&](db_client& client) -> task<void> {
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
    repository_runtime runtime;
    test::with_connected_db_client(runtime.attachment_, database_config(), [&](db_client& client) -> task<void> {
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
    repository_runtime runtime;
    db_client client(runtime.attachment_.loop(), peer.config());
    test::drive_backend_client(runtime.attachment_, client, [&](db_client& connected) -> task<void> {
        auto repository = connected.executor().repository<entity_type>();
        auto read = repository.query_builder("i");
        read.select({"name"});
        const auto one = co_await read.get_scalar<std::string>();
        const auto many = co_await read.get_scalars<string>();
        auto update = repository.update_builder();
        update.set(entity_type::column<"name">().set(second)).where(entity_type::column<"id">() == 1).returning({"name"});
        const auto returned_one = co_await update.get_scalar<string>();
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
RUVIA_DB_PROJECTION(array_projection, db_column<"values", std::vector<std::optional<string>>>);

TEST(Ruvia, db_repository_array_results_own_tokens_in_scalars_entities_and_projections) {
    const std::string long_text(256, 'x');
    const auto array_text = std::string("{\"") + long_text + "\",NULL,\"NULL\",\"comma,quote\\\"slash\\\\\",\"\"}";
    test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.column_ = std::string("values"), .rows_ = std::vector<std::string>({std::string(array_text)})}, {.column_ = std::string("values"), .rows_ = std::vector<std::string>({std::string(array_text), std::string("{}")})}, {.column_ = std::string("values"), .rows_ = std::vector<std::string>({std::string(array_text)}), .command_ = std::string("UPDATE 1")}, {.column_ = std::string("values"), .rows_ = std::vector<std::string>({std::string(array_text), std::string("{}")}), .command_ = std::string("DELETE 2")}, {.column_ = std::string("values"), .rows_ = std::vector<std::string>({std::string(array_text)})}, {.column_ = std::string("values"), .rows_ = std::vector<std::string>({std::string(array_text)})}, {.column_ = std::string("values"), .rows_ = std::vector<std::string>({std::string(array_text)})}}));
    repository_runtime runtime;
    db_client client(runtime.attachment_.loop(), peer.config());
    test::drive_backend_client(runtime.attachment_, client, [&](db_client& connected) -> task<void> {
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
    repository_runtime runtime;
    db_client client(runtime.attachment_.loop(), peer.config());
    test::drive_backend_client(runtime.attachment_, client, [&](db_client& connected) -> task<void> {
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
    repository_runtime runtime;
    db_client client(runtime.attachment_.loop(), peer.config());
    test::drive_backend_client(runtime.attachment_, client, [&](db_client& connected) -> task<void> {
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
    repository_runtime runtime;
    db_client client(runtime.attachment_.loop(), peer.config());
    test::drive_backend_client(runtime.attachment_, client, [&](db_client& connected) -> task<void> {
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
    repository_runtime runtime;
    db_client client(runtime.attachment_.loop(), peer.config());
    test::drive_backend_client(runtime.attachment_, client, [&](db_client& connected) -> task<void> {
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
    repository_runtime runtime;
    db_client client(runtime.attachment_.loop(), peer.config());
    test::drive_backend_client(runtime.attachment_, client, [](db_client& connected) -> task<void> {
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
    repository_runtime runtime;
    test::with_connected_db_client(runtime.attachment_, {.driver_ = db_driver::postgresql}, [&](db_client& client) -> task<void> {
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
    repository_runtime runtime;
    test::with_connected_db_client(runtime.attachment_, {.driver_ = db_driver::postgresql}, [&](db_client& client) -> task<void> {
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
    repository_runtime runtime;
    test::with_connected_db_client(runtime.attachment_, {.driver_ = db_driver::postgresql}, [&](db_client& client) -> task<void> {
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
    repository_runtime runtime;
    test::with_connected_db_client(runtime.attachment_, {.driver_ = db_driver::postgresql}, [&](db_client& client) -> task<void> {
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
    repository_runtime runtime;
    test::with_connected_db_client(runtime.attachment_, {.driver_ = db_driver::postgresql}, [&](db_client& client) -> task<void> {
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
    repository_runtime runtime;
    test::with_connected_db_client(runtime.attachment_, {.driver_ = db_driver::postgresql}, [&](db_client& client) -> task<void> {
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
    repository_runtime runtime;
    test::with_connected_db_client(runtime.attachment_, {.driver_ = db_driver::postgresql}, [&](db_client& client) -> task<void> {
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
    repository_runtime runtime;
    test::with_connected_db_client(runtime.attachment_, {.driver_ = db_driver::postgresql}, [&](db_client& client) -> task<void> {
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
    repository_runtime runtime;
    test::with_connected_db_client(runtime.attachment_, {.driver_ = db_driver::postgresql}, [&](db_client& client) -> task<void> {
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
    repository_runtime runtime;
    test::with_connected_db_client(runtime.attachment_, {.driver_ = db_driver::postgresql}, [&](db_client& client) -> task<void> {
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

TEST(Ruvia, db_repository_builder_binds_entity_predicates_to_join_alias) {
    repository_runtime runtime;
    const auto config = database_config();
    test::with_connected_db_client(runtime.attachment_, config, [&](db_client& client) -> task<void> {
        auto repository = client.executor().repository<entity_type>();
        auto builder = repository.query_builder("i");
        builder.where(entity_type::column<"id">() >= 7).and_where(entity_type::column<"name">() == std::string("temporary"));
        builder.order_by(entity_type::column<"id">().asc()).limit(3);
        const auto statement = builder.compile();
        if (config.driver_ == db_driver::postgresql) {
            EXPECT_EQ(statement.sql(), "SELECT \"i\".\"id\", \"i\".\"name\" FROM \"items\" AS \"i\" WHERE ((\"i\".\"id\" >= $1) AND (\"i\".\"name\" = $2)) ORDER BY \"i\".\"id\" ASC LIMIT $3");
        } else {
            EXPECT_TRUE(statement.sql().find("WHERE ((`i`.`id` >= ?) AND (`i`.`name` = ?))") != std::string_view::npos);
        }
        EXPECT_EQ(statement.params().size(), std::size_t{3});
        co_return;
    });
}

TEST(Ruvia, db_repository_rejects_unbounded_writes_and_missing_primary_key) {
    repository_runtime runtime;
    test::with_connected_db_client(runtime.attachment_, database_config(), [&](db_client& client) -> task<void> {
        auto repository = client.executor().repository<entity_type>();
        entity_type changes;
        changes.set<"name">("new");
        EXPECT_TRUE(testing::throws_on([&] {
            (void)repository.update({}, changes);
        }));
        EXPECT_TRUE(testing::throws_on([&] {
            (void)repository.delete_by({});
        }));
        EXPECT_TRUE(testing::throws_on([&] {
            (void)repository.remove(changes);
        }));
        EXPECT_TRUE(testing::throws_on([&] {
            (void)repository.update({}, {entity_type::column<"id">().increment(1)});
        }));
        std::array<entity_type, 2> batch;
        batch[0].set<"id">(1);
        batch[0].set<"name">("new");
        batch[1].set<"id">(2);
        const borrowed_text conflict_paths[]{"id"};
        EXPECT_TRUE(testing::throws_on([&] {
            (void)repository.upsert(batch, {.conflict_target_ = conflict_paths});
        }));
        co_return;
    });
}

TEST(Ruvia, db_repository_rejects_writes_that_only_target_computed_columns) {
    repository_runtime runtime;
    test::with_connected_db_client(runtime.attachment_, database_config(), [&](db_client& client) -> task<void> {
        auto repository = client.executor().repository<computed_entity_type>();
        computed_entity_type changes;
        changes.set<"name_length">(3);
        auto predicate = computed_entity_type::column<"id">() == 1;
        EXPECT_TRUE(testing::throws_on([&] {
            (void)repository.update(predicate, changes);
        }));
        const borrowed_text update_columns[]{"name_length"};
        EXPECT_TRUE(testing::throws_on([&] {
            (void)repository.upsert(changes, {.update_columns_ = update_columns});
        }));

        computed_entity_type input;
        input.set<"id">(1);
        input.set<"name">("Ada");
        input.set<"name_length">(999);
        {
            const auto operation = repository.insert(input);
        }
        co_return;
    });
}

RUVIA_DB_ENTITY(key_only_type, "keys", db_column<"id", std::int64_t, db_column_options{.primary_key_ = true}>);

TEST(Ruvia, db_repository_conditional_upsert_owns_options_and_releases_cold_storage) {
    const std::array drivers{
#ifdef RUVIA_ENABLE_POSTGRESQL
        db_driver::postgresql,
#endif
#ifdef RUVIA_ENABLE_MARIADB
        db_driver::mariadb,
#endif
    };
    for (const auto driver : drivers) {
        repository_runtime runtime;
        const db_config config{.driver_ = driver};
        test::with_connected_db_client(runtime.attachment_, config, [&](db_client& client) -> task<void> {
            auto repository = client.executor().repository<entity_type>();
            entity_type input;
            input.set<"id">(1);
            input.set<"name">(std::string(400, 'n'));
            const borrowed_text conflict_paths[]{"id"};
            for (int i = 0; i < 12; ++i) {
                if (config.driver_ == db_driver::postgresql) {
                    {
                        const auto operation = repository.upsert(input, {.conflict_target_ = conflict_paths, .index_predicate_ = entity_type::column<"name">().is_not_null(), .skip_update_if_no_values_changed_ = true});
                    }
                } else {
                    EXPECT_TRUE(testing::throws_on([&] {
                        (void)repository.upsert(input, {.skip_update_if_no_values_changed_ = true, .any_unique_key_ = true});
                    }));
                    EXPECT_TRUE(testing::throws_on([&] {
                        (void)repository.upsert(input, {.index_predicate_ = entity_type::column<"name">().is_not_null(), .any_unique_key_ = true});
                    }));
                }
            }
            auto keys = client.executor().repository<key_only_type>();
            key_only_type key;
            key.set<"id">(1);
            {
                db_conflict_options options;
                if (config.driver_ == db_driver::postgresql) {
                    options.conflict_target_ = conflict_paths;
                } else {
                    options.any_unique_key_ = true;
                }
                if (config.driver_ == db_driver::postgresql) {
                    const auto operation = keys.upsert(key, options);
                } else {
                    EXPECT_TRUE(testing::throws_on([&] {
                        (void)keys.upsert(key, options);
                    }));
                }
            }
            co_return;
        });
    }
}

TEST(Ruvia, db_repository_builder_orders_entity_fields_and_owns_predicates) {
    repository_runtime runtime;
    const auto config = database_config();
    test::with_connected_db_client(runtime.attachment_, config, [&](db_client& client) -> task<void> {
        auto repository = client.executor().repository<entity_type>();
        auto builder = repository.query_builder("i");
        builder.where(entity_type::column<"id">() >= 1).and_where(entity_type::column<"name">().is_not_null()).or_where(entity_type::column<"id">() == 2).order_by(entity_type::column<"name">().desc(db_nulls_order::last)).add_order_by(entity_type::column<"id">().asc(db_nulls_order::first)).offset(2).limit(3);
        builder.cache({.id_ = "builder-page", .duration_ = std::chrono::seconds(5)});
        const auto statement = builder.compile();
        const auto sql = statement.sql();
        if (config.driver_ == db_driver::postgresql) {
            EXPECT_TRUE(sql.find("ORDER BY \"i\".\"name\" DESC NULLS LAST, \"i\".\"id\" ASC NULLS FIRST") != std::string_view::npos);
        } else {
            EXPECT_TRUE(sql.find("ORDER BY") != std::string_view::npos);
            EXPECT_TRUE(sql.find("LIMIT ? OFFSET ?") != std::string_view::npos);
        }
        EXPECT_EQ(statement.params().size(), std::size_t{4});

        auto locked = repository.query_builder("i");
        if (config.driver_ == db_driver::postgresql) {
            const borrowed_text lock_tables[]{"i"};
            pg_query_builder(locked).lock({.mode_ = pg_row_lock::share, .nowait_ = true, .tables_ = lock_tables});
        } else {
            locked.lock({.mode_ = db_row_lock::share, .nowait_ = true});
        }
        const auto lock_statement = locked.compile();
        if (config.driver_ == db_driver::postgresql) {
            EXPECT_TRUE(lock_statement.sql().find("FOR SHARE OF \"i\" NOWAIT") != std::string_view::npos);
        } else {
            EXPECT_TRUE(lock_statement.sql().find("LOCK IN SHARE MODE") != std::string_view::npos);
        }
        auto relation = client.executor().repository<parent>().query_builder("p");
        relation.inner_join_and_select("children", "c");
        const auto relation_statement = relation.compile();
        EXPECT_TRUE(relation_statement.sql().find("INNER JOIN") != std::string_view::npos);
        {
            auto many = builder.get_many();
            auto one = builder.get_first();
            auto count = builder.get_count();
            auto exists = builder.get_exists();
            auto page = builder.get_many_and_count();
            entity_type patch;
            patch.set<"name">("cold");
            auto write = repository.update(entity_type::column<"id">() == 1, patch);
        }
        co_return;
    });
}

TEST(Ruvia, db_repository_write_inputs_cover_default_sparse_nullable_and_composite_keys) {
    repository_runtime runtime;
    test::with_connected_db_client(runtime.attachment_, database_config(), [&](db_client& client) -> task<void> {
        auto repository = client.executor().repository<entity_type>();

        // A single entity with no explicit values uses DEFAULT VALUES. Bulk
        // default-only input is rejected because there is no row width to encode.
        {
            entity_type defaults;
            auto operation = repository.insert(defaults);
        }
        std::array<entity_type, 2> sparse;
        sparse[0].set<"id">(1);
        sparse[1].set<"name">("only-name");
        auto sparse_insert = repository.insert(std::span<const entity_type>(sparse));
        EXPECT_TRUE(testing::throws_on([&] {
            std::array<entity_type, 2> defaults;
            (void)repository.insert(std::span<const entity_type>(defaults));
        }));

        auto nullable_repository = client.executor().repository<nullable_entity_type>();
        nullable_entity_type nullable;
        nullable.set<"id">(7);
        nullable.set_null<"name">();
        auto update = nullable_repository.update(nullable_entity_type::column<"id">() == 7, nullable);
        auto increment = nullable_repository.update(nullable_entity_type::column<"id">() == 7, {nullable_entity_type::column<"id">().increment(1.5)});
        auto decrement = nullable_repository.update(nullable_entity_type::column<"id">() == 7, {nullable_entity_type::column<"id">().decrement(1)});
        auto deleted = nullable_repository.delete_by(nullable_entity_type::column<"id">() == 7);
        (void)sparse_insert;
        (void)update;
        (void)increment;
        (void)decrement;
        (void)deleted;

        auto composite = client.executor().repository<composite_entity_type>();
        composite_entity_type key;
        key.set<"tenant_id">(10);
        key.set<"item_id">(20);
        auto removed = composite.remove(key);
        composite_entity_type partial;
        partial.set<"tenant_id">(10);
        EXPECT_TRUE(testing::throws_on([&] {
            (void)composite.remove(partial);
        }));
        co_return;
    });
}

TEST(Ruvia, db_repository_insert_batches_merge_columns_without_reinterpreting_rows) {
    repository_runtime runtime;
    test::with_connected_db_client(runtime.attachment_, database_config(), [&](db_client& client) -> task<void> {
        auto repository = client.executor().repository<entity_type>();
        std::array<entity_type, 2> entities;
        entities[0].set<"id">(17);
        entities[1].set<"name">("second");
        auto batch = repository.insert_builder(std::span<const entity_type>(entities));
        auto appended = repository.insert_builder(entities[0]);
        appended.values(entities[1]);
        auto reversed = repository.insert_builder(entities[1]);
        reversed.values(entities[0]);
        db_query expected_rows;
        expected_rows.insert_into("items", {"id", "name"}).values({db_expr::value(17), db_expr::default_value()}).values({db_expr::default_value(), db_expr::value("second")});
        db_query expected_reversed;
        expected_reversed.insert_into("items", {"name", "id"}).values({db_expr::value("second"), db_expr::default_value()}).values({db_expr::default_value(), db_expr::value(17)});
        for (const auto driver : {db_driver::postgresql, db_driver::mariadb}) {
            const auto expected = batch.query().compile(driver, db_parameter_mode::literal);
            const auto actual = appended.query().compile(driver, db_parameter_mode::literal);
            EXPECT_EQ(actual.sql(), expected.sql());
            const auto positioned = expected_rows.compile(driver, db_parameter_mode::literal);
            EXPECT_EQ(actual.sql(), positioned.sql());
            const auto reverse = reversed.query().compile(driver, db_parameter_mode::literal);
            const auto positioned_reverse = expected_reversed.compile(driver, db_parameter_mode::literal);
            EXPECT_EQ(reverse.sql(), positioned_reverse.sql());
            const auto bound = appended.query().compile(driver);
            EXPECT_EQ(bound.params().size(), std::size_t{2});
        }
        const borrowed_text keys[]{"id"};
        const auto driver = database_config().driver_;
        reversed.on_conflict(driver == db_driver::postgresql ? db_conflict_options{.conflict_target_ = keys} : db_conflict_options{.any_unique_key_ = true});
        const auto upsert = reversed.compile();
        EXPECT_TRUE(upsert.sql().find(driver == db_driver::postgresql ? "\"name\" = excluded.\"name\"" : "`name` = VALUES(`name`)") != std::string_view::npos);
        if (driver == db_driver::postgresql) {
            entity_type keyed;
            keyed.set<"id">(17);
            keyed.set<"name">("keyed");
            auto primary_key_target = repository.insert_builder(keyed);
            EXPECT_THROW(primary_key_target.on_conflict({}), std::invalid_argument);
            primary_key_target.on_conflict({.conflict_target_ = keys});
            const auto defaulted = primary_key_target.compile();
            EXPECT_TRUE(defaulted.sql().find("ON CONFLICT (\"id\") DO UPDATE SET \"name\" = excluded.\"name\"") != std::string_view::npos);
        }
        co_return;
    });
}

TEST(Ruvia, db_repository_numeric_arrays_preserve_floating_precision_and_range) {
    repository_runtime runtime;
    test::with_connected_db_client(runtime.attachment_, database_config(), [&](db_client& client) -> task<void> {
        auto repository = client.executor().repository<numeric_array_entity>();
        for (const auto input : {std::nextafter(1.0L, 2.0L), std::numeric_limits<long double>::max(), std::numeric_limits<long double>::lowest()}) {
            numeric_array_entity entity;
            entity.set<"samples">(std::vector<long double>({input}));
            auto builder = repository.insert_builder(entity);
            const auto statement = builder.query().compile(db_driver::postgresql, db_parameter_mode::literal);
            const auto sql = statement.sql();
            const auto opening = sql.find('{');
            const auto closing = sql.find('}', opening);
            EXPECT_NE(opening, std::string_view::npos);
            EXPECT_NE(closing, std::string_view::npos);
            if (opening == std::string_view::npos || closing == std::string_view::npos) {
                co_return;
            }
            long double decoded{};
            const auto end = sql.data() + closing;
            const auto parsed = std::from_chars(sql.data() + opening + 1, end, decoded);
            EXPECT_EQ(parsed.ec, std::errc{});
            EXPECT_EQ(parsed.ptr, end);
            EXPECT_EQ(decoded, input);
        }
        co_return;
    });
}

TEST(Ruvia, db_repository_nonfinite_array_elements_preserve_prior_insert_rows) {
    repository_runtime runtime;
    test::with_connected_db_client(runtime.attachment_, database_config(), [&](db_client& client) -> task<void> {
        auto repository = client.executor().repository<numeric_array_entity>();
        numeric_array_entity entity;
        entity.set<"samples">(std::vector<long double>({2.0L}));
        auto builder = repository.insert_builder(entity);
        const auto before = builder.query().compile(db_driver::postgresql, db_parameter_mode::literal);
        for (const auto invalid : {std::numeric_limits<long double>::infinity(), -std::numeric_limits<long double>::infinity(), std::numeric_limits<long double>::quiet_NaN()}) {
            entity.set<"samples">(std::vector<long double>({1.0L, invalid}));
            EXPECT_THROW(builder.values(entity), std::invalid_argument);
            const auto after = builder.query().compile(db_driver::postgresql, db_parameter_mode::literal);
            EXPECT_EQ(after.sql(), before.sql());
        }
        co_return;
    });
}

TEST(Ruvia, db_repository_insert_defaults_and_rejected_batches_preserve_existing_rows) {
    repository_runtime runtime;
    test::with_connected_db_client(runtime.attachment_, database_config(), [&](db_client& client) -> task<void> {
        auto repository = client.executor().repository<entity_type>();
        std::array<entity_type, 3> entities;
        entities[1].set<"name">("explicit");
        auto appended = repository.insert_builder(entities[0]);
        for (const auto driver : {db_driver::postgresql, db_driver::mariadb}) {
            const auto before = appended.query().compile(driver, db_parameter_mode::literal);
            EXPECT_EQ(before.sql(), driver == db_driver::postgresql ? "INSERT INTO \"items\" DEFAULT VALUES" : "INSERT INTO `items` () VALUES ()");
            EXPECT_TRUE(testing::throws_on([&] {
                appended.values(std::span<const entity_type>{});
            }));
            EXPECT_TRUE(testing::throws_on([&] {
                appended.values(entities[2]);
            }));
            const auto after = appended.query().compile(driver, db_parameter_mode::literal);
            EXPECT_EQ(after.sql(), before.sql());
        }
        appended.values(entities[1]).values(entities[2]);
        auto batch = repository.insert_builder(std::span<const entity_type>(entities));
        db_query expected_rows;
        expected_rows.insert_into("items", {"name"}).values({db_expr::default_value()}).values({db_expr::value("explicit")}).values({db_expr::default_value()});
        for (const auto driver : {db_driver::postgresql, db_driver::mariadb}) {
            const auto expected = batch.query().compile(driver, db_parameter_mode::literal);
            const auto before = appended.query().compile(driver, db_parameter_mode::literal);
            EXPECT_EQ(before.sql(), expected.sql());
            const auto positioned = expected_rows.compile(driver, db_parameter_mode::literal);
            EXPECT_EQ(before.sql(), positioned.sql());
            EXPECT_TRUE(testing::throws_on([&] {
                appended.values(std::span<const entity_type>{});
            }));
            const auto after = appended.query().compile(driver, db_parameter_mode::literal);
            EXPECT_EQ(after.sql(), before.sql());
            const auto parameterized = appended.query().compile(driver);
            EXPECT_EQ(parameterized.params().size(), std::size_t{1});
        }
        co_return;
    });
}

TEST(Ruvia, db_repository_insert_sources_cannot_replace_or_append_value_rows) {
    repository_runtime runtime;
    test::with_connected_db_client(runtime.attachment_, database_config(), [&](db_client& client) -> task<void> {
        auto repository = client.executor().repository<entity_type>();
        entity_type entity;
        entity.set<"name">("retained");
        auto source = repository.query_builder();
        source.select({"id"});
        db_query raw_source;
        raw_source.select(db_expr::value(8));
        auto values = repository.insert_builder(entity);
        auto defaults = repository.insert_builder(entity_type{});
        auto selected = repository.insert_builder();
        selected.insert_from({"id"}, source);
        for (const auto driver : {db_driver::postgresql, db_driver::mariadb}) {
            const auto before = values.query().compile(driver, db_parameter_mode::literal);
            const auto default_before = defaults.query().compile(driver, db_parameter_mode::literal);
            const auto selected_before = selected.query().compile(driver, db_parameter_mode::literal);
            EXPECT_TRUE(testing::throws_on([&] {
                values.insert_from({"id"}, source);
            }));
            EXPECT_TRUE(testing::throws_on([&] {
                values.insert_from({"name"}, raw_source);
            }));
            EXPECT_TRUE(testing::throws_on([&] {
                defaults.insert_from({"id"}, raw_source);
            }));
            EXPECT_TRUE(testing::throws_on([&] {
                selected.values(entity);
            }));
            EXPECT_TRUE(testing::throws_on([&] {
                selected.values(entity_type{});
            }));
            const auto after = values.query().compile(driver, db_parameter_mode::literal);
            const auto default_after = defaults.query().compile(driver, db_parameter_mode::literal);
            const auto selected_after = selected.query().compile(driver, db_parameter_mode::literal);
            EXPECT_EQ(after.sql(), before.sql());
            EXPECT_EQ(default_after.sql(), default_before.sql());
            EXPECT_EQ(selected_after.sql(), selected_before.sql());
        }
        const borrowed_text keys[]{"id"};
        const auto driver = database_config().driver_;
        values.on_conflict(driver == db_driver::postgresql ? db_conflict_options{.conflict_target_ = keys} : db_conflict_options{.any_unique_key_ = true});
        const auto upsert = values.compile();
        EXPECT_TRUE(upsert.sql().find(driver == db_driver::postgresql ? "\"name\" = excluded.\"name\"" : "`name` = VALUES(`name`)") != std::string_view::npos);
        co_return;
    });
}

TEST(Ruvia, db_repository_batch_set_rejects_invalid_suffix_without_publishing_prefix) {
    repository_runtime runtime;
    test::with_connected_db_client(runtime.attachment_, database_config(), [&](db_client& client) -> task<void> {
        auto repository = client.executor().repository<computed_entity_type>();
        auto update = repository.update_builder("i");
        update.set(computed_entity_type::column<"name">().set("original")).where(computed_entity_type::column<"id">() == 7);
        const std::array invalid{
            db_assignment{"unknown", db_expr::value(9)},
            db_assignment{"name_length", db_expr::value(9)},
            db_assignment{"name", db_expr{}},
        };
        for (const auto& rejected : invalid) {
            for (const auto driver : {db_driver::postgresql, db_driver::mariadb}) {
                const auto before = update.query().compile(driver, db_parameter_mode::literal);
                const auto bound_before = update.query().compile(driver);
                const db_assignment assignments[]{
                    {"name", db_expr::value("not committed")},
                    {"id", db_expr::value(99)},
                    rejected,
                };
                EXPECT_TRUE(testing::throws_on([&] {
                    update.set(std::span<const db_assignment>(assignments));
                }));
                const auto after = update.query().compile(driver, db_parameter_mode::literal);
                const auto bound_after = update.query().compile(driver);
                EXPECT_EQ(after.sql(), before.sql());
                EXPECT_EQ(bound_after.sql(), bound_before.sql());
                EXPECT_EQ(bound_after.params().size(), bound_before.params().size());
            }
        }
        update.set({{"name", db_expr::value("committed")}, {"id", db_expr::value(8)}});
        computed_entity_type changes;
        changes.set<"name">("entity");
        changes.set<"id">(10);
        update.set(changes);
        for (const auto driver : {db_driver::postgresql, db_driver::mariadb}) {
            const auto statement = update.query().compile(driver, db_parameter_mode::literal);
            const auto expected_value = db_query::render_expression(db_expr::value("entity"), driver);
            const auto expected_assignment = std::string(driver == db_driver::postgresql ? "\"name\" = " : "`name` = ") + std::string(expected_value);
            EXPECT_TRUE(statement.sql().find(expected_assignment) != std::string_view::npos);
            EXPECT_TRUE(statement.sql().find(driver == db_driver::postgresql ? "\"id\" = 10" : "`id` = 10") != std::string_view::npos);
        }
        co_return;
    });
}

TEST(Ruvia, db_repository_upsert_option_families_validate_paths_and_driver_rules) {
    const std::array drivers{
#ifdef RUVIA_ENABLE_POSTGRESQL
        db_driver::postgresql,
#endif
#ifdef RUVIA_ENABLE_MARIADB
        db_driver::mariadb,
#endif
    };
    for (const auto driver : drivers) {
        repository_runtime runtime;
        test::with_connected_db_client(runtime.attachment_, db_config{.driver_ = driver}, [&](db_client& client) -> task<void> {
            auto repository = client.executor().repository<entity_type>();
            entity_type input;
            input.set<"id">(1);
            input.set<"name">("Ada");

            const std::array<borrowed_text, 1> conflict_paths{"id"};
            const std::array<borrowed_text, 1> update_columns{"name"};
            db_conflict_options options;
            if (driver == db_driver::postgresql) {
                options.conflict_target_ = conflict_paths;
                options.update_columns_ = update_columns;
                options.skip_update_if_no_values_changed_ = true;
                options.index_predicate_ = entity_type::column<"name">().is_not_null();
                auto conditional = repository.upsert(input, options);
                (void)conditional;

                options = {};
                options.conflict_target_ = conflict_paths;
                options.do_nothing_ = true;
                auto nothing = repository.upsert(input, options);
                (void)nothing;
            } else {
                options.any_unique_key_ = true;
                auto any_key = repository.upsert(input, options);
                (void)any_key;
                auto explicit_target = repository.upsert(input, db_conflict_options{.conflict_target_ = conflict_paths});
                (void)explicit_target;
                EXPECT_TRUE(testing::throws_on([&] {
                    (void)repository.upsert(input, db_conflict_options{});
                }));
                EXPECT_TRUE(testing::throws_on([&] {
                    (void)repository.upsert(input, db_conflict_options{.constraint_ = "items_pkey"});
                }));
                EXPECT_TRUE(testing::throws_on([&] {
                    (void)repository.upsert(input, db_conflict_options{.do_nothing_ = true, .any_unique_key_ = true});
                }));
                EXPECT_TRUE(testing::throws_on([&] {
                    (void)repository.upsert(input, db_conflict_options{.skip_update_if_no_values_changed_ = true, .any_unique_key_ = true});
                }));
            }
            EXPECT_TRUE(testing::throws_on([&] {
                const borrowed_text missing_columns[]{"missing"};
                (void)repository.upsert(input, db_conflict_options{.conflict_target_ = missing_columns});
            }));
            EXPECT_TRUE(testing::throws_on([&] {
                const borrowed_text missing_columns[]{"missing"};
                (void)repository.upsert(input, db_conflict_options{.update_columns_ = missing_columns});
            }));
            co_return;
        });
    }
}

TEST(Ruvia, db_repository_save_compiles_returning_on_every_driver_but_update_returning_only_on_postgresql) {
    const std::array drivers{
#ifdef RUVIA_ENABLE_POSTGRESQL
        db_driver::postgresql,
#endif
#ifdef RUVIA_ENABLE_MARIADB
        db_driver::mariadb,
#endif
    };
    for (const auto driver : drivers) {
        repository_runtime runtime;
        test::with_connected_db_client(runtime.attachment_, db_config{.driver_ = driver}, [&](db_client& client) -> task<void> {
            auto repository = client.executor().repository<entity_type>();
            entity_type input;
            input.set<"id">(1);
            input.set<"name">("Ada");
            // insert_builder().on_conflict().returning() compiles on every
            // driver; MariaDB accepts RETURNING on INSERT.
            const std::array<borrowed_text, 1> conflict_keys{"id"};
            const db_conflict_options upsert_options = driver == db_driver::postgresql
                ? db_conflict_options{.conflict_target_ = conflict_keys}
                : db_conflict_options{.any_unique_key_ = true};
            auto saved = repository.insert_builder(input).on_conflict(upsert_options).returning().get_first();
            (void)saved;
            std::array<entity_type, 2> batch;
            batch[0].set<"id">(1);
            batch[0].set<"name">("Ada");
            batch[1].set<"id">(2);
            batch[1].set<"name">("Bob");
            auto saved_many = repository.insert_builder(batch).on_conflict(upsert_options).returning().get_many();
            (void)saved_many;

            auto updated = repository.update_builder();
            updated.where(entity_type::column<"id">() == 1).set({entity_type::column<"name">().set("next")}).returning({{"id"}});
            if (driver == db_driver::postgresql) {
                auto one = updated.get_first();
                (void)one;
            } else {
                EXPECT_TRUE(testing::throws_on([&] {
                    (void)updated.get_first();
                }));
            }
            co_return;
        });
    }
}

#ifdef RUVIA_ENABLE_POSTGRESQL
RUVIA_DB_ENTITY(role_entity, "roles", db_column<"id", std::int64_t, db_column_options{.primary_key_ = true}>, db_column<"name", std::string>);
RUVIA_DB_ENTITY(user_role_entity, "user_roles", db_column<"user_id", std::int64_t, db_column_options{.primary_key_ = true}>, db_column<"role_id", std::int64_t, db_column_options{.primary_key_ = true}>);
RUVIA_DB_ENTITY(trigger_populated_entity, "devices", db_column<"id", std::int64_t, db_column_options{.primary_key_ = true}>, db_column<"name", std::string, db_column_options{.nullable_ = true}>, db_column<"revision", std::int64_t>, db_column<"protocol_address", std::string, db_column_options{.read_only_ = true}>, db_column<"updated_at", std::string>);

TEST(Ruvia, db_repository_builders_support_typed_joins_assignments_upserts_delete_using_and_read_only_columns) {
    repository_runtime runtime;
    test::with_connected_db_client(runtime.attachment_, {.driver_ = db_driver::postgresql}, [&](db_client& client) -> task<void> {
        auto roles = client.executor().repository<role_entity>();
        auto query = roles.query_builder("r");
        query.join<user_role_entity>(db_join_type::inner, "ur", user_role_entity::column<"role_id">() == role_entity::column<"id">()).where(user_role_entity::column<"user_id">("ur") == 42).order_by(role_entity::column<"id">()).add_order_by(user_role_entity::column<"role_id">("ur"), order_direction::desc);
        pg_query_builder(query).distinct_on({role_entity::column<"id">()});
        const auto role_sql = query.compile();
        EXPECT_EQ(role_sql.sql(),
            "SELECT DISTINCT ON (\"r\".\"id\") \"r\".\"id\", \"r\".\"name\" FROM \"roles\" AS \"r\" "
            "INNER JOIN \"user_roles\" AS \"ur\" ON (\"ur\".\"role_id\" = \"r\".\"id\") "
            "WHERE (\"ur\".\"user_id\" = $1) ORDER BY \"r\".\"id\" ASC, \"ur\".\"role_id\" DESC");

        auto clean_grouped = roles.query_builder("r");
        clean_grouped.select({{"id"}, role_entity::column<"name">().coalesce("fallback", "label")}).group_by({role_entity::column<"id">()}).add_group_by({role_entity::column<"name">()}).having(role_entity::column<"id">() > 0).and_having(query.exists());
        const auto grouped_sql = clean_grouped.compile();
        EXPECT_TRUE(grouped_sql.sql().find("GROUP BY \"r\".\"id\", \"r\".\"name\" HAVING ((\"r\".\"id\" > $2) AND EXISTS (SELECT") != std::string_view::npos);

        auto devices = client.executor().repository<trigger_populated_entity>();
        trigger_populated_entity dev;
        dev.set<"id">(1);
        dev.set<"name">("sensor-1");
        dev.set<"revision">(1);
        dev.set<"protocol_address">("ignored-by-orm-writes");
        dev.set<"updated_at">("2026-01-01T00:00:00Z");

        auto insert_dev = devices.insert_builder(dev);
        const borrowed_text conflict_paths[]{"id"};
        insert_dev.on_conflict({.conflict_target_ = conflict_paths, .skip_update_if_no_values_changed_ = true}).returning();
        const auto insert_dev_sql = insert_dev.compile();
        EXPECT_TRUE(insert_dev_sql.sql().find("protocol_address\") VALUES") == std::string_view::npos);
        EXPECT_TRUE(insert_dev_sql.sql().find("DO UPDATE SET \"name\" = excluded.\"name\"") != std::string_view::npos);
        EXPECT_TRUE(insert_dev_sql.sql().find("RETURNING \"devices\".\"id\", \"devices\".\"name\", \"devices\".\"revision\", \"devices\".\"protocol_address\", \"devices\".\"updated_at\"") != std::string_view::npos);
        auto one_inserted = insert_dev.get_first();
        (void)one_inserted;

        db_query incoming;
        incoming.values({db_expr::value(10), db_expr::value("edge-a"), db_expr::value(1), db_expr::value("now")});
        auto from_cte = devices.query_builder("inc");
        from_cte.from_cte("incoming")
            .select({
                {"id", db_expr::table_column("inc", "id")},
                {"name", db_expr::table_column("inc", "name")},
                {"revision", db_expr::table_column("inc", "revision")},
                {"updated_at", db_expr::table_column("inc", "updated_at")},
            });
        auto pipeline = devices.insert_builder();
        const borrowed_text cte_columns[]{"id", "name", "revision", "updated_at"};
        const db_assignment update_expressions[]{trigger_populated_entity::column<"revision">().increment(1)};
        pipeline.with("incoming", incoming, {.columns_ = cte_columns})
            .insert_from({"id", "name", "revision", "updated_at"}, from_cte)
            .on_conflict({
                .conflict_target_ = conflict_paths,
                .update_set_ = update_expressions,
                .update_where_ = trigger_populated_entity::column<"revision">() < 100,
                .skip_update_if_no_values_changed_ = true,
            })
            .returning({{"id"}});
        const auto pipeline_sql = pipeline.compile();
        EXPECT_TRUE(pipeline_sql.sql().find("WITH \"incoming\" (\"id\", \"name\", \"revision\", \"updated_at\") AS (VALUES ($1, $2, $3, $4))") == 0);
        EXPECT_TRUE(pipeline_sql.sql().find("ON CONFLICT (\"id\") DO UPDATE SET") != std::string_view::npos);
        EXPECT_TRUE(pipeline_sql.sql().find("\"revision\" = (\"devices\".\"revision\" + $5)") != std::string_view::npos);

        auto update_builder = devices.update_builder("d");
        pg_write_query_builder(update_builder).update_from<role_entity>("r");
        update_builder.set(trigger_populated_entity::column<"name">().set("renamed")).set(trigger_populated_entity::column<"name">().set_null()).set(trigger_populated_entity::column<"revision">().increment(2)).set(trigger_populated_entity::column<"updated_at">().set_now()).join<user_role_entity>(db_join_type::inner, "ur", user_role_entity::column<"role_id">("ur") == role_entity::column<"id">("r")).where(trigger_populated_entity::column<"id">() == user_role_entity::column<"user_id">("ur")).returning({{"id"}});
        const auto update_sql = update_builder.compile();
        EXPECT_EQ(update_sql.sql(),
            "UPDATE \"devices\" AS \"d\" SET \"name\" = NULL, \"revision\" = (\"d\".\"revision\" + $1), \"updated_at\" = \"now\"() "
            "FROM \"roles\" AS \"r\" INNER JOIN \"user_roles\" AS \"ur\" ON (\"ur\".\"role_id\" = \"r\".\"id\") "
            "WHERE (\"d\".\"id\" = \"ur\".\"user_id\") RETURNING \"d\".\"id\" AS \"id\"");

        auto delete_builder = devices.delete_builder("d");
        pg_write_query_builder(delete_builder).delete_using<role_entity>("r");
        delete_builder.join_cte(db_join_type::inner, "expired", "e", role_entity::column<"id">("r") == role_entity::column<"id">("e")).where(trigger_populated_entity::column<"id">() == role_entity::column<"id">("r")).returning({{"id"}});
        const auto delete_sql = delete_builder.compile();
        EXPECT_EQ(delete_sql.sql(),
            "DELETE FROM \"devices\" AS \"d\" USING \"roles\" AS \"r\" INNER JOIN \"expired\" AS \"e\" ON (\"r\".\"id\" = \"e\".\"id\") "
            "WHERE (\"d\".\"id\" = \"r\".\"id\") RETURNING \"d\".\"id\" AS \"id\"");

        auto ret_one_builder = devices.update_builder();
        ret_one_builder.where(trigger_populated_entity::column<"id">() == 1)
            .set({
                trigger_populated_entity::column<"name">().set("next"),
                trigger_populated_entity::column<"revision">().increment(1),
                trigger_populated_entity::column<"updated_at">().set_now(),
            })
            .returning({{"id"}, trigger_populated_entity::column<"name">().coalesce("", "label"), {"rank", trigger_populated_entity::column<"revision">()}});
        auto ret_one = ret_one_builder.get_first<item_summary>();
        (void)ret_one;
        co_return;
    });
}

RUVIA_DB_ENTITY(soft_entity, "articles", db_column<"id", std::int64_t, db_column_options{.primary_key_ = true}>, db_column<"title", std::string>, db_column<"views", std::int64_t>, db_column<"revision", std::int64_t, db_column_options{.version_ = true}>, db_column<"updated_at", std::string, db_column_options{.update_date_ = true}>, db_column<"deleted_at", std::string, db_column_options{.delete_date_ = true}>);

TEST(Ruvia, db_repository_typeorm_style_api_covers_soft_delete_save_aggregates_joins_and_raw_queries) {
    repository_runtime runtime;
    test::with_connected_db_client(runtime.attachment_, {.driver_ = db_driver::postgresql}, [&](db_client& client) -> task<void> {
        auto repo = client.executor().repository<soft_entity>();

        auto active_qb = repo.query_builder("a");
        active_qb.select({"id", "title"}).add_select({"views"}).add_select(db_expr::count(), "total_count").where(soft_entity::column<"views">() >= 10).and_where(pg_column(soft_entity::column<"title">()).ilike("%ruvia%") || (soft_entity::column<"id">() == 1)).group_by({soft_entity::column<"id">(), soft_entity::column<"title">(), soft_entity::column<"views">()}).having(soft_entity::column<"views">() > 0).or_having(soft_entity::column<"id">() == 1).limit(20).offset(5);
        const auto active_sql = active_qb.compile();
        EXPECT_TRUE(active_sql.sql().find("SELECT \"a\".\"id\" AS \"id\", \"a\".\"title\" AS \"title\", \"a\".\"views\" AS \"views\", \"count\"(*) AS \"total_count\" FROM \"articles\" AS \"a\"") == 0);
        EXPECT_TRUE(active_sql.sql().find("(\"a\".\"deleted_at\" IS NULL)") != std::string_view::npos);
        EXPECT_TRUE(active_sql.sql().find("HAVING ((\"a\".\"views\" > $4) OR (\"a\".\"id\" = $5))") != std::string_view::npos);
        EXPECT_TRUE(active_sql.sql().find("LIMIT $6 OFFSET $7") != std::string_view::npos);
        const auto borrowed = active_qb.query().compile(db_driver::postgresql);
        EXPECT_TRUE(borrowed.sql().find("deleted_at") == std::string_view::npos);

        active_qb.with_deleted();
        const auto with_deleted_sql = active_qb.compile();
        EXPECT_TRUE(with_deleted_sql.sql().find("deleted_at") == std::string_view::npos);
        EXPECT_EQ(with_deleted_sql.sql(), borrowed.sql());

        auto parents = client.executor().repository<parent>();
        auto rel_join = parents.query_builder("p");
        rel_join.left_join("children", "c", child::column<"id">("c") > 0).add_select(db_expr::count(child::column<"id">("c")), "child_count").group_by({parent::column<"id">()});
        const auto rel_join_sql = rel_join.compile();
        EXPECT_EQ(rel_join_sql.sql(),
            "SELECT \"p\".\"id\", \"count\"(\"c\".\"id\") AS \"child_count\" FROM \"parents\" AS \"p\" "
            "LEFT JOIN \"children\" AS \"c\" ON ((\"p\".\"id\" = \"c\".\"parent_id\") AND (\"c\".\"id\" > $1)) "
            "GROUP BY \"p\".\"id\"");

        // A soft-deleting builder nested as a source keeps its filter unless with_deleted() opts out.
        auto live_articles = repo.query_builder("s");
        live_articles.select({"id"}).where(soft_entity::column<"views">() > 0);
        auto parents_with_live = parents.query_builder("p");
        parents_with_live.where(live_articles.exists());
        const auto parents_with_live_sql = parents_with_live.compile();
        EXPECT_TRUE(parents_with_live_sql.sql().find("EXISTS") != std::string_view::npos);
        EXPECT_TRUE(parents_with_live_sql.sql().find("(\"s\".\"deleted_at\" IS NULL)") != std::string_view::npos);
        live_articles.with_deleted();
        auto parents_with_any = parents.query_builder("p");
        parents_with_any.where(live_articles.exists());
        const auto parents_with_any_sql = parents_with_any.compile();
        EXPECT_TRUE(parents_with_any_sql.sql().find("deleted_at") == std::string_view::npos);

        db_values_builder incoming({"id", "title", "views"});
        incoming.row({db_expr::value(1), db_expr::value("Hello"), db_expr::value(10)});
        auto values_select = repo.query_builder("v");
        values_select.with_deleted();
        pg_query_builder(values_select).with("incoming", incoming, pg_materialization::materialized);
        values_select.from_cte("incoming").select({"id", "title", "views"});
        const auto values_sql = values_select.compile();
        EXPECT_TRUE(values_sql.sql().find("WITH \"incoming\" (\"id\", \"title\", \"views\") AS MATERIALIZED (VALUES ($1, $2, $3))") == 0);

        soft_entity item;
        item.set<"id">(1);
        item.set<"title">("Ruvia ORM");
        item.set<"views">(100);
        auto ins_ignore = repo.insert_builder();
        ins_ignore.values(item).on_conflict({.do_nothing_ = true}).returning({"id"});
        const auto ins_ignore_sql = ins_ignore.compile();
        EXPECT_EQ(ins_ignore_sql.sql(), "INSERT INTO \"articles\" (\"id\", \"title\", \"views\") VALUES ($1, $2, $3) ON CONFLICT DO NOTHING RETURNING \"articles\".\"id\" AS \"id\"");

        auto ins_update = repo.insert_builder();
        const borrowed_text conflict_paths[]{"id"};
        const borrowed_text update_columns[]{"title", "views"};
        ins_update.values(item).on_conflict({.conflict_target_ = conflict_paths, .update_columns_ = update_columns}).returning({"id"});
        const auto ins_update_sql = ins_update.compile();
        // The conflict update stamps the lifecycle columns the caller left unnamed.
        EXPECT_EQ(ins_update_sql.sql(),
            "INSERT INTO \"articles\" (\"id\", \"title\", \"views\") VALUES ($1, $2, $3) ON CONFLICT (\"id\") DO UPDATE SET \"title\" = excluded.\"title\", \"views\" = excluded.\"views\", "
            "\"updated_at\" = \"now\"(), \"revision\" = (\"articles\".\"revision\" + $4) RETURNING \"articles\".\"id\" AS \"id\"");
        {
            auto op1 = repo.find({.where_ = soft_entity::column<"id">() == 1});
            auto op2 = repo.find_first({.where_ = soft_entity::column<"id">() == 1});
            auto op3 = repo.find_and_count({.where_ = soft_entity::column<"id">() == 1});
            auto op4 = repo.count({.where_ = soft_entity::column<"id">() == 1});
            auto op5 = repo.exists({.where_ = soft_entity::column<"id">() == 1});
            auto op6 = repo.upsert(item, "id");
            auto op7 = repo.soft_delete(soft_entity::column<"id">() == 1);
            auto op8 = repo.restore(soft_entity::column<"id">() == 1);
            auto op13 = repo.truncate();
            auto op15 = active_qb.get_raw_many();
            auto op16 = rel_join.get_raw_and_entities();
            auto op17 = active_qb.get_scalar<std::int64_t>();
            auto op18 = active_qb.get_scalars<std::int64_t>();
            auto op19 = ins_update.get_scalar<std::int64_t>();
            auto op20 = active_qb.stream();
            (void)op1;
            (void)op2;
            (void)op3;
            (void)op4;
            (void)op5;
            (void)op6;
            (void)op7;
            (void)op8;
            (void)op13;
            (void)op15;
            (void)op16;
            (void)op17;
            (void)op18;
            (void)op19;
            (void)op20;
        }
        co_return;
    });
}
#endif
// Column names, assignments and orderings are typed field references: text
// spellings and unwritable or non-numeric targets no longer compile.
template <typename builder_type>
concept orders_by_text = requires(builder_type& builder) { builder.order_by("id"); };
template <typename builder_type>
concept adds_order_by_text = requires(builder_type& builder) { builder.add_order_by("id"); };
template <typename builder_type>
concept sets_by_text = requires(builder_type& builder) { builder.set("name", "x"); };
template <typename repository_type>
concept increments_by_text = requires(const repository_type& repository) { repository.increment(db_predicate{}, "id", 1); };
template <typename field_type>
concept assignable_field = requires(const field_type& field) { field.set(std::string("x")); };
template <typename field_type>
concept incrementable_field = requires(const field_type& field) { field.increment(1); };
using typed_repository_type = decltype(std::declval<const db_executor&>().repository<entity_type>());
static_assert(!orders_by_text<decltype(std::declval<typed_repository_type&>().query_builder())>);
static_assert(!adds_order_by_text<decltype(std::declval<typed_repository_type&>().query_builder())>);
static_assert(!sets_by_text<decltype(std::declval<typed_repository_type&>().update_builder())>);
static_assert(!increments_by_text<typed_repository_type>);
#ifdef RUVIA_ENABLE_POSTGRESQL
static_assert(!assignable_field<decltype(trigger_populated_entity::column<"protocol_address">())>);
#endif
static_assert(!incrementable_field<decltype(computed_entity_type::column<"name_length">())>);
static_assert(!incrementable_field<decltype(entity_type::column<"name">())>);
static_assert(incrementable_field<decltype(entity_type::column<"id">())>);

template <typename executor_type>
concept accepts_direct_query = requires(executor_type&& executor, const db_query& query) {
    { std::forward<executor_type>(executor).query(query) } -> std::same_as<task<db_rows>>;
    { std::forward<executor_type>(executor).execute(query) } -> std::same_as<task<db_exec_result>>;
    { std::forward<executor_type>(executor).query_and_count(query, query) } -> std::same_as<task<std::pair<db_rows, std::uint64_t>>>;
};
static_assert(accepts_direct_query<const db_executor&>);
static_assert(accepts_direct_query<db_executor>);
static_assert(accepts_direct_query<db_transaction&>);
static_assert(!accepts_direct_query<const db_transaction&>);
static_assert(!accepts_direct_query<db_transaction>);
static_assert(accepts_direct_query<db_transaction_operations>);

}  // namespace db_repository_test

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_postgresql_declares_float8_for_doubles_and_leaves_other_parameters_untyped) {
    using namespace ruvia;
    test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("raw")})}, {.rows_ = std::vector<std::string>({std::string("compiled")})}}));
    decltype(auto) context = test::new_test_io_context();
    auto attachment = event_loop_attachment(context, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        auto executor = connected.executor();
        // An integral double must still reach the server as float8.
        const std::array<db_value, 4> params{db_value{5}, db_value{5.0}, db_value{true}, db_value{"text"}};
        (void)co_await executor.query("SELECT $1, $2, $3, $4", std::span<const db_value>(params));
        // Untyped, json_build_object's variadic "any" arguments cannot be resolved.
        auto operation = [&] {
            db_query query;
            query.select(db_expr::call("json_build_object", {db_expr::value("k"), db_expr::value(5)})).from("records");
            return executor.query(query);
        }();
        // The query and its expression graph are gone before the task starts.
        (void)co_await std::move(operation);
    });
    const auto statements = peer.postgres_parses();
    EXPECT_EQ(statements.size(), std::size_t{2});
    if (statements.size() == 2) {
        // Binary-encoded parameters declare their PostgreSQL OIDs; strings stay
        // untyped so SQL casts or context decide.
        EXPECT_TRUE(statements[0].sql_ == "SELECT $1, $2, $3, $4");
        EXPECT_TRUE((statements[0].parameter_types_ == std::vector<std::uint32_t>({20, 701, 16, 0})));
        EXPECT_TRUE(statements[1].sql_ == "SELECT \"json_build_object\"($1::text, $2::int8) FROM \"records\"");
        EXPECT_TRUE((statements[1].parameter_types_ == std::vector<std::uint32_t>({0, 20})));
        EXPECT_TRUE((statements[0].parameter_values_ == std::vector<std::optional<std::string>>({pg_be_i64(5), pg_be_f64(5.0), std::string("\x01", 1), std::string("text")})));
        EXPECT_TRUE((statements[1].parameter_values_ == std::vector<std::optional<std::string>>({std::string("k"), pg_be_i64(5)})));
    }
}

TEST(Ruvia, db_postgresql_owns_lazy_query_inputs_and_preserves_text_parameter_values) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("first")})}, {.rows_ = std::vector<std::string>({std::string("second")})}}));
    decltype(auto) io = test::new_test_io_context();
    auto attachment = event_loop_attachment(io);
    db_client client(attachment.loop(), peer.config());
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        auto executor = connected.executor();
        auto operation = [&] {
            const std::array<char, 4> unterminated{'a', 'b', 'c', '!'};
            const std::string long_value(4096, 'x');
            const std::array params{db_value{std::string_view(unterminated.data(), 3)}, db_value{long_value}, db_value{std::string_view{}}, db_value{nullptr}, db_value{false}, db_value{-7}, db_value{std::uint64_t{18446744073709551615ULL}}, db_value{1.5}};
            return executor.query("SELECT $1, $2, $3, $4, $5, $6, $7, $8", params);
        }();
        (void)co_await std::move(operation);
        // A compiled value is checked by the driver before it reaches the wire.
        const std::string invalid_text("a\0b", 3);
        const std::array invalid_params{db_value{std::string_view(invalid_text)}};
        bool rejected = false;
        try {
            (void)co_await executor.query("SELECT $1", invalid_params);
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        EXPECT_TRUE(rejected);
        // Validation failure keeps the connection reusable, and this query
        // must not borrow the previous operation's parameter storage.
        const std::array params{db_value{"next"}, db_value{9}};
        (void)co_await executor.query("SELECT $1, $2", params);
    });
    const auto statements = peer.postgres_parses();
    EXPECT_EQ(statements.size(), std::size_t{2});
    if (statements.size() == 2) {
        EXPECT_TRUE((statements[0].parameter_values_ == std::vector<std::optional<std::string>>({std::string("abc"), std::string(4096, 'x'), std::string(""), std::nullopt, std::string("\x00", 1), pg_be_i64(-7), std::string("18446744073709551615"), pg_be_f64(1.5)})));
        EXPECT_TRUE((statements[1].parameter_values_ == std::vector<std::optional<std::string>>({std::string("next"), pg_be_i64(9)})));
    }
}

namespace db_repository_array_test {

RUVIA_DB_ENTITY(array_entity, "array_records", ruvia::db_column<"values", std::vector<int>>);

struct array_case final {
    std::string_view text_;
    std::vector<int> values_{};
};

TEST(Ruvia, db_repository_decodes_postgresql_array_bounds_in_element_order) {
    using namespace ruvia;
    const std::array valid{
        array_case{"{7,8,9}", std::vector<int>({7, 8, 9})},
        array_case{"[0:2]={7,8,9}", std::vector<int>({7, 8, 9})},
        array_case{"[0:0]={7}", std::vector<int>({7})},
        array_case{"[-3:-1]={9,7,8}", std::vector<int>({9, 7, 8})},
        array_case{"[2:4]={8,9,7}", std::vector<int>({8, 9, 7})},
        array_case{"[-2147483648:-2147483647]={7,8}", std::vector<int>({7, 8})},
        array_case{"[2147483645:2147483646]={8,9}", std::vector<int>({8, 9})},
        array_case{"{}", std::vector<int>()},
    };
    const std::array invalid{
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
    std::vector<test::backend_startup_peer::postgres_reply> replies{};
    for (const auto& value : valid) {
        replies.push_back({.column_ = "values", .type_ = 1007, .rows_ = {std::string(value.text_)}});
    }
    for (const auto value : invalid) {
        replies.push_back({.column_ = "values", .type_ = 1007, .rows_ = {value}});
    }
    replies.push_back({.column_ = "values", .type_ = 1007, .rows_ = {"{21,22}"}});
    test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::idle, std::move(replies));
    decltype(auto) context = test::new_test_io_context();
    auto attachment = event_loop_attachment(context, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        auto repository = connected.executor().repository<array_entity>();
        for (const auto& value : valid) {
            bool decoded = false;
            try {
                const auto rows = co_await repository.find();
                EXPECT_EQ(rows.size(), std::size_t{1});
                if (!rows.empty()) {
                    EXPECT_TRUE(std::ranges::equal(rows[0].get<"values">(), value.values_));
                }
                decoded = true;
            } catch (const conversion_error&) {
                decoded = false;
            }
            EXPECT_TRUE(decoded);
        }
        for (const auto value : invalid) {
            SCOPED_TRACE(value);
            bool rejected = false;
            try {
                (void)co_await repository.find();
            } catch (const conversion_error& error) {
                rejected = error.code() == conversion_error::code_type::invalid_format;
            }
            EXPECT_TRUE(rejected);
        }
        const auto rows = co_await repository.find();
        EXPECT_EQ(rows.size(), std::size_t{1});
        if (!rows.empty()) {
            EXPECT_TRUE(std::ranges::equal(rows[0].get<"values">(), std::array{21, 22}));
        }
    });
}

TEST(Ruvia, db_repository_bounds_declared_postgresql_array_length_by_arrived_text) {
    using namespace ruvia;
    std::vector<test::backend_startup_peer::postgres_reply> replies{};
    replies.push_back({.column_ = "values", .type_ = 1007, .rows_ = {"[0:2147483646]={7}"}});
    replies.push_back({.column_ = "values", .type_ = 1007, .rows_ = {"{21,22}"}});
    test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::idle, std::move(replies));
    decltype(auto) context = test::new_test_io_context();
    auto attachment = event_loop_attachment(context, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        auto repository = connected.executor().repository<array_entity>();
        bool rejected = false;
        try {
            (void)co_await repository.query_builder().get_scalar<std::vector<int>>();
        } catch (const conversion_error& error) {
            rejected = error.code() == conversion_error::code_type::invalid_format;
        }
        EXPECT_TRUE(rejected);
        const auto values = co_await repository.query_builder().get_scalar<std::vector<int>>();
        EXPECT_TRUE(values.has_value());
        if (values) {
            EXPECT_TRUE(std::ranges::equal(*values, std::array{21, 22}));
        }
    });
}

}  // namespace db_repository_array_test

namespace db_repository_lifecycle_test {

RUVIA_DB_ENTITY(versioned_entity, "articles", ruvia::db_column<"id", std::int64_t, ruvia::db_column_options{.primary_key_ = true}>, ruvia::db_column<"views", std::int64_t>, ruvia::db_column<"revision", std::int64_t, ruvia::db_column_options{.version_ = true}>, ruvia::db_column<"updated_at", std::string, ruvia::db_column_options{.update_date_ = true}>, ruvia::db_column<"deleted_at", std::string, ruvia::db_column_options{.delete_date_ = true}>);

// Every repository write that changes a row moves the version token and the
// update date, unless the caller assigns that column itself.
TEST(Ruvia, db_repository_write_paths_stamp_version_and_update_date) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    std::vector<peer_type::postgres_reply> replies(6, peer_type::postgres_reply{.column_ = std::string(""), .command_ = std::string("UPDATE 1")});
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::move(replies));
    decltype(auto) context = test::new_test_io_context();
    auto attachment = event_loop_attachment(context, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        auto repository = connected.executor().repository<versioned_entity>();
        const auto row = versioned_entity::column<"id">() == 1;
        (void)co_await repository.restore(row);
        (void)co_await repository.soft_delete(row);
        (void)co_await repository.update(row, {versioned_entity::column<"views">().increment(1)});
        const std::array assignments{versioned_entity::column<"views">().set(5)};
        (void)co_await repository.update(row, std::span<const db_assignment>(assignments));
        versioned_entity entity;
        entity.set<"id">(1);
        entity.set<"views">(7);
        const borrowed_text conflict_paths[]{"id"};
        (void)co_await repository.upsert(entity, {.conflict_target_ = conflict_paths});
        versioned_entity explicit_version;
        explicit_version.set<"revision">(42);
        (void)co_await repository.update(row, explicit_version);
    });
    const auto statements = peer.postgres_parses();
    EXPECT_EQ(statements.size(), std::size_t{6});
    for (std::size_t i = 0; i < statements.size(); ++i) {
        const std::string_view sql = statements[i].sql_;
        EXPECT_TRUE(sql.find("\"updated_at\" = \"now\"()") != std::string_view::npos);
        const bool bumped = sql.find("\"revision\" = (\"articles\".\"revision\" + $") != std::string_view::npos;
        EXPECT_EQ(bumped, i + 1 < statements.size());
    }
    if (statements.size() == 6) {
        EXPECT_TRUE(std::string_view(statements[5].sql_).find("\"revision\" = $") != std::string_view::npos);
        EXPECT_TRUE(std::ranges::find(statements[5].parameter_values_, std::optional<std::string>{std::in_place, "42"}) != statements[5].parameter_values_.end());
    }
}

}  // namespace db_repository_lifecycle_test

namespace db_repository_result_column_test {

RUVIA_DB_ENTITY(named_entity, "named_records", ruvia::db_column<"id", std::int64_t, ruvia::db_column_options{.primary_key_ = true}>, ruvia::db_column<"name", std::string>);

// A mapped column must resolve to exactly one result column in every
// projection mode; a repeated name is ambiguous rather than "first wins".
TEST(Ruvia, db_repository_rejects_repeated_mapped_result_columns_without_wildcards) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.columns_ = std::vector<std::string>({std::string("id"), std::string("name"), std::string("name")}), .values_ = std::vector<std::vector<std::string>>({std::vector<std::string>({std::string("1"), std::string("first"), std::string("second")})})}, {.columns_ = std::vector<std::string>({std::string("name"), std::string("id")}), .values_ = std::vector<std::vector<std::string>>({std::vector<std::string>({std::string("third"), std::string("3")})})}}));
    decltype(auto) context = test::new_test_io_context();
    auto attachment = event_loop_attachment(context, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        auto repository = connected.executor().repository<named_entity>();
        bool ambiguous = false;
        try {
            (void)co_await repository.find();
        } catch (const conversion_error& error) {
            ambiguous = error.code() == conversion_error::code_type::invalid_format;
        }
        EXPECT_TRUE(ambiguous);
        const auto rows = co_await repository.find();
        EXPECT_EQ(rows.size(), std::size_t{1});
        if (!rows.empty()) {
            EXPECT_EQ(rows[0].get<"id">(), std::int64_t{3});
            EXPECT_EQ(rows[0].get<"name">(), "third");
        }
    });
}

}  // namespace db_repository_result_column_test
#endif

namespace {

template <typename columns_type>
concept db_find_options_accepts_select = requires(columns_type&& columns) { ruvia::db_find_options{.select_ = std::forward<columns_type>(columns)}; };

static_assert(db_find_options_accepts_select<const std::vector<ruvia::db_selection>&>);
static_assert(!db_find_options_accepts_select<std::vector<ruvia::db_selection>>);
static_assert(!db_find_options_accepts_select<std::array<ruvia::db_selection, 1>>);

template <typename order_type>
concept db_find_options_accepts_order = requires(order_type&& order) { ruvia::db_find_options{.order_ = std::forward<order_type>(order)}; };

static_assert(db_find_options_accepts_order<const std::array<ruvia::db_order_term, 1>&>);
static_assert(!db_find_options_accepts_order<const std::array<ruvia::borrowed_text, 1>&>);

template <typename columns_type>
concept db_conflict_options_accepts_conflict_target = requires(columns_type&& columns) { ruvia::db_conflict_options{.conflict_target_ = std::forward<columns_type>(columns)}; };

template <typename partition_type>
concept db_window_options_accepts_partition = requires(partition_type&& partitions) { ruvia::db_window_options{.partition_by_ = std::forward<partition_type>(partitions)}; };

static_assert(db_conflict_options_accepts_conflict_target<const std::vector<ruvia::borrowed_text>&>);
static_assert(!db_conflict_options_accepts_conflict_target<std::vector<ruvia::borrowed_text>>);
static_assert(!db_conflict_options_accepts_conflict_target<std::array<ruvia::borrowed_text, 1>>);
static_assert(db_window_options_accepts_partition<const std::vector<ruvia::db_expr>&>);
static_assert(!db_window_options_accepts_partition<std::vector<ruvia::db_expr>>);
static_assert(!db_window_options_accepts_partition<std::array<ruvia::db_expr, 1>>);

template <typename rows_type>
concept entity_rows_allows_rvalue_reserve = requires(rows_type rows) { std::move(rows).reserve(1); };

template <typename rows_type, typename row_type>
concept entity_rows_allows_rvalue_push_back = requires(rows_type rows, row_type row) { std::move(rows).push_back(std::move(row)); };

template <typename cache_type>
concept db_cache_allows_const_clear = requires(const cache_type& cache) { cache.clear(); };

template <typename exec_type, typename params_type>
concept db_command_set_allows_query = requires(const exec_type& exec, std::string_view sql, params_type params) { exec.query(sql, params); };

template <typename exec_type, typename params_type>
concept db_command_set_allows_execute = requires(const exec_type& exec, std::string_view sql, params_type params) { exec.execute(sql, params); };

static_assert(!entity_rows_allows_rvalue_reserve<ruvia::entity_rows<db_repository_test::entity_type>>);
static_assert(!entity_rows_allows_rvalue_push_back<ruvia::entity_rows<db_repository_test::entity_type>, db_repository_test::entity_type>);
static_assert(db_cache_allows_const_clear<ruvia::db_query_result_cache>);
static_assert(db_command_set_allows_query<ruvia::db_command_set<ruvia::db_executor>, std::span<const ruvia::db_value>>);
static_assert(!db_command_set_allows_query<ruvia::db_command_set<ruvia::db_executor>, std::initializer_list<ruvia::db_value>>);
static_assert(!db_command_set_allows_execute<ruvia::db_command_set<ruvia::db_executor>, std::initializer_list<ruvia::db_value>>);

using contract_entity = db_repository_test::entity_type;
using field_reference = ruvia::db_field_reference<contract_entity, "id">;
static_assert(std::default_initializable<field_reference>);
static_assert(std::constructible_from<field_reference, ruvia::borrowed_text>);
static_assert(!std::convertible_to<ruvia::borrowed_text, field_reference>);

template <typename builder_type>
concept borrows_values_columns = requires(builder_type&& builder) {
    std::forward<builder_type>(builder).row({}).columns();
};

template <typename builder_type>
concept borrows_values_query = requires(builder_type&& builder) {
    { std::forward<builder_type>(builder).row({}).query() } -> std::same_as<const ruvia::db_query&>;
};

template <typename builder_type>
concept borrows_read_query = requires(builder_type&& builder) {
    { std::forward<builder_type>(builder).select({"id"}).limit(1).query() } -> std::same_as<const ruvia::db_query&>;
};

template <typename builder_type>
concept borrows_write_query = requires(builder_type&& builder) {
    { std::forward<builder_type>(builder).where(contract_entity::column<"id">() == 1).returning().query() } -> std::same_as<const ruvia::db_query&>;
};

template <typename builder_type>
concept borrows_pg_query = requires(builder_type&& builder) {
    { std::forward<builder_type>(builder).from("items").distinct_on({ruvia::db_expr::column("id")}).query() } -> std::same_as<const ruvia::db_query&>;
};

using read_builder = ruvia::db_query_builder<contract_entity>;
using write_builder = ruvia::db_write_query_builder<contract_entity>;
static_assert(borrows_values_columns<ruvia::db_values_builder&>);
static_assert(!borrows_values_columns<ruvia::db_values_builder>);
static_assert(borrows_values_query<ruvia::db_values_builder&>);
static_assert(!borrows_values_query<ruvia::db_values_builder>);
static_assert(borrows_read_query<read_builder&>);
static_assert(!borrows_read_query<read_builder>);
static_assert(borrows_write_query<write_builder&>);
static_assert(!borrows_write_query<write_builder>);
static_assert(borrows_pg_query<ruvia::pg_query&>);
static_assert(!borrows_pg_query<ruvia::pg_query>);
static_assert(requires {
    { ruvia::db_values_builder({"id"}).row({ruvia::db_expr::value(1)}).take_query() } -> std::same_as<ruvia::db_query>;
    { ruvia::pg_query{}.select({ruvia::db_expr::column("id")}).from("items").limit(1).take_query() } -> std::same_as<ruvia::db_query>;
    { ruvia::db_values_builder({"id"}).row({ruvia::db_expr::value(1)}).take_columns() } -> std::same_as<std::vector<std::string>>;
});
static_assert(requires(read_builder&& read, write_builder&& write) {
    { std::move(read).select({"id"}).limit(1) } -> std::same_as<read_builder&&>;
    { std::move(write).where(contract_entity::column<"id">() == 1).returning() } -> std::same_as<write_builder&&>;
});
}  // namespace

#ifdef RUVIA_ENABLE_POSTGRESQL
namespace db_repository_runner_test {

ruvia::task<std::string> run_shared_repository_query(const ruvia::db_repository<db_repository_test::entity_type>& repository, std::int64_t id) {
    auto builder = repository.query_builder();
    builder.where(db_repository_test::entity_type::column<"id">() == id);
    const auto compiled = builder.compile();
    EXPECT_EQ(compiled.sql(), "SELECT \"items\".\"id\", \"items\".\"name\" FROM \"items\" AS \"items\" WHERE (\"items\".\"id\" = $1)");
    auto rows = co_await builder.get_raw_many();
    co_return rows.empty() ? std::string{} : std::string(rows.front()[std::size_t{0}].raw_text().value_or(""));
}

}  // namespace db_repository_runner_test

TEST(Ruvia, db_repository_single_template_param_works_across_executor_and_transaction) {
    using peer_type = ruvia::test::backend_startup_peer;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
        std::vector<peer_type::postgres_reply>({
            {.rows_ = std::vector<std::string>({std::string("from-executor")})},
            {.column_ = std::string(""), .command_ = std::string("BEGIN"), .status_ = 'T'},
            {.rows_ = std::vector<std::string>({std::string("from-tx")}), .status_ = 'T'},
            {.rows_ = std::vector<std::string>({std::string("from-tx-options")}), .status_ = 'T'},
            {.column_ = std::string(""), .command_ = std::string("COMMIT")},
        }));
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::db_client client(attachment.loop(), peer.config());
    ruvia::test::drive_backend_client(attachment, client, [&](ruvia::db_client& connected) -> ruvia::task<void> {
        const auto executor = connected.executor();
        EXPECT_EQ(co_await db_repository_runner_test::run_shared_repository_query(executor.repository<db_repository_test::entity_type>(), 1), "from-executor");

        co_await executor.in_transaction([](ruvia::db_transaction& tx) -> ruvia::task<void> {
            const auto tx_repo = tx.repository<db_repository_test::entity_type>();
            EXPECT_EQ(co_await db_repository_runner_test::run_shared_repository_query(tx_repo, 2), "from-tx");
            EXPECT_THROW((void)tx_repo.query_builder().stream(), std::logic_error);

            const auto tx_opts_repo = tx.with_options({.timeout_ = std::chrono::seconds(5)}).repository<db_repository_test::entity_type>();
            EXPECT_EQ(co_await db_repository_runner_test::run_shared_repository_query(tx_opts_repo, 3), "from-tx-options");
            EXPECT_THROW((void)tx_opts_repo.query_builder().stream(), std::logic_error);

            co_await tx.commit();
        });
    });
}
#endif

TEST(Ruvia, db_entity_rows_and_statement_support_zero_copy_take) {
    ruvia::entity_rows<db_repository_test::entity_type> rows;
    rows.reserve(1);
    db_repository_test::entity_type row;
    std::string name(160, 'n');
    const char* const name_ptr = name.data();
    row.set<"id">(7).set<"name">(std::move(name));
    rows.push_back(std::move(row));

    const auto* const vec_ptr = &rows[0];
    auto taken_rows = std::move(rows).take_rows();
    EXPECT_TRUE(rows.empty());
    ASSERT_EQ(taken_rows.size(), std::size_t{1});
    EXPECT_EQ(&taken_rows[0], vec_ptr);

    const std::string taken_name = std::move(taken_rows[0]).take<"name">();
    EXPECT_EQ(taken_name.data(), name_ptr);
    EXPECT_FALSE(taken_rows[0].is_set<"name">());

    ruvia::db_query q;
    const std::string long_param(160, 'p');
    q.select(ruvia::db_expr::column("id")).from("items").where(ruvia::db_expr::column("name") == ruvia::db_expr::value(long_param));
    auto compiled = q.compile(ruvia::db_driver::postgresql);
    const char* const sql_ptr = compiled.sql().data();
    const auto* const params_ptr = compiled.params().data();
    const std::string taken_sql = std::move(compiled).take_sql();
    const auto taken_params = std::move(compiled).take_params();
    EXPECT_EQ(taken_sql.data(), sql_ptr);
    EXPECT_EQ(taken_params.data(), params_ptr);
    EXPECT_TRUE(compiled.sql().empty());
    EXPECT_TRUE(compiled.params().empty());
}

TEST(Ruvia, db_exception_and_values_builder_noexcept_contracts) {
    static_assert(std::is_nothrow_copy_constructible_v<ruvia::db_error>);
    static_assert(std::is_nothrow_move_constructible_v<ruvia::db_error>);
    static_assert(std::is_nothrow_copy_assignable_v<ruvia::db_error>);
    static_assert(std::is_nothrow_move_assignable_v<ruvia::db_error>);
    static_assert(std::is_nothrow_copy_constructible_v<ruvia::conversion_error>);
    static_assert(std::is_nothrow_move_constructible_v<ruvia::conversion_error>);

    const ruvia::db_error error(ruvia::backend_error_code::command_failed, ruvia::db_driver::postgresql, "duplicate key", {.vendor_code_ = std::int64_t{23505}, .sqlstate_ = "23505", .constraint_name_ = "users_email_key"});
    const ruvia::db_error copied(error);
    EXPECT_EQ(copied.driver(), ruvia::db_driver::postgresql);
    EXPECT_EQ(copied.vendor_code(), std::int64_t{23505});
    EXPECT_EQ(copied.sqlstate(), std::optional<std::string_view>("23505"));
    EXPECT_EQ(copied.constraint_name(), std::optional<std::string_view>("users_email_key"));

    const ruvia::db_error empty_details(ruvia::backend_error_code::timeout, ruvia::db_driver::mariadb, "timed out");
    EXPECT_FALSE(empty_details.sqlstate().has_value());
    EXPECT_FALSE(empty_details.constraint_name().has_value());

    static_assert(noexcept(std::declval<ruvia::db_values_builder&&>().take_query()));
    const auto query = ruvia::db_values_builder({"id", "name"})
                           .row({ruvia::db_expr::value(1), ruvia::db_expr::value("alice")})
                           .take_query();
#ifdef RUVIA_ENABLE_POSTGRESQL
    const auto compiled = query.compile(ruvia::db_driver::postgresql);
    EXPECT_NE(compiled.sql().find("VALUES"), std::string_view::npos);
#else
    (void)query;
#endif
}

#ifdef RUVIA_ENABLE_MARIADB
TEST(Ruvia, db_repository_relation_decoder_deduplicates_binary_single_pk_rows) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    constexpr std::uint8_t type_longlong = 8;
    const auto le_i64 = [](std::int64_t value) {
        const auto bits = static_cast<std::uint64_t>(value);
        std::string out(8, '\0');
        for (std::size_t i = 0; i < 8; ++i) {
            out[i] = static_cast<char>((bits >> (i * 8U)) & 0xffU);
        }
        return out;
    };

    const std::int64_t parent_a = 1000000000000000001LL;
    const std::int64_t parent_b = 1000000000000000002LL;
    const std::int64_t child_a1 = 2000000000000000001LL;
    const std::int64_t child_a2 = 2000000000000000002LL;
    const std::int64_t child_b1 = 2000000000000000003LL;
    const std::int64_t child_b2 = 2000000000000000004LL;

    using binary_row = std::vector<std::optional<std::string>>;
    peer_type peer(
        std::vector<peer_type::maria_reply>({
            {
                .columns_ = {
                    {.name_ = "id", .type_ = type_longlong, .length_ = 20},
                    {.name_ = "__ruvia_column_0", .type_ = type_longlong, .length_ = 20},
                    {.name_ = "__ruvia_column_1", .type_ = type_longlong, .length_ = 20},
                },
                .binary_rows_ = {
                    binary_row{le_i64(parent_a), le_i64(child_a1), le_i64(parent_a)},
                    binary_row{le_i64(parent_b), le_i64(child_b1), le_i64(parent_b)},
                    binary_row{le_i64(parent_a), le_i64(child_a2), le_i64(parent_a)},
                    binary_row{le_i64(parent_b), le_i64(child_b2), le_i64(parent_b)},
                },
            },
        }),
        peer_type::after_startup::idle);
    auto config = peer.config();
    config.driver_ = db_driver::mariadb;
    config.username_ = "test";
    decltype(auto) io = test::new_test_io_context();
    event_loop_attachment attachment(io);
    db_client client(attachment.loop(), config);
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto repo = connected.executor().repository<db_repository_test::parent>();
        auto builder = repo.query_builder();
        builder.left_join_and_select("children", "c").where(db_repository_test::parent::column<"id">() >= std::int64_t{0});
        const auto roots = co_await builder.get_many();
        EXPECT_EQ(roots.size(), std::size_t{2});
        if (roots.size() == 2) {
            EXPECT_EQ(roots[0].get<"id">(), parent_a);
            EXPECT_EQ(roots[0].get<"children">().size(), std::size_t{2});
            if (roots[0].get<"children">().size() == 2) {
                EXPECT_EQ(roots[0].get<"children">()[0].get<"id">(), child_a1);
                EXPECT_EQ(roots[0].get<"children">()[1].get<"id">(), child_a2);
            }
            EXPECT_EQ(roots[1].get<"id">(), parent_b);
            EXPECT_EQ(roots[1].get<"children">().size(), std::size_t{2});
            if (roots[1].get<"children">().size() == 2) {
                EXPECT_EQ(roots[1].get<"children">()[0].get<"id">(), child_b1);
                EXPECT_EQ(roots[1].get<"children">()[1].get<"id">(), child_b2);
            }
        }
    });
}
#endif

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_repository_short_circuit_update_rejects_finished_transaction_and_honors_statement_policy) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    const auto entity_row = [](char status) {
        return peer_type::postgres_reply{
            .status_ = status,
            .columns_ = {"id", "name"},
            .values_ = {{"1", "alpha"}},
        };
    };
    const auto count_row = [](char status) {
        return peer_type::postgres_reply{
            .column_ = "count",
            .rows_ = {"1"},
            .status_ = status,
        };
    };
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
        {
            entity_row('I'),
            count_row('I'),
            entity_row('I'),
            count_row('I'),
            entity_row('I'),
            count_row('I'),
            {.column_ = "", .command_ = "BEGIN", .status_ = 'T'},
            entity_row('T'),
            count_row('T'),
            entity_row('T'),
            count_row('T'),
            entity_row('T'),
            count_row('T'),
            {.column_ = "", .command_ = "COMMIT"},
        });
    decltype(auto) io = test::new_test_io_context();
    event_loop_attachment attachment(io);
    db_client client(attachment.loop(), peer.config());
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto one_shot = connected.executor().with_statement_policy(db_statement_policy::unnamed_one_shot);
        for (int i = 0; i < 3; ++i) {
            const auto [rows, total] = co_await one_shot.repository<db_repository_test::entity_type>().find_and_count();
            EXPECT_EQ(rows.size(), std::size_t{1});
            EXPECT_EQ(total, std::uint64_t{1});
        }
        co_await connected.executor().in_transaction([](db_transaction& tx) -> task<void> {
            const auto tx_one_shot = tx.with_statement_policy(db_statement_policy::unnamed_one_shot).repository<db_repository_test::entity_type>();
            for (int i = 0; i < 3; ++i) {
                const auto [rows, total] = co_await tx_one_shot.find_and_count();
                EXPECT_EQ(rows.size(), std::size_t{1});
                EXPECT_EQ(total, std::uint64_t{1});
            }
            const auto tx_repo = tx.repository<db_repository_test::entity_type>();
            co_await tx.commit();
            db_repository_test::entity_type clean;
            clean.set<"id">(1).set<"name">("alpha");
            clean.clear_dirty();
            EXPECT_THROW((void)tx_repo.update(clean), std::logic_error);
        });
    });
    // 6 pooled parses + BEGIN + 6 transactional parses + COMMIT = 14 Parse messages.
    // If unnamed_one_shot had been dropped in favor of cached, the 3rd iterations would reuse named statements.
    EXPECT_EQ(peer.postgres_parses().size(), std::size_t{14});
}
#endif

namespace db_builder_dialect_isolation_test {

template <typename builder_type>
concept has_pg_read_clauses =
    requires(builder_type& b, const ruvia::db_expr& e) { b.from_function(e, "f"); } ||
    requires(builder_type& b, const ruvia::db_expr& e) { b.join_function(ruvia::pg_join_type::inner, e, "f"); } ||
    requires(builder_type& b, const ruvia::db_expr& e) { b.distinct_on({e}); };

template <typename builder_type>
concept has_pg_write_clauses =
    requires(builder_type& b) { b.update_from_cte("cte", "c"); } ||
    requires(builder_type& b) { b.delete_using_cte("cte", "c"); } ||
    requires(builder_type& b) { b.template update_from<db_repository_test::entity_type>("s"); } ||
    requires(builder_type& b) { b.template delete_using<db_repository_test::entity_type>("s"); };

using read_b_t = ruvia::db_query_builder<db_repository_test::entity_type>;
using write_b_t = ruvia::db_write_query_builder<db_repository_test::entity_type>;
using pg_read_b_t = ruvia::pg_query_builder<db_repository_test::entity_type>;
using pg_write_b_t = ruvia::pg_write_query_builder<db_repository_test::entity_type>;

static_assert(!has_pg_read_clauses<read_b_t>);
static_assert(has_pg_read_clauses<pg_read_b_t>);
static_assert(!std::is_constructible_v<pg_read_b_t, read_b_t&&>);

static_assert(!has_pg_write_clauses<write_b_t>);
static_assert(has_pg_write_clauses<pg_write_b_t>);
static_assert(!std::is_constructible_v<pg_write_b_t, write_b_t&&>);

}  // namespace db_builder_dialect_isolation_test

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_repository_templated_relation_find_first_find_and_count_and_truncate) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
        {
            // find_first<"children">(): root query + Select-IN children query
            {.columns_ = {"id"}, .values_ = {{"7"}}},
            {.columns_ = {"id", "parent_id"}, .values_ = {{"70", "7"}, {"71", "7"}}},
            // find_and_count<"children">(): root query + count + Select-IN children query
            {.columns_ = {"id"}, .values_ = {{"7"}}},
            {.column_ = "count", .rows_ = {"1"}},
            {.columns_ = {"id", "parent_id"}, .values_ = {{"70", "7"}}},
            // truncate()
            {.column_ = "", .command_ = "TRUNCATE TABLE"},
        });
    decltype(auto) io = test::new_test_io_context();
    event_loop_attachment attachment(io);
    db_client client(attachment.loop(), peer.config());
    test::drive_backend_client(attachment, client, [](db_client& connected) -> task<void> {
        const auto repo = connected.executor().repository<db_repository_test::parent>();
        const auto first = co_await repo.find_first<"children">();
        EXPECT_TRUE(first.has_value());
        if (first) {
            EXPECT_EQ(first->get<"id">(), 7);
            EXPECT_EQ(first->get<"children">().size(), std::size_t{2});
        }

        const auto [rows, total] = co_await repo.find_and_count<"children">();
        EXPECT_EQ(total, std::uint64_t{1});
        EXPECT_EQ(rows.size(), std::size_t{1});
        if (rows.size() == 1) {
            EXPECT_EQ(rows[0].get<"children">().size(), std::size_t{1});
        }

        (void)co_await repo.truncate();
    });
}
#endif
