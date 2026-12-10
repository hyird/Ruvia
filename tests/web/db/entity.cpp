#include <algorithm>
#include <array>
#include <barrier>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <initializer_list>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <asio/io_context.hpp>
#include <gtest/gtest.h>

#include "backend_client_fixture.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/db_entity.h"
#include "ruvia/db_entity_codec.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_migration.h"
#include "ruvia/db_pg.h"
#include "ruvia/db_query.h"
#include "ruvia/db_repository.h"
#include "ruvia/entity_storage.h"
#include "ruvia/event_loop.h"
#include "ruvia/http_date.h"
#include "ruvia/http_server.h"
#include "ruvia/model_json.h"
#include "ruvia/router.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_scope.h"
#include "ruvia/worker_signal.h"
#include "worker_task_fixture.h"

namespace db_entity_fixture {

RUVIA_DB_ENTITY(entity, "users", ruvia::db_column<ruvia::fixed_string{"id"}, int>, ruvia::db_column<ruvia::fixed_string{"name"}, std::string, ruvia::db_column_options{.nullable_ = true}>);

RUVIA_DB_ENTITY(owned_type, "owned", ruvia::db_column<"text", ruvia::string>, ruvia::db_column<"values", std::vector<std::optional<std::string>>>);

RUVIA_DB_ENTITY(string_array_entity, "string_arrays", ruvia::db_column<"values", std::vector<std::string>>);

RUVIA_DB_ENTITY(owned_container_entity, "owned_containers", ruvia::db_column<"text", std::string>, ruvia::db_column<"values", std::vector<std::string>>);

RUVIA_DB_ENTITY(numeric_input_entity, "numeric_input", ruvia::db_column<"signed_value", std::int32_t, ruvia::db_column_options{.nullable_ = true}>, ruvia::db_column<"unsigned_value", std::uint32_t, ruvia::db_column_options{.nullable_ = true}>, ruvia::db_column<"real_value", float, ruvia::db_column_options{.nullable_ = true}>, ruvia::db_column<"values", std::vector<std::int32_t>>, ruvia::db_column<"optional_values", std::vector<std::optional<std::int32_t>>>, ruvia::db_column<"real_values", std::vector<float>>);

template <typename receiver_type>
concept can_derive_db_options = requires(receiver_type&& receiver) {
    std::forward<receiver_type>(receiver).with_options(ruvia::operation_options{});
};
template <typename receiver_type>
concept has_db_close = requires(receiver_type& receiver) { receiver.close(); };

static_assert(can_derive_db_options<ruvia::db_transaction&>);
static_assert(!can_derive_db_options<const ruvia::db_transaction&>);
static_assert(!can_derive_db_options<ruvia::db_transaction>);
static_assert(can_derive_db_options<const ruvia::db_transaction_operations&>);
static_assert(can_derive_db_options<ruvia::db_transaction_operations>);
static_assert(!has_db_close<ruvia::db_client>);
static_assert(has_db_close<ruvia::db_stream_result>);

TEST(Ruvia, db_entity_tracks_unset_null_and_value_states) {
    entity entity;
    EXPECT_TRUE(!entity.is_set<"id">());
    entity.set<"id">(7);
    EXPECT_TRUE(entity.is_set<"id">());
    EXPECT_EQ(entity.get<"id">(), 7);
    const auto& const_entity = entity;
    EXPECT_EQ(const_entity.get<"id">(), 7);
    entity.set_null<"name">();
    EXPECT_TRUE(entity.is_null<"name">());
    entity.reset<"id">();
    EXPECT_TRUE(!entity.is_set<"id">());
    EXPECT_EQ(entity::table_name(), std::string_view("users"));
    EXPECT_EQ(entity::column_index<"name">(), std::size_t{1});
}

TEST(Ruvia, db_entity_numeric_overflow_preserves_value_null_and_unset) {
    const auto above_signed = static_cast<std::int64_t>((std::numeric_limits<std::int32_t>::max)()) + 1;
    const auto below_signed = static_cast<std::int64_t>((std::numeric_limits<std::int32_t>::min)()) - 1;
    const auto above_unsigned = static_cast<std::uint64_t>((std::numeric_limits<std::uint32_t>::max)()) + 1;
    for (int state = 0; state != 3; ++state) {
        numeric_input_entity value;
        if (state == 1) {
            value.set_null<"signed_value">().set_null<"unsigned_value">().set_null<"real_value">();
        } else if (state == 2) {
            value.set<"signed_value">(7).set<"unsigned_value">(9).set<"real_value">(1.5);
        }
        const auto check_rejected = [&](auto assign) {
            bool rejected = false;
            try {
                assign();
            } catch (const std::out_of_range&) {
                rejected = true;
            }
            EXPECT_TRUE(rejected);
        };
        check_rejected([&] {
            value.set<"signed_value">(above_signed);
        });
        check_rejected([&] {
            value.set<"signed_value">(below_signed);
        });
        check_rejected([&] {
            value.set<"signed_value">((std::numeric_limits<std::uint64_t>::max)());
        });
        check_rejected([&] {
            value.set<"unsigned_value">(-1);
        });
        check_rejected([&] {
            value.set<"unsigned_value">(above_unsigned);
        });
        check_rejected([&] {
            value.set<"real_value">((std::numeric_limits<double>::max)());
        });
        check_rejected([&] {
            value.set<"real_value">(-(std::numeric_limits<double>::max)());
        });
        EXPECT_EQ(value.is_set<"signed_value">(), state != 0);
        EXPECT_EQ(value.is_set<"unsigned_value">(), state != 0);
        EXPECT_EQ(value.is_set<"real_value">(), state != 0);
        EXPECT_EQ(value.is_null<"signed_value">(), state == 1);
        EXPECT_EQ(value.is_null<"unsigned_value">(), state == 1);
        EXPECT_EQ(value.is_null<"real_value">(), state == 1);
        if (state == 2) {
            EXPECT_EQ(value.get<"signed_value">(), 7);
            EXPECT_EQ(value.get<"unsigned_value">(), 9U);
            EXPECT_EQ(value.get<"real_value">(), 1.5F);
        }
    }
}

TEST(Ruvia, db_entity_numeric_arrays_reject_late_overflow_without_partial_replacement) {
    numeric_input_entity value;
    value.set<"values">(std::vector<std::int32_t>({11, 12}));
    value.set<"optional_values">(std::vector<std::optional<std::int32_t>>({11, std::nullopt, 12}));
    value.set<"real_values">(std::vector<float>({1.5F, 2.5F}));
    const auto above_signed = static_cast<std::int64_t>((std::numeric_limits<std::int32_t>::max)()) + 1;
    const auto check_rejected = [&](auto assign) {
        bool rejected = false;
        try {
            assign();
        } catch (const std::out_of_range&) {
            rejected = true;
        }
        EXPECT_TRUE(rejected);
    };
    check_rejected([&] {
        value.set<"values">(std::vector<std::int64_t>({42, above_signed}));
    });
    check_rejected([&] {
        value.set<"optional_values">(std::vector<std::optional<std::int64_t>>({42, std::nullopt, above_signed}));
    });
    check_rejected([&] {
        value.set<"real_values">(std::vector<double>({0.5, (std::numeric_limits<double>::max)()}));
    });
    EXPECT_EQ(value.get<"values">().size(), std::size_t{2});
    EXPECT_EQ(value.get<"values">()[0], 11);
    EXPECT_EQ(value.get<"values">()[1], 12);
    EXPECT_EQ(value.get<"optional_values">().size(), std::size_t{3});
    EXPECT_EQ(*value.get<"optional_values">()[0], 11);
    EXPECT_TRUE(!value.get<"optional_values">()[1]);
    EXPECT_EQ(*value.get<"optional_values">()[2], 12);
    EXPECT_EQ(value.get<"real_values">().size(), std::size_t{2});
    EXPECT_EQ(value.get<"real_values">()[0], 1.5F);
    EXPECT_EQ(value.get<"real_values">()[1], 2.5F);
}

TEST(Ruvia, db_entity_numeric_set_accepts_representable_boundaries_and_scalar_wrappers) {
    numeric_input_entity value;
    const auto minimum = static_cast<std::int64_t>((std::numeric_limits<std::int32_t>::min)());
    const auto maximum = static_cast<std::uint64_t>((std::numeric_limits<std::int32_t>::max)());
    value.set<"signed_value">(minimum);
    EXPECT_EQ(value.get<"signed_value">(), minimum);
    value.set<"signed_value">(maximum);
    EXPECT_EQ(value.get<"signed_value">(), (std::numeric_limits<std::int32_t>::max)());
    value.set<"unsigned_value">(static_cast<std::uint64_t>((std::numeric_limits<std::uint32_t>::max)()));
    EXPECT_EQ(value.get<"unsigned_value">(), (std::numeric_limits<std::uint32_t>::max)());
    value.set<"values">(std::vector<std::int64_t>({minimum, static_cast<std::int64_t>(maximum)}));
    EXPECT_EQ(value.get<"values">()[0], minimum);
    EXPECT_EQ(value.get<"values">()[1], (std::numeric_limits<std::int32_t>::max)());
    value.set<"real_value">(static_cast<double>((std::numeric_limits<float>::max)()));
    EXPECT_EQ(value.get<"real_value">(), (std::numeric_limits<float>::max)());
    value.set<"real_value">(std::numeric_limits<double>::infinity());
    EXPECT_EQ(value.get<"real_value">(), std::numeric_limits<float>::infinity());
    value.set<"real_values">(std::vector<std::int64_t>({-7, 9}));
    EXPECT_EQ(value.get<"real_values">()[0], -7.0F);
    EXPECT_EQ(value.get<"real_values">()[1], 9.0F);
    const auto json = ruvia::to_json(value);
    EXPECT_NE(json.find(R"("real_value":null)"), std::string::npos);
    EXPECT_NE(json.find(R"("real_values":[-7,9])"), std::string::npos);
}

TEST(Ruvia, db_entity_set_owns_nested_values_and_supports_reset) {
    owned_type entity;
    {
        ruvia::string text(std::string(200, 'x'));
        entity.set<"text">(std::move(text));
        std::vector<std::optional<std::string>> values;
        values.emplace_back(std::string(200, 'y'));
        values.emplace_back(std::nullopt);
        entity.set<"values">(std::move(values));
    }
    EXPECT_EQ(std::string_view(entity.get<"text">()), std::string(200, 'x'));
    EXPECT_EQ(std::string_view(*entity.get<"values">()[0]), std::string(200, 'y'));
    entity.reset<"text">();
    entity.reset<"values">();
    EXPECT_FALSE(entity.is_set<"text">());
    EXPECT_FALSE(entity.is_set<"values">());
}

}  // namespace db_entity_fixture

using db_entity_fixture::entity;

#ifdef RUVIA_ENABLE_POSTGRESQL
RUVIA_DB_ENTITY(numeric_decode_entity, "numeric_decode", ruvia::db_column<"id", std::int64_t, ruvia::db_column_options{.primary_key_ = true}>, ruvia::db_column<"ratio", double>, ruvia::db_column<"ratios", std::vector<double>>, ruvia::db_column<"counts", std::vector<std::int64_t>>);

using pg_text_array = std::vector<std::optional<std::string>>;
using pg_bigint_array = std::vector<std::int64_t>;
RUVIA_DB_ENTITY(pg_array_round_trip_entity, "pg_array_round_trip", ruvia::db_column<"id", std::int64_t, ruvia::db_column_options{.primary_key_ = true}>, ruvia::db_column<"texts", pg_text_array, ruvia::db_column_options{.nullable_ = true}>, ruvia::db_column<"numbers", pg_bigint_array>);

TEST(Ruvia, db_postgresql_live_entity_and_scalar_array_round_trip) {
    using namespace ruvia;
    const auto* port_text = std::getenv("RUVIA_PG_ARRAY_PORT");
    if (port_text == nullptr) {
        GTEST_SKIP() << "Set RUVIA_PG_ARRAY_PORT to an isolated PostgreSQL instance (database, user and password: ruvia)";
    }
    const std::string_view port_string(port_text);
    std::uint16_t port = 0;
    const auto [end, error] = std::from_chars(port_string.data(), port_string.data() + port_string.size(), port);
    ASSERT_EQ(error, std::errc{});
    ASSERT_EQ(end, port_string.data() + port_string.size());
    ASSERT_NE(port, 0);

    decltype(auto) attachment_io = test::new_test_io_context();
    event_loop_attachment attachment(attachment_io);
    db_client client(attachment.loop(), {.driver_ = db_driver::postgresql, .port_ = port_number(port), .username_ = "ruvia", .password_ = "ruvia", .tls_ = {.mode_ = client_tls_mode::disabled}, .database_ = "ruvia", .pool_size_per_worker_ = 1});
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        co_await db.in_transaction([](db_transaction& transaction) -> task<void> {
            (void)co_await transaction.execute("CREATE TEMP TABLE pg_array_round_trip (id bigint PRIMARY KEY, texts text[], numbers bigint[] NOT NULL) ON COMMIT DROP");
            auto repository = transaction.repository<pg_array_round_trip_entity>();
            constexpr auto minimum = (std::numeric_limits<std::int64_t>::min)();
            constexpr auto maximum = (std::numeric_limits<std::int64_t>::max)();
            const pg_text_array texts{std::nullopt, "NULL", "null", "", R"(a\"b)", R"(\\)", ",", "{text}", " \t "};
            const pg_bigint_array numbers{minimum, -4294967297LL, 4294967297LL, maximum};
            pg_array_round_trip_entity row;
            row.set<"id">(minimum).set<"texts">(texts).set<"numbers">(numbers);
            EXPECT_EQ((co_await repository.insert(row)).affected_rows(), 1U);
            row.set<"id">(0).set<"texts">(pg_text_array{}).set<"numbers">(pg_bigint_array{});
            EXPECT_EQ((co_await repository.insert(row)).affected_rows(), 1U);
            row.set<"id">(maximum).set_null<"texts">();
            EXPECT_EQ((co_await repository.insert(row)).affected_rows(), 1U);

            auto query = repository.query_builder();
            query.order_by(pg_array_round_trip_entity::column<"id">().asc());
            const auto rows = co_await query.get_many();
            EXPECT_EQ(rows.size(), 3U);
            if (rows.size() == 3) {
                EXPECT_EQ(rows[0].get<"id">(), minimum);
                EXPECT_EQ(rows[0].get<"texts">(), texts);
                EXPECT_EQ(rows[0].get<"numbers">(), numbers);
                EXPECT_FALSE(rows[1].is_null<"texts">());
                EXPECT_TRUE(rows[1].get<"texts">().empty());
                EXPECT_TRUE(rows[1].get<"numbers">().empty());
                EXPECT_TRUE(rows[2].is_null<"texts">());
            }
            query.select({"id"});
            const std::vector<std::int64_t> ids{minimum, 0, maximum};
            EXPECT_EQ(co_await query.get_scalars<std::int64_t>(), ids);
            query.select({"numbers"});
            const std::vector<pg_bigint_array> number_rows{numbers, {}, {}};
            EXPECT_EQ(co_await query.get_scalars<pg_bigint_array>(), number_rows);
            for (const auto id : ids) {
                auto text_query = repository.query_builder();
                text_query.select({"texts"}).where(pg_array_round_trip_entity::column<"id">() == id);
                const auto scalar = co_await text_query.get_scalar<pg_text_array>();
                if (id == minimum) {
                    EXPECT_EQ(scalar, std::optional(texts));
                } else if (id == 0) {
                    EXPECT_EQ(scalar, std::optional(pg_text_array{}));
                } else {
                    EXPECT_FALSE(scalar);
                    const auto raw = co_await text_query.get_raw_many();
                    const auto field = raw.front().at("texts");
                    EXPECT_FALSE(decode_db_field<std::optional<pg_text_array>>(field));
                    try {
                        (void)decode_db_field<pg_text_array>(field);
                        ADD_FAILURE() << "A non-optional array cannot represent SQL NULL";
                    } catch (const conversion_error& exception) {
                        EXPECT_EQ(exception.code(), conversion_error::code_type::unexpected_null);
                    }
                }
            }
            co_await transaction.commit();
        });
    });
}

TEST(Ruvia, db_postgresql_live_prepared_text_array_matches_text_fallback) {
    using namespace ruvia;
    const auto* port_text = std::getenv("RUVIA_PG_ARRAY_PORT");
    if (port_text == nullptr) {
        GTEST_SKIP() << "Set RUVIA_PG_ARRAY_PORT to an isolated PostgreSQL instance (database, user and password: ruvia)";
    }
    const std::string_view port_string(port_text);
    std::uint16_t port = 0;
    const auto [end, error] = std::from_chars(port_string.data(), port_string.data() + port_string.size(), port);
    ASSERT_EQ(error, std::errc{});
    ASSERT_EQ(end, port_string.data() + port_string.size());
    ASSERT_NE(port, 0);

    decltype(auto) attachment_io = test::new_test_io_context();
    event_loop_attachment attachment(attachment_io);
    db_client client(attachment.loop(), {.driver_ = db_driver::postgresql, .port_ = port_number(port), .username_ = "ruvia", .password_ = "ruvia", .tls_ = {.mode_ = client_tls_mode::disabled}, .database_ = "ruvia", .pool_size_per_worker_ = 1});
    // PostgreSQL parses the typed column; the text column keeps the same literal verbatim.
    constexpr std::string_view sql = "SELECT $1::text::text[] AS native_array, $1::text AS text_fallback";
    const auto check = [](const db_rows& rows, const pg_text_array& expected) {
        ASSERT_EQ(rows.size(), 1U);
        const auto& row = rows.front();
        EXPECT_EQ(decode_db_field<pg_text_array>(row.at("native_array")), expected);
        EXPECT_EQ(decode_db_field<pg_text_array>(row.at("text_fallback")), expected);
    };
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        const pg_text_array canonical{std::nullopt, "NULL", "", "a,b"};
        check(co_await db.query(sql, R"({NULL,"NULL","","a,b"})"), canonical);

        const pg_text_array spaced{std::nullopt, "NULL", "", "a,b", "two words", " \t ", " lead ", "end ", "NuLl"};
        check(co_await db.query(sql, "{ \tNuLl , \"NULL\" , \"\" , \"a,b\" , two words , \" \t \" , \\ lead\\  , end\\  , N\\uLl }"), spaced);
        const pg_text_array empty;
        check(co_await db.query(sql, " \n{ \t }\r "), empty);

        const pg_text_array bounded{"one", "two"};
        for (const std::string_view literal : {
                 "[0:1] \t=  {one,two}",
                 "[-2:-1]=  {one,two}",
                 "[+0:+1]={one,two}",
                 "[+2] = \n{one,two}",
             }) {
            SCOPED_TRACE(literal);
            check(co_await db.query(sql, literal), bounded);
        }

        const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", sql);
        EXPECT_EQ(plans.size(), 1U);
        if (!plans.empty()) {
            EXPECT_GE(plans.front().at("executions").as<std::int64_t>().value_or(0), 2);
        }
    });
}

TEST(Ruvia, db_field_and_array_decoding_reject_nonfinite_floats_and_prioritize_format_errors) {
    using namespace ruvia;
    std::vector<test::backend_startup_peer::postgres_reply> replies({
        {.column_ = std::string("val"), .rows_ = std::vector<std::string>({std::string("nan")})},
        {.column_ = std::string("val"), .rows_ = std::vector<std::string>({std::string("nan(123)")})},
        {.column_ = std::string("val"), .rows_ = std::vector<std::string>({std::string("inf")})},
        {.column_ = std::string("val"), .rows_ = std::vector<std::string>({std::string("-infinity")})},
        {.column_ = std::string("val"), .rows_ = std::vector<std::string>({std::string("999999999999999999999abc")})},
        {.column_ = std::string("val"), .rows_ = std::vector<std::string>({std::string("999999999999999999999")})},
        {.column_ = std::string("ratios"), .type_ = 1022, .rows_ = std::vector<std::string>({std::string("{nan}")})},
        {.column_ = std::string("ratios"), .type_ = 1022, .rows_ = std::vector<std::string>({std::string("{inf}")})},
        {.column_ = std::string("counts"), .type_ = 1016, .rows_ = std::vector<std::string>({std::string("{999999999999999999999abc}")})},
        {.column_ = std::string("counts"), .type_ = 1016, .rows_ = std::vector<std::string>({std::string("{999999999999999999999}")})},
        {.column_ = std::string("val"), .rows_ = std::vector<std::string>({std::string("9999-12-31 23:59:59.999999+00")})},
    });
    test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::idle, std::move(replies));
    decltype(auto) context = test::new_test_io_context();
    auto attachment = event_loop_attachment(context, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        auto executor = connected.executor();
        for (int i = 0; i < 4; ++i) {
            const auto rows = co_await executor.query("SELECT 1 AS val");
            EXPECT_EQ(rows.size(), std::size_t{1});
            bool invalid_double = false;
            bool invalid_float = false;
            try {
                (void)rows.front().at("val").as<double>();
            } catch (const conversion_error& error) {
                invalid_double = error.code() == conversion_error::code_type::invalid_format;
            }
            try {
                (void)rows.front().at("val").as<float>();
            } catch (const conversion_error& error) {
                invalid_float = error.code() == conversion_error::code_type::invalid_format;
            }
            EXPECT_TRUE(invalid_double);
            EXPECT_TRUE(invalid_float);
        }
        {
            const auto rows = co_await executor.query("SELECT 1 AS val");
            bool invalid_format = false;
            try {
                (void)rows.front().at("val").as<std::int64_t>();
            } catch (const conversion_error& error) {
                invalid_format = error.code() == conversion_error::code_type::invalid_format;
            }
            EXPECT_TRUE(invalid_format);
        }
        {
            const auto rows = co_await executor.query("SELECT 1 AS val");
            bool out_of_range = false;
            try {
                (void)rows.front().at("val").as<std::int64_t>();
            } catch (const conversion_error& error) {
                out_of_range = error.code() == conversion_error::code_type::out_of_range;
            }
            EXPECT_TRUE(out_of_range);
        }

        auto repo = executor.repository<numeric_decode_entity>();
        for (int i = 0; i < 2; ++i) {
            bool invalid_array_float = false;
            try {
                auto qb = repo.query_builder("n");
                qb.select({"ratios"});
                (void)co_await qb.get_many();
            } catch (const conversion_error& error) {
                invalid_array_float = error.code() == conversion_error::code_type::invalid_format;
            }
            EXPECT_TRUE(invalid_array_float);
        }
        {
            bool invalid_array_int_format = false;
            try {
                auto qb = repo.query_builder("n");
                qb.select({"counts"});
                (void)co_await qb.get_many();
            } catch (const conversion_error& error) {
                invalid_array_int_format = error.code() == conversion_error::code_type::invalid_format;
            }
            EXPECT_TRUE(invalid_array_int_format);
        }
        {
            bool array_int_out_of_range = false;
            try {
                auto qb = repo.query_builder("n");
                qb.select({"counts"});
                (void)co_await qb.get_many();
            } catch (const conversion_error& error) {
                array_int_out_of_range = error.code() == conversion_error::code_type::out_of_range;
            }
            EXPECT_TRUE(array_int_out_of_range);
        }
        {
            const auto rows = co_await executor.query("SELECT 1 AS val");
            EXPECT_EQ(rows.size(), std::size_t{1});
            if (!rows.empty()) {
                const auto max_ts = rows.front().at("val").as<utc_microseconds>();
                EXPECT_TRUE(max_ts.has_value());
                if (max_ts.has_value()) {
                    EXPECT_EQ(format_rfc3339_utc(*max_ts, rfc3339_subsecond_precision::microseconds), std::optional<std::string>("9999-12-31T23:59:59.999999Z"));
                }
            }
        }
    });
}
#endif

#ifdef RUVIA_ENABLE_POSTGRESQL
namespace db_pg_entity_coro_tests {
using namespace ruvia;
RUVIA_DB_ENTITY(mapped_user, "users", db_column<"id", int>, db_column<"name", std::string>);

TEST(Ruvia, db_public_mapping_owns_values_and_rejects_missing_or_ambiguous_columns) {
    using peer_type = test::backend_startup_peer;
    const std::string name(128, 'n');
    std::vector<peer_type::postgres_reply> replies;
    replies.push_back({.columns_ = {"name", "id", "ignored"}, .values_ = {{name, "7", "extra"}}});
    replies.push_back({.column_ = "values", .rows_ = {R"({"comma,quote\"slash\\",NULL,"NULL"})"}});
    replies.push_back({.rows_ = {""}, .null_rows_ = {true}});
    replies.push_back({.column_ = "id", .rows_ = {"8"}});
    replies.push_back({.columns_ = {"id", "id", "name"}, .values_ = {{"1", "2", "ambiguous"}}});
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::move(replies));
    decltype(auto) context = test::new_test_io_context();
    auto attachment = event_loop_attachment(context, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        auto executor = connected.executor();
        std::optional<mapped_user> owned;
        {
            const auto rows = co_await executor.query("SELECT name, id, ignored FROM users");
            owned.emplace(decode_db_row<mapped_user>(rows.front()));
            const auto batch = decode_db_rows<mapped_user>(rows);
            EXPECT_EQ(batch[0].get<"id">(), 7);
            EXPECT_EQ(batch[0].get<"name">(), name);
        }
        EXPECT_EQ(owned->get<"id">(), 7);
        EXPECT_EQ(owned->get<"name">(), name);
        using array_type = std::vector<std::optional<std::string>>;
        array_type values;
        {
            const auto rows = co_await executor.query("SELECT values FROM arrays");
            values = decode_db_field<array_type>(rows.front().at("values"));
        }
        EXPECT_EQ(values.size(), std::size_t{3});
        if (values.size() == 3) {
            EXPECT_EQ(values[0], "comma,quote\"slash\\");
            EXPECT_FALSE(values[1]);
            EXPECT_EQ(values[2], "NULL");
        }
        {
            const auto rows = co_await executor.query("SELECT NULL AS v");
            const auto field = rows.front().at("v");
            EXPECT_FALSE(decode_db_field<std::optional<std::string>>(field));
            EXPECT_FALSE(decode_db_field<std::optional<array_type>>(field));
            const auto expect_unexpected_null = [&]<typename value_type> {
                try {
                    (void)decode_db_field<value_type>(field);
                    ADD_FAILURE() << "A non-optional destination cannot represent SQL NULL";
                } catch (const conversion_error& error) {
                    EXPECT_EQ(error.code(), conversion_error::code_type::unexpected_null);
                }
            };
            expect_unexpected_null.template operator()<int>();
            expect_unexpected_null.template operator()<array_type>();
        }
        for (const auto expected : {conversion_error::code_type::missing_column, conversion_error::code_type::invalid_format}) {
            const auto rows = co_await executor.query("SELECT * FROM invalid_mapping");
            bool rejected = false;
            try {
                (void)decode_db_row<mapped_user>(rows.front());
            } catch (const conversion_error& error) {
                rejected = error.code() == expected;
            }
            EXPECT_TRUE(rejected);
        }
    });
}

TEST(Ruvia, db_row_column_lookup_reports_absent_found_and_repeated) {
    using peer_type = test::backend_startup_peer;
    std::vector<peer_type::postgres_reply> replies;
    replies.push_back({.columns_ = {"id", "id", "name"}, .values_ = {{"1", "2", "alice"}}});
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::move(replies));
    decltype(auto) context = test::new_test_io_context();
    auto attachment = event_loop_attachment(context, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        auto executor = connected.executor();
        const auto rows = co_await executor.query("SELECT id, id, name FROM users");
        const auto& row = rows.front();
        const auto found = row.find("name");
        EXPECT_TRUE(found.status_ == unique_lookup_status::found);
        EXPECT_TRUE(found.value_.as<std::string_view>() == "alice");
        EXPECT_TRUE(row[2].as<std::string_view>() == "alice");
        EXPECT_TRUE(row.find("id").status_ == unique_lookup_status::repeated);
        EXPECT_TRUE(row.find("missing").status_ == unique_lookup_status::absent);
    });
}
}  // namespace db_pg_entity_coro_tests
#endif

#ifdef RUVIA_ENABLE_MARIADB
TEST(Ruvia, db_mariadb_float_narrowing_rejects_underflow_but_preserves_zero_and_subnormals) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    constexpr std::uint8_t type_double = 5;
    constexpr std::array native_values{1e-300, -1e-300, 1e-45, 0.0, -0.0};
    peer_type::maria_reply prepared{.columns_ = {{.type_ = type_double, .length_ = 22}}};
    for (const auto value : native_values) {
        const auto bits = std::bit_cast<std::uint64_t>(value);
        std::string bytes(sizeof(bits), '\0');
        for (std::size_t i = 0; i < bytes.size(); ++i) {
            bytes[i] = static_cast<char>((bits >> (8 * i)) & 0xff);
        }
        prepared.binary_rows_.push_back({std::move(bytes)});
    }
    peer_type peer(std::vector<peer_type::maria_reply>{
                       {.rows_ = {"1e-300", "-1e-300", "1e-45", "0", "-0"}},
                       std::move(prepared),
                   },
        peer_type::after_startup::idle);
    decltype(auto) context = test::new_test_io_context();
    auto attachment = event_loop_attachment(context, {.queue_capacity_ = 8});
    auto config = peer.config();
    config.driver_ = db_driver::mariadb;
    config.username_ = "test";
    db_client client(attachment.loop(), config);
    const auto check = [&native_values](const db_rows& rows) {
        ASSERT_EQ(rows.size(), native_values.size());
        for (std::size_t i = 0; i < 2; ++i) {
            try {
                (void)rows[i][0].as<float>();
                ADD_FAILURE() << "Nonzero double became zero in float";
            } catch (const conversion_error& error) {
                EXPECT_EQ(error.code(), conversion_error::code_type::out_of_range);
            }
        }
        EXPECT_EQ(rows[2][0].as<float>(), std::numeric_limits<float>::denorm_min());
        for (std::size_t i = 3; i < native_values.size(); ++i) {
            const auto value = rows[i][0].as<float>();
            ASSERT_EQ(value, 0.0F);
            EXPECT_EQ(std::signbit(*value), i == 4);
        }
    };
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        check(co_await db.query("SELECT v FROM reals"));
        check(co_await db.query("SELECT v FROM reals WHERE ? = 1", 1));
    });
}
#endif

TEST(Ruvia, db_transaction_options_support_cold_cancellation_and_reject_invalid_values) {
    using namespace ruvia;
    const std::array drivers{
#ifdef RUVIA_ENABLE_POSTGRESQL
        db_driver::postgresql,
#endif
#ifdef RUVIA_ENABLE_MARIADB
        db_driver::mariadb,
#endif
    };
    for (const auto driver : drivers) {
        decltype(auto) context_value = test::new_test_io_context();
        auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
        test::with_connected_db_client(attachment, db_config{.driver_ = driver}, [&](db_client& client) -> task<void> {
            auto executor = client.executor();
            stop_source cancellation;
            cancellation.request_stop();
            auto cancelled = executor.with_options({.stop_token_ = cancellation.token()});
            const auto noop = [](db_transaction&) -> task<void> {
                co_return;
            };
            for (int iteration = 0; iteration < 8; ++iteration) {
                {
                    const auto cold = executor.in_transaction(noop, {.isolation_ = db_transaction_isolation::serializable, .access_mode_ = db_transaction_access_mode::read_only});
                }
                bool observed_cancellation = false;
                bool observed_invalid = false;
                db_transaction_options options{.isolation_ = db_transaction_isolation::repeatable_read, .access_mode_ = db_transaction_access_mode::read_only};
                auto operation = cancelled.in_transaction(noop, options);
                options.isolation_ = static_cast<db_transaction_isolation>(255);
                try {
                    co_await std::move(operation);
                    EXPECT_TRUE(false);
                } catch (const db_error& error) {
                    observed_cancellation = error.code() == backend_error_code::cancelled;
                }
                auto invalid = executor.in_transaction(noop, options);
                options = {};
                try {
                    co_await std::move(invalid);
                    EXPECT_TRUE(false);
                } catch (const std::invalid_argument&) {
                    observed_invalid = true;
                }
                EXPECT_TRUE(observed_cancellation);
                EXPECT_TRUE(observed_invalid);
            }
        });
    }
}

#ifdef RUVIA_ENABLE_POSTGRESQL
namespace db_transaction_operation_test {

RUVIA_DB_ENTITY(text_entity, "records", ruvia::db_column<"v", std::string>);

struct queued_transaction_operations final {
    explicit queued_transaction_operations(ruvia::db_transaction& transaction) :
        commit_(transaction.commit()),
        rollback_(transaction.rollback()),
        query_(transaction.query("SELECT v FROM records")),
        execute_(transaction.execute("UPDATE records SET v = 'raw'")),
        compiled_query_(transaction.repository<text_entity>().query_builder().get_raw_many()),
        compiled_execute_(transaction.repository<text_entity>().delete_builder().where(text_entity::column<"v">().is_not_null()).execute()),
        mapped_(transaction.repository<text_entity>().find()),
        page_(transaction.repository<text_entity>().find_and_count()) {}

    ruvia::task<void> commit_;
    ruvia::task<void> rollback_;
    ruvia::task<ruvia::db_rows> query_;
    ruvia::task<ruvia::db_exec_result> execute_;
    ruvia::task<ruvia::db_rows> compiled_query_;
    ruvia::task<ruvia::db_exec_result> compiled_execute_;
    ruvia::task<ruvia::entity_rows<text_entity>> mapped_;
    ruvia::task<std::pair<ruvia::entity_rows<text_entity>, std::uint64_t>> page_;
};

struct queued_stream_operations final {
    explicit queued_stream_operations(ruvia::db_stream_result& stream) :
        close_(stream.close()),
        read_(stream.read()) {}

    ruvia::task<void> close_;
    ruvia::task<std::optional<ruvia::db_row>> read_;
};

TEST(Ruvia, db_transaction_can_prepare_cold_operations_while_a_statement_is_running) {
    using namespace ruvia;
    test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.column_ = std::string(""), .command_ = std::string("BEGIN"), .status_ = 'T'}, {.rows_ = std::vector<std::string>({std::string("first")}), .status_ = 'T', .deferred_ = true}, {.rows_ = std::vector<std::string>({std::string("raw")}), .status_ = 'T'}, {.column_ = std::string(""), .command_ = std::string("UPDATE 2"), .status_ = 'T'}, {.rows_ = std::vector<std::string>({std::string("compiled")}), .status_ = 'T'}, {.column_ = std::string(""), .command_ = std::string("DELETE 4"), .status_ = 'T'}, {.rows_ = std::vector<std::string>({std::string("mapped")}), .status_ = 'T'}, {.rows_ = std::vector<std::string>({std::string("counted")}), .status_ = 'T'}, {.column_ = std::string("count"), .rows_ = std::vector<std::string>({std::string("1")}), .status_ = 'T'}, {.column_ = std::string(""), .command_ = std::string("COMMIT")}}));
    decltype(auto) context = test::new_test_io_context();
    auto attachment = event_loop_attachment(context, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        auto executor = connected.executor();
        const auto run_first = [](db_transaction& tx, bool& completed) -> task<void> {
            const auto rows = co_await tx.query("SELECT v FROM records");
            completed = rows.size() == 1 && rows.front().at("v").as<std::string_view>() == "first";
        };
        co_await executor.in_transaction([&](db_transaction& transaction) -> task<void> {
            bool first_completed = false;
            task_scope running(connected.worker());
            running.spawn(run_first(transaction, first_completed));
            std::unique_ptr<queued_transaction_operations> queued;
            bool concurrent_created = false;
            bool concurrent_rejected = false;
            std::exception_ptr failure;
            try {
                queued = std::make_unique<queued_transaction_operations>(transaction);
            } catch (const std::logic_error&) {
                queued.reset();
            } catch (...) {
                failure = std::current_exception();
            }
            try {
                auto concurrent = transaction.query("SELECT v FROM records");
                concurrent_created = true;
                try {
                    (void)co_await std::move(concurrent);
                } catch (const std::logic_error&) {
                    concurrent_rejected = true;
                }
            } catch (const std::logic_error&) {
                concurrent_created = false;
            } catch (...) {
                failure = std::current_exception();
            }
            peer.release_replies();
            co_await running.join();
            if (failure) {
                std::rethrow_exception(failure);
            }
            EXPECT_TRUE(first_completed);
            EXPECT_TRUE(transaction.active());
            EXPECT_TRUE(queued != nullptr);
            EXPECT_TRUE(concurrent_created && concurrent_rejected);
            if (!queued) {
                co_return;
            }
            const auto raw = co_await std::move(queued->query_);
            EXPECT_EQ(raw.size(), std::size_t{1});
            if (!raw.empty()) {
                EXPECT_TRUE(raw.front().at("v").as<std::string_view>() == "raw");
            }
            const auto executed = co_await std::move(queued->execute_);
            EXPECT_EQ(executed.affected_rows(), std::uint64_t{2});
            const auto compiled = co_await std::move(queued->compiled_query_);
            EXPECT_EQ(compiled.size(), std::size_t{1});
            if (!compiled.empty()) {
                EXPECT_TRUE(compiled.front().at("v").as<std::string_view>() == "compiled");
            }
            const auto changed = co_await std::move(queued->compiled_execute_);
            EXPECT_EQ(changed.affected_rows(), std::uint64_t{4});
            const auto mapped = co_await std::move(queued->mapped_);
            EXPECT_EQ(mapped.size(), std::size_t{1});
            if (!mapped.empty()) {
                EXPECT_EQ(mapped[0].get<"v">(), std::string_view("mapped"));
            }
            const auto page = co_await std::move(queued->page_);
            EXPECT_EQ(page.first.size(), std::size_t{1});
            EXPECT_EQ(page.second, std::uint64_t{1});
            if (!page.first.empty()) {
                EXPECT_EQ(page.first[0].get<"v">(), std::string_view("counted"));
            }
            co_await std::move(queued->commit_);
            EXPECT_TRUE(!transaction.active());
        });
    });
}

TEST(Ruvia, db_stream_cold_reads_and_close_wait_for_the_started_read_to_finish) {
    using namespace ruvia;
    test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = {"prefetched", "first", "second"}, .command_ = "SELECT 3", .deferred_ = true, .first_row_before_hold_ = true}}));
    decltype(auto) context = test::new_test_io_context();
    auto attachment = event_loop_attachment(context, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        auto executor = connected.executor();
        auto stream = co_await executor.query_stream("SELECT v FROM records");
        const auto prefetched = co_await stream.read();
        EXPECT_TRUE(prefetched && prefetched->at("v").as<std::string_view>() == "prefetched");
        bool first_completed = false;
        task_scope reading(connected.worker());
        const auto first = [&]() -> task<void> {
            const auto row = co_await stream.read();
            first_completed = row && row->at("v").as<std::string_view>() == "first";
        };
        reading.spawn(first());
        std::exception_ptr failure;
        std::unique_ptr<queued_stream_operations> queued;
        bool rejected = false;
        try {
            queued = std::make_unique<queued_stream_operations>(stream);
            auto concurrent = stream.read();
            try {
                (void)co_await std::move(concurrent);
            } catch (const std::logic_error&) {
                rejected = true;
            }
        } catch (...) {
            failure = std::current_exception();
        }
        peer.release_replies();
        co_await reading.join();
        if (failure) {
            std::rethrow_exception(failure);
        }
        EXPECT_TRUE(rejected);
        EXPECT_TRUE(first_completed);
        const auto row = co_await std::move(queued->read_);
        EXPECT_TRUE(row.has_value());
        if (row) {
            EXPECT_TRUE(row->at("v").as<std::string_view>() == "second");
        }
        EXPECT_TRUE(!(co_await stream.read()));
        EXPECT_TRUE(!stream.active());
    });
}

// A read's own operation refines the stream's options. An already-stopped
// token is refused before the connection is touched, so the stream stays
// usable; once the read waits, its timeout or stop request closes the
// connection and ends the stream.
TEST(Ruvia, db_stream_read_takes_its_own_operation_options) {
    using namespace ruvia;
    for (const bool cancel : {false, true}) {
        SCOPED_TRACE(cancel ? "cancelled" : "timed out");
        test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = {"first", "withheld"}, .command_ = "SELECT 2", .deferred_ = true, .first_row_before_hold_ = true}}));
        decltype(auto) context = test::new_test_io_context();
        auto attachment = event_loop_attachment(context, {.queue_capacity_ = 8});
        db_client client(attachment.loop(), peer.config());
        test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
            auto stream = co_await connected.executor().query_stream("SELECT v FROM records");
            const auto failure_of = [](task<std::optional<db_row>> read) -> task<std::optional<std::error_code>> {
                try {
                    (void)co_await std::move(read);
                } catch (const db_error& error) {
                    EXPECT_EQ(error.driver(), db_driver::postgresql);
                    co_return error.code();
                }
                co_return std::nullopt;
            };
            stop_source stopped;
            stopped.request_stop();
            EXPECT_TRUE(co_await failure_of(stream.read({.stop_token_ = stopped.token()})) == backend_error_code::cancelled);
            EXPECT_TRUE(stream.active());
            EXPECT_THROW((void)stream.read({.timeout_ = std::chrono::milliseconds(0)}), std::invalid_argument);
            const auto first = co_await stream.read();
            EXPECT_TRUE(first && first->at("v").as<std::string_view>() == "first");
            stop_source stop;
            task_scope stopper(connected.worker());
            const auto stop_later = [&]() -> task<void> {
                (void)co_await sleep_for(connected.worker(), std::chrono::milliseconds(30));
                stop.request_stop();
            };
            operation_options operation{.timeout_ = std::chrono::milliseconds(30)};
            if (cancel) {
                operation = {.stop_token_ = stop.token()};
                stopper.spawn(stop_later());
            }
            const auto code = co_await failure_of(stream.read(std::move(operation)));
            co_await stopper.join();
            EXPECT_TRUE(code == (cancel ? backend_error_code::cancelled : backend_error_code::timeout));
            EXPECT_TRUE(!stream.active());
        });
    }
}

template <typename operation_type>
ruvia::task<void> expect_cancelled_db_operation(operation_type operation) {
    bool cancelled = false;
    try {
        (void)co_await std::move(operation);
    } catch (const ruvia::db_error& error) {
        EXPECT_EQ(error.driver(), ruvia::db_driver::postgresql);
        cancelled = error.code() == ruvia::backend_error_code::cancelled;
    }
    EXPECT_TRUE(cancelled);
}

TEST(Ruvia, db_transaction_every_wait_accepts_owned_operation_options_without_consuming_a_precancelled_lease) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
        {{.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, {.column_ = "", .command_ = "COMMIT"}});
    decltype(auto) io = test::new_test_io_context();
    auto attachment = event_loop_attachment(io);
    db_client client(attachment.loop(), peer.config());
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        co_await connected.executor().in_transaction([](db_transaction& transaction) -> task<void> {
            stop_source stop;
            operation_options options{.stop_token_ = stop.token()};
            auto cold = transaction.with_options(options).query<"SELECT $1">(1);
            options = {};
            stop.request_stop();
            co_await expect_cancelled_db_operation(std::move(cold));
            options.stop_token_ = stop.token();
            const auto commands = transaction.with_options(options);
            const auto copied = commands;
            co_await expect_cancelled_db_operation(copied.with_options({}).query("SELECT $1", 2));
            co_await expect_cancelled_db_operation(commands.execute<"UPDATE records SET v = $1">(3));
            co_await expect_cancelled_db_operation(commands.repository<entity>().find());
            co_await expect_cancelled_db_operation(commands.repository<entity>().find_and_count());
            co_await expect_cancelled_db_operation(commands.repository<entity>().delete_by(entity::column<"id">() == 1));
            co_await expect_cancelled_db_operation(transaction.commit(options));
            co_await expect_cancelled_db_operation(transaction.rollback(options));
            co_await expect_cancelled_db_operation(transaction.savepoint("s", options));
            co_await expect_cancelled_db_operation(transaction.rollback_to_savepoint("s", options));
            co_await expect_cancelled_db_operation(transaction.release_savepoint("s", options));
            const pg_transaction pg_tx(transaction);
            co_await expect_cancelled_db_operation(pg_tx.notify("events", "", options));
            co_await expect_cancelled_db_operation(pg_tx.advisory_lock(std::int64_t{1}, options));
            co_await expect_cancelled_db_operation(pg_tx.advisory_lock(1, 2, options));
            co_await expect_cancelled_db_operation(pg_tx.advisory_lock("key", 0, options));
            co_await expect_cancelled_db_operation(pg_tx.try_advisory_lock(std::int64_t{1}, options));
            co_await expect_cancelled_db_operation(pg_tx.try_advisory_lock(1, 2, options));
            co_await expect_cancelled_db_operation(pg_tx.try_advisory_lock("key", 0, options));
            co_await expect_cancelled_db_operation(pg_tx.declare_cursor("c", "SELECT 1", std::span<const db_value>{}, pg_cursor_scroll::no_scroll, options));
            co_await expect_cancelled_db_operation(pg_tx.fetch_cursor("c", 1, options));
            co_await expect_cancelled_db_operation(pg_tx.close_cursor("c", options));
            EXPECT_TRUE(transaction.active());
            co_await transaction.commit();
        });
    });
    EXPECT_EQ(peer.postgres_parses().size(), std::size_t{2});
}

TEST(Ruvia, db_transaction_savepoint_commands_quote_identifiers_and_keep_transaction_active) {
    using namespace ruvia;
    test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.column_ = std::string(""), .command_ = std::string("BEGIN"), .status_ = 'T'}, {.column_ = std::string(""), .command_ = std::string("SAVEPOINT"), .status_ = 'T'}, {.column_ = std::string(""), .command_ = std::string("ROLLBACK"), .status_ = 'T'}, {.column_ = std::string(""), .command_ = std::string("RELEASE"), .status_ = 'T'}, {.column_ = std::string(""), .command_ = std::string("COMMIT")}}));
    decltype(auto) context = test::new_test_io_context();
    auto attachment = event_loop_attachment(context, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        co_await connected.executor().in_transaction([](db_transaction& transaction) -> task<void> {
            EXPECT_TRUE(ruvia::test::throws_on([&] {
                (void)transaction.savepoint("");
            }));
            constexpr std::string_view name = "stage.\"1";
            co_await transaction.savepoint(name);
            EXPECT_TRUE(transaction.active());
            co_await transaction.rollback_to_savepoint(name);
            EXPECT_TRUE(transaction.active());
            co_await transaction.release_savepoint(name);
            EXPECT_TRUE(transaction.active());
            co_await transaction.commit();
            EXPECT_TRUE(!transaction.active());
        });
    });
    const auto statements = peer.postgres_parses();
    EXPECT_EQ(statements.size(), std::size_t{5});
    if (statements.size() == 5) {
        EXPECT_EQ(statements[1].sql_, "SAVEPOINT \"stage.\"\"1\"");
        EXPECT_EQ(statements[2].sql_, "ROLLBACK TO SAVEPOINT \"stage.\"\"1\"");
        EXPECT_EQ(statements[3].sql_, "RELEASE SAVEPOINT \"stage.\"\"1\"");
    }
}

TEST(Ruvia, db_postgresql_live_clock_precision_and_date_composition) {
    using namespace ruvia;
    using namespace std::chrono;
    const auto* port_text = std::getenv("RUVIA_PG_TRANSACTION_PORT");
    if (port_text == nullptr) {
        GTEST_SKIP() << "Set RUVIA_PG_TRANSACTION_PORT to an isolated PostgreSQL instance (database, user and password: ruvia)";
    }
    const std::string_view text(port_text);
    std::uint16_t port = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), port);
    ASSERT_EQ(error, std::errc{});
    ASSERT_EQ(end, text.data() + text.size());
    ASSERT_NE(port, 0);

    decltype(auto) attachment_io = test::new_test_io_context();
    event_loop_attachment attachment(attachment_io);
    db_client client(attachment.loop(), {.driver_ = db_driver::postgresql, .port_ = port_number(port), .username_ = "ruvia", .password_ = "ruvia", .tls_ = {.mode_ = client_tls_mode::disabled}, .database_ = "ruvia", .pool_size_per_worker_ = 1, .command_timeout_ = seconds(5)});
    constexpr std::string_view sql =
        "SELECT local_clock, zoned_clock, $1::date + local_clock AS plain, $1::date + zoned_clock AS zoned "
        "FROM (VALUES (0, time(3) '07:08:09.123550', timetz(4) '07:08:09.123550-00:00:30'), "
        "(1, time(3) '10:11:59.999600', timetz(4) '10:11:59.999960+00:00:30')) "
        "AS samples(pos, local_clock, zoned_clock) ORDER BY pos";
    constexpr civil_date date = year{2024} / 2 / 29;
    constexpr auto day = sys_days{date};
    const auto check_row = [=](const db_row& row, std::size_t index) {
        SCOPED_TRACE(index);
        EXPECT_EQ(row.at("local_clock").type(), db_value_type::string);
        EXPECT_EQ(row.at("zoned_clock").type(), db_value_type::string);
        EXPECT_EQ(row.at("local_clock").as<std::string>(), index == 0 ? "07:08:09.124" : "10:12:00");
        EXPECT_EQ(row.at("zoned_clock").as<std::string>(), index == 0 ? "07:08:09.1236-00:00:30" : "10:12:00+00:00:30");
        const auto plain = index == 0 ? day + hours{7} + minutes{8} + seconds{9} + milliseconds{124} : day + hours{10} + minutes{12};
        const auto zoned = index == 0 ? day + hours{7} + minutes{8} + seconds{39} + microseconds{123600} : day + hours{10} + minutes{11} + seconds{30};
        EXPECT_EQ(row.at("plain").as<utc_microseconds>(), plain);
        EXPECT_EQ(row.at("zoned").as<utc_microseconds>(), zoned);
    };

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        (void)co_await db.execute("SET DateStyle = 'ISO, MDY'");
        (void)co_await db.execute("SET TIME ZONE 'UTC'");
        for (int execution = 0; execution < 3; ++execution) {
            SCOPED_TRACE(execution);
            const auto rows = co_await db.query(sql, date);
            EXPECT_EQ(rows.size(), 2U);
            if (rows.size() == 2) {
                check_row(rows[0], 0);
                check_row(rows[1], 1);
            }
        }
        auto stream = co_await db.query_stream(sql, date);
        for (std::size_t index = 0; index < 2; ++index) {
            const auto row = co_await stream.read();
            EXPECT_TRUE(row);
            if (row) {
                check_row(*row, index);
            }
        }
        EXPECT_FALSE(co_await stream.read());
    });
}

TEST(Ruvia, db_postgresql_live_prepared_timestamptz_tracks_transaction_local_time_zone) {
    using namespace ruvia;
    using namespace std::chrono;
    const auto* port_text = std::getenv("RUVIA_PG_TRANSACTION_PORT");
    if (port_text == nullptr) {
        GTEST_SKIP() << "Set RUVIA_PG_TRANSACTION_PORT to an isolated PostgreSQL instance (database, user and password: ruvia)";
    }
    const std::string_view text(port_text);
    std::uint16_t port = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), port);
    ASSERT_EQ(error, std::errc{});
    ASSERT_EQ(end, text.data() + text.size());
    ASSERT_NE(port, 0);

    decltype(auto) attachment_io = test::new_test_io_context();
    event_loop_attachment attachment(attachment_io);
    db_client client(attachment.loop(), {.driver_ = db_driver::postgresql, .port_ = port_number(port), .username_ = "ruvia", .password_ = "ruvia", .tls_ = {.mode_ = client_tls_mode::disabled}, .database_ = "ruvia", .pool_size_per_worker_ = 1, .command_timeout_ = seconds(5)});
    constexpr std::string_view sql =
        "SELECT $1::timestamptz AS bound, $2::text::timestamptz AS explicit_offset, "
        "$1::timestamptz::text AS bound_text, $2::text::timestamptz::text AS offset_text";
    constexpr auto modern = sys_days{year{2024} / 2 / 29} + microseconds{123456};
    constexpr auto before_epoch = utc_microseconds{} - microseconds{1};
    constexpr std::string_view positive_offset = "2024-02-29 05:30:00.123456+05:30";
    constexpr std::string_view negative_offset = "1969-12-31 20:29:59.999999-03:30";
    const auto expect_row = [](const db_rows& rows, utc_microseconds instant, std::string_view local_text) {
        ASSERT_EQ(rows.size(), 1U);
        const auto expected_utc = format_rfc3339_utc(instant, rfc3339_subsecond_precision::microseconds);
        for (const auto column : {"bound", "explicit_offset"}) {
            const auto value = rows.front().at(column);
            EXPECT_EQ(value.as<std::string>(), expected_utc) << column;
            EXPECT_EQ(value.as<utc_microseconds>(), instant) << column;
            EXPECT_EQ(value.as<utc_milliseconds>(), floor<milliseconds>(instant)) << column;
            EXPECT_EQ(value.as<ruvia::utc_seconds>(), floor<seconds>(instant)) << column;
        }
        for (const auto column : {"bound_text", "offset_text"}) {
            EXPECT_EQ(rows.front().at(column).raw_text(), local_text) << column;
        }
    };

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        (void)co_await db.execute("SET DateStyle = 'ISO, MDY'");
        (void)co_await db.execute("SET TIME ZONE 'UTC'");
        expect_row(co_await db.query(sql, modern, positive_offset), modern, "2024-02-29 00:00:00.123456+00");

        co_await db.in_transaction([&](db_transaction& east) -> task<void> {
            (void)co_await east.execute("SET LOCAL TIME ZONE INTERVAL '+05:30' HOUR TO MINUTE");
            expect_row(co_await east.query(sql, modern, positive_offset), modern, positive_offset);
            expect_row(co_await east.query(sql, before_epoch, negative_offset), before_epoch, "1970-01-01 05:29:59.999999+05:30");
            co_await east.rollback();
        });
        expect_row(co_await db.query(sql, before_epoch, negative_offset), before_epoch, "1969-12-31 23:59:59.999999+00");

        co_await db.in_transaction([&](db_transaction& west) -> task<void> {
            (void)co_await west.execute("SET LOCAL TIME ZONE INTERVAL '-03:30' HOUR TO MINUTE");
            expect_row(co_await west.query(sql, before_epoch, negative_offset), before_epoch, negative_offset);
            expect_row(co_await west.query(sql, modern, positive_offset), modern, "2024-02-28 20:30:00.123456-03:30");
            co_await west.commit();
        });
        expect_row(co_await db.query(sql, modern, positive_offset), modern, "2024-02-29 00:00:00.123456+00");

        const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", sql);
        EXPECT_EQ(plans.size(), 1U);
        if (!plans.empty()) {
            EXPECT_GE(plans.front().at("executions").as<std::int64_t>().value_or(0), 6);
        }
    });
}

TEST(Ruvia, db_postgresql_live_read_only_repeatable_read_snapshot_survives_savepoint_release) {
    using namespace ruvia;
    const auto* port_text = std::getenv("RUVIA_PG_TRANSACTION_PORT");
    if (port_text == nullptr) {
        GTEST_SKIP() << "Set RUVIA_PG_TRANSACTION_PORT to an isolated PostgreSQL instance (database, user and password: ruvia)";
    }
    const std::string_view text(port_text);
    std::uint16_t port = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), port);
    ASSERT_EQ(error, std::errc{});
    ASSERT_EQ(end, text.data() + text.size());
    ASSERT_NE(port, 0);

    decltype(auto) attachment_io = test::new_test_io_context();
    event_loop_attachment attachment(attachment_io);
    const db_config config{.driver_ = db_driver::postgresql, .port_ = port_number(port), .username_ = "ruvia", .password_ = "ruvia", .tls_ = {.mode_ = client_tls_mode::disabled}, .database_ = "ruvia", .pool_size_per_worker_ = 1, .command_timeout_ = std::chrono::seconds(5)};
    db_client writer_client(attachment.loop(), config);
    db_client reader_client(attachment.loop(), config);
    test::drive_backend_client(attachment, writer_client, [&](db_client& connected_writer) -> task<void> {
        const auto writer = connected_writer.executor();
        const auto writer_backend = co_await writer.query("SELECT pg_backend_pid() AS pid");
        const auto writer_pid = writer_backend.front().at("pid").as<int>().value();
        // A permanent relation is visible to both sessions; the writer's PID isolates concurrent runs.
        const auto table = "public.ruvia_snapshot_" + std::to_string(writer_pid);
        const auto select = "SELECT value, pg_backend_pid() AS pid, current_setting('transaction_isolation') AS isolation, current_setting('transaction_read_only') = 'on' AS read_only FROM " + table;
        const auto update = "UPDATE " + table + " SET value = $1";
        (void)co_await writer.execute("CREATE TABLE " + table + " AS SELECT 10 AS value");

        auto check_snapshot = [&](db_client& connected_reader) -> task<void> {
            const auto db = connected_reader.executor();
            (void)co_await db.execute("SET SESSION CHARACTERISTICS AS TRANSACTION ISOLATION LEVEL READ COMMITTED, READ WRITE");
            const auto reader_backend = co_await db.query("SELECT pg_backend_pid() AS pid");
            const auto reader_pid = reader_backend.front().at("pid").as<int>().value();
            EXPECT_NE(reader_pid, writer_pid);
            const auto expect_row = [reader_pid](const db_rows& rows, int value, std::string_view isolation, bool read_only) {
                ASSERT_EQ(rows.size(), 1U);
                const auto& row = rows.front();
                EXPECT_EQ(row.at("value").as<int>(), value);
                EXPECT_EQ(row.at("pid").as<int>(), reader_pid);
                EXPECT_EQ(row.at("isolation").as<std::string_view>(), isolation);
                EXPECT_EQ(row.at("read_only").as<bool>(), read_only);
            };

            co_await db.in_transaction([&](db_transaction& snapshot) -> task<void> {
                expect_row(co_await snapshot.query(select), 10, "repeatable read", true);
                co_await snapshot.savepoint("before_write");
                try {
                    (void)co_await snapshot.execute(update, 99);
                    ADD_FAILURE() << "PostgreSQL allowed an update in a read-only transaction";
                } catch (const db_error& failure) {
                    EXPECT_EQ(failure.code(), backend_error_code::command_failed);
                    EXPECT_EQ(failure.driver(), db_driver::postgresql);
                    EXPECT_EQ(failure.sqlstate(), "25006");
                }
                co_await snapshot.rollback_to_savepoint("before_write");

                co_await writer.in_transaction([&](db_transaction& change) -> task<void> {
                    EXPECT_EQ((co_await change.execute(update, 20)).affected_rows(), 1U);
                    co_await change.commit();
                    EXPECT_FALSE(change.active());
                });

                co_await snapshot.release_savepoint("before_write");
                expect_row(co_await snapshot.query(select), 10, "repeatable read", true);
                co_await snapshot.commit();
                EXPECT_FALSE(snapshot.active());
            }, {.isolation_ = db_transaction_isolation::repeatable_read, .access_mode_ = db_transaction_access_mode::read_only});

            co_await db.in_transaction([&](db_transaction& fresh) -> task<void> {
                expect_row(co_await fresh.query(select), 20, "read committed", false);
                EXPECT_EQ((co_await fresh.execute(update, 30)).affected_rows(), 1U);
                expect_row(co_await fresh.query(select), 30, "read committed", false);
                co_await fresh.rollback();
                EXPECT_FALSE(fresh.active());
            });
            expect_row(co_await db.query(select), 20, "read committed", false);
        };

        std::exception_ptr failure;
        try {
            co_await test::exercise_backend_client(reader_client, check_snapshot);
        } catch (...) {
            failure = std::current_exception();
        }
        (void)co_await writer.execute("DROP TABLE " + table);
        if (failure) {
            std::rethrow_exception(failure);
        }
    });
}

TEST(Ruvia, db_postgresql_commit_reports_a_server_rollback_and_releases_the_lease) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
        {{.column_ = "", .command_ = "BEGIN", .status_ = 'T'},
            {.column_ = "", .command_ = "SAVEPOINT", .status_ = 'T'},
            {.status_ = 'E', .error_ = "division by zero", .sql_state_ = "22012"},
            {.column_ = "", .command_ = "ROLLBACK"},
            {.column_ = "", .command_ = "ROLLBACK"},
            {.rows_ = {"42"}}});
    decltype(auto) context = test::new_test_io_context();
    auto attachment = event_loop_attachment(context);
    auto config = peer.config();
    config.pool_size_per_worker_ = 1;
    db_client client(attachment.loop(), config);
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        co_await connected.executor().in_transaction([](db_transaction& transaction) -> task<void> {
            co_await transaction.savepoint("stage");
            try {
                (void)co_await transaction.query("SELECT 1/0");
                ADD_FAILURE() << "the statement should fail";
            } catch (const db_error& error) {
                EXPECT_EQ(error.sqlstate(), "22012");
            }
            EXPECT_TRUE(transaction.active());
            try {
                co_await transaction.commit();
                ADD_FAILURE() << "a server rollback must not look like a successful commit";
            } catch (const db_error& error) {
                EXPECT_EQ(error.code(), backend_error_code::command_failed);
                EXPECT_EQ(error.driver(), db_driver::postgresql);
            }
            EXPECT_FALSE(transaction.active());
        });
        const auto rows = co_await connected.executor().query("SELECT 42 AS v");
        EXPECT_EQ(rows.front().at("v").as<int>(), 42);
    });
}

TEST(Ruvia, db_transaction_advisory_locks_notify_and_cursors_execute_in_order) {
    using namespace ruvia;
    test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.column_ = std::string(""), .command_ = std::string("BEGIN"), .status_ = 'T'}, {.rows_ = std::vector<std::string>({std::string("")}), .status_ = 'T'}, {.rows_ = std::vector<std::string>({std::string("")}), .status_ = 'T'}, {.rows_ = std::vector<std::string>({std::string("")}), .status_ = 'T'}, {.rows_ = std::vector<std::string>({std::string("t")}), .status_ = 'T'}, {.rows_ = std::vector<std::string>({std::string("")}), .status_ = 'T'}, {.column_ = std::string(""), .command_ = std::string("DECLARE CURSOR"), .status_ = 'T'}, {.column_ = std::string("v"), .rows_ = std::vector<std::string>({std::string("chunk-1"), std::string("chunk-2")}), .status_ = 'T'}, {.column_ = std::string(""), .command_ = std::string("CLOSE CURSOR"), .status_ = 'T'}, {.column_ = std::string(""), .command_ = std::string("COMMIT")}}));
    decltype(auto) context = test::new_test_io_context();
    auto attachment = event_loop_attachment(context, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        co_await connected.executor().in_transaction([](db_transaction& transaction) -> task<void> {
            const pg_transaction pg_tx(transaction);
            co_await pg_tx.advisory_lock(7001);
            co_await pg_tx.advisory_lock(17, 1);
            co_await pg_tx.advisory_lock("resource-key", 99);
            EXPECT_TRUE(co_await pg_tx.try_advisory_lock(7001));
            EXPECT_THROW((void)pg_tx.notify("", "ready"), std::invalid_argument);
            co_await pg_tx.notify("iot_outbox_pending", "ready");

            co_await pg_tx.declare_cursor("chunk_cursor", "SELECT \"v\" FROM \"records\"");
            constexpr auto max_count = static_cast<std::uint64_t>((std::numeric_limits<std::int32_t>::max)());
            EXPECT_THROW((void)pg_tx.fetch_cursor("chunk_cursor", max_count + 1), std::invalid_argument);
            const auto fetched = co_await pg_tx.fetch_cursor("chunk_cursor", 8);
            EXPECT_EQ(fetched.size(), std::size_t{2});
            co_await pg_tx.close_cursor("chunk_cursor");
            co_await transaction.commit();
        });
    });
    const auto statements = peer.postgres_parses();
    EXPECT_EQ(statements.size(), std::size_t{10});
    if (statements.size() == 10) {
        EXPECT_EQ(statements[1].sql_, "SELECT \"pg_advisory_xact_lock\"($1::bigint)");
        EXPECT_EQ(statements[2].sql_, "SELECT \"pg_advisory_xact_lock\"($1::integer, $2::integer)");
        EXPECT_EQ(statements[3].sql_, "SELECT \"pg_advisory_xact_lock\"(\"hashtextextended\"($1::text, $2::bigint))");
        EXPECT_EQ(statements[4].sql_, "SELECT \"pg_try_advisory_xact_lock\"($1::bigint)");
        EXPECT_EQ(statements[5].sql_, "SELECT \"pg_notify\"($1::text, $2::text)");
        EXPECT_EQ(statements[6].sql_, "DECLARE \"chunk_cursor\" NO SCROLL CURSOR FOR SELECT \"v\" FROM \"records\"");
        EXPECT_EQ(statements[7].sql_, "FETCH FORWARD 8 FROM \"chunk_cursor\"");
        EXPECT_EQ(statements[8].sql_, "CLOSE \"chunk_cursor\"");
    }
}

TEST(Ruvia, db_postgresql_live_prepared_mixed_sign_interval_math) {
    using namespace ruvia;
    using namespace std::chrono;
    const auto* port_text = std::getenv("RUVIA_PG_PREPARED_PORT");
    if (port_text == nullptr) {
        GTEST_SKIP() << "Set RUVIA_PG_PREPARED_PORT to an isolated PostgreSQL instance (database, user and password: ruvia)";
    }
    const std::string_view port_string(port_text);
    std::uint16_t port = 0;
    const auto [end, error] = std::from_chars(port_string.data(), port_string.data() + port_string.size(), port);
    ASSERT_EQ(error, std::errc{});
    ASSERT_EQ(end, port_string.data() + port_string.size());
    ASSERT_NE(port, 0);

    decltype(auto) attachment_io = test::new_test_io_context();
    event_loop_attachment attachment(attachment_io);
    db_client client(attachment.loop(), {.driver_ = db_driver::postgresql, .host_ = "127.0.0.1", .port_ = port_number(port), .username_ = "ruvia", .password_ = "ruvia", .tls_ = {.mode_ = client_tls_mode::disabled}, .database_ = "ruvia", .pool_size_per_worker_ = 1});
    constexpr std::string_view select =
        "SELECT EXTRACT(EPOCH FROM $1::interval) AS full_seconds, DATE '2024-01-31' + $1::interval AS shifted";
    struct sample final {
        std::string_view input_;
        decimal full_seconds_;
        utc_microseconds shifted_;
    };
    const std::array samples{
        sample{"1 mon -2 days -3661.125 seconds", decimal("2415538.875"), sys_days(year{2024} / 2 / 26) + hours{22} + minutes{58} + seconds{58} + milliseconds{875}},
        sample{"-1 mon +3 days +3661.875 seconds", decimal("-2329138.125"), sys_days(year{2024} / 1 / 3) + hours{1} + minutes{1} + seconds{1} + milliseconds{875}},
    };

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = seconds(5)});
        (void)co_await db.execute("SET DateStyle = 'ISO, MDY'");
        (void)co_await db.execute("SET plan_cache_mode = 'force_generic_plan'");
        for (const std::string_view style : {"postgres", "postgres_verbose", "sql_standard", "iso_8601"}) {
            SCOPED_TRACE(style);
            (void)co_await db.query("SELECT set_config('IntervalStyle', $1, false)", style);
            for (const auto& expected : samples) {
                SCOPED_TRACE(expected.input_);
                const auto rows = co_await db.query(select, expected.input_);
                EXPECT_EQ(rows.size(), 1U);
                if (rows.size() != 1U) {
                    co_return;
                }
                EXPECT_EQ(decode_db_field<decimal>(rows.front().at("full_seconds")), expected.full_seconds_);
                EXPECT_EQ(decode_db_field<utc_microseconds>(rows.front().at("shifted")), expected.shifted_);
            }
        }
        const auto plans = co_await db.query("SELECT generic_plans AS executions FROM pg_prepared_statements WHERE statement = $1", select);
        EXPECT_EQ(plans.size(), 1U);
        if (plans.size() == 1U) {
            EXPECT_GE(plans.front().at("executions").as<std::int64_t>().value_or(0), 6);
        }
    });
}

TEST(Ruvia, db_postgresql_live_cursor_positions_and_reuse) {
    using namespace ruvia;
    const auto* port_text = std::getenv("RUVIA_PG_CURSOR_PORT");
    if (port_text == nullptr) {
        GTEST_SKIP() << "Set RUVIA_PG_CURSOR_PORT to an isolated PostgreSQL instance (database, user and password: ruvia)";
    }
    const std::string_view port_string(port_text);
    std::uint16_t port = 0;
    const auto [end, error] = std::from_chars(port_string.data(), port_string.data() + port_string.size(), port);
    ASSERT_EQ(error, std::errc{});
    ASSERT_EQ(end, port_string.data() + port_string.size());
    ASSERT_NE(port, 0);

    decltype(auto) attachment_io = test::new_test_io_context();
    event_loop_attachment attachment(attachment_io);
    db_client client(attachment.loop(), {.driver_ = db_driver::postgresql, .port_ = port_number(port), .username_ = "ruvia", .password_ = "ruvia", .tls_ = {.mode_ = client_tls_mode::disabled}, .database_ = "ruvia", .pool_size_per_worker_ = 1});
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        constexpr std::string_view name = "Batch \"Cursor";
        constexpr auto max_count = static_cast<std::uint64_t>((std::numeric_limits<std::int32_t>::max)());
        const auto expect_values = [](const db_rows& rows, std::initializer_list<int> values) {
            EXPECT_EQ(rows.size(), values.size());
            if (rows.size() == values.size()) {
                auto expected = values.begin();
                for (const auto& row : rows) {
                    EXPECT_EQ(row.at("v").as<int>(), *expected++);
                }
            }
        };
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        co_await db.in_transaction([&](db_transaction& transaction) -> task<void> {
            const pg_transaction pg_tx(transaction);
            for (const int base : {10, 20, 30}) {
                const std::array params{db_value(base), db_value(2)};
                co_await pg_tx.declare_cursor(name,
                    "SELECT $1::integer + s.i * EXTRACT(DAY FROM make_interval(\"days\" => $2::integer))::integer AS v "
                    "FROM generate_series(0, 4) AS s(i) ORDER BY s.i",
                    params, pg_cursor_scroll::scroll);
                expect_values(co_await pg_tx.fetch_cursor(name, 0), {});
                expect_values(co_await pg_tx.fetch_cursor(name, 2), {base, base + 2});
                expect_values(co_await pg_tx.fetch_cursor(name, 0), {base + 2});
                const auto forward = co_await transaction.execute("MOVE FORWARD 2 FROM \"Batch \"\"Cursor\"");
                EXPECT_EQ(forward.affected_rows(), 2U);
                expect_values(co_await pg_tx.fetch_cursor(name, 0), {base + 6});
                EXPECT_THROW((void)pg_tx.fetch_cursor(name, max_count + 1), std::invalid_argument);
                expect_values(co_await pg_tx.fetch_cursor(name, max_count), {base + 8});
                expect_values(co_await pg_tx.fetch_cursor(name, 0), {});
                const auto backward = co_await transaction.execute("MOVE BACKWARD 2 FROM \"Batch \"\"Cursor\"");
                EXPECT_EQ(backward.affected_rows(), 2U);
                expect_values(co_await pg_tx.fetch_cursor(name, 0), {base + 6});
                co_await pg_tx.close_cursor(name);
            }

            // Reuse the same name and FETCH text with a different cursor row shape.
            constexpr std::array refreshed_columns{std::string_view("label"), std::string_view("flag")};
            const auto expect_empty_fetch = [](const db_rows& rows, std::span<const std::string_view> columns) {
                EXPECT_TRUE(rows.empty());
                EXPECT_TRUE(std::ranges::equal(rows.column_names(), columns));
            };
            co_await pg_tx.declare_cursor(name,
                "SELECT label, flag FROM (VALUES (1, ''::text, true), (2, NULL::text, false)) AS v(i, label, flag) ORDER BY i",
                std::span<const db_value>{}, pg_cursor_scroll::scroll);
            expect_empty_fetch(co_await pg_tx.fetch_cursor(name, 0), refreshed_columns);
            const auto changed = co_await pg_tx.fetch_cursor(name, 2);
            EXPECT_TRUE(std::ranges::equal(changed.column_names(), refreshed_columns));
            EXPECT_EQ(changed.size(), 2U);
            if (changed.size() == 2) {
                EXPECT_FALSE(changed[0].at("label").is_null());
                EXPECT_EQ(changed[0].at("label").raw_text(), std::string_view{});
                EXPECT_EQ(changed[0].at("flag").as<bool>(), true);
                EXPECT_TRUE(changed[1].at("label").is_null());
                EXPECT_EQ(changed[1].at("label").raw_text(), std::nullopt);
                EXPECT_EQ(changed[1].at("flag").as<bool>(), false);
            }

            // Fetching exactly the remaining rows leaves the cursor on the last row.
            const auto last = co_await pg_tx.fetch_cursor(name, 0);
            EXPECT_EQ(last.size(), 1U);
            if (last.size() == 1) {
                EXPECT_TRUE(last.front().at("label").is_null());
                EXPECT_EQ(last.front().at("flag").as<bool>(), false);
            }
            expect_empty_fetch(co_await pg_tx.fetch_cursor(name), refreshed_columns);
            expect_empty_fetch(co_await pg_tx.fetch_cursor(name, 0), refreshed_columns);
            co_await pg_tx.close_cursor(name);

            // The same transaction can re-declare the closed cursor over an empty query.
            constexpr std::array empty_columns{std::string_view("empty_value")};
            co_await pg_tx.declare_cursor(name, "SELECT NULL::integer AS empty_value WHERE false");
            expect_empty_fetch(co_await pg_tx.fetch_cursor(name), empty_columns);
            co_await pg_tx.close_cursor(name);
            co_await transaction.commit();
        });

        co_await db.in_transaction([&](db_transaction& forward_only) -> task<void> {
            const pg_transaction pg_fwd(forward_only);
            co_await pg_fwd.declare_cursor(name, "SELECT v FROM generate_series(1, 3) AS s(v) ORDER BY v");
            expect_values(co_await pg_fwd.fetch_cursor(name, 0), {});
            expect_values(co_await pg_fwd.fetch_cursor(name), {1});
            const auto moved = co_await forward_only.execute("MOVE FORWARD 1 FROM \"Batch \"\"Cursor\"");
            EXPECT_EQ(moved.affected_rows(), 1U);
            expect_values(co_await pg_fwd.fetch_cursor(name), {3});
            try {
                (void)co_await forward_only.execute("MOVE BACKWARD 1 FROM \"Batch \"\"Cursor\"");
                ADD_FAILURE() << "a NO SCROLL cursor cannot move backward";
            } catch (const db_error& e) {
                EXPECT_EQ(e.sqlstate(), "55000");
            }
            if (forward_only.active()) {
                co_await forward_only.rollback();
            }
        });
    });
}

TEST(Ruvia, db_transaction_scalar_decode_failure_releases_slot_for_next_transaction) {
    using namespace ruvia;
    test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::reaccept, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.column_ = std::string(""), .command_ = std::string("BEGIN"), .status_ = 'T'}, {.rows_ = std::vector<std::string>({std::string("invalid-bool")}), .status_ = 'T'}, {.column_ = std::string(""), .command_ = std::string("BEGIN"), .status_ = 'T'}, {.rows_ = std::vector<std::string>({std::string("t")}), .status_ = 'T'}, {.column_ = std::string(""), .command_ = std::string("COMMIT")}}));
    decltype(auto) context = test::new_test_io_context();
    auto attachment = event_loop_attachment(context, {.queue_capacity_ = 8});
    auto config = peer.config();
    config.pool_size_per_worker_ = 1;
    db_client client(attachment.loop(), config);
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        co_await connected.executor().in_transaction([](db_transaction& transaction) -> task<void> {
            bool failed = false;
            try {
                (void)co_await pg_transaction(transaction).try_advisory_lock(7001);
            } catch (const conversion_error&) {
                failed = true;
            }
            EXPECT_TRUE(failed);
            EXPECT_TRUE(!transaction.active());
        });
        co_await connected.executor().in_transaction([](db_transaction& next) -> task<void> {
            EXPECT_TRUE(co_await pg_transaction(next).try_advisory_lock(7001));
            co_await next.commit();
        });
    });
}
}  // namespace db_transaction_operation_test
#endif

#ifdef RUVIA_ENABLE_MARIADB
TEST(Ruvia, db_mariadb_reusing_a_savepoint_name_leaves_no_hidden_savepoint) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    const peer_type::maria_reply held{.column_ = "", .status_ = 3};
    peer_type peer({held, held, held, held, held, held,
                       {.error_ = "table does not exist", .code_ = 1146, .sql_state_ = "42S02"},
                       {.column_ = ""}},
        peer_type::after_startup::idle);
    decltype(auto) context = test::new_test_io_context();
    auto attachment = event_loop_attachment(context);
    auto config = peer.config();
    config.driver_ = db_driver::mariadb;
    config.username_ = "test";
    db_client client(attachment.loop(), config);
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        co_await connected.executor().in_transaction([](db_transaction& transaction) -> task<void> {
            co_await transaction.savepoint("stage");
            co_await transaction.savepoint("middle");
            co_await transaction.savepoint("STAGE");
            co_await transaction.release_savepoint("stage");
            co_await transaction.release_savepoint("middle");
            try {
                (void)co_await transaction.query("SELECT * FROM missing_table");
                ADD_FAILURE() << "the statement should fail";
            } catch (const db_error& error) {
                EXPECT_EQ(error.sqlstate(), "42S02");
            }
            EXPECT_FALSE(transaction.active());
        });
    });
}

TEST(Ruvia, db_mariadb_releasing_replaced_unicode_savepoint_does_not_leave_transaction_active_after_error) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    const peer_type::maria_reply held{.column_ = "", .status_ = 3};
    const peer_type::maria_reply sort_key{.rows_ = {"ÉTAPE"}, .status_ = 3};
    peer_type peer({held, sort_key, held, sort_key, held, sort_key, held,
                       {.error_ = "duplicate key", .code_ = 1062, .sql_state_ = "23000"},
                       {.column_ = ""}, {.rows_ = {"available"}}},
        peer_type::after_startup::idle);
    decltype(auto) context = test::new_test_io_context();
    auto attachment = event_loop_attachment(context);
    auto config = peer.config();
    config.driver_ = db_driver::mariadb;
    config.username_ = "test";
    config.pool_size_per_worker_ = 1;
    db_client client(attachment.loop(), config);
    test::drive_backend_client(attachment, client, [](db_client& connected) -> task<void> {
        const auto executor = connected.executor();
        bool still_active = false;
        co_await executor.in_transaction([&still_active](db_transaction& transaction) -> task<void> {
            co_await transaction.savepoint("étape");
            co_await transaction.savepoint("ÉTAPE");
            co_await transaction.release_savepoint("ÉTAPE");
            try {
                (void)co_await transaction.execute("INSERT INTO records VALUES (1)");
                ADD_FAILURE() << "the duplicate insert should fail";
            } catch (const db_error& error) {
                EXPECT_EQ(error.sqlstate(), "23000");
            }
            still_active = transaction.active();
            EXPECT_FALSE(still_active);
        });
        if (still_active) {
            co_return;
        }
        const auto rows = co_await executor.query("SELECT v FROM records");
        EXPECT_EQ(rows.size(), std::size_t{1});
        if (!rows.empty()) {
            EXPECT_EQ(rows.front().at("v").raw_text(), "available");
        }
    });
}

TEST(Ruvia, db_mariadb_savepoint_recovery_requires_an_open_server_transaction) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    using namespace std::chrono_literals;
    const peer_type::maria_reply held{.column_ = "", .status_ = 3};
    const peer_type::maria_reply idle{.column_ = ""};
    for (const auto server_transaction_open : std::array<std::optional<bool>, 3>{false, true, std::nullopt}) {
        const bool still_open = server_transaction_open.value_or(false);
        SCOPED_TRACE(server_transaction_open.has_value() ? (still_open ? "open" : "ended") : "status unavailable");
        std::vector<peer_type::maria_reply> replies{
            held,
            held,
            {.error_ = "Lock wait timeout exceeded", .code_ = 1205, .sql_state_ = "HY000"},
        };
        if (server_transaction_open.has_value()) {
            replies.push_back({.rows_ = {still_open ? "1" : "0"}, .status_ = still_open ? held.status_ : idle.status_});
        } else {
            replies.push_back({.drop_ = true});
        }
        if (still_open) {
            replies.insert(replies.end(), {held, held, idle});
        }
        replies.push_back({.rows_ = {"42"}});
        peer_type peer(std::move(replies), peer_type::after_startup::reaccept);
        decltype(auto) context = test::new_test_io_context();
        auto attachment = event_loop_attachment(context);
        auto config = peer.config();
        config.driver_ = db_driver::mariadb;
        config.username_ = "test";
        config.pool_size_per_worker_ = 1;
        config.acquire_timeout_ = 1s;
        db_client client(attachment.loop(), config);
        test::drive_backend_client(attachment, client, [still_open](db_client& connected) -> task<void> {
            const auto db = connected.executor();
            const bool ok = co_await db.in_transaction([still_open](db_transaction& transaction) -> task<bool> {
                co_await transaction.savepoint("stage");
                try {
                    (void)co_await transaction.execute("UPDATE records SET v = 7 WHERE id = 1");
                    ADD_FAILURE() << "the update should report a server lock timeout";
                } catch (const db_error& error) {
                    EXPECT_EQ(error.vendor_code(), 1205);
                    EXPECT_EQ(error.sqlstate(), "HY000");
                }
                EXPECT_EQ(transaction.active(), still_open);
                if (transaction.active() != still_open) {
                    co_return false;
                }
                if (still_open) {
                    co_await transaction.rollback_to_savepoint("stage");
                    co_await transaction.release_savepoint("stage");
                    co_await transaction.commit();
                }
                co_return true;
            });
            if (!ok) {
                co_return;
            }
            const auto rows = co_await db.query("SELECT 42 AS v");
            EXPECT_EQ(rows.size(), std::size_t{1});
            if (!rows.empty()) {
                EXPECT_EQ(rows.front().at("v").as<int>(), 42);
            }
        });
    }
}

TEST(Ruvia, db_mariadb_cold_savepoint_scope_follows_a_moved_transaction) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    const peer_type::maria_reply held{.column_ = "", .status_ = 3};
    peer_type peer({held, held, {.rows_ = {"42"}, .status_ = 3}, held, {.column_ = ""}}, peer_type::after_startup::idle);
    decltype(auto) context = test::new_test_io_context();
    auto attachment = event_loop_attachment(context);
    auto config = peer.config();
    config.driver_ = db_driver::mariadb;
    config.username_ = "test";
    db_client client(attachment.loop(), config);
    test::drive_backend_client(attachment, client, [](db_client& connected) -> task<void> {
        co_await connected.executor().in_transaction([](db_transaction& transaction) -> task<void> {
            std::optional<db_transaction> moved;
            auto operation = transaction.in_savepoint("stage", [&moved]() -> task<int> {
                const auto rows = co_await moved->query("SELECT 42 AS v");
                co_return rows.front().at("v").as<int>().value();
            });
            moved.emplace(std::move(transaction));
            EXPECT_EQ(co_await std::move(operation), 42);
            co_await moved->commit();
        });
    });
}

TEST(Ruvia, db_mariadb_failing_savepoint_scope_recovers_after_its_callback_moves_the_transaction) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    const peer_type::maria_reply held{.column_ = "", .status_ = 3};
    const peer_type::maria_reply duplicate{.error_ = "duplicate key", .code_ = 1062, .sql_state_ = "23000"};
    peer_type peer({held, held, duplicate, {.rows_ = {"1"}, .status_ = 3}, held, held, duplicate, {.column_ = ""}}, peer_type::after_startup::idle);
    decltype(auto) context = test::new_test_io_context();
    auto attachment = event_loop_attachment(context);
    auto config = peer.config();
    config.driver_ = db_driver::mariadb;
    config.username_ = "test";
    db_client client(attachment.loop(), config);
    test::drive_backend_client(attachment, client, [](db_client& connected) -> task<void> {
        co_await connected.executor().in_transaction([](db_transaction& transaction) -> task<void> {
            std::optional<db_transaction> moved;
            try {
                co_await transaction.in_savepoint("stage", [&moved, &transaction]() -> task<void> {
                    moved.emplace(std::move(transaction));
                    (void)co_await moved->execute("INSERT INTO records VALUES (1)");
                });
                ADD_FAILURE() << "the duplicate insert in the callback should fail";
            } catch (const db_error& error) {
                EXPECT_EQ(error.vendor_code(), 1062);
            }
            EXPECT_TRUE(moved->active());
            try {
                (void)co_await moved->execute("INSERT INTO records VALUES (2)");
                ADD_FAILURE() << "the duplicate insert outside the savepoint should fail";
            } catch (const db_error& error) {
                EXPECT_EQ(error.vendor_code(), 1062);
            }
            EXPECT_FALSE(moved->active());
        });
    });
}

TEST(Ruvia, db_mariadb_unicode_savepoint_shares_one_timeout_across_both_commands) {
    using namespace ruvia;
    using namespace std::chrono_literals;
    using peer_type = test::backend_startup_peer;
    peer_type peer({{.column_ = "", .status_ = 3},
                       {.rows_ = {"ÉTAPE"}, .status_ = 3, .hold_ = 1},
                       {.column_ = "", .status_ = 3, .hold_ = 2},
                       {.rows_ = {"clean"}}},
        peer_type::after_startup::reaccept);
    decltype(auto) context = test::new_test_io_context();
    auto attachment = event_loop_attachment(context);
    auto config = peer.config();
    config.driver_ = db_driver::mariadb;
    config.username_ = "test";
    config.pool_size_per_worker_ = 1;
    db_client client(attachment.loop(), config);
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor();
        bool still_active = false;
        co_await executor.in_transaction([&connected, &peer, &still_active](db_transaction& transaction) -> task<void> {
            task_scope replies(connected.worker());
            const auto release_replies = [&connected, &peer]() -> task<void> {
                // Each reply takes less than a second; the two together take
                // longer. A fresh timeout on the second wait would accept it.
                (void)co_await sleep_for(connected.worker(), 650ms);
                peer.release_hold(1);
                (void)co_await sleep_for(connected.worker(), 700ms);
                peer.release_hold(2);
            };
            replies.spawn(release_replies());
            try {
                co_await transaction.savepoint("étape", {.timeout_ = 1s});
                ADD_FAILURE() << "the savepoint must time out before its late reply";
            } catch (const db_error& error) {
                EXPECT_EQ(error.code(), backend_error_code::timeout);
            }
            co_await replies.join();
            still_active = transaction.active();
            EXPECT_FALSE(still_active);
        });
        if (!still_active) {
            const auto rows = co_await executor.query("SELECT v FROM records");
            EXPECT_EQ(rows.size(), std::size_t{1});
            if (!rows.empty()) {
                EXPECT_EQ(rows.front().at("v").raw_text(), "clean");
            }
        }
    });
}
#endif

namespace db_transaction_timeout_test {

using peer_type = ruvia::test::backend_startup_peer;

constexpr std::array drivers{
#ifdef RUVIA_ENABLE_POSTGRESQL
    ruvia::db_driver::postgresql,
#endif
#ifdef RUVIA_ENABLE_MARIADB
    ruvia::db_driver::mariadb,
#endif
};

// What the peer answers, in order, on its one connection.
enum class step : std::uint8_t {
    begin,
    // One row inside the transaction.
    row,
    // One row inside the transaction, held until release_replies().
    held_row,
    commit,
    // Two rows outside a transaction, for a stream.
    stream_rows,
};

[[nodiscard]] std::unique_ptr<peer_type> make_peer(ruvia::db_driver driver, std::initializer_list<step> steps) {
    if (driver == ruvia::db_driver::postgresql) {
        std::vector<peer_type::postgres_reply> replies{};
        for (const auto value : steps) {
            switch (value) {
                case step::begin:
                    replies.push_back({.column_ = "", .command_ = "BEGIN", .status_ = 'T'});
                    break;
                case step::row:
                    replies.push_back({.rows_ = {"kept"}, .status_ = 'T'});
                    break;
                case step::held_row:
                    replies.push_back({.rows_ = {"late"}, .status_ = 'T', .deferred_ = true});
                    break;
                case step::commit:
                    replies.push_back({.column_ = "", .command_ = "COMMIT"});
                    break;
                case step::stream_rows:
                    replies.push_back({.rows_ = {"first", "second"}, .command_ = "SELECT 2"});
                    break;
            }
        }
        return std::make_unique<peer_type>(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::move(replies));
    }
    // MariaDB status 3: autocommit with a transaction open.
    std::vector<peer_type::maria_reply> replies{};
    for (const auto value : steps) {
        switch (value) {
            case step::begin:
                replies.push_back({.column_ = "", .status_ = 3});
                break;
            case step::row:
                replies.push_back({.rows_ = {"kept"}, .status_ = 3});
                break;
            case step::held_row:
                replies.push_back({.rows_ = {"late"}, .status_ = 3, .deferred_ = true});
                break;
            case step::commit:
                replies.push_back({.column_ = "", .status_ = 2});
                break;
            case step::stream_rows:
                replies.push_back({.rows_ = {"first", "second"}});
                break;
        }
    }
    return std::make_unique<peer_type>(std::move(replies), peer_type::after_startup::idle);
}

[[nodiscard]] bool sent_statement(peer_type& peer, ruvia::db_driver driver, std::string_view sql) {
    if (driver == ruvia::db_driver::postgresql) {
        const auto parses = peer.postgres_parses();
        return std::ranges::any_of(parses, [&](const auto& parse) {
            return parse.sql_ == sql;
        });
    }
    const auto commands = peer.maria_commands();
    return std::ranges::any_of(commands, [&](const std::string& command) {
        return command.find(sql) != std::string::npos;
    });
}

// Waits for the peer's sessions to end on a blocking-pool thread, so the
// worker keeps running the timers and closes under test meanwhile. The peer
// outlives the wait: drive_client() joins the pool before returning.
ruvia::task<void> await_disconnects(const ruvia::worker_ref& worker, peer_type& peer) {
    auto waited = co_await ruvia::run_blocking(worker, [target = &peer] {
        target->wait_for_disconnects();
    });
    waited.value();
}

template <typename callback_type>
void drive_client(peer_type& peer, ruvia::db_driver driver, std::optional<ruvia::timeout_duration> transaction_timeout, callback_type&& callback) {
    auto config = peer.config();
    config.driver_ = driver;
    config.transaction_timeout_ = transaction_timeout;
    ruvia::blocking_pool waits({.thread_count_ = 1});
    decltype(auto) context_value = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(context_value, {.queue_capacity_ = 8, .blocking_pool_ = &waits});
    ruvia::db_client client(attachment.loop(), config);
    try {
        ruvia::test::drive_backend_client(attachment, client, std::forward<callback_type>(callback));
    } catch (...) {
        waits.join();
        throw;
    }
    waits.join();
}

TEST(Ruvia, db_transaction_operation_views_tighten_inherited_budgets_on_every_execution_route) {
    using namespace ruvia;
    for (const auto driver : drivers) {
        for (int route = 0; route != 4; ++route) {
            auto peer = make_peer(driver, {step::begin, step::held_row});
            drive_client(*peer, driver, std::chrono::seconds(5), [&](db_client& connected) -> task<void> {
                co_await connected.executor().with_options({.timeout_ = std::chrono::milliseconds(200)}).in_transaction([&](db_transaction& transaction) -> task<void> {
                    const auto commands = transaction.with_options({.timeout_ = std::chrono::milliseconds(100)});
                    const auto derived = commands.with_options({.timeout_ = std::chrono::seconds(5)});
                    const auto started = std::chrono::steady_clock::now();
                    std::optional<std::error_code> code;
                    try {
                        if (route == 0) {
                            (void)co_await derived.query("SELECT v FROM records");
                        } else if (route == 1) {
                            (void)co_await derived.execute("UPDATE records SET v = 1");
                        } else if (route == 2) {
                            (void)co_await derived.repository<entity>().find_and_count();
                        } else {
                            co_await transaction.commit({.timeout_ = std::chrono::seconds(5)});
                        }
                    } catch (const db_error& error) {
                        code = error.code();
                    }
                    EXPECT_TRUE(code == backend_error_code::timeout);
                    EXPECT_TRUE(std::chrono::steady_clock::now() - started < std::chrono::seconds(1));
                    EXPECT_TRUE(!transaction.active());
                });
                peer->release_replies();
                co_await await_disconnects(connected.worker(), *peer);
            });
        }
    }
}

TEST(Ruvia, db_config_transaction_timeout_rejects_non_positive_values) {
    using namespace ruvia;
    event_loop_pool pool({.loop_count_ = 1});
    for (const auto driver : drivers) {
        for (const auto value : {std::chrono::milliseconds(0), std::chrono::milliseconds(-1)}) {
            const db_config config{.driver_ = driver, .transaction_timeout_ = value};
            bool client_rejected = false;
            bool migrator_rejected = false;
            try {
                db_client client(pool.loop(0), config);
            } catch (const std::invalid_argument&) {
                client_rejected = true;
            }
            try {
                db_migrator migrator(pool.loop(0), config);
            } catch (const std::invalid_argument&) {
                migrator_rejected = true;
            }
            EXPECT_TRUE(client_rejected);
            EXPECT_TRUE(migrator_rejected);
        }
    }
    pool.join();
}

// The holder keeps the transaction while it awaits something else, such as a
// remote call. The lease timer closes the session at the deadline, so the
// server rolls back and releases the locks without waiting for the holder;
// commit then reports the timeout and sends nothing.
TEST(Ruvia, db_transaction_held_idle_past_its_deadline_closes_the_session_and_fails_commit) {
    using namespace ruvia;
    for (const auto driver : drivers) {
        auto peer = make_peer(driver, {step::begin});
        std::optional<std::error_code> code;
        bool ended = false;
        drive_client(*peer, driver, std::chrono::milliseconds(100), [&](db_client& connected) -> task<void> {
            co_await connected.executor().in_transaction([&](db_transaction& transaction) -> task<void> {
                (void)co_await sleep_for(connected.worker(), std::chrono::milliseconds(300));
                // Throws unless the session already ended while the transaction sat idle.
                co_await await_disconnects(connected.worker(), *peer);
                try {
                    co_await transaction.commit();
                } catch (const db_error& error) {
                    code = error.code();
                }
                ended = !transaction.active();
            });
        });
        EXPECT_TRUE(code == backend_error_code::timeout);
        EXPECT_TRUE(ended);
        EXPECT_TRUE(!sent_statement(*peer, driver, "COMMIT"));
    }
}

// Half the transaction's time passes idle; the statement then waits on a reply
// that never comes. command_timeout_ (30 s) alone would let it wait on: it gets
// only what is left of the transaction, fails with timeout, ends the
// transaction and closes the connection instead of returning it to the pool.
TEST(Ruvia, db_transaction_statement_is_bounded_by_the_remaining_transaction_time) {
    using namespace ruvia;
    constexpr auto lease = std::chrono::milliseconds(600);
    for (const auto driver : drivers) {
        auto peer = make_peer(driver, {step::begin, step::held_row});
        std::optional<std::error_code> code;
        std::chrono::steady_clock::duration statement_time{};
        bool ended = false;
        drive_client(*peer, driver, lease, [&](db_client& connected) -> task<void> {
            co_await connected.executor().in_transaction([&](db_transaction& transaction) -> task<void> {
                (void)co_await sleep_for(connected.worker(), lease / 2);
                const auto started = std::chrono::steady_clock::now();
                try {
                    (void)co_await transaction.with_options({.timeout_ = std::chrono::seconds(5)}).query("SELECT v FROM records");
                } catch (const db_error& error) {
                    code = error.code();
                }
                statement_time = std::chrono::steady_clock::now() - started;
                ended = !transaction.active();
            });
            peer->release_replies();
            // Throws unless the timed-out connection was closed.
            co_await await_disconnects(connected.worker(), *peer);
        });
        EXPECT_TRUE(code == backend_error_code::timeout);
        EXPECT_TRUE(statement_time < lease);
        EXPECT_TRUE(ended);
    }
}

// Without a transaction deadline, idle time between operations ends nothing:
// the same idle period that expires a 100 ms transaction above leaves this one
// committing on its original session.
TEST(Ruvia, db_transaction_without_a_deadline_keeps_its_session_while_idle) {
    using namespace ruvia;
    for (const auto driver : drivers) {
        auto peer = make_peer(driver, {step::begin, step::row, step::commit});
        std::string value{};
        bool committed = false;
        drive_client(*peer, driver, std::nullopt, [&](db_client& connected) -> task<void> {
            co_await connected.executor().in_transaction([&](db_transaction& transaction) -> task<void> {
                (void)co_await sleep_for(connected.worker(), std::chrono::milliseconds(300));
                const auto rows = co_await transaction.query("SELECT v FROM records");
                if (!rows.empty()) {
                    value = rows.front().at("v").as<std::string_view>().value_or("");
                }
                co_await transaction.commit();
                committed = !transaction.active();
            });
        });
        EXPECT_TRUE(value == "kept");
        EXPECT_TRUE(committed);
        EXPECT_TRUE(sent_statement(*peer, driver, "COMMIT"));
        EXPECT_EQ(peer->startups(), std::size_t{1});
    }
}

// A stream held between reads past its deadline loses its session the same
// way; either terminal operation reports timeout, even with unread rows buffered.
TEST(Ruvia, db_stream_held_idle_past_its_deadline_closes_the_session_and_fails_read_or_close) {
    using namespace ruvia;
    for (const auto driver : drivers) {
        for (const bool close : {false, true}) {
            auto peer = make_peer(driver, {step::stream_rows});
            std::string first{};
            std::optional<std::error_code> code;
            bool ended = false;
            drive_client(*peer, driver, std::chrono::milliseconds(100), [&](db_client& connected) -> task<void> {
                auto stream = co_await connected.executor().query_stream("SELECT v FROM records");
                if (const auto row = co_await stream.read(); row) {
                    first = row->at("v").as<std::string_view>().value_or("");
                }
                (void)co_await sleep_for(connected.worker(), std::chrono::milliseconds(300));
                // Throws unless the session already ended while the stream sat idle.
                co_await await_disconnects(connected.worker(), *peer);
                try {
                    if (close) {
                        co_await stream.close();
                    } else {
                        (void)co_await stream.read();
                    }
                } catch (const db_error& error) {
                    code = error.code();
                }
                ended = !stream.active();
                co_await stream.close();
            });
            EXPECT_TRUE(first == "first");
            EXPECT_TRUE(code == backend_error_code::timeout);
            EXPECT_TRUE(ended);
        }
    }
}

#if defined(RUVIA_ENABLE_POSTGRESQL)
TEST(Ruvia, db_stream_result_move_retains_request_stop_token_over_explicit_unstopped_option) {
    using namespace ruvia;
    test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::idle, std::vector<test::backend_startup_peer::postgres_reply>({{.rows_ = {"first", "held"}, .command_ = "SELECT 2", .deferred_ = true, .first_row_before_hold_ = true}}));
    asio::io_context io;
    blocking_pool pool({.thread_count_ = 1});
    auto attachment = event_loop_attachment(io, {.queue_capacity_ = 16, .blocking_pool_ = &pool});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    db_client client(loop, peer.config());

    std::string first_row{};
    std::optional<std::error_code> observed_code;
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::address_v4::loopback(), 0});
    const auto port = acceptor.local_endpoint().port();
    asio::ip::tcp::socket peer_socket(io);
    peer_socket.connect(acceptor.local_endpoint());
    auto accepted = acceptor.accept();
    const std::string http_request = "GET /stream HTTP/1.1\r\nHost: localhost\r\n\r\n";
    asio::write(peer_socket, asio::buffer(http_request));

    const auto run = [&]() -> task<void> {
        co_await client.connect();
        worker_signal entered(worker);
        router routes(worker);
        routes.install(bind_db("main", client));
        routes.get("/stream", [&](context& c) -> task<http_response> {
            stop_source uncancelled;
            auto stream = co_await db(c, "main").with_options({.stop_token_ = uncancelled.token()}).query_stream("SELECT v FROM records");
            auto moved = std::move(stream);
            if (const auto row = co_await moved.read(); row) {
                first_row = row->at("v").as<std::string_view>().value_or("");
            }
            entered.notify();
            try {
                (void)co_await moved.read();
            } catch (const db_error& error) {
                observed_code = error.code();
            }
            co_return c.text("done");
        });
        routes.freeze();

        http_server server(loop, {.request_stream_ = [&](request_stream& stream_value) {
            return routes.dispatch(stream_value);
        }});
        co_await server.add_connection_service({.address_ = "127.0.0.1", .http_ = port, .dispatch_ = listener_dispatch::request_stream});
        co_await server.start();
        server.adopt({.address_ = "127.0.0.1", .port_ = port}, accepted.release());
        co_await entered.wait();
        co_await server.shutdown();
        peer.release_replies();
        co_await client.shutdown();
        attachment.request_stop();
    };

    auto root = loop.submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    EXPECT_EQ(first_row, "first");
    EXPECT_EQ(observed_code, std::optional<std::error_code>(backend_error_code::cancelled));
}
#endif

}  // namespace db_transaction_timeout_test

#if defined(RUVIA_ENABLE_POSTGRESQL)

namespace db_pg_connect_tests {

ruvia::task<void> connect_until_stopped(ruvia::db_client& client, bool& cancelled) {
    try {
        co_await client.connect();
    } catch (const ruvia::db_error& error) {
        if (error.code() != ruvia::backend_error_code::closing) {
            throw;
        }
        cancelled = true;
    }
}

ruvia::task<bool> can_create_operation(ruvia::db_client& client) {
    try {
        // A cold operation exercises the public connected-client contract
        // without requiring the startup peer to implement query execution.
        auto operation = client.executor().query("SELECT 1");
        (void)operation;
        co_return true;
    } catch (const std::logic_error&) {
        co_return false;
    }
}

TEST(Ruvia, db_client_rejects_duplicate_connect_without_interrupting_startup) {
    ruvia::test::backend_startup_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    auto loop = pool.loop(0);
    ruvia::db_client client(loop, peer.config());
    pool.start();
    auto first = loop.submit(client.connect()).take_value();
    peer.wait_for_startup();
    auto duplicate = loop.submit(client.connect()).take_value();
    duplicate.wait();
    peer.authenticate();
    first.wait();
    auto ready = loop.submit(can_create_operation(client)).take_value();
    ready.wait();
    auto closing = loop.submit(client.shutdown()).take_value();
    closing.wait();
    pool.join();
    std::move(first).take_value();
    std::move(closing).take_value();
    bool rejected = false;
    try {
        std::move(duplicate).take_value();
    } catch (const std::logic_error&) {
        rejected = true;
    }
    EXPECT_TRUE(rejected);
    EXPECT_TRUE(std::move(ready).take_value());
}

TEST(Ruvia, db_client_rejects_duplicate_connect_without_closing_connected_client) {
    ruvia::test::backend_startup_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    auto loop = pool.loop(0);
    ruvia::db_client client(loop, peer.config());
    pool.start();
    auto first = loop.submit(client.connect()).take_value();
    peer.wait_for_startup();
    peer.authenticate();
    first.wait();
    auto duplicate = loop.submit(client.connect()).take_value();
    duplicate.wait();
    auto ready = loop.submit(can_create_operation(client)).take_value();
    ready.wait();
    auto closing = loop.submit(client.shutdown()).take_value();
    closing.wait();
    pool.join();
    std::move(first).take_value();
    std::move(closing).take_value();
    bool rejected = false;
    try {
        std::move(duplicate).take_value();
    } catch (const std::logic_error&) {
        rejected = true;
    }
    EXPECT_TRUE(rejected);
    EXPECT_TRUE(std::move(ready).take_value());
}

TEST(Ruvia, db_client_fresh_request_stop_and_loop_stop_share_worker_completion) {
    for (int iteration = 0; iteration < 64; ++iteration) {
        ruvia::event_loop_pool pool({.loop_count_ = 1});
        ruvia::db_client client(pool.loop(0), {.driver_ = ruvia::db_driver::postgresql});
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

TEST(Ruvia, db_client_cold_connect_can_be_discarded_before_pool_start) {
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    {
        ruvia::db_client client(pool.loop(0), {.driver_ = ruvia::db_driver::postgresql});
        auto cold = client.connect();
        (void)cold;
    }
    pool.join();
    const auto retired_loop = pool.loop(0);
    EXPECT_TRUE(!retired_loop.worker().accepting());
}

TEST(Ruvia, db_client_event_loop_stop_awaits_retirement_of_pending_authentication) {
    for (const bool use_attachment_run : {false, true}) {
        ruvia::test::backend_startup_peer peer;
        asio::io_context io;
        auto attachment = ruvia::event_loop_attachment(io);
        ruvia::db_client client(attachment.loop(), peer.config());
        bool cancelled = false;
        auto root = attachment.loop().submit(connect_until_stopped(client, cancelled)).take_value();
        std::thread driver([&] {
            if (use_attachment_run) {
                attachment.run();
            } else {
                io.run();
            }
        });
        std::exception_ptr peer_failure;
        try {
            peer.wait_for_startup();
        } catch (...) {
            peer_failure = std::current_exception();
        }
        attachment.request_stop();
        driver.join();
        std::move(root).take_value();
        if (peer_failure) {
            std::rethrow_exception(peer_failure);
        }
        EXPECT_TRUE(cancelled);
        EXPECT_TRUE(!client.worker().accepting());
    }
}

TEST(Ruvia, db_client_shutdown_waiters_join_pending_authentication) {
    ruvia::test::backend_startup_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    auto loop = pool.loop(0);
    ruvia::db_client client(loop, peer.config());
    pool.start();
    auto first = loop.submit(client.connect()).take_value();
    peer.wait_for_startup();
    auto closing = loop.submit(client.shutdown()).take_value();
    auto also_closing = loop.submit(client.shutdown()).take_value();
    first.wait();
    closing.wait();
    also_closing.wait();
    auto ready = loop.submit(can_create_operation(client)).take_value();
    ready.wait();
    auto closed_again = loop.submit(client.shutdown()).take_value();
    closed_again.wait();
    pool.join();
    bool cancelled = false;
    try {
        std::move(first).take_value();
    } catch (const ruvia::db_error& error) {
        if (error.code() != ruvia::backend_error_code::closing) {
            throw;
        }
        cancelled = true;
    }
    std::move(closing).take_value();
    std::move(also_closing).take_value();
    std::move(closed_again).take_value();
    EXPECT_TRUE(cancelled);
    EXPECT_TRUE(!std::move(ready).take_value());
}

}  // namespace db_pg_connect_tests

#endif

namespace db_entity_interop_test {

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

RUVIA_DB_ENTITY(
    surface_department_entity,
    "departments",
    RUVIA_DB_COLUMN(id, std::int64_t, {.primary_key_ = true}),
    RUVIA_DB_COLUMN(title, std::string));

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
    RUVIA_DB_MANY_TO_ONE(department, surface_department_entity, RUVIA_DB_JOIN_COLUMN(department_id, id)));

RUVIA_DB_PROJECTION(
    surface_account_summary,
    RUVIA_DB_COLUMN(handle, std::string),
    RUVIA_DB_COLUMN(balance, ruvia::decimal));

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

}  // namespace db_entity_interop_test

TEST(Ruvia, orm_rich_types_json_serialization_transactional_patch_and_field_comparisons) {
    using namespace db_entity_interop_test;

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
    EXPECT_NE(json_out.find(R"("avatar":"AQL/")"), std::string_view::npos);
    EXPECT_NE(json_out.find(R"("id":"018f3b5c-7d8e-7000-8000-aabbccddeeff")"), std::string::npos);
    EXPECT_NE(json_out.find(R"("joined_on":"2026-05-19")"), std::string::npos);
    EXPECT_NE(json_out.find(R"("updated_at":"2026-05-19T12:00:00.000500Z")"), std::string::npos);

    ruvia::entity_rows<surface_account_summary> summaries;
    surface_account_summary sum;
    sum.set<"handle">("bob").set<"balance">(bal);
    summaries.push_back(std::move(sum));
    EXPECT_EQ(ruvia::to_json(summaries), R"([{"handle":"bob","balance":"12345.67"}])");

    std::string long_unpatched_handle(128, 'h');
    cloned.set<"handle">(long_unpatched_handle);
    const char* const handle_ptr_before = cloned.get<"handle">().data();
    const auto* const dept_ptr_before = &cloned.get<"department">();

    auto failing_patch = ruvia::parse_json<bad_null_patch>(R"({"balance":"999.99","handle":null})").value();
    EXPECT_THROW(ruvia::apply_model_patch(cloned, failing_patch), std::invalid_argument);
    EXPECT_EQ(cloned.get<"balance">(), bal);
    EXPECT_EQ(cloned.get<"handle">(), long_unpatched_handle);
    EXPECT_EQ(cloned.get<"handle">().data(), handle_ptr_before);
    EXPECT_EQ(&cloned.get<"department">(), dept_ptr_before);

    auto valid_patch = ruvia::parse_json<surface_account_patch_dto>(R"({"tier":"enterprise","avatar":null,"metadata":{"theme":"light"},"tags":["v2"],"audit_seq":555})").value();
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
    EXPECT_EQ(pg_lit_stmt.sql(), R"(SELECT E'\\x0102ff'::bytea AS "raw")");
#endif
#ifdef RUVIA_ENABLE_MARIADB
    ruvia::db_query maria_lit;
    maria_lit.select({ruvia::db_expr::value(ruvia::byte_view(raw_avatar)).as("raw")});
    const auto maria_lit_stmt = maria_lit.compile(ruvia::db_driver::mariadb, ruvia::db_parameter_mode::literal);
    EXPECT_NE(maria_lit_stmt.sql().find("X'0102ff'"), std::string_view::npos);
#endif
}

namespace db_savepoint_contract_test {

struct sync_tx_fn final {
    int operator()(ruvia::db_transaction&) const {
        return 1;
    }
};

struct sync_sp_fn final {
    int operator()() const {
        return 1;
    }
};

template <typename executor_type, typename fn_type>
concept accepts_in_transaction = requires(const executor_type& ex, fn_type fn) {
    ex.in_transaction(fn);
};

template <typename tx_type, typename fn_type>
concept accepts_in_savepoint = requires(tx_type& tx, fn_type fn) {
    tx.in_savepoint("sp", fn);
};

static_assert(!accepts_in_transaction<ruvia::db_executor, sync_tx_fn>);
static_assert(!accepts_in_savepoint<ruvia::db_transaction, sync_sp_fn>);

}  // namespace db_savepoint_contract_test

TEST(Ruvia, db_savepoint_sync_validation_and_local_cancel_preserves_outer_transaction) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
#ifdef RUVIA_ENABLE_POSTGRESQL
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
        {
            {.column_ = "", .command_ = "BEGIN", .status_ = 'T'},
            {.column_ = "", .command_ = "SAVEPOINT", .status_ = 'T'},
            {.column_ = "", .command_ = "ROLLBACK", .status_ = 'T'},
            {.column_ = "", .command_ = "RELEASE", .status_ = 'T'},
            {.column_ = "ok", .rows_ = {"1"}, .status_ = 'T'},
            {.column_ = "", .command_ = "COMMIT"},
        });
    auto config = peer.config();
#else
    peer_type peer(
        std::vector<peer_type::maria_reply>({
            {.column_ = "", .status_ = 3},
            {.column_ = "", .status_ = 3},
            {.column_ = "", .status_ = 3},
            {.column_ = "", .status_ = 3},
            {.column_ = "ok", .rows_ = {"1"}, .status_ = 3},
            {.column_ = "", .status_ = 2},
        }),
        peer_type::after_startup::idle);
    auto config = peer.config();
    config.driver_ = db_driver::mariadb;
    config.username_ = "test";
#endif
    decltype(auto) io = test::new_test_io_context();
    event_loop_attachment attachment(io);
    db_client client(attachment.loop(), config);
    test::drive_backend_client(attachment, client, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        const auto noop_tx = [](db_transaction&) -> task<void> {
            co_return;
        };
        // Synchronous validation before co_await:
        EXPECT_THROW((void)db.in_transaction(noop_tx, {.retry_base_delay_ = std::chrono::milliseconds(0)}), std::invalid_argument);
        EXPECT_THROW((void)db.in_transaction(noop_tx, {.retry_base_delay_ = std::chrono::milliseconds(10), .retry_max_delay_ = std::chrono::milliseconds(5)}), std::invalid_argument);

        co_await db.in_transaction([](db_transaction& tx) -> task<void> {
            const auto noop_sp = []() -> task<void> {
                co_return;
            };
            // Savepoint name is validated synchronously before returning the cold task.
            EXPECT_THROW((void)tx.in_savepoint("", noop_sp), std::invalid_argument);

            // Local cancellation inside in_savepoint rolls back only the savepoint
            // via an unaffected cleanup options budget, keeping the outer transaction alive.
            stop_source local_stop;
            bool got_cancelled = false;
            try {
                co_await tx.in_savepoint(
                    "sp_local",
                    [&tx, &local_stop]() -> task<void> {
                    local_stop.request_stop();
                    (void)co_await tx.with_options({.stop_token_ = local_stop.token()}).execute("UPDATE items SET v = 1");
                },
                    {.stop_token_ = local_stop.token()});
            } catch (const db_error& err) {
                got_cancelled = (err.code() == backend_error_code::cancelled);
            }
            EXPECT_TRUE(got_cancelled);
            EXPECT_TRUE(tx.active());

            const auto rows = co_await tx.query("SELECT 1 AS ok");
            EXPECT_EQ(rows.size(), std::size_t{1});
            co_await tx.commit();
        });
    });
}

TEST(Ruvia, db_nested_savepoint_recovers_after_parent_local_cancellation) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
#ifdef RUVIA_ENABLE_POSTGRESQL
    const peer_type::postgres_reply savepoint{.column_ = "", .command_ = "SAVEPOINT", .status_ = 'T'};
    const peer_type::postgres_reply rollback{.column_ = "", .command_ = "ROLLBACK", .status_ = 'T'};
    const peer_type::postgres_reply release{.column_ = "", .command_ = "RELEASE", .status_ = 'T'};
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
        {{.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, savepoint, savepoint, rollback, release, rollback, release,
            {.rows_ = {"kept"}, .status_ = 'T'}, {.column_ = "", .command_ = "COMMIT"}});
    const auto config = peer.config();
#else
    const peer_type::maria_reply open{.column_ = "", .status_ = 3};
    peer_type peer({open, open, open, open, open, open, open, {.rows_ = {"kept"}, .status_ = 3}, {.column_ = ""}}, peer_type::after_startup::idle);
    auto config = peer.config();
    config.driver_ = db_driver::mariadb;
    config.username_ = "test";
#endif
    decltype(auto) io = test::new_test_io_context();
    event_loop_attachment attachment(io);
    db_client client(attachment.loop(), config);
    test::drive_backend_client(attachment, client, [](db_client& connected) -> task<void> {
        co_await connected.executor().in_transaction([](db_transaction& tx) -> task<void> {
            stop_source parent_stop;
            const auto parent = [&]() -> task<void> {
                try {
                    co_await tx.in_savepoint("child", [&]() -> task<void> {
                        parent_stop.request_stop();
                        (void)co_await tx.execute("UPDATE records SET v = 'cancelled'");
                    });
                } catch (const db_error& error) {
                    EXPECT_EQ(error.code(), backend_error_code::cancelled);
                    EXPECT_TRUE(tx.active());
                    throw;
                }
                ADD_FAILURE() << "the child did not report the parent savepoint cancellation";
            };
            try {
                co_await tx.in_savepoint("parent", parent, {.stop_token_ = parent_stop.token()});
                ADD_FAILURE() << "the parent did not propagate the cancellation";
            } catch (const db_error& error) {
                EXPECT_EQ(error.code(), backend_error_code::cancelled);
            }
            EXPECT_TRUE(tx.active());
            if (tx.active()) {
                const auto rows = co_await tx.query("SELECT v FROM records");
                EXPECT_EQ(rows.size(), 1U);
                if (!rows.empty()) {
                    EXPECT_EQ(rows.front().at("v").raw_text(), "kept");
                }
                co_await tx.commit();
            }
        });
    });
#ifdef RUVIA_ENABLE_POSTGRESQL
    std::vector<std::string> commands;
    for (const auto& parse : peer.postgres_parses()) {
        commands.push_back(parse.sql_);
    }
    EXPECT_EQ(commands, (std::vector<std::string>{"BEGIN", "SAVEPOINT \"parent\"", "SAVEPOINT \"child\"", "ROLLBACK TO SAVEPOINT \"child\"", "RELEASE SAVEPOINT \"child\"", "ROLLBACK TO SAVEPOINT \"parent\"", "RELEASE SAVEPOINT \"parent\"", "SELECT v FROM records", "COMMIT"}));
#else
    EXPECT_EQ(peer.maria_queries(), (std::vector<std::string>{"START TRANSACTION", "SAVEPOINT `parent`", "SAVEPOINT `child`", "ROLLBACK TO SAVEPOINT `child`", "RELEASE SAVEPOINT `child`", "ROLLBACK TO SAVEPOINT `parent`", "RELEASE SAVEPOINT `parent`", "SELECT v FROM records", "COMMIT"}));
#endif
}
