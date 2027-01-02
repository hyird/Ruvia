#include <algorithm>
#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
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
#include "ruvia/stop_token.h"
#include "worker_task_fixture.h"

namespace db_repository_test {
using namespace ruvia;
RUVIA_MODEL(entity_with_rank, RUVIA_REQUIRED_FIELD(id, std::int64_t), RUVIA_REQUIRED_FIELD(name, std::string), RUVIA_REQUIRED_FIELD(rank, std::int64_t));

struct live_basket;
struct live_entry;
RUVIA_MODEL(live_basket, RUVIA_DB_TABLE("repo_live_baskets"), RUVIA_REQUIRED_FIELD(tenant, std::int64_t, RUVIA_PK), RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK), RUVIA_REQUIRED_FIELD(label, std::string, RUVIA_NULLABLE), RUVIA_DB_ONE_TO_MANY(entries, live_entry, basket));
RUVIA_MODEL(live_entry, RUVIA_DB_TABLE("repo_live_entries"), RUVIA_REQUIRED_FIELD(tenant, std::int64_t, RUVIA_PK), RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK), RUVIA_REQUIRED_FIELD(basket_id, std::int64_t, RUVIA_NULLABLE), RUVIA_REQUIRED_FIELD(rank, std::int64_t), RUVIA_DB_MANY_TO_ONE(basket, live_basket, RUVIA_DB_JOIN_COLUMN(tenant, tenant), RUVIA_DB_JOIN_COLUMN(basket_id, id)));
RUVIA_MODEL(live_basket_card, RUVIA_REQUIRED_FIELD(id, std::int64_t), RUVIA_REQUIRED_FIELD(label, std::string, RUVIA_NULLABLE));
RUVIA_MODEL(narrow_basket, RUVIA_REQUIRED_FIELD(id, std::uint8_t), RUVIA_REQUIRED_FIELD(label, std::string, RUVIA_NULLABLE));
RUVIA_MODEL(user_csv,
    RUVIA_REQUIRED_FIELD(id, std::int64_t),
    RUVIA_REQUIRED_FIELD(uuid, std::string),
    RUVIA_REQUIRED_FIELD(speed_limit, std::uint32_t),
    RUVIA_REQUIRED_FIELD(device_limit, std::uint16_t, RUVIA_NULLABLE));
using live_basket_view = db_projection_view<live_basket_card>;

template <typename rows_type, typename callback_type>
concept can_visit_baskets = requires(rows_type&& rows, callback_type visit) {
    std::forward<rows_type>(rows).template for_each_borrowed<live_basket_card>(visit);
};

template <typename builder_type>
concept can_retain_basket_views = requires(const builder_type& builder) {
    builder.template get_many<live_basket_view>();
};

static_assert(!db_mapped_value<std::string_view> && !db_projection<live_basket_view>);
static_assert(!std::move_constructible<live_basket_view>);
static_assert(!can_visit_baskets<db_rows, void (*)(const live_basket_view&)>);
static_assert(!can_visit_baskets<const db_rows&, void (*)(live_basket_view&)>);
static_assert(!can_visit_baskets<const db_rows&, task<void> (*)(const live_basket_view&)>);

using live_membership = db_join_table<"repo_live_links", db_join_columns<db_join_column<"basket_tenant", "tenant">, db_join_column<"basket_id", "id">>, db_join_columns<db_join_column<"label_id", "id">>>;
struct tagged_basket;
RUVIA_MODEL(live_label, RUVIA_DB_TABLE("repo_live_labels"), RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK), RUVIA_REQUIRED_FIELD(__ruvia_m2m_0, std::string), RUVIA_REQUIRED_FIELD(__ruvia_column_0, std::int64_t, RUVIA_NULLABLE, RUVIA_DB_DELETED_AT), RUVIA_DB_MANY_TO_MANY(baskets, tagged_basket, RUVIA_DB_INVERSE(labels)));
RUVIA_MODEL(tagged_basket, RUVIA_DB_TABLE("repo_live_baskets"), RUVIA_REQUIRED_FIELD(tenant, std::int64_t, RUVIA_PK), RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK), RUVIA_DB_MANY_TO_MANY(labels, live_label, live_membership));

struct composed_basket;
struct composed_entry;
struct composed_basket final : model_base<composed_basket, db_table_option<"repo_live_baskets">, required_field<"tenant", std::int64_t, field_primary_key>, required_field<"id", std::int64_t, field_primary_key>, required_field<"label", std::string, field_nullable>, db_one_to_many<"entries", composed_entry, "basket">> {};
struct composed_entry final : model_base<composed_entry, db_table_option<"repo_live_entries">, required_field<"tenant", std::int64_t, field_primary_key>, required_field<"id", std::int64_t, field_primary_key>, required_field<"basket_id", std::int64_t, field_nullable>, required_field<"rank", std::int64_t>, db_many_to_one<"basket", composed_basket, db_join_column<"tenant", "tenant">, db_join_column<"basket_id", "id">>> {};
struct composed_card final : model_base<composed_card, required_field<"id", std::int64_t>, required_field<"label", std::string, field_nullable>> {};
#ifdef RUVIA_ENABLE_POSTGRESQL
RUVIA_MODEL(live_saved_item, RUVIA_DB_TABLE("repo_live_saved_items"), RUVIA_REQUIRED_FIELD(tenant, std::int64_t, RUVIA_PK), RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK), RUVIA_REQUIRED_FIELD(label, std::string), RUVIA_REQUIRED_FIELD(revision, std::int64_t, RUVIA_DB_VERSION), RUVIA_REQUIRED_FIELD(label_size, std::int64_t, RUVIA_DB_GENERATED(db_generated_type::stored)));
#endif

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

TEST_P(repository_live_test, borrowed_projections_reuse_raw_text_and_write_csv) {
    exercise([](db_client& client) -> task<void> {
        auto query = client.executor().repository<live_basket>().query_builder();
        static_assert(!can_retain_basket_views<decltype(query)>);
        static_assert(!can_retain_basket_views<db_write_query_builder<live_basket>>);
        query.select({"label", "tenant", "id"}).order_by(db_column<live_basket, "tenant">()).add_order_by(db_column<live_basket, "id">());
        const auto baskets = co_await query.get_raw_many();
        std::size_t visited = 0;
        baskets.for_each_borrowed<live_basket_card>([&](const live_basket_view& basket) {
            const auto text = baskets[visited].at("label").raw_text();
            EXPECT_EQ(basket.is_null<"label">(), visited == 0);
            EXPECT_EQ(basket.get<"id">(), visited % 2 + 1);
            ++visited;
            const auto* label = basket.try_get<"label">();
            ASSERT_EQ(label != nullptr, text.has_value());
            if (label != nullptr) {
                EXPECT_EQ(label->data(), text->data());
                EXPECT_EQ(label->size(), text->size());
                EXPECT_EQ(label->empty(), visited == 2);
            }
        });
        EXPECT_EQ(visited, 4U);

        const auto rows = co_await client.executor().query(
            "SELECT 11 AS id, 'ba88184c-71e4-4d4f-a2f3-530267d11ff9' AS uuid, 500 AS speed_limit, NULL AS device_limit "
            "UNION ALL SELECT 12, '86631cdf-6914-4205-a979-1955088d5795', 75, 3 ORDER BY id");
        std::string csv;
        rows.for_each_borrowed<user_csv>([&](const db_projection_view<user_csv>& user) {
            const auto uuid_text = user.get<"uuid">();
            const auto raw = rows[csv.empty() ? 0 : 1].at("uuid").raw_text();
            ASSERT_TRUE(raw);
            EXPECT_EQ(uuid_text.data(), raw->data());
            append_decimal(csv, user.get<"id">());
            csv.push_back(',');
            csv.append(uuid_text);
            csv.push_back(',');
            append_decimal(csv, user.get<"speed_limit">());
            csv.push_back(',');
            if (const auto* limit = user.try_get<"device_limit">()) {
                append_decimal(csv, *limit);
            }
            csv.push_back('\n');
        });
        EXPECT_EQ(csv, "11,ba88184c-71e4-4d4f-a2f3-530267d11ff9,500,\n12,86631cdf-6914-4205-a979-1955088d5795,75,3\n");
    });
}

TEST_P(repository_live_test, empty_projections_validate_mapped_columns_before_iteration) {
    exercise([](db_client& client) -> task<void> {
        const auto db = client.executor();
        using code = conversion_error::code_type;
        const auto check = [](const db_rows& rows, code expected) {
            EXPECT_TRUE(rows.empty());
            for (const bool borrowed : {false, true}) {
                try {
                    if (borrowed) {
                        rows.for_each_borrowed<narrow_basket>([](const db_projection_view<narrow_basket>&) {
                            ADD_FAILURE();
                        });
                    } else {
                        (void)decode_db_rows<narrow_basket>(rows);
                    }
                    ADD_FAILURE() << "expected a schema error";
                } catch (const conversion_error& error) {
                    EXPECT_EQ(error.code(), expected);
                }
            }
        };
        check(co_await db.query("SELECT 1 AS id WHERE 1 = 0"), code::missing_column);
        check(co_await db.query("SELECT 1 AS id, 'x' AS label, 'y' AS label WHERE 1 = 0"), code::invalid_format);
        const auto empty = co_await db.query("SELECT label, tenant, id FROM repo_live_baskets WHERE tenant = 77");
        EXPECT_TRUE(decode_db_rows<live_basket_card>(empty).empty());
        empty.for_each_borrowed<live_basket_card>([](const live_basket_view&) {
            ADD_FAILURE();
        });

        auto query = db.repository<live_basket>().query_builder("b");
        query.where(db_column<live_basket, "tenant">() == 77).select({"id"});
        EXPECT_TRUE((co_await query.get_many<live_basket_card>()).empty());
        EXPECT_FALSE(co_await query.get_first<live_basket_card>());
        query.select({db_selection::star("b"), "id"});
        EXPECT_THROW((void)co_await query.get_many<live_basket_card>(), conversion_error);
        EXPECT_THROW((void)co_await query.get_first<live_basket_card>(), conversion_error);
    });
}

TEST_P(repository_live_test, borrowed_projections_report_schema_value_and_callback_errors) {
    exercise([](db_client& client) -> task<void> {
        const auto db = client.executor();
        using code = conversion_error::code_type;
        const auto expect_error = [](const db_rows& rows, code expected, std::size_t prior_rows = 0) {
            std::size_t visited = 0;
            try {
                rows.for_each_borrowed<narrow_basket>([&](const db_projection_view<narrow_basket>&) {
                    ++visited;
                });
                ADD_FAILURE() << "expected a projection conversion error";
            } catch (const conversion_error& error) {
                EXPECT_EQ(error.code(), expected);
            }
            EXPECT_EQ(visited, prior_rows);
        };
        expect_error(co_await db.query("SELECT 1 AS id, 'x' AS label, 'y' AS label"), code::invalid_format);
        expect_error(co_await db.query("SELECT NULL AS id, 'x' AS label"), code::unexpected_null);
        expect_error(co_await db.query("SELECT 'bad' AS id, 'x' AS label"), code::invalid_format);
        expect_error(co_await db.query("SELECT 1 AS id, CAST(1.2 AS DECIMAL(5,1)) AS label"), code::invalid_format);
        expect_error(co_await db.query("SELECT 1 AS id, 'x' AS label UNION ALL SELECT 256, 'y' ORDER BY id"), code::out_of_range, 1);

        const auto rows = co_await db.query("SELECT id, label FROM repo_live_baskets ORDER BY tenant, id");
        std::size_t visited = 0;
        EXPECT_THROW(rows.for_each_borrowed<live_basket_card>([&](const live_basket_view&) {
            ++visited;
            throw std::logic_error("stop");
        }),
            std::logic_error);
        EXPECT_EQ(visited, 1U);
    });
}

TEST_P(repository_live_test, projections_relation_graphs_paging_and_bounds) {
    exercise([](db_client& client) -> task<void> {
        auto baskets = client.executor().repository<live_basket>();
        // 1. Projection mapping + empty match.
        auto cards = baskets.query_builder("b");
        cards.select({"id", "label"}).order_by(db_column<live_basket, "tenant">()).add_order_by(db_column<live_basket, "id">());
        const auto projected = co_await cards.get_many<live_basket_card>();
        EXPECT_EQ(projected.size(), 4U);
        if (projected.size() == 4U) {
            EXPECT_TRUE(projected[0].is_null<"label">());
            EXPECT_TRUE(projected[1].has_value<"label">() && projected[1].get<"label">() == "");
            EXPECT_TRUE(projected[2].has_value<"label">() && projected[2].get<"label">() == "two-one");
        }
        cards.where(db_column<live_basket, "tenant">() == 77);
        EXPECT_FALSE((co_await cards.get_first<live_basket_card>()).has_value());

        // 2. Multi-hop composite parent-child graph & NULL foreign key orphan.
        auto graph = baskets.query_builder("b");
        graph.left_join_and_select("entries", "e").left_join_and_select("e.basket", "owner").order_by(db_column<live_basket, "tenant">()).add_order_by(db_column<live_basket, "id">()).add_order_by(db_column<live_entry, "id">("e"));
        const auto joined = co_await graph.get_many();
        EXPECT_EQ(joined.size(), 4U);
        if (joined.size() == 4U) {
            EXPECT_EQ(joined[0].get<"entries">().size(), 2U);
            EXPECT_TRUE(joined[1].get<"entries">().empty());
            const auto& nested = joined[2].get<"entries">();
            EXPECT_EQ(nested.size(), 2U);
            if (!nested.empty()) {
                EXPECT_TRUE(nested[0].get<"basket">().has_value<"label">() && nested[0].get<"basket">().get<"label">() == "two-one");
            }
        }
        auto orphan = client.executor().repository<live_entry>().query_builder("e");
        orphan.left_join_and_select("basket", "b").where(db_column<live_entry, "basket_id">().is_null());
        const auto no_basket = co_await orphan.get_first();
        EXPECT_TRUE(no_basket && no_basket->is_null<"basket">());

        // 3. Composite paging by joined rank, unqualified root column, and unordered complete PK.
        auto page = baskets.query_builder("b");
        page.left_join_and_select("entries", "e").order_by(db_column<live_entry, "rank">("e").asc(db_nulls_order::last)).add_order_by(db_column<live_entry, "id">("e")).offset(1).limit(2);
        const auto [paged, count] = co_await page.get_many_and_count();
        EXPECT_EQ(count, 4U);
        EXPECT_EQ(paged.size(), 2U);
        if (paged.size() == 2U) {
            EXPECT_EQ(paged[0].get<"tenant">(), 1);
            EXPECT_EQ(paged[1].get<"tenant">(), 2);
            for (const auto& b : paged) {
                EXPECT_EQ(b.get<"id">(), 1);
                EXPECT_EQ(b.get<"entries">().size(), 2U);
            }
        }
        page.offset(3).limit(std::nullopt);
        const auto [tail, raw] = co_await page.get_raw_and_entities();
        EXPECT_EQ(tail.size(), 1U);
        EXPECT_EQ(raw.size(), 1U);
        if (!tail.empty()) {
            EXPECT_EQ(tail[0].get<"tenant">(), 1);
            EXPECT_EQ(tail[0].get<"id">(), 2);
            EXPECT_TRUE(tail[0].get<"entries">().empty());
        }

        auto unqual = baskets.query_builder("b");
        unqual.left_join_and_select("entries", "e").offset(1).limit(1);
        for (const auto nulls : {db_nulls_order::default_, db_nulls_order::last}) {
            unqual.order_by(db_expr::column("id").asc(nulls));
            const auto rows = co_await unqual.get_many();
            EXPECT_EQ(rows.size(), 1U);
            if (!rows.empty()) {
                EXPECT_EQ(rows[0].get<"tenant">(), 2);
                EXPECT_EQ(rows[0].get<"id">(), 1);
                EXPECT_EQ(rows[0].get<"entries">().size(), 2U);
            }
        }
        auto unordered = baskets.query_builder("b");
        unordered.left_join_and_select("entries", "e").offset(2).limit(1);
        const auto pk_page = co_await unordered.get_many();
        EXPECT_TRUE(pk_page.size() == 1U && pk_page[0].get<"tenant">() == 2 && pk_page[0].get<"id">() == 1 && pk_page[0].get<"entries">().size() == 2U);

        // 4. get_first and get_scalar respect limit(0) and offset/limit bounds on plain & joined builders.
        auto bounded = baskets.query_builder("b");
        bounded.order_by(db_column<live_basket, "tenant">()).add_order_by(db_column<live_basket, "id">()).offset(1).limit(0);
        EXPECT_TRUE((co_await bounded.get_many()).empty());
        EXPECT_FALSE((co_await bounded.get_first()).has_value());
        EXPECT_FALSE((co_await baskets.find_first({.offset_ = 1, .limit_ = 0})).has_value());
        bounded.limit(2);
        const auto first = co_await bounded.get_first();
        EXPECT_TRUE(first && first->get<"tenant">() == 1 && first->get<"id">() == 2);
        bounded.select({"id"}).limit(0);
        EXPECT_FALSE((co_await bounded.get_scalar<std::int64_t>()).has_value());
        bounded.limit(2);
        EXPECT_EQ(co_await bounded.get_scalar<std::int64_t>(), std::optional<std::int64_t>(2));

        auto bgraph = baskets.query_builder("b");
        bgraph.left_join_and_select("entries", "e").order_by(db_column<live_basket, "tenant">()).add_order_by(db_column<live_basket, "id">()).offset(2).limit(0);
        EXPECT_TRUE((co_await bgraph.get_many()).empty());
        EXPECT_FALSE((co_await bgraph.get_first()).has_value());
        bgraph.limit(2);
        const auto fg = co_await bgraph.get_first();
        EXPECT_TRUE(fg && fg->get<"tenant">() == 2 && fg->get<"id">() == 1 && fg->get<"entries">().size() == 2U);
    });
}

TEST_P(repository_live_test, select_in_transactions_cancellation_suffix_m2m_and_batching) {
    exercise([](db_client& client) -> task<void> {
        const auto db = client.executor();
        // 1. Select-IN must see transaction-local inserts; rollback and cancellation.
        co_await db.in_transaction([](db_transaction& tx) -> task<void> {
            (void)co_await tx.execute("INSERT INTO repo_live_entries VALUES (1,14,2,9)");
            const auto b = co_await tx.with_options({}).repository<live_basket>().query_builder().preload<"entries">().where((db_column<live_basket, "tenant">() == 1) && (db_column<live_basket, "id">() == 2)).get_first();
            EXPECT_TRUE(b && b->get<"entries">().size() == 1U && b->get<"entries">()[0].get<"id">() == 14);
            co_await tx.rollback();
        });
        EXPECT_EQ(co_await db.repository<live_entry>().count(), 6U);

        stop_source stop;
        auto cancelled_op = db.with_options({.stop_token_ = stop.token()}).repository<live_basket>().query_builder().preload<"entries">().get_many();
        stop.request_stop();
        bool cancelled = false;
        try {
            (void)co_await std::move(cancelled_op);
        } catch (const db_error& e) {
            cancelled = e.code() == backend_error_code::cancelled;
        }
        EXPECT_TRUE(cancelled);

        // 2. Invalid suffix preserves prior graph; pending task snapshots relations against later builder mutation.
        auto suffix_q = db.repository<live_basket>().query_builder();
        suffix_q.where(db_column<live_basket, "tenant">() == 2).order_by(db_column<live_basket, "id">());
        EXPECT_THROW(suffix_q.preload({"entries.unknown"}), std::invalid_argument);
        const auto plain = co_await suffix_q.get_first();
        EXPECT_TRUE(plain && !plain->is_present<"entries">());
        suffix_q.preload({"entries"});
        EXPECT_THROW(suffix_q.preload({"entries.basket", "missing"}), std::invalid_argument);
        auto pending = suffix_q.get_raw_and_entities();
        suffix_q.preload<"entries.basket">().limit(0);
        const auto [snap_baskets, snap_raw] = co_await std::move(pending);
        EXPECT_EQ(snap_raw.size(), 2U);
        EXPECT_EQ(snap_baskets.size(), 2U);
        if (!snap_baskets.empty()) {
            const auto& e = snap_baskets[0].get<"entries">();
            EXPECT_TRUE(e.size() == 2U && !e[0].is_present<"basket">());
        }

        // 3. M:N junction keys do not shadow target columns and honor soft-delete / with_deleted.
        (void)co_await db.execute("CREATE TEMPORARY TABLE repo_live_labels (id BIGINT PRIMARY KEY, __ruvia_m2m_0 VARCHAR(32), __ruvia_column_0 BIGINT)");
        (void)co_await db.execute("CREATE TEMPORARY TABLE repo_live_links (basket_tenant BIGINT, basket_id BIGINT, label_id BIGINT)");
        (void)co_await db.execute("INSERT INTO repo_live_labels VALUES (1,'active',NULL), (2,'removed',1)");
        (void)co_await db.execute("INSERT INTO repo_live_links VALUES (1,1,2), (1,1,1), (2,1,1)");
        auto m2m = db.repository<tagged_basket>().query_builder();
        m2m.preload<"labels.baskets">().where(db_column<tagged_basket, "id">() == 1).order_by(db_column<tagged_basket, "tenant">());
        const auto tagged = co_await m2m.get_many();
        EXPECT_EQ(tagged.size(), 2U);
        for (const auto& b : tagged) {
            const auto& labels = b.get<"labels">();
            EXPECT_TRUE(labels.size() == 1U && labels[0].get<"__ruvia_m2m_0">() == "active" && labels[0].get<"baskets">().size() == 2U);
        }
        const auto with_del = co_await m2m.with_deleted().get_first();
        EXPECT_TRUE(with_del && with_del->get<"labels">().size() == 2U && with_del->get<"labels">()[1].get<"__ruvia_m2m_0">() == "removed");

        // 4. Composite-key batching (>500 rows) and independent ownership of nested results.
        std::vector<live_basket> big_b(501);
        std::vector<live_entry> big_e(501);
        for (std::size_t i = 0; i < big_b.size(); ++i) {
            const auto id = static_cast<std::int64_t>(i);
            big_b[i].set<"tenant">(3).set<"id">(id).set<"label">("batch");
            big_e[i].set<"tenant">(3).set<"id">(id).set<"basket_id">(id).set<"rank">(1);
        }
        (void)co_await db.repository<live_basket>().insert(big_b);
        (void)co_await db.repository<live_entry>().insert(big_e);
        auto batch_q = db.repository<live_entry>().query_builder();
        batch_q.preload<"basket.entries">().order_by(db_column<live_entry, "tenant">()).add_order_by(db_column<live_entry, "id">());
        auto [rows, total] = co_await batch_q.get_many_and_count();
        EXPECT_EQ(total, 507U);
        EXPECT_EQ(rows.size(), 507U);
        if (rows.size() == 507U) {
            EXPECT_TRUE(rows[5].is_null<"basket">());
            for (const auto& row : rows) {
                if (row.is_null<"basket_id">()) {
                    continue;
                }
                const auto& owner = row.get<"basket">();
                EXPECT_EQ(owner.get<"tenant">(), row.get<"tenant">());
                EXPECT_EQ(owner.get<"id">(), row.get<"basket_id">());
                EXPECT_TRUE(std::ranges::any_of(owner.get<"entries">(), [&](const live_entry& c) {
                    return c.get<"id">() == row.get<"id">() && c.get<"tenant">() == row.get<"tenant">();
                }));
            }
            rows[0].ensure<"basket">().set<"label">("changed");
            EXPECT_TRUE(rows[1].get<"basket">().is_null<"label">());
        }
    });
}

TEST_P(repository_live_test, macro_free_hosts_composite_save_and_typed_returning) {
#ifdef RUVIA_ENABLE_POSTGRESQL
    const bool is_pg = GetParam() == db_driver::postgresql;
#endif
    exercise([&](db_client& client) -> task<void> {
        auto db = client.executor();
        // 1. Macro-free CRTP entity/projection hosts (both PostgreSQL & MariaDB).
        auto baskets = db.repository<composed_basket>();
        composed_basket created;
        created.set<"tenant">(3).set<"id">(1).set<"label">("three-one");
        EXPECT_EQ((co_await baskets.insert(created)).affected_rows(), 1U);
        auto graph = baskets.query_builder("b");
        graph.left_join_and_select("entries", "e").left_join_and_select("e.basket", "owner").where(db_column<composed_basket, "tenant">() == 2).order_by(db_column<composed_basket, "id">()).add_order_by(db_column<composed_entry, "id">("e"));
        const auto joined = co_await graph.get_many();
        EXPECT_TRUE(joined.size() == 2U && joined[0].get<"entries">().size() == 2U && joined[0].get<"entries">()[0].get<"basket">().has_value<"label">() && joined[0].get<"entries">()[0].get<"basket">().get<"label">() == "two-one" && joined[1].get<"entries">().size() == 1U);
        auto card_q = baskets.query_builder("b");
        card_q.select({"id", "label"}).where(db_column<composed_basket, "tenant">() == 3);
        const auto card = co_await card_q.get_first<composed_card>();
        EXPECT_TRUE(card && card->has_value<"label">() && card->get<"label">() == "three-one");

#ifdef RUVIA_ENABLE_POSTGRESQL
        if (!is_pg) {
            co_return;
        }
        // 2. Composite-key conflict UPDATE returning defaults, mixed new+existing rows, and 21000 duplicate rejection.
        (void)co_await db.execute("CREATE TEMPORARY TABLE repo_live_saved_items (tenant BIGINT DEFAULT 1, id BIGINT GENERATED BY DEFAULT AS IDENTITY, label TEXT NOT NULL DEFAULT 'default', revision BIGINT NOT NULL DEFAULT 1, label_size BIGINT GENERATED ALWAYS AS (length(label)) STORED, PRIMARY KEY (tenant, id))");
        auto repo = db.repository<live_saved_item>();
        const auto make_key = [](std::int64_t tenant) {
            live_saved_item item;
            item.set<"tenant">(tenant).set<"id">(9);
            return item;
        };
        const std::array<borrowed_text, 2> pk_target{"tenant", "id"};
        db_updates no_op;
        no_op.set("tenant", db_column<live_saved_item, "tenant">().to_expr()).set("revision", db_column<live_saved_item, "revision">().to_expr());
        const db_conflict_options upsert_ret = db_do_update{db_conflict_columns{pk_target}, {.updates_ = no_op}};
        const auto def = co_await repo.insert_builder(live_saved_item{}).on_conflict(upsert_ret).returning().get_first();
        EXPECT_TRUE(def && def->get<"tenant">() == 1 && def->get<"id">() == 1 && def->get<"label">() == "default" && def->get<"label_size">() == 7);
        auto orig = make_key(3);
        orig.set<"label">("kept");
        EXPECT_EQ((co_await repo.insert(orig)).affected_rows(), 1U);
        const std::array mixed{make_key(4), make_key(3)};
        const auto rows = co_await repo.insert_builder(mixed).on_conflict(upsert_ret).returning().get_many();
        EXPECT_EQ(rows.size(), 2U);
        bool saw_existing = false, saw_new = false;
        for (const auto& r : rows) {
            EXPECT_EQ(r.get<"id">(), 9);
            EXPECT_EQ(r.get<"revision">(), 1);
            if (r.get<"tenant">() == 3) {
                saw_existing = r.get<"label">() == "kept" && r.get<"label_size">() == 4;
            } else if (r.get<"tenant">() == 4) {
                saw_new = r.get<"label">() == "default" && r.get<"label_size">() == 7;
            }
        }
        EXPECT_TRUE(saw_existing && saw_new);
        EXPECT_EQ((co_await repo.upsert(make_key(3), {"tenant", "id"})).affected_rows(), 0U);
        EXPECT_EQ((co_await repo.upsert(make_key(3), db_do_nothing{})).affected_rows(), 0U);
        const std::array dups{make_key(3), make_key(3)};
        try {
            (void)co_await repo.insert_builder(dups).on_conflict(upsert_ret).returning().get_many();
            ADD_FAILURE();
        } catch (const db_error& e) {
            EXPECT_EQ(e.sqlstate(), std::optional<std::string_view>("21000"));
        }

        // 3. Typed RETURNING preserves quoted aliases and NULLs across commit & rollback.
        constexpr fixed_string ins = "INSERT INTO repo_live_baskets (tenant, id, label) VALUES (8, $1, $2) ON CONFLICT DO NOTHING RETURNING id AS \"ItemId\", label AS \"ItemLabel\"";
        constexpr fixed_string upd = "UPDATE repo_live_baskets SET label = $2 WHERE tenant = 8 AND id = $1 RETURNING id AS \"ItemId\", label AS \"ItemLabel\"";
        constexpr fixed_string del = "DELETE FROM repo_live_baskets WHERE tenant = 8 AND id = $1 RETURNING id AS \"ItemId\", label AS \"ItemLabel\"";
        const auto check_ret = [](const db_rows& r, std::optional<std::int64_t> id, std::optional<std::string_view> lbl = {}) {
            const auto cols = r.column_names();
            EXPECT_TRUE(cols.size() == 2U && cols[0] == "ItemId" && cols[1] == "ItemLabel");
            EXPECT_EQ(r.size(), id ? 1U : 0U);
            if (id && !r.empty()) {
                const auto row = r.front();
                EXPECT_EQ(row.at("ItemId").as<std::int64_t>(), id);
                EXPECT_EQ(row.at("ItemLabel").is_null(), !lbl.has_value());
                EXPECT_EQ(row.at("ItemLabel").as<std::string_view>(), lbl);
            }
        };
        for (const std::int64_t id : {1, 2}) {
            co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
                check_ret(co_await tx.query<ins, db_driver::postgresql>(id, ""), id, "");
                check_ret(co_await tx.query<ins, db_driver::postgresql>(id, "ignored"), std::nullopt);
                check_ret(co_await tx.query<upd, db_driver::postgresql>(id + 10, nullptr), std::nullopt);
                check_ret(co_await tx.query<upd, db_driver::postgresql>(id, nullptr), id);
                check_ret(co_await tx.query<del, db_driver::postgresql>(id), id);
                check_ret(co_await tx.query<del, db_driver::postgresql>(id), std::nullopt);
                check_ret(co_await tx.query<ins, db_driver::postgresql>(id, nullptr), id);
                if (id == 1) {
                    co_await tx.commit();
                } else {
                    co_await tx.rollback();
                }
            });
        }
        check_ret(co_await db.query<"SELECT id AS \"ItemId\", label AS \"ItemLabel\" FROM repo_live_baskets WHERE tenant = 8", db_driver::postgresql>(), 1);
#endif
    });
}

INSTANTIATE_TEST_SUITE_P(database, repository_live_test, ::testing::ValuesIn(test::database_drivers), test::database_driver_name);

TEST(Ruvia, db_entity_moves_guard_the_entire_relation_tree) {
    parent root;
    root.set<"id">(1);
    auto& descendant = root.ensure<"children">().emplace_back().ensure<"parent">();
    descendant.set<"id">(2).ensure<"children">().emplace_back().set<"id">(3);
    const auto before = root.clone();
    ASSERT_THROW(descendant = std::move(root), std::invalid_argument);
    EXPECT_EQ(root, before);

    root = std::move(descendant);
    EXPECT_EQ(root.get<"id">(), 2);
    ASSERT_EQ(root.get<"children">().size(), 1U);
    EXPECT_EQ(root.get<"children">().front().get<"id">(), 3);
}

TEST(Ruvia, db_entity_get_or_clones_relations_and_defaults) {
    child item;
    parent fallback;
    fallback.set<"id">(13);
    auto missing = item.get_or<"parent">(fallback);
    missing.set<"id">(99);
    EXPECT_EQ(fallback.get<"id">(), 13);
    EXPECT_FALSE(item.is_present<"parent">());
    item.set_null<"parent">();
    const auto null_parent = item.get_or<"parent">(fallback);
    EXPECT_EQ(null_parent.get<"id">(), 13);

    auto& loaded = item.ensure<"parent">();
    loaded.set<"id">(7);
    model_array<child> defaults;
    child sibling;
    sibling.set<"id">(8);
    defaults.push_back(std::move(sibling));
    auto children = loaded.get_or<"children">(defaults);
    ASSERT_EQ(children.size(), 1U);
    children.front().set<"id">(9);
    EXPECT_EQ(defaults.front().get<"id">(), 8);
    auto& originals = loaded.ensure<"children">();
    EXPECT_TRUE(loaded.get_or<"children">(defaults).empty());
    originals.push_back(std::move(children.front()));

    auto copied_parent = item.get_or<"parent">(parent{});
    EXPECT_EQ(copied_parent.get<"id">(), 7);
    auto& copied_children = copied_parent.ensure<"children">();
    ASSERT_EQ(copied_children.size(), 1U);
    copied_children.front().set<"id">(10);
    auto copied_rows = loaded.get_or<"children">(model_array<child>{});
    ASSERT_EQ(copied_rows.size(), 1U);
    EXPECT_EQ(copied_rows.front().get<"id">(), 9);
    copied_rows.front().set<"id">(11);
    EXPECT_EQ(originals.front().get<"id">(), 9);
}

TEST(Ruvia, db_repository_page_preserves_worker_and_client_scope) {
    decltype(auto) io = test::new_test_io_context();
    worker_attachment other(io);
    std::optional<task<db_page<entity_type>>> pending;
    test::with_connected_db_client(test::database_drivers.front(), [&](db_client& client) -> task<void> {
        pending.emplace(client.executor().repository<entity_type>().page(2, 3));
        EXPECT_THROW((void)other.worker().submit(std::move(*pending)), std::logic_error);
        EXPECT_TRUE(pending->valid());
        co_return;
    });
    test::retire_backend_attachment(other);
    ASSERT_TRUE(pending);
    EXPECT_FALSE(pending->valid());
}

TEST(Ruvia, db_page_total_pages_rounds_without_unsigned_overflow) {
    constexpr auto max = (std::numeric_limits<std::uint64_t>::max)();
    db_page<entity_type> page{.total_ = max, .page_ = max / 2, .page_size_ = 2};
    EXPECT_EQ(page.total_pages(), max / 2 + 1);
    EXPECT_TRUE(page.has_next());
    page.page_size_ = max;
    EXPECT_EQ(page.total_pages(), 1U);
    page.page_size_ = 1;
    EXPECT_EQ(page.total_pages(), max);
    page.total_ = 0;
    EXPECT_EQ(page.total_pages(), 0U);
    page.page_size_ = 0;
    EXPECT_EQ(page.total_pages(), 0U);
}

TEST(Ruvia, db_repository_dto_validation_wildcards_and_cte_rules) {
    const auto driver = test::database_drivers.front();
    test::with_connected_db_client(driver, [](db_client& client) -> task<void> {
        auto repo = client.executor().repository<entity_type>();
        // 1. Computed DTO projection owns expression sources; rejects entity mapping and invalid/duplicate selects.
        auto dto_qb = repo.query_builder("i");
        {
            const db_order_term win_order[]{{db_expr::table_column("i", "id")}};
            auto lbl = db_expr::call("concat", {db_expr::table_column("i", "name"), db_expr::value(std::string(200, 'x'))});
            dto_qb.select({{"id"}, {"label", lbl}, {"rank", db_expr::call("row_number").over({.order_by_ = win_order})}});
        }
        const auto dto_stmt = dto_qb.compile();
        EXPECT_NE(dto_stmt.sql().find(driver == db_driver::postgresql ? "\"row_number\"() OVER (ORDER BY" : "row_number() OVER (ORDER BY"), std::string_view::npos);
        EXPECT_EQ(dto_stmt.params().size(), 1U);
        (void)dto_qb.get_many<item_summary>();
        (void)dto_qb.get_first<item_summary>();
        (void)dto_qb.get_many_and_count<item_summary>();
        EXPECT_THROW((void)dto_qb.get_many(), std::exception);

        auto partial = repo.query_builder();
        partial.select({{"name"}});
        (void)partial.get_many();
        EXPECT_THROW(partial.select({{"missing"}}), std::exception);
        EXPECT_THROW(partial.select({{"id"}, {"id"}}), std::exception);

        // 2. Empty updates & mutation CTEs in hydrated relation queries rejected at every entry point.
        const auto cond = db_column<entity_type, "id">() == 1;
        const entity_type empty_patch;
        auto upd = repo.update_builder();
        EXPECT_THROW(upd.set(empty_patch), std::exception);
        EXPECT_THROW(upd.set(std::span<const db_assignment>{}), std::exception);
        EXPECT_THROW((void)repo.update(cond, empty_patch), std::exception);
        EXPECT_THROW((void)repo.update(cond, std::span<const db_assignment>{}), std::exception);

        auto parents = client.executor().repository<parent>();
        auto hydrated = parents.query_builder("p");
        hydrated.left_join_and_select("children", "c").with("read_src", parents.query_builder("r"));
        auto mut = parents.delete_builder();
        mut.where(db_column<parent, "id">() == 1).returning();
        auto nested = parents.query_builder("changed");
        nested.with("deleted", mut).from_cte("deleted");
        EXPECT_THROW(hydrated.with("m", mut), std::exception);
        EXPECT_THROW(hydrated.with("m", mut.query()), std::exception);
        EXPECT_THROW(hydrated.with("n", nested), std::exception);

        // 3. Wildcard CTE projection owns qualifier, compiles across dialects, and rejects bad selections cleanly.
        auto wc = repo.query_builder("samples");
        {
            db_query src;
            src.select(db_selection::star()).from("measurements");
            std::string qual("samples");
            wc.with("samples", src).from_cte("samples").select({db_selection::star(qual), db_expr::value(5).as("rank")});
            qual.assign("destroyed");
        }
        const auto pg_s = wc.compile();
        EXPECT_EQ(pg_s.sql(), R"(WITH "samples" AS (SELECT * FROM "measurements") SELECT "samples".*, $1 AS "rank" FROM "samples" AS "samples")");
        EXPECT_THROW(wc.add_select(db_expr::value(6), "rank"), std::exception);
        EXPECT_THROW(wc.select({db_selection{}}), std::exception);
        EXPECT_THROW(wc.select({db_expr::value(1).as("")}), std::exception);
        const auto unchanged = wc.compile();
        EXPECT_EQ(unchanged.sql(), pg_s.sql());
        auto ins = repo.insert_builder();
        ins.insert_from({"id", "name"}, wc);
        EXPECT_THROW(ins.insert_from({"id", "unknown"}, wc), std::exception);
        co_return;
    });
}

#ifdef RUVIA_ENABLE_POSTGRESQL
using nullable_text_array = std::vector<std::optional<std::string>>;
RUVIA_MODEL(array_entity, RUVIA_DB_TABLE("array_items"), RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK), RUVIA_REQUIRED_FIELD(values, model_array<std::optional<std::string>>));
RUVIA_MODEL(array_projection, RUVIA_REQUIRED_FIELD(values, model_array<std::optional<std::string>>));
RUVIA_MODEL(archive_type, RUVIA_DB_TABLE("archive"), RUVIA_REQUIRED_FIELD(id, std::int64_t), RUVIA_REQUIRED_FIELD(name, std::string));

TEST(Ruvia, db_repository_pg_scalar_array_wildcard_and_error_decoding) {
    const std::string long_a(192, 'a'), long_b(256, 'b');
    const std::string arr_txt = std::string("{\"") + long_b + "\",NULL,\"NULL\",\"comma,quote\\\"slash\\\\\",\"\"}";
    test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::idle,
        {
            {.column_ = "name", .rows_ = {long_a}},
            {.column_ = "name", .rows_ = {long_a, long_b}},
            {.column_ = "name", .rows_ = {long_b}, .command_ = "UPDATE 1"},
            {.column_ = "name", .rows_ = {long_b, long_a}, .command_ = "DELETE 2"},
            {.column_ = "name", .rows_ = {}},
            {.column_ = "values", .rows_ = {arr_txt}},
            {.column_ = "values", .rows_ = {arr_txt, "{}"}},
            {.column_ = "values", .rows_ = {arr_txt}},
            {.column_ = "values", .rows_ = {arr_txt}},
            {.column_ = "values", .rows_ = {arr_txt}},
            {.columns_ = {"name", "rank", "unmapped"}, .values_ = {{"Ada", "7", "extra"}}},
            {.columns_ = {"name", "rank", "unmapped"}, .values_ = {{"Grace", "8", "raw"}}},
            {.columns_ = {"id", "name", "rank"}, .values_ = {{"9", "Linus", "6"}}},
            {.columns_ = {"name"}, .values_ = {{"missing-rank"}}},
            {.columns_ = {"name", "name", "rank"}, .values_ = {{"first", "second", "7"}}},
            {.column_ = "label", .rows_ = {"Solo"}},
            {.column_ = "id", .rows_ = {"7"}},
            {.column_ = "id", .rows_ = {"1"}},
        });
    test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
        auto repo = connected.executor().repository<entity_type>();
        // 1. Owned scalars across reads, returning, and reused connection.
        auto read = repo.query_builder("i");
        read.select({"name"});
        const auto s_one = co_await read.get_scalar<std::string>();
        const auto s_many = co_await read.get_scalars<std::string>();
        auto upd = repo.update_builder();
        upd.set(db_column<entity_type, "name">().set(long_b)).where(db_column<entity_type, "id">() == 1).returning({"name"});
        const auto r_one = co_await upd.get_scalar<std::string>();
        auto del = repo.delete_builder();
        del.where(db_column<entity_type, "id">() > 0).returning({"name"});
        const auto r_many = co_await del.get_scalars<std::string>();
        EXPECT_FALSE((co_await read.get_scalar<std::string>()).has_value());
        EXPECT_TRUE(s_one && *s_one == long_a);
        EXPECT_TRUE(s_many.size() == 2U && s_many[0] == long_a && s_many[1] == long_b);
        EXPECT_TRUE(r_one && *r_one == long_b);
        EXPECT_TRUE(r_many.size() == 2U && r_many[0] == long_b && r_many[1] == long_a);

        // 2. Owned array decoding across scalar/entity/projection + NULL in non-nullable array rejected.
        auto arr_qb = connected.executor().repository<array_entity>().query_builder("a");
        arr_qb.select({"values"});
        const auto a_one = co_await arr_qb.get_scalar<nullable_text_array>();
        const auto a_many = co_await arr_qb.get_scalars<nullable_text_array>();
        const auto a_ent = co_await arr_qb.get_first();
        const auto a_proj = co_await arr_qb.get_first<array_projection>();
        const nullable_text_array expected{long_b, std::nullopt, "NULL", "comma,quote\"slash\\", ""};
        model_array<std::optional<std::string>> expected_model;
        expected_model.emplace_back(std::in_place, long_b);
        expected_model.emplace_back(std::nullopt);
        expected_model.emplace_back(std::in_place, "NULL");
        expected_model.emplace_back(std::in_place, "comma,quote\"slash\\");
        expected_model.emplace_back(std::in_place, "");
        EXPECT_TRUE(a_one && *a_one == expected);
        EXPECT_TRUE(a_many.size() == 2U && a_many[0] == expected && a_many[1].empty());
        EXPECT_TRUE(a_ent && a_ent->get<"values">() == expected_model);
        EXPECT_TRUE(a_proj && a_proj->get<"values">().size() == 5U && *a_proj->get<"values">()[0] == long_b && !a_proj->get<"values">()[1].has_value());
        try {
            (void)co_await arr_qb.get_scalar<std::vector<std::string>>();
            ADD_FAILURE();
        } catch (const conversion_error& e) {
            EXPECT_EQ(e.code(), conversion_error::code_type::invalid_format);
        }

        // 3. Wildcard decoding, returning DTO, partial projection, add_select duplicates, and conversion errors.
        auto make_wc = [&] {
            db_query src;
            src.select(db_selection::star()).from("measurements");
            auto b = repo.query_builder("samples");
            b.with("samples", src).from_cte("samples").select({db_selection::star("samples")}).add_select(db_expr::value(7), "rank");
            return b;
        };
        auto wc = make_wc();
        const auto wc_many = co_await wc.get_many<entity_with_rank>();
        EXPECT_TRUE(wc_many.size() == 1U && !wc_many[0].is_present<"id">() && wc_many[0].get<"name">() == "Ada" && wc_many[0].get<"rank">() == 7);
        const auto [wc_ent, wc_raw] = co_await wc.get_raw_and_entities();
        EXPECT_TRUE(wc_ent.size() == 1U && wc_ent[0].get<"name">() == "Grace" && wc_raw.size() == 1U && wc_raw[0].at("unmapped").raw_text() == "raw");
        auto del_ret = repo.delete_builder("d");
        del_ret.where(db_column<entity_type, "id">() == 9).returning({db_selection::star("d"), db_expr::value(6).as("rank")});
        const auto del_dto = co_await del_ret.get_first<entity_with_rank>();
        EXPECT_TRUE(del_dto && del_dto->get<"id">() == 9 && del_dto->get<"name">() == "Linus" && del_dto->get<"rank">() == 6);
        try {
            (void)co_await wc.get_first<entity_with_rank>();
            ADD_FAILURE();
        } catch (const conversion_error& e) {
            EXPECT_EQ(e.code(), conversion_error::code_type::missing_column);
        }
        try {
            (void)co_await wc.get_many<entity_with_rank>();
            ADD_FAILURE();
        } catch (const conversion_error& e) {
            EXPECT_EQ(e.code(), conversion_error::code_type::invalid_format);
        }

        auto sel_qb = repo.query_builder("i");
        sel_qb.select({{"label", db_expr::table_column("i", "name")}});
        const auto solo = co_await sel_qb.get_first<item_summary>();
        EXPECT_TRUE(solo && solo->get<"label">() == "Solo" && !solo->is_present<"id">() && !solo->is_present<"rank">());

        auto add_qb = repo.query_builder("i");
        add_qb.select({"id"}).add_select(db_column<entity_type, "name">("i"), "label");
        EXPECT_THROW(add_qb.add_select({"id"}), std::exception);
        EXPECT_THROW(add_qb.add_select(db_expr::value(1), "label"), std::exception);
        EXPECT_THROW((void)add_qb.get_many(), std::exception);
        try {
            (void)co_await add_qb.get_first<item_summary>();
            ADD_FAILURE();
        } catch (const conversion_error& e) {
            EXPECT_EQ(e.code(), conversion_error::code_type::missing_column);
        }

        auto rel_qb = connected.executor().repository<parent>().query_builder("p");
        rel_qb.inner_join_and_select("children", "c");
        try {
            (void)co_await rel_qb.get_many();
            ADD_FAILURE();
        } catch (const conversion_error& e) {
            EXPECT_EQ(e.code(), conversion_error::code_type::missing_column);
        }
    });
}

TEST(Ruvia, db_repository_pg_builders_joins_ctes_writes_and_cancellation) {
    test::with_connected_db_client(db_driver::postgresql, [](db_client& client) -> task<void> {
        // 1. Relation join alias validation and alias/relation-name ambiguity rejection.
        auto parents = client.executor().repository<parent>();
        auto rel = parents.query_builder("p");
        EXPECT_THROW(rel.left_join("bogus.children", "c"), std::exception);
        EXPECT_THROW(rel.left_join("children", "p"), std::exception);
        rel.left_join("p.children", "c");
        EXPECT_THROW(rel.inner_join("children", "c"), std::exception);
        const auto rel_stmt = rel.compile();
        EXPECT_EQ(rel_stmt.sql(), R"(SELECT "p"."id" FROM "parents" AS "p" LEFT JOIN "children" AS "c" ON ("p"."id" = "c"."parent_id"))");

        auto amb = parents.query_builder("p");
        amb.left_join_and_select("children", "c").left_join_and_select("c.parent", "children");
        EXPECT_THROW(amb.left_join_and_select("children.children", "g"), std::exception);
        amb.left_join_and_select("c.parent.children", "siblings");
        auto shadowed = parents.query_builder("children");
        EXPECT_THROW(shadowed.left_join_and_select("children.parent", "owner"), std::exception);

        // 2. Write CTEs (FOR UPDATE SKIP LOCKED -> UPDATE FROM CTE -> INSERT FROM CTE), lateral joins, grouped param reuse.
        auto repo = client.executor().repository<entity_type>();
        auto arch = client.executor().repository<archive_type>();
        auto ins = arch.insert_builder();
        {
            auto cand = repo.query_builder("c");
            cand.where(db_column<entity_type, "name">() == "pending").order_by(db_column<entity_type, "id">().asc()).limit(10).lock({.mode_ = db_row_lock::update, .wait_ = db_row_lock_wait::skip_locked});
            auto claim = repo.update_builder("t");
            pg_write_query_builder(claim).update_from_cte("candidates", "c");
            claim.set(db_column<entity_type, "name">().set(db_expr::value(std::string(200, 'x')))).where(db_expr::table_column("t", "id") == db_expr::table_column("c", "id")).returning();
            auto claimed = repo.query_builder("claimed");
            claimed.from_cte("claimed");
            ins.with("candidates", cand).with("claimed", claim).insert_from({"id", "name"}, claimed).returning();
            auto read = repo.query_builder("r");
            read.with("candidates", cand).with("claimed", claim).from_cte("claimed");
            EXPECT_THROW((void)read.get_many_and_count(), std::exception);
            EXPECT_THROW((void)read.get_count(), std::exception);
            EXPECT_THROW((void)read.subquery(), std::exception);
            EXPECT_THROW(arch.insert_builder().insert_from({"id"}, claimed), std::exception);
        }
        const auto claim_stmt = ins.compile();
        EXPECT_NE(claim_stmt.sql().find("FOR UPDATE SKIP LOCKED"), std::string_view::npos);
        EXPECT_NE(claim_stmt.sql().find(R"(INSERT INTO "archive" ("id", "name") SELECT "claimed"."id", "claimed"."name" FROM "claimed" AS "claimed" RETURNING "archive"."id", "archive"."name")"), std::string_view::npos);
        EXPECT_EQ(claim_stmt.params().size(), 3U);

        // 3. Correlated lateral joins on read & write builders + MariaDB rejection + grouped parameter reuse.
        auto lat_r = repo.query_builder("i");
        auto lat_w = repo.update_builder("i");
        pg_write_query_builder(lat_w).update_from_cte("incoming", "n");
        lat_w.set(db_column<entity_type, "name">().set("changed")).where(db_column<entity_type, "id">() > 8);
        {
            db_query cte, src;
            cte.values({db_expr::value(2)});
            const borrowed_text cte_cols[]{"id"};
            lat_r.with("bounds", cte, {.columns_ = cte_cols});
            lat_w.with("incoming", cte, {.columns_ = cte_cols});
            src.select(db_expr::table_column("s", "id")).from("samples", "s").where(db_expr::table_column("s", "owner_id") == db_expr::table_column("i", "id")).and_where(db_expr::table_column("s", "score") > 3);
            const pg_source_column cols[]{{.name_ = "sample_id"}};
            pg_query_builder(lat_r).join(pg_join_type::left, src, "m", db_column<entity_type, "id">() == db_expr::table_column("m", "sample_id"), {.lateral_ = true, .columns_ = cols});
            pg_write_query_builder(lat_w).join(pg_join_type::inner, src, "m", db_expr::table_column("n", "id") == db_expr::table_column("m", "sample_id"), {.lateral_ = true, .columns_ = cols});
            src.where(db_expr::value(false));
        }
        const auto lr_s = lat_r.compile();
        EXPECT_NE(lr_s.sql().find("LEFT JOIN LATERAL"), std::string_view::npos);
        EXPECT_EQ(lr_s.params().size(), 2U);
        const auto lw_s = lat_w.compile();
        EXPECT_NE(lw_s.sql().find("INNER JOIN LATERAL"), std::string_view::npos);
        EXPECT_EQ(lw_s.params().size(), 4U);
        db_query lat_probe;
        lat_probe.select(db_selection::star()).from("items").where(lat_r.exists());
        EXPECT_THROW((void)lat_probe.compile(db_driver::mariadb), std::exception);
        db_query dml;
        dml.delete_from("samples").returning({db_expr::column("id")});
        EXPECT_THROW(lat_r.left_join(dml, "bad"), std::exception);

        auto grp = repo.query_builder("i");
        {
            db_query x;
            const auto bucket = (db_expr::table_column("i", "id") + 3).expression(x);
            grp.select({{"id", bucket}}).group_by({bucket}).having(db_expr(bucket) > 10);
        }
        const auto grp_s = grp.compile();
        EXPECT_EQ(grp_s.sql(), R"(SELECT ("i"."id" + $1) AS "id" FROM "items" AS "i" GROUP BY ("i"."id" + $1) HAVING (("i"."id" + $1) > $2))");
        EXPECT_EQ(grp_s.params().size(), 2U);

        // 4. Public .query() snapshot ownership, values_builder IN/NOT IN, returning validation, repeated set last-wins, duplicate upsert updates.
        db_query outer;
        entity_type e;
        e.set<"id">(1).set<"name">("new");
        auto ins_b = repo.insert_builder(e);
        ins_b.returning({"id"});
        outer.with("inserted", ins_b.query());
        e.set<"name">("mutated");
        ins_b.values(e);
        auto del_b = repo.delete_builder("d");
        del_b.where(db_column<entity_type, "id">() == 3).returning({"id"});
        outer.with("removed", del_b.query());
        auto unbounded = repo.delete_builder();
        EXPECT_THROW(outer.with("unsafe", unbounded.query()), std::exception);
        EXPECT_THROW((void)(db_column<entity_type, "id">().in(del_b.query())), std::exception);
        outer.select(db_selection::star("inserted")).from("inserted");
        const auto lit = outer.compile(db_driver::postgresql, db_parameter_mode::literal);
        EXPECT_NE(lit.sql().find("VALUES (1, E'new')"), std::string_view::npos);
        EXPECT_EQ(lit.sql().find("mutated"), std::string_view::npos);

        auto bad_ret = repo.insert_builder(e);
        bad_ret.returning();
        EXPECT_THROW((void)bad_ret.get_many<item_summary>(), std::exception);
        auto rep_upd = repo.update_builder();
        rep_upd.set({{"id", db_expr::value(1)}, {"id", db_expr::value(2)}}).where(db_column<entity_type, "id">() == 1);
        const auto rep_sql = rep_upd.query().compile(db_driver::postgresql, db_parameter_mode::literal);
        EXPECT_NE(rep_sql.sql().find(R"(SET "id" = 2)"), std::string_view::npos);
        EXPECT_EQ(rep_sql.sql().find(R"(SET "id" = 1)"), std::string_view::npos);
        const std::array<borrowed_text, 1> conflicts{"id"};
        db_updates dup_set;
        dup_set.set("name", db_expr::excluded("name")).set("name", db_expr::value("duplicate"));
        EXPECT_THROW((void)repo.upsert(e, conflicts, {.updates_ = dup_set}), std::invalid_argument);

        // 5. Pre-cancelled write CTE operation releases input snapshots cleanly.
        stop_source stop;
        stop.request_stop();
        auto c_repo = client.executor().with_options({.stop_token_ = stop.token()}).repository<entity_type>();
        auto op = [&] {
            auto u = c_repo.update_builder();
            u.set(db_column<entity_type, "name">().set(db_expr::value(std::string(300, 'v')))).where(db_expr::column("id").is_distinct_from(1)).returning();
            auto o = c_repo.query_builder("u");
            o.with("u", u).from_cte("u");
            return o.get_many();
        }();
        bool cancelled = false;
        try {
            (void)co_await std::move(op);
        } catch (const db_error& err) {
            cancelled = err.code() == backend_error_code::cancelled;
        }
        EXPECT_TRUE(cancelled);
    });
}
#endif

}  // namespace db_repository_test
