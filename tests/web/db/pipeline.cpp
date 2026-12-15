#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <asio/post.hpp>
#include <gtest/gtest.h>

#include "backend_client_fixture.h"
#include "ruvia/db_entity_codec.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_query.h"
#include "ruvia/event_loop.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_scope.h"
#include "worker_task_fixture.h"

namespace pipeline_test {

enum class shape_state : std::uint8_t { cold,
    quoted,
    null_label };
RUVIA_ENUM(shape_state, RUVIA_ENUM_VALUE(shape_state::cold, "cold"), RUVIA_ENUM_VALUE(shape_state::quoted, R"(comma,quote"slash\)"), RUVIA_ENUM_VALUE(shape_state::null_label, "NULL"));

using shape_states = std::vector<std::optional<shape_state>>;
constexpr ruvia::db_column_options nullable_shape_field{.nullable_ = true};
RUVIA_DB_PROJECTION(prepared_shape,
    ruvia::db_column<"point", std::string, nullable_shape_field>,
    ruvia::db_column<"states", shape_states, nullable_shape_field>,
    ruvia::db_column<"score", int, nullable_shape_field>,
    ruvia::db_column<"state", shape_state, nullable_shape_field>);

[[nodiscard]] inline std::vector<std::string> parsed_sql(peer_type& peer) {
    std::vector<std::string> sql{};
    for (const auto& parse : peer.postgres_parses()) {
        sql.push_back(parse.sql_);
    }
    return sql;
}

}  // namespace pipeline_test

TEST(Ruvia, db_transaction_pipeline_follows_moves_and_rejects_expired_flushes) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
        {{.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, {.rows_ = {"inside"}, .status_ = 'T'}, {.column_ = "", .command_ = "COMMIT"}});
    decltype(auto) io = test::new_test_io_context();
    event_loop_attachment attachment(io);
    db_client client(attachment.loop(), peer.config());
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        std::optional<db_pipeline> pipeline;
        std::optional<task<std::vector<db_pipeline_result>>> pending;
        co_await connected.executor().with_options({.timeout_ = std::chrono::seconds(5)}).in_transaction([&](db_transaction& original) -> task<void> {
            pipeline.emplace(original.pipeline());
            pipeline->query("SELECT 'inside'");
            auto moved = std::move(original);
            const auto result = co_await pipeline->flush();
            EXPECT_EQ(result.at(0).rows().front()[0].as<std::string_view>(), "inside");
            pending.emplace(pipeline->query("SELECT 'must not run'").flush());
            co_await moved.commit();
            EXPECT_THROW((void)co_await pipeline->flush(), std::logic_error);
        });
        EXPECT_THROW((void)co_await std::move(*pending), std::logic_error);
        EXPECT_THROW((void)co_await pipeline->query("SELECT 'not pooled'").flush(), std::logic_error);
    });
}

TEST(Ruvia, db_postgresql_exhausted_stream_preserves_buffered_results_and_connection) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    for (const bool empty : {false, true}) {
        std::vector<peer_type::postgres_reply> replies{};
        // The buffered SQL is first uncached, then prepared, then a cache hit.
        for (int iteration = 0; iteration < 3; ++iteration) {
            replies.push_back({.rows_ = empty ? std::vector<std::string>() : std::vector<std::string>({std::string("stream-a"), std::string("stream-b")}), .command_ = empty ? "SELECT 0" : "SELECT 2"});
            replies.push_back({.rows_ = {"buffered-a", "buffered-b"}, .command_ = "SELECT 2"});
        }
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::move(replies));
        decltype(auto) context = test::new_test_io_context();
        auto attachment = event_loop_attachment(context, {.queue_capacity_ = 8});
        auto config = peer.config();
        config.pool_size_per_worker_ = 1;
        db_client client(attachment.loop(), config);
        test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
            const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            for (int iteration = 0; iteration < 3; ++iteration) {
                auto stream = co_await executor.query_stream("SELECT v FROM streamed WHERE id > $1", iteration);
                const auto names = stream.column_names();
                EXPECT_EQ(names.size(), std::size_t{1});
                EXPECT_TRUE(!names.empty() && names.front() == "v");
                std::vector<std::string> values{};
                while (auto row = co_await stream.read()) {
                    values.emplace_back(row->at("v").as<std::string_view>().value_or(""));
                }
                EXPECT_TRUE((values == (empty ? std::vector<std::string>() : std::vector<std::string>({std::string("stream-a"), std::string("stream-b")}))));
                EXPECT_TRUE(!stream.active());
                EXPECT_EQ(stream.column_names().data(), names.data());
                EXPECT_TRUE(!names.empty() && names.front() == "v");
                co_await stream.close();
                EXPECT_EQ(stream.column_names().data(), names.data());
                const auto rows = co_await executor.query("SELECT v FROM buffered WHERE id > $1", iteration);
                EXPECT_EQ(rows.size(), std::size_t{2});
                if (rows.size() == 2) {
                    EXPECT_TRUE(rows[0].at("v").as<std::string_view>() == "buffered-a");
                    EXPECT_TRUE(rows[1].at("v").as<std::string_view>() == "buffered-b");
                }
            }
        });
        EXPECT_EQ(peer.startups(), std::size_t{1});
    }
}

TEST(Ruvia, db_postgresql_utc_parameters_keep_the_offset_in_buffered_and_streamed_queries) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    const utc_seconds seconds = std::chrono::sys_days(std::chrono::year{2024} / 2 / 29);
    const db_value timestamp(seconds + std::chrono::microseconds(123456));
    constexpr std::string_view sql = "SELECT $1::timestamptz AS v";
    const std::array results{
        "2024-02-29 05:00:00.123456+05",
        "2024-02-29 05:30:00.123456+05:30",
        "2024-02-29 00:09:21.123456+00:09:21",
        "2024-02-28 20:29:08.123456-03:30:52",
    };
    std::vector<peer_type::postgres_reply> replies;
    for (const auto* result : results) {
        replies.push_back({.rows_ = {result}});
    }
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::move(replies));
    decltype(auto) context = test::new_test_io_context();
    auto attachment = event_loop_attachment(context, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        const auto expected = seconds + std::chrono::microseconds(123456);
        for (int i = 0; i < 3; ++i) {
            const auto rows = co_await executor.query(sql, timestamp);
            EXPECT_EQ(rows.size(), std::size_t{1});
            if (!rows.empty()) {
                EXPECT_EQ(rows[0].at("v").as<utc_microseconds>(), expected);
            }
        }
        auto stream = co_await executor.query_stream(sql, timestamp);
        const auto streamed = co_await stream.read();
        EXPECT_TRUE(streamed.has_value());
        if (streamed) {
            EXPECT_EQ(streamed->at("v").as<utc_microseconds>(), expected);
        }
        EXPECT_FALSE(co_await stream.read());
    });
    std::vector<std::optional<std::string>> bound_values;
    for (const auto& parse : peer.postgres_parses()) {
        EXPECT_EQ(parse.parameter_types_, std::vector<std::uint32_t>{0});
        bound_values.insert(bound_values.end(), parse.parameter_values_.begin(), parse.parameter_values_.end());
    }
    EXPECT_EQ(bound_values, std::vector<std::optional<std::string>>(4, "2024-02-29T00:00:00.123456Z"));
}

TEST(Ruvia, db_postgresql_live_prepared_results_keep_timestamps_and_native_bytes) {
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
    db_client client(attachment.loop(), {.driver_ = db_driver::postgresql, .port_ = port_number(port), .username_ = "ruvia", .password_ = "ruvia", .tls_ = {.mode_ = client_tls_mode::disabled}, .database_ = "ruvia", .pool_size_per_worker_ = 1});
    const utc_microseconds modern = sys_days(year{2024} / 2 / 29) + microseconds{123456};
    const utc_microseconds historical = sys_days(year{1900} / 1 / 1) + microseconds{123456};
    const utc_microseconds before_epoch = utc_microseconds{} - microseconds{1};
    const utc_microseconds first_ad = sys_days(year{1} / 1 / 1) + microseconds{123456};
    const utc_microseconds last_four_digit = sys_days(year{9999} / 12 / 31) + days{1} - microseconds{1};
    constexpr std::string_view text = "\\x00805cff \xc3\xa9";
    std::array<std::byte, 256> binary;
    for (std::size_t i = 0; i < binary.size(); ++i) {
        binary[i] = static_cast<std::byte>(i);
    }
    constexpr auto big = std::numeric_limits<std::uint64_t>::max();
    const decimal exact("-1234567890.123456789");
    constexpr std::string_view sql = "SELECT $1::timestamp AS plain, $2::timestamptz AS zoned, $2::timestamptz::text AS zoned_text, $3::date AS day, $4::numeric AS big, $5::float8 AS real, $6::text AS text, $7 AS binary, NULL::bytea AS missing, ''::bytea AS empty, $8::numeric AS exact";

    struct temporal_case final {
        utc_microseconds timestamp_;
        civil_date date_;
        std::string_view zoned_text_;
    };
    const std::array kolkata{
        temporal_case{modern, year{2024} / 2 / 29, "2024-02-29 05:30:00.123456+05:30"},
        temporal_case{historical, year{1900} / 1 / 1, "1900-01-01 05:21:10.123456+05:21:10"},
        temporal_case{before_epoch, year{1969} / 12 / 31, "1970-01-01 05:29:59.999999+05:30"},
        temporal_case{last_four_digit, year{9999} / 12 / 31, "10000-01-01 05:29:59.999999+05:30"},
    };
    const temporal_case st_johns{first_ad, year{1} / 1 / 1, "0001-12-31 20:29:08.123456-03:30:52 BC"};

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = seconds(5)});
        (void)co_await db.execute("SET DateStyle = 'ISO, MDY'");
        (void)co_await db.execute("SET bytea_output = 'hex'");
        (void)co_await db.execute("SET TIME ZONE 'Asia/Kolkata'");
        const auto check = [&](const db_row& row, const temporal_case& expected) {
            EXPECT_EQ(row.at("day").as<civil_date>(), expected.date_);
            EXPECT_EQ(row.at("plain").as<utc_microseconds>(), expected.timestamp_);
            EXPECT_EQ(row.at("plain").as<utc_milliseconds>(), floor<milliseconds>(expected.timestamp_));
            EXPECT_EQ(row.at("plain").as<ruvia::utc_seconds>(), floor<seconds>(expected.timestamp_));
            EXPECT_EQ(row.at("zoned").type(), db_value_type::utc_microseconds);
            EXPECT_EQ(row.at("zoned").raw_text(), std::nullopt);
            EXPECT_EQ(row.at("zoned_text").raw_text(), expected.zoned_text_);
            EXPECT_EQ(row.at("zoned").as<utc_microseconds>(), expected.timestamp_);
            EXPECT_EQ(row.at("zoned").as<utc_milliseconds>(), floor<milliseconds>(expected.timestamp_));
            EXPECT_EQ(row.at("zoned").as<ruvia::utc_seconds>(), floor<seconds>(expected.timestamp_));
            EXPECT_EQ(row.at("big").as<std::uint64_t>(), big);
            EXPECT_EQ(row.at("real").as<double>(), -1.25);
            EXPECT_EQ(row.at("exact").as<decimal>(), exact);
            EXPECT_EQ(row.at("text").type(), db_value_type::string);
            EXPECT_EQ(row.at("text").raw_text(), text);
            EXPECT_EQ(row.at("binary").type(), db_value_type::bytes);
            const auto raw = row.at("binary").raw_bytes();
            EXPECT_TRUE(raw && std::ranges::equal(*raw, binary));
            EXPECT_TRUE(row.at("missing").is_null());
            EXPECT_EQ(row.at("empty").type(), db_value_type::bytes);
            const auto empty = row.at("empty").raw_bytes();
            EXPECT_TRUE(empty && empty->empty());
        };
        for (const auto& expected : kolkata) {
            const auto rows = co_await db.query(sql, expected.timestamp_, expected.timestamp_, expected.date_, big, -1.25, text, byte_view(binary), exact);
            EXPECT_EQ(rows.size(), 1U);
            if (!rows.empty()) {
                check(rows.front(), expected);
            }
        }
        const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", sql);
        EXPECT_EQ(plans.size(), 1U);
        if (!plans.empty()) {
            EXPECT_GE(plans.front().at("executions").as<std::int64_t>().value_or(0), 2);
        }

        (void)co_await db.execute("SET TIME ZONE 'America/St_Johns'");
        (void)co_await db.execute("SET bytea_output = 'escape'");
        const auto st_johns_rows = co_await db.query(sql, st_johns.timestamp_, st_johns.timestamp_, st_johns.date_, big, -1.25, text, byte_view(binary), exact);
        EXPECT_EQ(st_johns_rows.size(), 1U);
        if (!st_johns_rows.empty()) {
            check(st_johns_rows.front(), st_johns);
        }

        auto stream = co_await db.query_stream(sql, st_johns.timestamp_, st_johns.timestamp_, st_johns.date_, big, -1.25, text, byte_view(binary), exact);
        const auto row = co_await stream.read();
        EXPECT_TRUE(row);
        if (row) {
            check(*row, st_johns);
        }
        EXPECT_FALSE(co_await stream.read());

        const utc_microseconds leap = sys_days{year{0} / 2 / 29} + hours{12};
        const utc_microseconds past = sys_days{year{-1} / 1 / 2};
        const utc_microseconds future = sys_days{year{10000} / 1 / 2};
        const auto bound_eras = co_await db.query(
            "SELECT $1::timestamp = TIMESTAMP '0001-02-29 12:00:00 BC' AS leap, "
            "$2::timestamptz = TIMESTAMPTZ '0002-01-02 00:00:00+00 BC' AS past, "
            "$3::timestamp = TIMESTAMP '10000-01-02 00:00:00' AS future",
            leap, past, future);
        EXPECT_EQ(bound_eras.size(), 1U);
        if (!bound_eras.empty()) {
            EXPECT_EQ(bound_eras.front().at("leap").as<bool>(), true);
            EXPECT_EQ(bound_eras.front().at("past").as<bool>(), true);
            EXPECT_EQ(bound_eras.front().at("future").as<bool>(), true);
        }

        const auto era_rows = co_await db.query("SELECT TIMESTAMPTZ '0001-02-29 12:00:00+00 BC' AS leap, TIMESTAMPTZ '0002-01-02 00:00:00+00 BC' AS past, TIMESTAMPTZ '10000-01-02 00:00:00+00' AS future");
        EXPECT_EQ(era_rows.size(), 1U);
        if (!era_rows.empty()) {
            const auto& era = era_rows.front();
            EXPECT_EQ(era.at("leap").as<utc_microseconds>(), sys_days{year{0} / 2 / 29} + hours{12});
            EXPECT_THROW((void)era.at("past").as<utc_microseconds>(), conversion_error);
            EXPECT_THROW((void)era.at("future").as<utc_microseconds>(), conversion_error);
        }
    });
}

TEST(Ruvia, db_postgresql_live_temporal_infinities_remain_distinct_from_null) {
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
    constexpr std::string_view sql =
        "SELECT day::date AS day, plain::timestamp AS plain, zoned::timestamptz AS zoned "
        "FROM (VALUES (0, $1::text, $1::text, $1::text), (1, NULL, NULL, NULL), "
        "(2, $2::text, $2::text, $2::text), "
        "(3, '2024-02-29', '2024-02-29 12:34:56.123456', '2024-02-29 18:04:56.123456+05:30')) "
        "AS samples(pos, day, plain, zoned) ORDER BY pos";
    const civil_date date = year{2024} / 2 / 29;
    const utc_microseconds timestamp = sys_days{date} + hours{12} + minutes{34} + seconds{56} + microseconds{123456};
    constexpr std::array<std::optional<std::string_view>, 3> specials{"infinity", std::nullopt, "-infinity"};

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = seconds(5)});
        (void)co_await db.execute("SET DateStyle = 'ISO, MDY'");
        (void)co_await db.execute("SET TIME ZONE 'UTC'");
        const auto check_special = []<typename value_type>(const db_field& field, std::optional<std::string_view> expected) {
            EXPECT_EQ(field.is_null(), !expected);
            EXPECT_EQ(field.as<std::string_view>(), expected);
            if (expected) {
                EXPECT_THROW((void)field.as<value_type>(), conversion_error);
            } else {
                EXPECT_EQ(field.as<value_type>(), std::nullopt);
            }
        };
        const auto check_row = [&](const db_row& row, std::size_t pos) {
            SCOPED_TRACE(pos);
            if (pos < specials.size()) {
                check_special.template operator()<civil_date>(row.at("day"), specials[pos]);
                for (const auto* name : {"plain", "zoned"}) {
                    SCOPED_TRACE(name);
                    check_special.template operator()<utc_microseconds>(row.at(name), specials[pos]);
                }
            } else {
                EXPECT_EQ(row.at("day").as<civil_date>(), date);
                EXPECT_EQ(row.at("plain").as<utc_microseconds>(), timestamp);
                EXPECT_EQ(row.at("zoned").as<utc_microseconds>(), timestamp);
            }
        };

        const auto row_count = specials.size() + 1;
        for (int iteration = 0; iteration < 3; ++iteration) {
            SCOPED_TRACE(iteration);
            const auto rows = co_await db.query(sql, *specials.front(), *specials.back());
            EXPECT_EQ(rows.size(), row_count);
            if (rows.size() == row_count) {
                for (std::size_t pos = 0; pos < row_count; ++pos) {
                    check_row(rows[pos], pos);
                }
            }
        }

        auto stream = co_await db.query_stream(sql, *specials.front(), *specials.back());
        for (std::size_t pos = 0; pos < row_count; ++pos) {
            const auto row = co_await stream.read();
            EXPECT_TRUE(row.has_value());
            if (!row) {
                break;
            }
            check_row(*row, pos);
        }
        EXPECT_FALSE(co_await stream.read());
    });
}

TEST(Ruvia, db_postgresql_live_native_xml_falls_back_to_text_in_prepared_and_streamed_queries) {
    using namespace ruvia;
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
    constexpr std::string_view sql =
        "SELECT pos AS sample_id, document::xml AS \"XML Document\" "
        "FROM (VALUES (0, $1::text), (1, NULL), (2, $2::text)) AS samples(pos, document) ORDER BY pos";
    constexpr std::array<std::string_view, 2> documents{
        "<note>caf\xc3\xa9 \xf0\x9f\x98\x80</note>",
        "<note>plain text</note>",
    };
    constexpr std::array<std::string_view, 2> names{"sample_id", "XML Document"};
    constexpr std::size_t row_count = 3;

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        const auto check_row = [&](const db_row& row, std::size_t pos, std::size_t first) {
            SCOPED_TRACE(pos);
            EXPECT_EQ(row.at("sample_id").as<int>(), static_cast<int>(pos));
            const auto field = row.at("XML Document");
            EXPECT_EQ(field.is_null(), pos == 1);
            if (pos == 1) {
                EXPECT_EQ(field.as<std::string_view>(), std::nullopt);
            } else {
                const auto expected = documents[pos == 0 ? first : 1 - first];
                EXPECT_EQ(field.type(), db_value_type::string);
                EXPECT_EQ(field.as<std::string_view>(), expected);
            }
        };
        const auto check_buffered = [&](const db_rows& rows, std::size_t first) {
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            ASSERT_EQ(rows.size(), row_count);
            for (std::size_t pos = 0; pos < row_count; ++pos) {
                check_row(rows[pos], pos, first);
            }
        };

        for (std::size_t iteration = 0; iteration < 3; ++iteration) {
            SCOPED_TRACE(iteration);
            const auto first = iteration % documents.size();
            const auto rows = co_await db.query(sql, documents[first], documents[1 - first]);
            check_buffered(rows, first);
        }

        for (std::size_t first = 0; first < documents.size(); ++first) {
            SCOPED_TRACE(first);
            auto stream = co_await db.query_stream(sql, documents[first], documents[1 - first]);
            EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
            for (std::size_t pos = 0; pos < row_count; ++pos) {
                const auto row = co_await stream.read();
                EXPECT_TRUE(row.has_value());
                if (!row) {
                    break;
                }
                check_row(*row, pos, first);
            }
            EXPECT_FALSE(co_await stream.read());
        }

        const auto rows = co_await db.query(sql, documents[1], documents[0]);
        check_buffered(rows, 1);
        const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", sql);
        EXPECT_EQ(plans.size(), 1U);
        if (!plans.empty()) {
            EXPECT_GE(plans.front().at("executions").as<std::int64_t>().value_or(0), 3);
        }
    });
}

TEST(Ruvia, db_postgresql_live_native_oid_and_tid_fall_back_to_text) {
    using namespace ruvia;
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
    constexpr std::string_view sql =
        "SELECT object_id AS \"Object ID\", tuple_id AS \"Tuple ID\" "
        "FROM (VALUES (0, $1::oid, $2::tid), (1, NULL, NULL)) AS samples(pos, object_id, tuple_id) ORDER BY pos";
    constexpr std::array<std::string_view, 2> names{"Object ID", "Tuple ID"};
    constexpr std::array<std::array<std::string_view, 2>, 3> samples{{
        {"4294967295", "(12,3)"},
        {"0", "(0,1)"},
        {"2147483648", "(8192,9)"},
    }};

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        const auto check = [&](const db_row& row, const auto& sample, bool missing) {
            EXPECT_TRUE(std::ranges::equal(row.column_names(), names));
            for (std::size_t column = 0; column < names.size(); ++column) {
                SCOPED_TRACE(names[column]);
                const auto field = row.at(names[column]);
                const auto expected = missing ? std::nullopt : std::optional{std::string(sample[column])};
                if (column == 0) {
                    EXPECT_EQ(field.type(), missing ? db_value_type::null : db_value_type::unsigned_value);
                    EXPECT_EQ(field.as<std::string>(), expected);
                } else {
                    EXPECT_EQ(field.type(), missing ? db_value_type::null : db_value_type::string);
                    EXPECT_EQ(field.raw_text(), expected);
                    EXPECT_EQ(field.as<std::string_view>(), expected);
                }
            }
        };
        for (const auto& sample : samples) {
            SCOPED_TRACE(sample[0]);
            const auto rows = co_await db.query(sql, sample[0], sample[1]);
            EXPECT_EQ(rows.size(), 2U);
            if (rows.size() == 2) {
                check(rows[0], sample, false);
                check(rows[1], sample, true);
            }
        }
        const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", sql);
        EXPECT_EQ(plans.size(), 1U);
        if (!plans.empty()) {
            EXPECT_GE(plans.front().at("executions").as<std::int64_t>().value_or(0), 2);
        }

        auto stream = co_await db.query_stream(sql, samples.front()[0], samples.front()[1]);
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        for (const bool missing : {false, true}) {
            const auto row = co_await stream.read();
            EXPECT_TRUE(row.has_value());
            if (!row) {
                break;
            }
            check(*row, samples.front(), missing);
        }
        EXPECT_FALSE(co_await stream.read());
    });
}

TEST(Ruvia, db_postgresql_live_native_composite_preserves_empty_and_null_fields) {
    using namespace ruvia;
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
    constexpr std::string_view sql =
        "SELECT payload AS \"Native Result\", (payload).label AS \"Nested Label\" "
        "FROM (VALUES (0, ROW($1::integer, ''::text)::pg_temp.composite_result), "
        "(1, ROW($1::integer, NULL::text)::pg_temp.composite_result), "
        "(2, NULL::pg_temp.composite_result), "
        "(3, ROW($1::integer, 'left,right'::text)::pg_temp.composite_result)) AS samples(pos, payload) ORDER BY pos";
    constexpr std::array<std::string_view, 2> names{"Native Result", "Nested Label"};
    constexpr std::array<std::optional<std::string_view>, 4> labels{"", std::nullopt, std::nullopt, "left,right"};

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        // PostgreSQL gives even a temporary table its own named composite type.
        (void)co_await db.execute("CREATE TEMP TABLE composite_result (sample_id integer, label text)");
        const auto check_field = [](const db_field& field, std::optional<std::string_view> expected) {
            EXPECT_EQ(field.type(), expected ? db_value_type::string : db_value_type::null);
            EXPECT_EQ(field.as<std::string_view>(), expected);
        };
        const auto check_row = [&](const db_row& row, std::size_t pos, int id) {
            SCOPED_TRACE(pos);
            EXPECT_TRUE(std::ranges::equal(row.column_names(), names));
            constexpr std::array<std::string_view, 4> suffixes{R"(,""))", ",)", "", R"(,"left,right"))"};
            if (pos == 2) {
                check_field(row.at(names[0]), std::nullopt);
            } else {
                const auto expected = "(" + std::to_string(id) + std::string(suffixes[pos]);
                check_field(row.at(names[0]), expected);
            }
            check_field(row.at(names[1]), labels[pos]);
        };

        for (const auto id : {7, 8, 9}) {
            SCOPED_TRACE(id);
            const auto rows = co_await db.query(sql, id);
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            EXPECT_EQ(rows.size(), labels.size());
            if (rows.size() == labels.size()) {
                for (std::size_t pos = 0; pos < labels.size(); ++pos) {
                    check_row(rows[pos], pos, id);
                }
            }
        }

        constexpr int streamed_id = 10;
        auto stream = co_await db.query_stream(sql, streamed_id);
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        for (std::size_t pos = 0; pos < labels.size(); ++pos) {
            const auto row = co_await stream.read();
            EXPECT_TRUE(row.has_value());
            if (!row) {
                break;
            }
            check_row(*row, pos, streamed_id);
        }
        EXPECT_FALSE(co_await stream.read());

        const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", sql);
        EXPECT_EQ(plans.size(), 1U);
        if (!plans.empty()) {
            EXPECT_GE(plans.front().at("executions").as<std::int64_t>().value_or(0), 2);
        }
    });
}

TEST(Ruvia, db_postgresql_live_native_money_preserves_server_text_and_ownership) {
    using namespace ruvia;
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
    constexpr std::string_view sql =
        "SELECT amount AS \"Invoice Total\" "
        "FROM (VALUES (0, $1::numeric::money), (1, NULL), (2, $2::numeric::money)) AS samples(pos, amount) ORDER BY pos";
    constexpr std::string_view positive = "$1,234,567.80";
    constexpr std::string_view negative = "-$42.05";
    constexpr std::string_view zero = "$0.00";
    constexpr std::string_view column = "Invoice Total";

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        (void)co_await db.execute("SET lc_monetary = 'C'");
        const auto check_field = [](const db_field& field, std::optional<std::string_view> expected) {
            EXPECT_EQ(field.type(), expected ? db_value_type::string : db_value_type::null);
            EXPECT_EQ(field.is_null(), !expected);
            EXPECT_EQ(field.raw_text(), expected);
        };
        const auto check_buffered = [&](const db_rows& rows, std::string_view first, std::string_view last) {
            ASSERT_EQ(rows.size(), 3U);
            check_field(rows[0].at(column), first);
            check_field(rows[1].at(column), std::nullopt);
            check_field(rows[2].at(column), last);
        };

        check_buffered(co_await db.query(sql, "0", "1234567.8"), zero, positive);
        check_buffered(co_await db.query(sql, "-42.05", "0"), negative, zero);
        const auto retained = co_await db.query(sql, "1234567.8", "-42.05");
        check_buffered(retained, positive, negative);
        const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", sql);
        EXPECT_EQ(plans.size(), 1U);
        if (!plans.empty()) {
            EXPECT_GE(plans.front().at("executions").as<std::int64_t>().value_or(0), 2);
        }

        std::optional<std::string> owned;
        {
            auto stream = co_await db.query_stream(sql, "-42.05", "0");
            EXPECT_TRUE(std::ranges::equal(stream.column_names(), std::array{column}));
            const std::array<std::optional<std::string_view>, 3> expected{negative, std::nullopt, zero};
            for (std::size_t pos = 0; pos < expected.size(); ++pos) {
                const auto row = co_await stream.read();
                if (!row) {
                    ADD_FAILURE() << "Missing streamed money row " << pos;
                    co_return;
                }
                const auto field = row->find(column).value_;
                check_field(field, expected[pos]);
                if (pos == 0) {
                    owned = field.as<std::string>();
                }
            }
            EXPECT_FALSE(co_await stream.read());
        }
        check_buffered(co_await db.query(sql, "0", "-42.05"), zero, negative);
        EXPECT_EQ(owned, negative);
        check_buffered(retained, positive, negative);
    });
}

TEST(Ruvia, db_postgresql_live_native_dates_cross_the_bc_leap_day) {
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
    constexpr std::string_view sql =
        "SELECT stamp::date AS day, stamp, ARRAY[stamp::date] AS days FROM "
        "(SELECT $1::timestamp + step * INTERVAL '1 day' AS stamp "
        "FROM generate_series(0, 2) AS step) AS samples ORDER BY samples.stamp";
    constexpr std::string_view start = "0001-02-28 23:59:59.123456 BC";
    constexpr std::array dates{year{0} / 2 / 28, year{0} / 2 / 29, year{0} / 3 / 1};
    constexpr std::array<std::string_view, 3> date_text{"0001-02-28 BC", "0001-02-29 BC", "0001-03-01 BC"};

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = seconds(5)});
        (void)co_await db.execute("SET DateStyle = 'ISO, MDY'");
        const auto check = [&](const db_row& row, std::size_t pos) {
            SCOPED_TRACE(date_text[pos]);
            EXPECT_EQ(row.at("day").type(), db_value_type::civil_date);
            EXPECT_EQ(row.at("day").as<civil_date>(), dates[pos]);
            EXPECT_EQ(decode_db_field<std::vector<civil_date>>(row.at("days")), std::vector{dates[pos]});
            EXPECT_EQ(row.at("stamp").as<utc_microseconds>(), sys_days{dates[pos]} + hours{23} + minutes{59} + seconds{59} + microseconds{123456});
            EXPECT_THROW((void)row.at("stamp").as<civil_date>(), conversion_error);
            EXPECT_THROW((void)row.at("day").as<utc_microseconds>(), conversion_error);
        };

        for (int iteration = 0; iteration < 3; ++iteration) {
            SCOPED_TRACE(iteration);
            const auto rows = co_await db.query(sql, start);
            EXPECT_EQ(rows.size(), dates.size());
            if (rows.size() == dates.size()) {
                for (std::size_t pos = 0; pos < dates.size(); ++pos) {
                    check(rows[pos], pos);
                }
            }
        }
        const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", sql);
        EXPECT_EQ(plans.size(), 1U);
        if (!plans.empty()) {
            EXPECT_GE(plans.front().at("executions").as<std::int64_t>().value_or(0), 2);
        }

        auto stream = co_await db.query_stream(sql, start);
        for (std::size_t pos = 0; pos < dates.size(); ++pos) {
            const auto row = co_await stream.read();
            EXPECT_TRUE(row.has_value());
            if (!row) {
                break;
            }
            check(*row, pos);
        }
        EXPECT_FALSE(co_await stream.read());

        for (int iteration = 0; iteration < 3; ++iteration) {
            const auto outside = co_await db.query("SELECT DATE '0002-12-31 BC' AS past, DATE '10000-01-01' AS future, DATE '65537-01-02' AS beyond");
            EXPECT_EQ(outside.size(), 1U);
            if (!outside.empty()) {
                EXPECT_EQ(outside.front().at("past").as<civil_date>(), year{-1} / 12 / 31);
                EXPECT_EQ(outside.front().at("future").as<civil_date>(), year{10000} / 1 / 1);
                for (const auto name : {"past", "future"}) {
                    const auto text = outside.front().at(name).try_as<std::string>();
                    EXPECT_FALSE(text.has_value());
                    if (!text) {
                        EXPECT_EQ(text.error().code(), conversion_error::code_type::out_of_range);
                    }
                }
                EXPECT_EQ(outside.front().at("beyond").raw_text(), "65537-01-02");
            }
        }
    });
}

TEST(Ruvia, db_postgresql_live_native_bit_strings_preserve_width_and_null) {
    using namespace ruvia;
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
    constexpr std::string_view sql =
        "SELECT bits::bit(10) AS fixed_bits, bits AS varying_bits "
        "FROM (VALUES (0, $1::varbit), (1, $2::varbit), (2, B''::varbit), (3, NULL)) "
        "AS samples(pos, bits) ORDER BY pos";
    constexpr std::array<std::optional<std::string_view>, 4> varying{"00101", "001010", "", std::nullopt};
    constexpr std::array<std::optional<std::string_view>, 4> fixed{"0010100000", "0010100000", "0000000000", std::nullopt};

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        const auto check_field = [](const db_field& field, std::optional<std::string_view> expected) {
            EXPECT_EQ(field.is_null(), !expected);
            if (expected) {
                EXPECT_EQ(field.type(), db_value_type::string);
            }
            EXPECT_EQ(field.as<std::string_view>(), expected);
        };
        const auto check_row = [&](const db_row& row, std::size_t pos) {
            SCOPED_TRACE(pos);
            check_field(row.at("fixed_bits"), fixed[pos]);
            check_field(row.at("varying_bits"), varying[pos]);
        };
        for (int iteration = 0; iteration < 3; ++iteration) {
            SCOPED_TRACE(iteration);
            const auto rows = co_await db.query(sql, *varying[0], *varying[1]);
            EXPECT_EQ(rows.size(), varying.size());
            for (std::size_t pos = 0; pos < (std::min)(rows.size(), varying.size()); ++pos) {
                check_row(rows[pos], pos);
            }
        }
        const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", sql);
        EXPECT_EQ(plans.size(), 1U);
        if (!plans.empty()) {
            EXPECT_GE(plans.front().at("executions").as<std::int64_t>().value_or(0), 2);
        }

        auto stream = co_await db.query_stream(sql, *varying[0], *varying[1]);
        for (std::size_t pos = 0; pos < varying.size(); ++pos) {
            const auto row = co_await stream.read();
            EXPECT_TRUE(row.has_value());
            if (!row) {
                break;
            }
            check_row(*row, pos);
        }
        EXPECT_FALSE(co_await stream.read());
    });
}

TEST(Ruvia, db_postgresql_live_native_log_positions_keep_canonical_text) {
    using namespace ruvia;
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
    constexpr std::string_view sql =
        "SELECT lsn AS \"WAL Position\" "
        "FROM (VALUES (0, $1::pg_lsn), (1, '0/0'::pg_lsn), (2, 'ffffffff/ffffffff'::pg_lsn), (3, NULL)) "
        "AS samples(pos, lsn) ORDER BY pos";
    constexpr std::array<std::string_view, 1> names{"WAL Position"};
    constexpr std::array<std::optional<std::string_view>, 4> expected{"A/BCDEF", "0/0", "FFFFFFFF/FFFFFFFF", std::nullopt};
    constexpr std::string_view input = "0000000a/000bcdef";

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        const auto check_row = [&](const db_row& row, std::size_t pos) {
            SCOPED_TRACE(pos);
            const auto field = row.at(names.front());
            EXPECT_EQ(field.type(), expected[pos] ? db_value_type::string : db_value_type::null);
            EXPECT_EQ(field.as<std::string_view>(), expected[pos]);
        };
        for (int iteration = 0; iteration < 3; ++iteration) {
            SCOPED_TRACE(iteration);
            const auto rows = co_await db.query(sql, input);
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            EXPECT_EQ(rows.size(), expected.size());
            for (std::size_t pos = 0; pos < (std::min)(rows.size(), expected.size()); ++pos) {
                check_row(rows[pos], pos);
            }
        }
        const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", sql);
        EXPECT_EQ(plans.size(), 1U);
        if (!plans.empty()) {
            EXPECT_GE(plans.front().at("executions").as<std::int64_t>().value_or(0), 2);
        }

        auto stream = co_await db.query_stream(sql, input);
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        for (std::size_t pos = 0; pos < expected.size(); ++pos) {
            const auto row = co_await stream.read();
            EXPECT_TRUE(row.has_value());
            if (!row) {
                break;
            }
            check_row(*row, pos);
        }
        EXPECT_FALSE(co_await stream.read());
    });
}

TEST(Ruvia, db_postgresql_live_native_snapshots_preserve_canonical_text_and_nulls) {
    using namespace ruvia;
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
    constexpr std::string_view sql =
        "SELECT snap AS \"MVCC Snapshot\", pg_snapshot_xmax(snap) AS \"Upper XID\" "
        "FROM (VALUES (0, $1::pg_snapshot), (1, NULL), (2, $2::pg_snapshot)) AS samples(pos, snap) ORDER BY pos";
    constexpr std::array<std::string_view, 2> names{"MVCC Snapshot", "Upper XID"};
    struct snapshot_sample final {
        std::string_view input_;
        std::string_view canonical_;
        std::uint64_t xmax_;
    };
    constexpr snapshot_sample active{"04294967300:04294967310:04294967300,04294967307", "4294967300:4294967310:4294967300,4294967307", 4294967310ULL};
    constexpr snapshot_sample idle{"240:240:", "240:240:", 240};

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        const auto check_row = [&](const db_row& row, const snapshot_sample* expected) {
            EXPECT_TRUE(std::ranges::equal(row.column_names(), names));
            const auto snapshot = row.at(names[0]);
            EXPECT_EQ(snapshot.type(), expected ? db_value_type::string : db_value_type::null);
            EXPECT_EQ(snapshot.as<std::string_view>(), expected ? std::optional{expected->canonical_} : std::nullopt);
            EXPECT_EQ(row.at(names[1]).as<std::uint64_t>(), expected ? std::optional{expected->xmax_} : std::nullopt);
        };
        for (const bool reversed : {false, false, true}) {
            const auto& first = reversed ? idle : active;
            const auto& last = reversed ? active : idle;
            const auto rows = co_await db.query(sql, first.input_, last.input_);
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            EXPECT_EQ(rows.size(), 3U);
            if (rows.size() == 3) {
                check_row(rows[0], &first);
                check_row(rows[1], nullptr);
                check_row(rows[2], &last);
            }
        }

        const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", sql);
        EXPECT_EQ(plans.size(), 1U);
        if (!plans.empty()) {
            EXPECT_GE(plans.front().at("executions").as<std::int64_t>().value_or(0), 2);
        }

        auto stream = co_await db.query_stream(sql, active.input_, idle.input_);
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        for (const auto* expected : std::array<const snapshot_sample*, 3>{&active, nullptr, &idle}) {
            const auto row = co_await stream.read();
            EXPECT_TRUE(row.has_value());
            if (!row) {
                co_return;
            }
            check_row(*row, expected);
        }
        EXPECT_FALSE(co_await stream.read());
    });
}

TEST(Ruvia, db_postgresql_live_native_jsonpath_preserves_canonical_text_and_nulls) {
    using namespace ruvia;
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
    constexpr std::string_view sql =
        "SELECT path AS \"JSON Path\" "
        "FROM (VALUES (0, $1::text::jsonpath), (1, NULL::jsonpath), (2, $2::text::jsonpath)) "
        "AS samples(pos, path) ORDER BY pos";
    constexpr std::array<std::string_view, 1> names{"JSON Path"};
    constexpr std::array<std::string_view, 2> inputs{"lax $.items[0].name", "strict $.enabled"};
    constexpr std::array<std::string_view, 2> canonical{R"($."items"[0]."name")", R"(strict $."enabled")"};

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        const auto check_row = [&](const db_row& row, std::optional<std::string_view> expected) {
            EXPECT_TRUE(std::ranges::equal(row.column_names(), names));
            const auto field = row.find(names.front()).value_;
            EXPECT_EQ(field.type(), expected ? db_value_type::string : db_value_type::null);
            EXPECT_EQ(field.is_null(), !expected);
            EXPECT_EQ(field.as<std::string_view>(), expected);
        };
        for (const std::size_t first : {0U, 0U, 1U}) {
            const auto last = 1 - first;
            const auto rows = co_await db.query(sql, inputs[first], inputs[last]);
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            EXPECT_EQ(rows.size(), 3U);
            if (rows.size() == 3) {
                check_row(rows[0], canonical[first]);
                check_row(rows[1], std::nullopt);
                check_row(rows[2], canonical[last]);
            }
        }
        const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", sql);
        EXPECT_EQ(plans.size(), 1U);
        if (!plans.empty()) {
            EXPECT_GE(plans.front().at("executions").as<std::int64_t>().value_or(0), 2);
        }

        auto stream = co_await db.query_stream(sql, inputs[0], inputs[1]);
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        for (const auto expected : std::array<std::optional<std::string_view>, 3>{canonical[0], std::nullopt, canonical[1]}) {
            const auto row = co_await stream.read();
            EXPECT_TRUE(row.has_value());
            if (!row) {
                co_return;
            }
            check_row(*row, expected);
        }
        EXPECT_FALSE(co_await stream.read());
    });
}

TEST(Ruvia, db_postgresql_live_native_text_search_names_keep_canonical_text_and_nulls) {
    using namespace ruvia;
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
    constexpr std::string_view sql =
        "SELECT cfg AS \"Search Config\", dict AS \"Search Dictionary\" "
        "FROM (VALUES (0, $1::regconfig, NULL::regdictionary), (1, NULL, $2::regdictionary), "
        "(2, 'pg_catalog.simple'::regconfig, 'pg_catalog.simple'::regdictionary)) "
        "AS samples(pos, cfg, dict) ORDER BY pos";
    constexpr std::array<std::string_view, 2> names{"Search Config", "Search Dictionary"};
    constexpr std::array<std::string_view, 3> configs{"english", "german", "french"};
    constexpr std::array<std::string_view, 3> dictionaries{"english_stem", "german_stem", "french_stem"};

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        (void)co_await db.execute("SET search_path = pg_catalog");
        const auto check_row = [&](const db_row& row, std::size_t pos, std::size_t variant) {
            SCOPED_TRACE(pos);
            EXPECT_TRUE(std::ranges::equal(row.column_names(), names));
            const auto check_field = [&](std::string_view name, std::optional<std::string_view> expected) {
                SCOPED_TRACE(name);
                const auto field = row.at(name);
                EXPECT_EQ(field.type(), expected ? db_value_type::string : db_value_type::null);
                EXPECT_EQ(field.as<std::string_view>(), expected);
            };
            const auto common = pos == 2 ? std::optional<std::string_view>{"simple"} : std::nullopt;
            check_field(names[0], pos == 0 ? std::optional{configs[variant]} : common);
            check_field(names[1], pos == 1 ? std::optional{dictionaries[variant]} : common);
        };
        const auto qualified = [](std::string_view name) {
            return std::string("pg_catalog.").append(name);
        };
        for (std::size_t variant = 0; variant < configs.size(); ++variant) {
            SCOPED_TRACE(variant);
            const auto rows = co_await db.query(sql, qualified(configs[variant]), qualified(dictionaries[variant]));
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            EXPECT_EQ(rows.size(), 3U);
            for (std::size_t pos = 0; pos < (std::min)(rows.size(), std::size_t{3}); ++pos) {
                check_row(rows[pos], pos, variant);
            }
        }
        const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", sql);
        EXPECT_EQ(plans.size(), 1U);
        if (!plans.empty()) {
            EXPECT_GE(plans.front().at("executions").as<std::int64_t>().value_or(0), 2);
        }

        auto stream = co_await db.query_stream(sql, qualified(configs[0]), qualified(dictionaries[0]));
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        for (std::size_t pos = 0; pos < 3; ++pos) {
            const auto row = co_await stream.read();
            EXPECT_TRUE(row.has_value());
            if (!row) {
                co_return;
            }
            check_row(*row, pos, 0);
        }
        EXPECT_FALSE(co_await stream.read());
    });
}

TEST(Ruvia, db_postgresql_live_native_tsvector_keeps_weights_positions_and_empty_values) {
    using namespace ruvia;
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
    constexpr std::string_view sql =
        "SELECT document, length(document) AS lexemes "
        "FROM (VALUES (0, $1::tsvector), (1, NULL), (2, $2::tsvector)) AS samples(pos, document) ORDER BY pos";
    struct sample final {
        std::string_view input_;
        std::string_view canonical_;
        int lexemes_;
    };
    constexpr sample weighted{"beta:2B alpha:3D,1A", "'alpha':1A,3 'beta':2B", 2};
    constexpr sample empty{"", "", 0};

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        const auto check_row = [](const db_row& row, const sample* expected) {
            const auto value = row.at("document");
            EXPECT_EQ(value.type(), expected ? db_value_type::string : db_value_type::null);
            EXPECT_EQ(value.as<std::string_view>(), expected ? std::optional{expected->canonical_} : std::nullopt);
            EXPECT_EQ(row.at("lexemes").as<int>(), expected ? std::optional{expected->lexemes_} : std::nullopt);
        };
        for (const bool reversed : {false, false, true}) {
            const auto& first = reversed ? empty : weighted;
            const auto& last = reversed ? weighted : empty;
            const auto rows = co_await db.query(sql, first.input_, last.input_);
            EXPECT_EQ(rows.size(), 3U);
            if (rows.size() == 3) {
                check_row(rows[0], &first);
                check_row(rows[1], nullptr);
                check_row(rows[2], &last);
            }
        }

        const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", sql);
        EXPECT_EQ(plans.size(), 1U);
        if (!plans.empty()) {
            EXPECT_GE(plans.front().at("executions").as<std::int64_t>().value_or(0), 2);
        }

        auto stream = co_await db.query_stream(sql, empty.input_, weighted.input_);
        for (const auto* expected : std::array<const sample*, 3>{&empty, nullptr, &weighted}) {
            const auto row = co_await stream.read();
            EXPECT_TRUE(row.has_value());
            if (!row) {
                co_return;
            }
            check_row(*row, expected);
        }
        EXPECT_FALSE(co_await stream.read());
    });
}

TEST(Ruvia, db_postgresql_live_native_jsonb_arrays_keep_canonical_text_and_nulls) {
    using namespace ruvia;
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
    constexpr std::string_view sql =
        "SELECT payload FROM (VALUES (0, $1::jsonb), (1, NULL), (2, 'null'::jsonb), (3, '[]'::jsonb)) "
        "AS samples(pos, payload) ORDER BY pos";
    constexpr std::string_view input = R"([ { "label":"paint, \"blue\"","id":1 }, {"label":null,"id":2} ])";
    constexpr std::array<std::optional<std::string_view>, 4> expected{
        R"([{"id": 1, "label": "paint, \"blue\""}, {"id": 2, "label": null}])",
        std::nullopt,
        "null",
        "[]",
    };

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        const auto check_row = [&](const db_row& row, std::size_t pos) {
            SCOPED_TRACE(pos);
            const auto field = row.at("payload");
            EXPECT_EQ(field.type(), expected[pos] ? db_value_type::string : db_value_type::null);
            EXPECT_EQ(field.as<std::string_view>(), expected[pos]);
        };
        for (int iteration = 0; iteration < 3; ++iteration) {
            SCOPED_TRACE(iteration);
            const auto rows = co_await db.query(sql, input);
            EXPECT_EQ(rows.size(), expected.size());
            for (std::size_t pos = 0; pos < (std::min)(rows.size(), expected.size()); ++pos) {
                check_row(rows[pos], pos);
            }
        }
        const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", sql);
        EXPECT_EQ(plans.size(), 1U);
        if (!plans.empty()) {
            EXPECT_GE(plans.front().at("executions").as<std::int64_t>().value_or(0), 2);
        }

        auto stream = co_await db.query_stream(sql, input);
        for (std::size_t pos = 0; pos < expected.size(); ++pos) {
            const auto row = co_await stream.read();
            EXPECT_TRUE(row.has_value());
            if (!row) {
                break;
            }
            check_row(*row, pos);
        }
        EXPECT_FALSE(co_await stream.read());
    });
}

TEST(Ruvia, db_postgresql_live_prepared_numeric_conversions) {
    using namespace ruvia;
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
    db_client client(attachment.loop(), {.driver_ = db_driver::postgresql, .port_ = port_number(port), .username_ = "ruvia", .password_ = "ruvia", .tls_ = {.mode_ = client_tls_mode::disabled}, .database_ = "ruvia", .pool_size_per_worker_ = 1});
    constexpr auto min_i64 = std::numeric_limits<std::int64_t>::min();
    constexpr auto max_i64 = std::numeric_limits<std::int64_t>::max();
    constexpr auto max_u64 = std::numeric_limits<std::uint64_t>::max();
    constexpr auto tiny_float = std::numeric_limits<float>::denorm_min();
    constexpr auto tiny_double = std::numeric_limits<double>::denorm_min();
    constexpr std::string_view precise = "1234567890123456789.123456789";
    constexpr std::string_view scaled = "1234567890123456789.12340000";
    const decimal exact(precise);
    const decimal scaled_exact("1234567890123456789.1234");
    constexpr std::string_view excess_precision = "12345678901234567890123456789";
    constexpr std::string_view sql =
        "SELECT $1::bigint AS signed_int, $1::bigint::numeric AS signed_numeric, "
        "$2::numeric AS unsigned_numeric, $2::numeric + 1 AS beyond_unsigned, "
        "$3::real AS single, $4::double precision AS dbl, "
        "$5::numeric(28,9) AS exact, $5::numeric(29,10) AS padded_over_limit, $6::numeric AS missing, "
        "0.000::numeric AS zero, 1.25::numeric AS fractional, "
        "-0.0000000000000000000000000001::numeric AS smallest, "
        "1000000000000000000000000000::numeric AS implicit_groups, "
        "(-1.2345)::numeric(90,80) AS wide_fraction, "
        "1234567890123456789.12340000::numeric AS scaled, "
        "12345678901234567890123456789::numeric AS oversized, "
        "0.00000000000000000000000000001::numeric AS excess_scale, "
        "'12345678901234567890123456789x'::text AS malformed, "
        "'NaN'::numeric AS nan, 'Infinity'::numeric AS pos_inf, '-Infinity'::numeric AS neg_inf";
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        const auto check_error = []<typename value_type>(const db_field& field, conversion_error::code_type expected) {
            try {
                (void)field.as<value_type>();
                ADD_FAILURE() << "Unexpected conversion success: " << field.as<std::string>().value_or("NULL");
            } catch (const conversion_error& failure) {
                EXPECT_EQ(failure.code(), expected) << field.as<std::string>().value_or("NULL");
            }
        };
        const auto check = [&](const db_row& row, std::int64_t signed_value) {
            EXPECT_EQ(row.at("signed_int").as<std::int64_t>(), signed_value);
            EXPECT_EQ(row.at("signed_numeric").as<std::int64_t>(), signed_value);
            EXPECT_EQ(row.at("unsigned_numeric").as<std::uint64_t>(), max_u64);
            check_error.template operator()<std::int64_t>(row.at("unsigned_numeric"), conversion_error::code_type::out_of_range);
            check_error.template operator()<std::uint64_t>(row.at("beyond_unsigned"), conversion_error::code_type::out_of_range);
            EXPECT_EQ(row.at("single").as<float>(), tiny_float);
            EXPECT_EQ(row.at("dbl").as<double>(), tiny_double);
            EXPECT_EQ(row.at("exact").type(), db_value_type::decimal);
            EXPECT_EQ(row.at("exact").as<decimal>(), exact);
            EXPECT_EQ(row.at("exact").as<std::string>(), precise);
            const auto scaled_decimal = row.at("scaled").as<decimal>();
            EXPECT_EQ(scaled_decimal, scaled_exact);
            if (scaled_decimal) {
                EXPECT_EQ(scaled_decimal->scale(), 8);
            }
            EXPECT_EQ(row.at("scaled").type(), db_value_type::decimal);
            EXPECT_EQ(row.at("scaled").as<std::string>(), scaled);
            EXPECT_EQ(row.at("padded_over_limit").raw_text(), "1234567890123456789.1234567890");
            check_error.template operator()<decimal>(row.at("padded_over_limit"), conversion_error::code_type::out_of_range);
            EXPECT_TRUE(row.at("missing").is_null());
            EXPECT_EQ(row.at("missing").as<decimal>(), std::nullopt);
            EXPECT_EQ(row.at("missing").as<double>(), std::nullopt);
            EXPECT_EQ(row.at("missing").as<std::int64_t>(), std::nullopt);
            EXPECT_EQ(row.at("missing").as<std::string_view>(), std::nullopt);
            EXPECT_FALSE(row.at("zero").is_null());
            EXPECT_EQ(row.at("zero").type(), db_value_type::decimal);
            EXPECT_EQ(row.at("zero").as<decimal>(), decimal{});
            EXPECT_EQ(row.at("zero").as<std::string>(), "0.000");
            EXPECT_EQ(row.at("fractional").as<double>(), 1.25);
            EXPECT_EQ(row.at("smallest").as<decimal>(), decimal("-0.0000000000000000000000000001"));
            EXPECT_EQ(row.at("implicit_groups").as<decimal>(), decimal("1000000000000000000000000000"));
            EXPECT_EQ(row.at("wide_fraction").raw_text(), "-1.2345" + std::string(76, '0'));
            check_error.template operator()<std::int64_t>(row.at("fractional"), conversion_error::code_type::invalid_format);
            EXPECT_EQ(row.at("oversized").raw_text(), excess_precision);
            check_error.template operator()<decimal>(row.at("oversized"), conversion_error::code_type::out_of_range);
            check_error.template operator()<decimal>(row.at("excess_scale"), conversion_error::code_type::out_of_range);
            check_error.template operator()<decimal>(row.at("malformed"), conversion_error::code_type::invalid_format);
            for (const auto& [column, text] : {std::pair{"nan", "NaN"}, std::pair{"pos_inf", "Infinity"}, std::pair{"neg_inf", "-Infinity"}}) {
                const auto field = row.at(column);
                EXPECT_FALSE(field.is_null()) << column;
                EXPECT_EQ(field.as<std::string_view>(), text) << column;
                check_error.template operator()<decimal>(field, conversion_error::code_type::invalid_format);
                check_error.template operator()<double>(field, conversion_error::code_type::invalid_format);
                check_error.template operator()<std::int64_t>(field, conversion_error::code_type::invalid_format);
            }
        };
        for (const auto signed_value : {min_i64, max_i64, std::int64_t{0}}) {
            const auto rows = co_await db.query(sql, signed_value, max_u64, tiny_float, tiny_double, exact, nullptr);
            EXPECT_EQ(rows.size(), 1U);
            if (!rows.empty()) {
                check(rows.front(), signed_value);
            }
        }
        const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", sql);
        EXPECT_EQ(plans.size(), 1U);
        if (!plans.empty()) {
            EXPECT_GE(plans.front().at("executions").as<std::int64_t>().value_or(0), 2);
        }

        auto stream = co_await db.query_stream(sql, max_i64, max_u64, tiny_float, tiny_double, exact, nullptr);
        const auto row = co_await stream.read();
        EXPECT_TRUE(row);
        if (row) {
            check(*row, max_i64);
        }
        EXPECT_FALSE(co_await stream.read());
    });
}

TEST(Ruvia, db_postgresql_live_prepared_numeric_casts_preserve_unsigned_values_and_scale) {
    using namespace ruvia;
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
    constexpr std::array<std::string_view, 2> names{"Unsigned units", "Rounded share"};
    struct sample final {
        std::uint64_t units_;
        std::string_view share_;
        std::string_view rounded_;
    };
    constexpr std::array samples{
        sample{9007199254740993ULL, "0.001234", "0.00123"},
        sample{9223372036854775809ULL, "-0.005555", "-0.00556"},
        sample{18446744073709551614ULL, "0", "0.00000"},
    };
    const auto statement_for = [&](const sample& input) {
        db_query query;
        query.select({
            db_expr::value(input.units_).cast({.data_type_ = db_data_type::numeric, .precision_ = 20}).as(names[0]),
            db_expr::value(decimal(input.share_)).cast({.data_type_ = db_data_type::numeric, .precision_ = 3, .scale_ = 5}).as(names[1]),
        });
        return query.compile(db_driver::postgresql);
    };
    const auto check_row = [&](const db_row& row, const sample& expected) {
        ASSERT_EQ(row.size(), names.size());
        EXPECT_EQ(row.at(names[0]).as<std::uint64_t>(), expected.units_);
        EXPECT_EQ(row[0].as<std::string>(), std::to_string(expected.units_));
        EXPECT_EQ(row[1].as<std::string>(), expected.rounded_);
        const auto share = row.at(names[1]).as<decimal>();
        ASSERT_TRUE(share);
        EXPECT_EQ(share->to_string(), expected.rounded_);
    };

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        for (const auto& input : samples) {
            const auto statement = statement_for(input);
            const auto rows = co_await db.query(statement.sql(), statement.params());
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            EXPECT_EQ(rows.size(), 1U);
            if (!rows.empty()) {
                check_row(rows.front(), input);
            }
        }

        const auto statement = statement_for(samples[1]);
        const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", statement.sql());
        EXPECT_EQ(plans.size(), 1U);
        if (!plans.empty()) {
            EXPECT_GE(plans.front().at("executions").as<int>().value_or(0), 2);
        }
        auto stream = co_await db.query_stream(statement.sql(), statement.params());
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        const auto row = co_await stream.read();
        EXPECT_TRUE(row);
        if (row) {
            check_row(*row, samples[1]);
        }
        EXPECT_FALSE(co_await stream.read());
    });
}

TEST(Ruvia, db_postgresql_live_prepared_aliased_float64_preserves_signed_zero) {
    using namespace ruvia;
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
    constexpr std::array<std::string_view, 2> names{"Sensor Reading", "Reading Bits"};
    // float8send exposes PostgreSQL's native scalar encoding as bytea.
    constexpr std::string_view select =
        "SELECT reading AS \"Sensor Reading\", pg_catalog.float8send(reading) AS \"Reading Bits\" "
        "FROM (VALUES (1, $1::float8), (2, NULL::float8), (3, $2::float8)) AS samples(pos, reading) ORDER BY pos";
    struct sample final {
        double value_;
        std::array<std::byte, 8> bits_;
    };
    constexpr sample finite{1.25, {std::byte{0x3f}, std::byte{0xf4}}};
    constexpr sample negative_zero{-0.0, {std::byte{0x80}}};
    constexpr sample positive_zero{0.0, {}};

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        const auto check_row = [&](const db_row& row, const sample* expected) {
            EXPECT_TRUE(std::ranges::equal(row.column_names(), names));
            const auto reading = row.at(names[0]);
            const auto binary = row.at(names[1]);
            const auto value = reading.as<double>();
            const auto bits = binary.raw_bytes();
            if (expected == nullptr) {
                EXPECT_TRUE(reading.is_null());
                EXPECT_TRUE(binary.is_null());
                EXPECT_EQ(value, std::nullopt);
                EXPECT_EQ(bits, std::nullopt);
                return;
            }
            EXPECT_EQ(binary.type(), db_value_type::bytes);
            ASSERT_TRUE(value.has_value());
            EXPECT_EQ(*value, expected->value_);
            EXPECT_EQ(std::signbit(*value), std::signbit(expected->value_));
            EXPECT_TRUE(bits && std::ranges::equal(*bits, expected->bits_));
        };
        const auto check_buffered = [&](const db_rows& rows, const sample& first, const sample& last) {
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            ASSERT_EQ(rows.size(), 3U);
            check_row(rows[0], &first);
            check_row(rows[1], nullptr);
            check_row(rows[2], &last);
        };

        check_buffered(co_await db.query(select, finite.value_, positive_zero.value_), finite, positive_zero);
        check_buffered(co_await db.query(select, negative_zero.value_, finite.value_), negative_zero, finite);

        auto stream = co_await db.query_stream(select, finite.value_, negative_zero.value_);
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        for (const auto* expected : std::array<const sample*, 3>{&finite, nullptr, &negative_zero}) {
            const auto row = co_await stream.read();
            if (!row) {
                ADD_FAILURE() << "Stream ended before all three readings";
                co_return;
            }
            check_row(*row, expected);
        }
        EXPECT_FALSE(co_await stream.read());

        check_buffered(co_await db.query(select, positive_zero.value_, negative_zero.value_), positive_zero, negative_zero);
        const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", select);
        EXPECT_EQ(plans.size(), 1U);
        if (!plans.empty()) {
            EXPECT_GE(plans.front().at("executions").as<std::int64_t>().value_or(0), 2);
        }
    });
}

TEST(Ruvia, db_postgresql_live_generated_identity_aliases_keep_native_integer_values) {
    using namespace ruvia;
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
    constexpr std::array<std::string_view, 3> names{"Small ID", "Standard ID", "Wide ID"};
    constexpr std::string_view insert =
        R"(INSERT INTO identity_alias_samples (sample) VALUES ($1) RETURNING small_id AS "Small ID", standard_id AS "Standard ID", wide_id AS "Wide ID")";
    constexpr std::string_view select =
        R"(SELECT small_id AS "Small ID", standard_id AS "Standard ID", wide_id AS "Wide ID" FROM identity_alias_samples WHERE sample = $1)";
    constexpr std::array<std::string_view, 3> samples{"first", "second", "third"};
    const auto check_row = [&](const db_row& row, std::size_t offset) {
        ASSERT_EQ(row.size(), names.size());
        EXPECT_EQ(row.at(names[0]).as<std::int16_t>(), static_cast<std::int16_t>(30000 + offset));
        EXPECT_EQ(row.at(names[1]).as<std::int32_t>(), static_cast<std::int32_t>(70000 + offset));
        const auto wide_id = std::int64_t{9007199254740993} + static_cast<std::int64_t>(offset);
        EXPECT_EQ(row.at(names[2]).as<std::int64_t>(), wide_id);
        EXPECT_EQ(row[2].as<std::string>(), std::to_string(wide_id));
    };

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        (void)co_await db.execute(
            "CREATE TEMP TABLE identity_alias_samples ("
            "sample text PRIMARY KEY, "
            "small_id smallint GENERATED ALWAYS AS IDENTITY (START WITH 30000), "
            "standard_id integer GENERATED ALWAYS AS IDENTITY (START WITH 70000), "
            "wide_id bigint GENERATED ALWAYS AS IDENTITY (START WITH 9007199254740993))");
        for (std::size_t i = 0; i < samples.size(); ++i) {
            const auto returned = co_await db.query(insert, samples[i]);
            EXPECT_TRUE(std::ranges::equal(returned.column_names(), names));
            EXPECT_EQ(returned.size(), 1U);
            if (!returned.empty()) {
                check_row(returned.front(), i);
            }
        }
        for (std::size_t i = samples.size(); i > 0; --i) {
            const auto selected = co_await db.query(select, samples[i - 1]);
            EXPECT_TRUE(std::ranges::equal(selected.column_names(), names));
            EXPECT_EQ(selected.size(), 1U);
            if (!selected.empty()) {
                check_row(selected.front(), i - 1);
            }
        }
        const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", select);
        EXPECT_EQ(plans.size(), 1U);
        if (!plans.empty()) {
            EXPECT_GE(plans.front().at("executions").as<std::int64_t>().value_or(0), 2);
        }

        auto stream = co_await db.query_stream(select, samples.back());
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        const auto row = co_await stream.read();
        EXPECT_TRUE(row);
        if (row) {
            check_row(*row, samples.size() - 1);
        }
        EXPECT_FALSE(co_await stream.read());
    });
}

TEST(Ruvia, db_postgresql_live_prepared_arrays_preserve_bounds_and_nulls) {
    using namespace ruvia;
    using namespace std::string_view_literals;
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
    constexpr auto sql =
        R"(SELECT id, v, array_send(v) AS wire FROM (VALUES
            (1, '[-1:0][4:5]={{NULL,""},{"NULL","a,b"}}'::text[]),
            (2, '[0:2]={NULL,"","NULL"}'::text[]),
            (3, ARRAY[]::text[]),
            (4, NULL::text[])
        ) AS arrays(id, v) WHERE id >= $1 ORDER BY id)"sv;
    using text_array = std::vector<std::optional<std::string>>;
    const text_array elements{std::nullopt, "", "NULL"};
    const auto check_row = [&](const db_row& row, int id) {
        SCOPED_TRACE(id);
        EXPECT_EQ(row.at("id").as<int>(), id);
        const auto value = row.at("v");
        const auto wire = row.at("wire");
        if (id == 4) {
            EXPECT_TRUE(value.is_null());
            EXPECT_TRUE(wire.is_null());
            EXPECT_EQ(decode_db_field<std::optional<text_array>>(value), std::nullopt);
            return;
        }
        ASSERT_EQ(wire.type(), db_value_type::bytes);
        const auto payload = wire.raw_bytes();
        ASSERT_TRUE(payload);
        // array_send returns PostgreSQL's native binary array payload as bytea,
        // even though the driver requests text format for the array column.
        if (id == 1) {
            EXPECT_EQ(value.raw_text(), R"([-1:0][4:5]={{NULL,""},{"NULL","a,b"}})");
            EXPECT_EQ(as_chars(*payload),
                "\0\0\0\2\0\0\0\1\0\0\0\x19"
                "\0\0\0\2\xff\xff\xff\xff\0\0\0\2\0\0\0\4"
                "\xff\xff\xff\xff\0\0\0\0\0\0\0\4NULL\0\0\0\3a,b"sv);
            EXPECT_THROW((void)decode_db_field<text_array>(value), conversion_error);
        } else if (id == 2) {
            EXPECT_EQ(value.raw_text(), R"([0:2]={NULL,"","NULL"})");
            EXPECT_EQ(as_chars(*payload),
                "\0\0\0\1\0\0\0\1\0\0\0\x19"
                "\0\0\0\3\0\0\0\0"
                "\xff\xff\xff\xff\0\0\0\0\0\0\0\4NULL"sv);
            EXPECT_EQ(decode_db_field<std::optional<text_array>>(value), std::optional(elements));
        } else {
            EXPECT_EQ(value.raw_text(), "{}");
            EXPECT_EQ(as_chars(*payload), "\0\0\0\0\0\0\0\0\0\0\0\x19"sv);
            EXPECT_EQ(decode_db_field<std::optional<text_array>>(value), std::optional(text_array{}));
        }
    };
    const auto check_bytea_array = [](const db_rows& rows) {
        ASSERT_EQ(rows.size(), 1U);
        using bytea_array = std::vector<std::optional<bytes>>;
        constexpr std::array<std::optional<std::string_view>, 4> expected{"\0\xab\xff"sv, std::nullopt, ""sv, "\\'"sv};
        const auto& row = rows.front();
        for (const std::string_view column : {"native_array", "text_fallback"}) {
            SCOPED_TRACE(column);
            const auto actual = decode_db_field<bytea_array>(row.at(column));
            ASSERT_EQ(actual.size(), expected.size());
            for (std::size_t i = 0; i < expected.size(); ++i) {
                ASSERT_EQ(actual[i].has_value(), expected[i].has_value()) << i;
                if (actual[i]) {
                    EXPECT_EQ(as_chars(actual[i]->view()), *expected[i]) << i;
                }
            }
        }
    };
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        (void)co_await db.execute("SET bytea_output = 'hex'");
        const auto original = co_await db.query(sql, 1);
        EXPECT_EQ(original.size(), 4U);
        for (const int first : {2, 1}) {
            const auto rows = co_await db.query(sql, first);
            EXPECT_EQ(rows.size(), static_cast<std::size_t>(5 - first));
            int id = first;
            for (const auto& row : rows) {
                check_row(row, id++);
            }
        }
        const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", sql);
        EXPECT_EQ(plans.size(), 1U);
        if (!plans.empty()) {
            EXPECT_GE(plans.front().at("executions").as<std::int64_t>().value_or(0), 2);
        }

        (void)co_await db.execute("SET bytea_output = 'escape'");
        auto stream = co_await db.query_stream(sql, 1);
        int id = 1;
        while (auto row = co_await stream.read()) {
            check_row(*row, id++);
        }
        EXPECT_EQ(id, 5);
        id = 1;
        for (const auto& row : original) {
            check_row(row, id++);
        }

        constexpr std::string_view bytea_input = "{\"\\\\x 00 aB\tff\", NULL, \"\\\\x \r\n\", \"\\\\x5C\r\n27 \"}";
        constexpr std::string_view bytea_sql = "SELECT $1::text::bytea[] AS native_array, $1::text AS text_fallback";
        check_bytea_array(co_await db.query(bytea_sql, bytea_input));
        (void)co_await db.execute("SET bytea_output = 'hex'");
        check_bytea_array(co_await db.query(bytea_sql, bytea_input));

        const auto invalid_pair = co_await db.query("SELECT $1::text AS v", R"({"\\x0 a"})");
        EXPECT_THROW((void)decode_db_field<std::vector<bytes>>(invalid_pair.front().at("v")), conversion_error);
    });
}

TEST(Ruvia, db_postgresql_live_prepared_numeric_and_date_arrays_follow_each_executions_bounds) {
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
    constexpr std::string_view sql = R"(SELECT $1::numeric[] AS "Net amounts", $2::date[] AS "Posting dates")";
    constexpr std::array<std::string_view, 2> names{"Net amounts", "Posting dates"};
    using amounts_array = std::vector<std::optional<decimal>>;
    using dates_array = std::vector<std::optional<civil_date>>;
    const amounts_array expected_amounts{decimal("9007199254740993.125"), std::nullopt, decimal("-0.000000001")};
    const dates_array expected_dates{year{2024} / 2 / 29, year{1969} / 12 / 31, std::nullopt};
    struct sample final {
        std::string_view amounts_;
        std::string_view dates_;
    };
    constexpr sample conventional{"{9007199254740993.125,NULL,-0.000000001}", "{2024-02-29,1969-12-31,NULL}"};
    constexpr sample bounded{"[0:2]={9007199254740993.125,NULL,-0.000000001}", "[4:6]={2024-02-29,1969-12-31,NULL}"};
    constexpr sample shifted{"[-3:-1]={9007199254740993.125,NULL,-0.000000001}", "[-1:1]={2024-02-29,1969-12-31,NULL}"};
    const auto check_row = [&](const db_row& row, const sample& expected) {
        SCOPED_TRACE(expected.amounts_);
        ASSERT_EQ(row.size(), names.size());
        EXPECT_TRUE(std::ranges::equal(row.column_names(), names));
        EXPECT_EQ(row.at(names[0]).type(), db_value_type::string);
        EXPECT_EQ(row.at(names[1]).type(), db_value_type::string);
        EXPECT_EQ(row[0].raw_text(), expected.amounts_);
        EXPECT_EQ(row[1].raw_text(), expected.dates_);
        EXPECT_EQ(decode_db_field<amounts_array>(row.at(names[0])), expected_amounts);
        EXPECT_EQ(decode_db_field<dates_array>(row.at(names[1])), expected_dates);
    };
    const auto check_buffered = [&](const db_rows& rows, const sample& expected) {
        EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
        ASSERT_EQ(rows.size(), 1U);
        check_row(rows.front(), expected);
    };

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = seconds(5)});
        (void)co_await db.execute("SET DateStyle = 'ISO, MDY'");
        check_buffered(co_await db.query(sql, conventional.amounts_, conventional.dates_), conventional);
        const auto prepared = co_await db.query(sql, bounded.amounts_, bounded.dates_);
        check_buffered(prepared, bounded);
        check_buffered(co_await db.query(sql, shifted.amounts_, shifted.dates_), shifted);

        const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", sql);
        EXPECT_EQ(plans.size(), 1U);
        if (!plans.empty()) {
            EXPECT_GE(plans.front().at("executions").as<int>().value_or(0), 2);
        }

        auto stream = co_await db.query_stream(sql, conventional.amounts_, conventional.dates_);
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        const auto streamed = co_await stream.read();
        EXPECT_TRUE(streamed);
        if (streamed) {
            check_row(*streamed, conventional);
        }
        EXPECT_FALSE(co_await stream.read());
        check_buffered(prepared, bounded);

        constexpr std::string_view matrix = "[-1:0][4:5]={{1,2},{3,4}}";
        const auto unsupported = co_await db.query(sql, matrix, nullptr);
        EXPECT_EQ(unsupported.size(), 1U);
        if (!unsupported.empty()) {
            const auto& row = unsupported.front();
            EXPECT_EQ(row.at(names[0]).raw_text(), matrix);
            EXPECT_THROW((void)decode_db_field<amounts_array>(row.at(names[0])), conversion_error);
            EXPECT_EQ(decode_db_field<std::optional<dates_array>>(row.at(names[1])), std::nullopt);
        }
    });
}

TEST(Ruvia, db_postgresql_live_native_uuid_array_preserves_element_and_row_nulls) {
    using namespace ruvia;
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
    constexpr std::string_view sql =
        "SELECT ids AS \"Batch Members\" FROM (VALUES "
        "(0, ARRAY[$1::uuid, NULL::uuid, '00000000-0000-0000-0000-000000000000'::uuid]), "
        "(1, NULL::uuid[]), (2, ARRAY[]::uuid[])) AS samples(pos, ids) ORDER BY pos";
    constexpr std::array<std::string_view, 1> names{"Batch Members"};
    constexpr std::array<std::optional<std::string_view>, 3> text{
        "{019535d9-3df7-79fb-b466-fa907fa17f9e,NULL,00000000-0000-0000-0000-000000000000}", std::nullopt, "{}"
    };
    using uuid_array = std::vector<std::optional<uuid>>;
    const std::array<std::optional<uuid_array>, 3> expected{
        uuid_array{uuid("019535d9-3df7-79fb-b466-fa907fa17f9e"), std::nullopt, uuid{}}, std::nullopt, uuid_array{}
    };
    constexpr std::string_view input = "019535D9-3DF7-79FB-B466-FA907FA17F9E";

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        const auto check_row = [&](const db_row& row, std::size_t pos) {
            SCOPED_TRACE(pos);
            const auto field = row.at(names.front());
            EXPECT_EQ(field.type(), text[pos] ? db_value_type::string : db_value_type::null);
            EXPECT_EQ(field.as<std::string_view>(), text[pos]);
            EXPECT_EQ(decode_db_field<std::optional<uuid_array>>(field), expected[pos]);
        };
        for (int iteration = 0; iteration < 3; ++iteration) {
            SCOPED_TRACE(iteration);
            const auto rows = co_await db.query(sql, input);
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            EXPECT_EQ(rows.size(), expected.size());
            for (std::size_t pos = 0; pos < (std::min)(rows.size(), expected.size()); ++pos) {
                check_row(rows[pos], pos);
            }
        }

        auto stream = co_await db.query_stream(sql, input);
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        for (std::size_t pos = 0; pos < expected.size(); ++pos) {
            const auto row = co_await stream.read();
            EXPECT_TRUE(row.has_value());
            if (!row) {
                break;
            }
            check_row(*row, pos);
        }
        EXPECT_FALSE(co_await stream.read());
    });
}

TEST(Ruvia, db_postgresql_live_prepared_geometric_values_keep_native_text) {
    using namespace ruvia;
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
    constexpr std::string_view sql =
        R"sql(SELECT route AS "Route path", boxes AS "Bounding boxes" FROM (VALUES
            (0, ' [ ( 1.25, -2 ), ( 3, 4.5 ) ] '::path, '[-1:0][4:5]={{"(1,2),(3,4)";NULL};{NULL;"(-3,-4),(-1,-2)"}}'::box[]),
            (1, NULL::path, NULL::box[]),
            (2, '((0,0),(1,0),(0,1))'::path, ARRAY[]::box[])
        ) AS routes(id, route, boxes) WHERE id >= $1 ORDER BY id)sql";
    constexpr std::array<std::string_view, 2> names{"Route path", "Bounding boxes"};
    constexpr std::array<std::array<std::optional<std::string_view>, names.size()>, 3> samples{{
        {"[(1.25,-2),(3,4.5)]", "[-1:0][4:5]={{(3,4),(1,2);NULL};{NULL;(-1,-2),(-3,-4)}}"},
        {std::nullopt, std::nullopt},
        {"((0,0),(1,0),(0,1))", "{}"},
    }};
    const auto check_row = [&](const db_row& row, std::size_t index) {
        SCOPED_TRACE(index);
        ASSERT_EQ(row.size(), names.size());
        for (std::size_t column = 0; column < names.size(); ++column) {
            const auto expected = samples[index][column];
            EXPECT_EQ(row[column].is_null(), !expected) << names[column];
            if (expected) {
                EXPECT_EQ(row[column].type(), db_value_type::string) << names[column];
            }
            EXPECT_EQ(row.at(names[column]).as<std::string_view>(), expected) << names[column];
        }
    };

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        for (const std::size_t start : {1U, 2U, 0U}) {
            const auto rows = co_await db.query(sql, start);
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            EXPECT_EQ(rows.size(), samples.size() - start);
            for (std::size_t index = start; index < samples.size() && index - start < rows.size(); ++index) {
                check_row(rows[index - start], index);
            }
        }
        const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", sql);
        EXPECT_EQ(plans.size(), 1U);
        if (!plans.empty()) {
            EXPECT_GE(plans.front().at("executions").as<int>().value_or(0), 2);
        }

        auto stream = co_await db.query_stream(sql, std::size_t{0});
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        for (std::size_t index = 0; index < samples.size(); ++index) {
            const auto row = co_await stream.read();
            EXPECT_TRUE(row);
            if (!row) {
                break;
            }
            check_row(*row, index);
        }
        EXPECT_FALSE(co_await stream.read());
    });
}

TEST(Ruvia, db_postgresql_live_prepared_text_json_and_bytea_preserve_values_and_metadata) {
    using namespace ruvia;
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
    constexpr std::string_view text = " \xc3\xa9 e\xcc\x81 \xf0\x9f\x98\x80\n\\x00 ";
    constexpr std::string_view json = "{ \"word\" : \"\xc3\xa9 e\\u0301 \\uD83D\\uDE00\" }";
    static constexpr std::string_view jsonb = "{\"word\": \"\xc3\xa9 e\xcc\x81 \xf0\x9f\x98\x80\"}";
    constexpr std::string_view empty_json = "\"\"";
    constexpr std::string_view json_string = "\"caf\xc3\xa9 e\\u0301 \\uD83D\\uDE00 \\\"ok\\\"\"";
    static constexpr std::string_view jsonb_string = "\"caf\xc3\xa9 e\xcc\x81 \xf0\x9f\x98\x80 \\\"ok\\\"\"";
    std::array<std::byte, 258> payload{std::byte{0x5c}, std::byte{0x78}};
    for (std::size_t index = 0; index < 256; ++index) {
        payload[index + 2] = static_cast<std::byte>(index);
    }
    constexpr std::array<std::string_view, 4> names{"Text_\xe9\x9b\xaa", "original", "normalized", "payload"};
    constexpr std::string_view select =
        "SELECT plain AS \"Text_\xe9\x9b\xaa\", original, normalized, payload "
        "FROM prepared_documents WHERE id >= $1 ORDER BY id";
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        constexpr fixed_string mixed_bindings =
            "SELECT ARRAY[$1::bigint, $2::bigint, $3::bigint, $4::bigint, $5::bigint, $6::bigint, $7::bigint, $8::bigint, $9::bigint] AS numbers, "
            "$10::bytea AS binary_value, $11::double precision AS non_integral";
        const auto check_mixed = [&payload](const db_rows& mixed) {
            ASSERT_EQ(mixed.size(), 1U);
            EXPECT_EQ(mixed.front().at("numbers").raw_text(), "{-1,2,3,4,5,6,7,8,-9}");
            const auto binary_value = mixed.front().at("binary_value").raw_bytes();
            ASSERT_TRUE(binary_value.has_value());
            EXPECT_TRUE(std::ranges::equal(*binary_value, payload));
            EXPECT_EQ(mixed.front().at("non_integral").as<double>(), 10.25);
        };
        check_mixed(co_await db.query<mixed_bindings>(-1, 2U, 3, 4U, 5, 6U, 7, 8U, -9, byte_view(payload), 10.25));

        (void)co_await db.execute("CREATE TEMP TABLE prepared_documents (id integer PRIMARY KEY, plain text, original json, normalized jsonb, payload bytea)");
        constexpr fixed_string insert = "INSERT INTO prepared_documents VALUES ($1, $2, $3, $4, $5)";
        EXPECT_EQ((co_await db.execute<insert>(2, std::string_view{}, empty_json, empty_json, byte_view{})).affected_rows(), 1U);
        EXPECT_EQ((co_await db.execute<insert>(1, text, json, json, byte_view(payload))).affected_rows(), 1U);
        EXPECT_EQ((co_await db.execute<insert>(3, nullptr, json_string, json_string, nullptr)).affected_rows(), 1U);
        EXPECT_EQ((co_await db.execute<insert>(4, nullptr, "null", "null", nullptr)).affected_rows(), 1U);
        EXPECT_EQ((co_await db.execute<insert>(5, nullptr, nullptr, nullptr, nullptr)).affected_rows(), 1U);

        const std::array<std::optional<std::string_view>, 5> plain{text, std::string_view{}, std::nullopt, std::nullopt, std::nullopt};
        const std::array<std::optional<std::string_view>, 5> original{json, empty_json, json_string, "null", std::nullopt};
        const std::array<std::optional<std::string_view>, 5> normalized{jsonb, empty_json, jsonb_string, "null", std::nullopt};
        const std::array<std::optional<byte_view>, 5> binary{byte_view(payload), byte_view{}, std::nullopt, std::nullopt, std::nullopt};
        const auto check_text = [](const db_field& field, std::optional<std::string_view> expected) {
            EXPECT_EQ(field.is_null(), !expected);
            EXPECT_EQ(field.type(), expected ? db_value_type::string : db_value_type::null);
            EXPECT_EQ(field.as<std::string_view>(), expected);
        };
        const auto check_row = [&](const db_row& row, std::size_t index) {
            SCOPED_TRACE(index);
            EXPECT_TRUE(std::ranges::equal(row.column_names(), names));
            check_text(row.at(names[0]), plain[index]);
            check_text(row.at(names[1]), original[index]);
            check_text(row.at(names[2]), normalized[index]);
            const auto field = row.at(names[3]);
            const auto expected = binary[index];
            EXPECT_EQ(field.type(), expected ? db_value_type::bytes : db_value_type::null);
            EXPECT_EQ(field.is_null(), !expected);
            const auto raw = field.raw_bytes();
            ASSERT_EQ(raw.has_value(), expected.has_value());
            if (expected) {
                EXPECT_TRUE(std::ranges::equal(*raw, *expected));
            }
        };

        for (const auto setting : {"SET bytea_output = 'hex'", "SET bytea_output = 'escape'"}) {
            SCOPED_TRACE(setting);
            (void)co_await db.execute(setting);
            const std::array params{db_value(1)};
            const auto rows = co_await db.query(select, params);
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            EXPECT_EQ(rows.size(), plain.size());
            for (std::size_t index = 0; index < (std::min)(rows.size(), plain.size()); ++index) {
                check_row(rows[index], index);
            }
            auto stream = co_await db.query_stream(select, 1);
            EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
            auto row = co_await stream.read();
            if (!row) {
                ADD_FAILURE() << "No row returned from the populated stream";
                co_return;
            }
            check_row(*row, 0);
            const auto owned_text = row->at(names[0]).as<std::string>();
            const auto owned_bytes = row->at(names[3]).as<bytes>();
            for (std::size_t index = 1; index < plain.size(); ++index) {
                row = co_await stream.read();
                if (!row) {
                    ADD_FAILURE() << "Stream ended before row " << index;
                    co_return;
                }
                check_row(*row, index);
            }
            EXPECT_FALSE(co_await stream.read());
            EXPECT_EQ(owned_text, text);
            EXPECT_TRUE(owned_bytes && std::ranges::equal(owned_bytes->view(), payload));
        }

        for (const bool spill : {false, true}) {
            SCOPED_TRACE(spill);
            constexpr std::size_t column_count = 130;
            const auto bytea_column = [spill](std::size_t column) {
                return column == 63 || (spill && (column == 64 || column == 129));
            };
            std::string wide_query = "SELECT chr(92) || 'x00ff'";
            for (std::size_t column = 1; column < column_count; ++column) {
                wide_query.append(bytea_column(column) ? ", decode('00ff', 'hex')" : ", chr(92) || 'x00ff'");
            }
            wide_query.append(" FROM generate_series(1, 2)");
            const auto rows = co_await db.query(wide_query);
            EXPECT_EQ(rows.size(), 2U);
            for (const auto& row : rows) {
                EXPECT_EQ(row.size(), column_count);
                for (std::size_t column = 0; column < row.size(); ++column) {
                    SCOPED_TRACE(column);
                    EXPECT_EQ(row[column].type(), bytea_column(column) ? db_value_type::bytes : db_value_type::string);
                    if (bytea_column(column)) {
                        const auto raw = row[column].raw_bytes();
                        EXPECT_TRUE(raw.has_value());
                        if (!raw.has_value()) {
                            co_return;
                        }
                        EXPECT_EQ(as_chars(*raw), std::string_view("\x00\xff", 2));
                    } else {
                        EXPECT_EQ(row[column].raw_text(), std::string_view("\\x00ff"));
                    }
                }
            }
        }

        const auto empty = co_await db.query(select, 6);
        EXPECT_TRUE(empty.empty());
        EXPECT_TRUE(std::ranges::equal(empty.column_names(), names));
        auto empty_stream = co_await db.query_stream(select, 6);
        EXPECT_TRUE(std::ranges::equal(empty_stream.column_names(), names));
        EXPECT_FALSE(co_await empty_stream.read());
        EXPECT_TRUE(std::ranges::equal(empty_stream.column_names(), names));

        const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", select);
        EXPECT_EQ(plans.size(), 1U);
        if (!plans.empty()) {
            EXPECT_GE(plans.front().at("executions").as<std::int64_t>().value_or(0), 2);
        }
    });
}

TEST(Ruvia, db_postgresql_live_prepared_custom_types_follow_result_shape_changes) {
    using namespace ruvia;
    using namespace pipeline_test;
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
    constexpr std::string_view select = "SELECT * FROM prepared_shapes WHERE id >= $1 ORDER BY id";
    constexpr std::string_view plans = "SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1";
    constexpr std::array<std::string_view, 5> original_names{"id", "score", "state", "point", "states"};
    constexpr std::array<std::string_view, 6> changed_names{"id", "score", "state", "point", "states", "note"};
    using text = std::optional<std::string_view>;
    constexpr std::array<std::array<text, 4>, 4> native{{
        {"42", R"(comma,quote"slash\)", R"((5,"a,b"))", R"({cold,NULL,"NULL","comma,quote\"slash\\"})"},
        {"0", "NULL", R"((,""))", "{}"},
        {std::nullopt, std::nullopt, "(,)", std::nullopt},
        {std::nullopt, std::nullopt, std::nullopt, std::nullopt},
    }};
    const shape_states expected_states{shape_state::cold, std::nullopt, shape_state::null_label, shape_state::quoted};

    const auto check_native = [&](const db_row& row, std::size_t index, std::span<const std::string_view> names) {
        SCOPED_TRACE(index);
        ASSERT_EQ(row.size(), names.size());
        EXPECT_TRUE(std::ranges::equal(row.column_names(), names));
        EXPECT_EQ(row.at("id").as<std::size_t>(), index + 1);
        for (std::size_t i = 0; i < native[index].size(); ++i) {
            const auto field = row.at(names[i + 1]);
            EXPECT_EQ(field.as<std::string>(), native[index][i]);
            EXPECT_EQ(field.type(), native[index][i] ? (i == 0 ? db_value_type::signed_value : db_value_type::string) : db_value_type::null);
        }
    };
    const auto check_plans = [](const db_rows& rows) {
        ASSERT_EQ(rows.size(), 1U);
        EXPECT_GE(rows.front().at("executions").as<std::int64_t>().value_or(0), 2);
    };
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        (void)co_await db.execute("SET standard_conforming_strings = on");
        (void)co_await db.execute("CREATE DOMAIN pg_temp.shape_score AS integer CHECK (VALUE >= 0)");
        (void)co_await db.execute(R"(CREATE TYPE pg_temp.shape_state AS ENUM ('cold', 'comma,quote"slash\', 'NULL'))");
        (void)co_await db.execute("CREATE TYPE pg_temp.shape_point AS (amount pg_temp.shape_score, label text)");
        (void)co_await db.execute(
            "CREATE TEMP TABLE prepared_shapes (id integer PRIMARY KEY, score pg_temp.shape_score, state pg_temp.shape_state, point pg_temp.shape_point, states pg_temp.shape_state[])");
        (void)co_await db.execute(R"(
            INSERT INTO prepared_shapes VALUES
                (1, 42, 'comma,quote"slash\', ROW(5, 'a,b'), ARRAY['cold', NULL, 'NULL', 'comma,quote"slash\']::pg_temp.shape_state[]),
                (2, 0, 'NULL', ROW(NULL, ''), '{}'),
                (3, NULL, NULL, ROW(NULL, NULL), NULL),
                (4, NULL, NULL, NULL, NULL)
        )");

        (void)co_await db.query(select, 4);
        const auto original = co_await db.query(select, 1);
        const auto empty = co_await db.query(select, 5);
        EXPECT_TRUE(empty.empty());
        EXPECT_TRUE(std::ranges::equal(empty.column_names(), original_names));
        check_plans(co_await db.query(plans, select));

        // SELECT * acquires a new result shape while the old prepared plan is still cached.
        (void)co_await db.execute("ALTER TABLE prepared_shapes ADD COLUMN note text");
        const auto changed = co_await db.query(select, 1);
        EXPECT_TRUE(std::ranges::equal(changed.column_names(), changed_names));
        const auto check_buffered = [&](const db_rows& before, const db_rows& after) {
            ASSERT_EQ(before.size(), native.size());
            ASSERT_EQ(after.size(), native.size());
            for (std::size_t i = 0; i < native.size(); ++i) {
                check_native(before[i], i, original_names);
                check_native(after[i], i, changed_names);
                EXPECT_EQ(before[i].find("note").status_, unique_lookup_status::absent);
                const auto note = after[i].find("note");
                ASSERT_EQ(note.status_, unique_lookup_status::found);
                EXPECT_TRUE(note.value_.is_null());
                EXPECT_EQ(decode_db_field<std::optional<std::string>>(note.value_), std::nullopt);
            }
        };
        check_buffered(original, changed);

        const auto typed = decode_db_rows<prepared_shape>(co_await db.query(select, 1));
        const auto check_typed = [&](const auto& rows) {
            ASSERT_EQ(rows.size(), native.size());
            EXPECT_EQ(rows[0].template get<"score">(), 42);
            EXPECT_EQ(rows[0].template get<"state">(), shape_state::quoted);
            EXPECT_EQ(rows[0].template get<"point">(), R"((5,"a,b"))");
            EXPECT_EQ(rows[0].template get<"states">(), expected_states);
            EXPECT_EQ(rows[1].template get<"score">(), 0);
            EXPECT_EQ(rows[1].template get<"state">(), shape_state::null_label);
            EXPECT_EQ(rows[1].template get<"point">(), R"((,""))");
            EXPECT_TRUE(rows[1].template get<"states">().empty());
            EXPECT_TRUE(rows[2].template is_null<"score">());
            EXPECT_TRUE(rows[2].template is_null<"state">());
            EXPECT_EQ(rows[2].template get<"point">(), "(,)");
            EXPECT_TRUE(rows[2].template is_null<"states">());
            EXPECT_TRUE(rows[3].template is_null<"point">());
        };

        auto stream = co_await db.query_stream(select, 1);
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), changed_names));
        std::vector<prepared_shape> streamed;
        while (auto row = co_await stream.read()) {
            if (streamed.size() < native.size()) {
                check_native(*row, streamed.size(), changed_names);
            }
            EXPECT_TRUE(row->at("note").is_null());
            streamed.push_back(decode_db_row<prepared_shape>(*row));
        }
        check_typed(streamed);
        check_typed(typed);

        const auto empty_after = co_await db.query(select, 5);
        EXPECT_TRUE(empty_after.empty());
        EXPECT_TRUE(std::ranges::equal(empty_after.column_names(), changed_names));
        check_plans(co_await db.query(plans, select));
    });
}

TEST(Ruvia, db_postgresql_live_prepared_uuid_and_network_values_survive_reuse) {
    using namespace ruvia;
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
    constexpr std::array octets{
        std::byte{0x00}, std::byte{0x11}, std::byte{0x22}, std::byte{0x33}, std::byte{0x44}, std::byte{0x55}, std::byte{0x76}, std::byte{0x77},
        std::byte{0x88}, std::byte{0x99}, std::byte{0xaa}, std::byte{0xbb}, std::byte{0xcc}, std::byte{0xdd}, std::byte{0xee}, std::byte{0xff}
    };
    constexpr uuid known{octets};
    constexpr uuid nil{};
    constexpr std::string_view canonical = "00112233-4455-7677-8899-aabbccddeeff";
    constexpr std::string_view nil_text = "00000000-0000-0000-0000-000000000000";
    constexpr std::string_view alternate = "{00112233-4455-7677-8899-AABBCCDDEEFF}";
    constexpr std::array<std::string_view, 6> names{"Device ID", "wire", "Host Address", "Route/Prefix", "MAC Address", "MAC Address (EUI-64)"};
    constexpr std::array<std::array<std::optional<std::string_view>, 4>, 3> networks{{
        {"127.0.0.42", "127.0.0.0/24", "08:00:2b:01:02:03", "08:00:2b:ff:fe:01:02:03"},
        {"::ffff:192.0.2.7/120", "2001:db8::cafe/128", "fe:dc:ba:98:76:54", "fe:dc:ba:98:76:54:32:10"},
        {},
    }};
    constexpr std::string_view select =
        "WITH samples(pos, id, ip, subnet, mac, mac8) AS (VALUES "
        "(1, $1::uuid, '127.0.0.42/32'::inet, '127.0.0.0/24'::cidr, '08-00-2B-01-02-03'::macaddr, '08-00-2B-01-02-03'::macaddr8), "
        "(2, $2::uuid, '0:0:0:0:0:FFFF:C000:0207/120', '2001:0DB8:0:0:0:0:0:CAFE/128', 'FE:DC:BA:98:76:54', 'FE:DC:BA:98:76:54:32:10'), "
        "(3, NULL, NULL, NULL, NULL, NULL)) "
        "SELECT id AS \"Device ID\", uuid_send(id) AS wire, ip AS \"Host Address\", subnet AS \"Route/Prefix\", "
        "mac AS \"MAC Address\", mac8 AS \"MAC Address (EUI-64)\" "
        "FROM samples WHERE $3::integer <> 0 ORDER BY pos * $3";
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        const auto check_text = [](const db_field& field, std::optional<std::string_view> expected) {
            EXPECT_EQ(field.type(), expected ? db_value_type::string : db_value_type::null);
            EXPECT_EQ(field.is_null(), !expected);
            EXPECT_EQ(field.raw_text(), expected);
            const auto raw = field.as<bytes>();
            ASSERT_EQ(raw.has_value(), expected.has_value());
            if (expected) {
                EXPECT_TRUE(std::ranges::equal(raw->view(), as_bytes(*expected)));
            }
        };
        const auto check_row = [&](const db_row& row, std::size_t network, std::optional<uuid> expected, std::optional<std::string_view> text) {
            SCOPED_TRACE(network);
            EXPECT_TRUE(std::ranges::equal(row.column_names(), names));
            const auto device = row.at("Device ID");
            EXPECT_EQ(device.type(), expected ? db_value_type::uuid : db_value_type::null);
            EXPECT_EQ(device.is_null(), !expected);
            EXPECT_EQ(device.raw_text(), std::nullopt);
            EXPECT_EQ(device.as<std::string>(), text);
            const auto device_raw = device.raw_bytes();
            ASSERT_EQ(device_raw.has_value(), expected.has_value());
            if (expected) {
                EXPECT_TRUE(std::ranges::equal(*device_raw, expected->bytes()));
            }
            const auto mapped = device.as<uuid>();
            EXPECT_EQ(mapped, expected);
            const auto wire = row.at("wire");
            EXPECT_EQ(wire.type(), expected ? db_value_type::bytes : db_value_type::null);
            const auto raw = wire.raw_bytes();
            ASSERT_EQ(raw.has_value(), expected.has_value());
            if (expected) {
                EXPECT_TRUE(std::ranges::equal(*raw, expected->bytes()));
            }
            for (std::size_t column = 0; column < networks[network].size(); ++column) {
                const auto field = row.at(names[column + 2]);
                const auto address = networks[network][column];
                check_text(field, address);
                EXPECT_EQ(field.as<std::string>(), address);
            }
        };

        (void)co_await db.execute("SET bytea_output = 'hex'");
        const auto original = co_await db.query(select, known, nil, 1);
        EXPECT_TRUE(std::ranges::equal(original.column_names(), names));
        EXPECT_EQ(original.size(), 3U);
        if (original.size() != 3) {
            co_return;
        }
        check_row(original[0], 0, known, canonical);
        check_row(original[1], 1, nil, nil_text);
        check_row(original[2], 2, std::nullopt, std::nullopt);

        (void)co_await db.execute("SET bytea_output = 'escape'");
        // UUID/UUID 与 NULL/text 的 Parse OID 不同；两种签名各自经历准入与复用。
        for (const bool typed : {true, false}) {
            const db_value first = typed ? db_value(nil) : db_value(nullptr);
            const db_value second = typed ? db_value(known) : db_value(alternate);
            for (const int order : {1, -1, 0}) {
                const auto rows = co_await db.query(select, first, second, order);
                EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
                if (order == 0) {
                    EXPECT_TRUE(rows.empty());
                    continue;
                }
                EXPECT_EQ(rows.size(), 3U);
                if (rows.size() == 3) {
                    const std::size_t first_row = order == 1 ? 0 : 2;
                    if (typed) {
                        check_row(rows[first_row], 0, nil, nil_text);
                    } else {
                        check_row(rows[first_row], 0, std::nullopt, std::nullopt);
                    }
                    check_row(rows[1], 1, known, canonical);
                    check_row(rows[2 - first_row], 2, std::nullopt, std::nullopt);
                }
            }
        }
        const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", select);
        EXPECT_EQ(plans.size(), 2U);
        for (const auto& plan : plans) {
            EXPECT_GE(plan.at("executions").as<std::int64_t>().value_or(0), 2);
        }

        auto stream = co_await db.query_stream(select, nullptr, alternate, -1);
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        auto row = co_await stream.read();
        if (!row) {
            ADD_FAILURE() << "Missing first streamed row";
            co_return;
        }
        check_row(*row, 2, std::nullopt, std::nullopt);
        row = co_await stream.read();
        if (!row) {
            ADD_FAILURE() << "Missing second streamed row";
            co_return;
        }
        check_row(*row, 1, known, canonical);
        const auto owned_id = row->at("Device ID").as<uuid>();
        const auto owned_wire = row->at("wire").as<bytes>();
        const auto owned_address = row->at("Host Address").as<std::string>();
        row = co_await stream.read();
        if (!row) {
            ADD_FAILURE() << "Missing third streamed row";
            co_return;
        }
        check_row(*row, 0, std::nullopt, std::nullopt);
        EXPECT_FALSE(co_await stream.read());
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        EXPECT_EQ(owned_id, known);
        EXPECT_TRUE(owned_wire && std::ranges::equal(owned_wire->view(), octets));
        EXPECT_EQ(owned_address, networks[1][0]);

        const auto empty = co_await db.query(select, nil, known, 0);
        EXPECT_TRUE(empty.empty());
        EXPECT_TRUE(std::ranges::equal(empty.column_names(), names));
        check_row(original[0], 0, known, canonical);
        check_row(original[1], 1, nil, nil_text);
    });
}

TEST(Ruvia, db_postgresql_live_prepared_intervals_keep_the_servers_display_style) {
    using namespace ruvia;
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
    constexpr std::array<std::string_view, 3> names{"span", "clock", "zoned"};
    struct style_sample final {
        std::string_view name_;
        std::array<std::string_view, 8> finite_;
    };
    constexpr std::array styles{
        style_sample{
            "postgres",
            {
                "1 year 2 mons 3 days 04:05:06.123456",
                "-1 years -2 mons -3 days -04:05:06.123456",
                "-1 years -2 mons +3 days -04:05:06.000001",
                "1 year 2 mons -3 days +04:05:06.000001",
                "00:00:00",
                "00:00:01.235",
                "-00:00:00.000001",
                "49:00:00.000001",
            },
        },
        style_sample{
            "postgres_verbose",
            {
                "@ 1 year 2 mons 3 days 4 hours 5 mins 6.123456 secs",
                "@ 1 year 2 mons 3 days 4 hours 5 mins 6.123456 secs ago",
                "@ 1 year 2 mons -3 days 4 hours 5 mins 6.000001 secs ago",
                "@ 1 year 2 mons -3 days 4 hours 5 mins 6.000001 secs",
                "@ 0",
                "@ 1.235 secs",
                "@ 0.000001 secs ago",
                "@ 49 hours 0.000001 secs",
            },
        },
        style_sample{
            "sql_standard",
            {
                "+1-2 +3 +4:05:06.123456",
                "-1-2 -3 -4:05:06.123456",
                "-1-2 +3 -4:05:06.000001",
                "+1-2 -3 +4:05:06.000001",
                "0",
                "0:00:01.235",
                "-0:00:00.000001",
                "49:00:00.000001",
            },
        },
        style_sample{
            "iso_8601",
            {
                "P1Y2M3DT4H5M6.123456S",
                "P-1Y-2M-3DT-4H-5M-6.123456S",
                "P-1Y-2M3DT-4H-5M-6.000001S",
                "P1Y2M-3DT4H5M6.000001S",
                "PT0S",
                "PT1.235S",
                "PT-0.000001S",
                "PT49H0.000001S",
            },
        },
    };
    constexpr std::array<std::array<std::string_view, 2>, 3> clocks{{
        {"24:00:00", "24:00:00-03:30"},
        {"23:59:59.999999", "23:59:59.999999-15:59:59"},
        {"00:00:00.000001", "00:00:00.000001+05:30:45"},
    }};
    constexpr std::array<std::string_view, 2> infinities{"infinity", "-infinity"};
    constexpr std::string_view select =
        "WITH samples(pos, span, clock, zoned) AS (VALUES "
        "(0, '1 year 2 mons 3 days 04:05:06.123456'::interval, '23:59:59.999999'::time(3), '24:00:00-03:30'::timetz), "
        "(1, '-1 year -2 mons -3 days -04:05:06.123456'::interval, '23:59:59.999999'::time, '23:59:59.999999-15:59:59'::timetz), "
        "(2, '-1 year -2 mons +3 days -04:05:06.000001'::interval, '00:00:00.000001'::time, '00:00:00.000001+05:30:45'::timetz), "
        "(3, '+1 year +2 mons -3 days +04:05:06.000001'::interval, NULL, NULL), "
        "(4, '0'::interval, NULL, NULL), (5, '1.234567 seconds'::interval(3), NULL, NULL), "
        "(6, '-0.000001 seconds'::interval, NULL, NULL), (7, '49:00:00.000001'::interval, NULL, NULL), "
        "(8, $1::interval, NULL, NULL), (9, $2::interval, NULL, NULL), (10, NULL, NULL, NULL)) "
        "SELECT span, clock, zoned FROM samples ORDER BY pos * $3::integer";

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        (void)co_await db.execute("SET DateStyle = 'ISO, MDY'");
        const auto version = co_await db.query("SELECT current_setting('server_version_num')::integer AS version");
        const bool has_infinite_interval = version.front().at("version").as<int>().value() >= 170000;
        const db_value positive = has_infinite_interval ? db_value(infinities[0]) : db_value(nullptr);
        const db_value negative = has_infinite_interval ? db_value(infinities[1]) : db_value(nullptr);
        const auto check_text = [](const db_field& field, std::optional<std::string_view> expected) {
            EXPECT_EQ(field.type(), expected ? db_value_type::string : db_value_type::null);
            EXPECT_EQ(field.is_null(), !expected);
            EXPECT_EQ(field.raw_text(), expected);
            EXPECT_EQ(field.as<std::string>(), expected);
            const auto raw = field.as<bytes>();
            ASSERT_EQ(raw.has_value(), expected.has_value());
            if (expected) {
                EXPECT_TRUE(std::ranges::equal(raw->view(), as_bytes(*expected)));
            }
        };
        for (const auto& style : styles) {
            SCOPED_TRACE(style.name_);
            (void)co_await db.query("SELECT set_config('IntervalStyle', $1, false)", style.name_);
            const auto check_row = [&](const db_row& row, std::size_t pos) {
                SCOPED_TRACE(pos);
                EXPECT_TRUE(std::ranges::equal(row.column_names(), names));
                std::optional<std::string_view> span;
                if (pos < style.finite_.size()) {
                    span = style.finite_[pos];
                } else if (const auto index = pos - style.finite_.size(); has_infinite_interval && index < infinities.size()) {
                    span = infinities[index];
                }
                check_text(row.at("span"), span);
                check_text(row.at("clock"), pos < clocks.size() ? std::optional{clocks[pos][0]} : std::nullopt);
                check_text(row.at("zoned"), pos < clocks.size() ? std::optional{clocks[pos][1]} : std::nullopt);
            };
            const auto row_count = style.finite_.size() + infinities.size() + 1;
            const auto rows = co_await db.query(select, positive, negative, 1);
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            EXPECT_EQ(rows.size(), row_count);
            if (rows.size() == row_count) {
                for (std::size_t pos = 0; pos < row_count; ++pos) {
                    check_row(rows[pos], pos);
                }
            }

            auto stream = co_await db.query_stream(select, positive, negative, -1);
            EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
            for (std::size_t pos = row_count; pos > 0; --pos) {
                const auto row = co_await stream.read();
                if (!row) {
                    ADD_FAILURE() << "Missing streamed temporal row " << pos - 1;
                    co_return;
                }
                check_row(*row, pos - 1);
            }
            EXPECT_FALSE(co_await stream.read());
        }
        const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", select);
        EXPECT_EQ(plans.size(), 1U);
        if (!plans.empty()) {
            EXPECT_GE(plans.front().at("executions").as<std::int64_t>().value_or(0), 2);
        }
    });
}

TEST(Ruvia, db_postgresql_live_timetz_keeps_its_wall_clock_and_offset) {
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
    constexpr std::string_view sql =
        "SELECT clock, EXTRACT(TIMEZONE FROM clock)::integer AS offset_seconds, "
        "DATE '2024-02-29' + clock AS instant "
        "FROM (VALUES ($1::text::time with time zone)) AS sample(clock)";
    constexpr std::string_view clock = "01:15:42.123456+05:45";
    constexpr auto instant = sys_days{year{2024} / 2 / 28} + hours{19} + minutes{30} + seconds{42} + microseconds{123456};
    const auto check_row = [&](const db_row& row, std::string_view /*localized_instant*/) {
        const auto field = row.at("clock");
        EXPECT_EQ(field.type(), db_value_type::string);
        EXPECT_EQ(field.raw_text(), clock);
        EXPECT_EQ(field.as<std::string_view>(), clock);
        EXPECT_EQ(row.at("offset_seconds").as<int>(), duration_cast<seconds>(hours{5} + minutes{45}).count());
        EXPECT_THROW((void)field.as<utc_microseconds>(), conversion_error);
        EXPECT_EQ(row.at("instant").type(), db_value_type::utc_microseconds);
        EXPECT_EQ(row.at("instant").raw_text(), std::nullopt);
        EXPECT_EQ(row.at("instant").as<std::string>(), "2024-02-28T19:30:42.123456Z");
        EXPECT_EQ(row.at("instant").as<utc_microseconds>(), instant);
    };
    const auto check_buffered = [&](const db_rows& rows, std::string_view localized_instant) {
        ASSERT_EQ(rows.size(), 1U);
        check_row(rows.front(), localized_instant);
    };

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = seconds(5)});
        (void)co_await db.execute("SET DateStyle = 'ISO, MDY'");
        (void)co_await db.execute("SET TIME ZONE 'UTC'");
        for (int execution = 0; execution < 3; ++execution) {
            check_buffered(co_await db.query(sql, clock), "2024-02-28 19:30:42.123456+00");
        }

        (void)co_await db.execute("SET TIME ZONE INTERVAL '-03:30' HOUR TO MINUTE");
        constexpr std::string_view localized_instant = "2024-02-28 16:00:42.123456-03:30";
        check_buffered(co_await db.query(sql, clock), localized_instant);
        auto stream = co_await db.query_stream(sql, clock);
        const auto row = co_await stream.read();
        EXPECT_TRUE(row);
        if (row) {
            check_row(*row, localized_instant);
        }
        EXPECT_FALSE(co_await stream.read());

        const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", sql);
        EXPECT_EQ(plans.size(), 1U);
        if (!plans.empty()) {
            EXPECT_GE(plans.front().at("executions").as<std::int64_t>().value_or(0), 3);
        }
    });
}

TEST(Ruvia, db_postgresql_live_prepared_interval_arrays_follow_the_current_display_style) {
    using namespace ruvia;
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
        "SELECT ARRAY[make_interval(days => $1::integer, secs => -0.125), NULL, make_interval(secs => -3600.5)] AS durations";
    struct display final {
        std::string_view native_;
        std::array<std::string_view, 2> elements_;
    };
    constexpr display postgres{R"({"3 days -00:00:00.125",NULL,-01:00:00.5})", {"3 days -00:00:00.125", "-01:00:00.5"}};
    constexpr display iso{"{P3DT-0.125S,NULL,PT-1H-0.5S}", {"P3DT-0.125S", "PT-1H-0.5S"}};
    const auto check_row = [](const db_row& row, const display& expected) {
        const auto field = row.at("durations");
        EXPECT_EQ(field.type(), db_value_type::string);
        EXPECT_EQ(field.raw_text(), expected.native_);
        const auto elements = decode_db_field<std::vector<std::optional<std::string>>>(field);
        ASSERT_EQ(elements.size(), 3U);
        EXPECT_EQ(elements[0], expected.elements_[0]);
        EXPECT_EQ(elements[1], std::nullopt);
        EXPECT_EQ(elements[2], expected.elements_[1]);
    };
    const auto check_buffered = [&](const db_rows& rows, const display& expected) {
        ASSERT_EQ(rows.size(), 1U);
        check_row(rows.front(), expected);
    };

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        (void)co_await db.execute("SET plan_cache_mode = 'force_generic_plan'");
        (void)co_await db.execute("SET IntervalStyle = 'postgres'");
        (void)co_await db.query(select, 3);
        const auto original = co_await db.query(select, 3);
        check_buffered(original, postgres);

        (void)co_await db.execute("SET IntervalStyle = 'iso_8601'");
        check_buffered(co_await db.query(select, 3), iso);
        auto stream = co_await db.query_stream(select, 3);
        const auto row = co_await stream.read();
        EXPECT_TRUE(row);
        if (row) {
            check_row(*row, iso);
        }
        EXPECT_FALSE(co_await stream.read());
        check_buffered(original, postgres);

        (void)co_await db.execute("SET IntervalStyle = 'postgres'");
        check_buffered(co_await db.query(select, 3), postgres);
        const auto plans = co_await db.query("SELECT generic_plans AS executions FROM pg_prepared_statements WHERE statement = $1", select);
        EXPECT_EQ(plans.size(), 1U);
        if (!plans.empty()) {
            EXPECT_GE(plans.front().at("executions").as<std::int64_t>().value_or(0), 3);
        }
    });
}

TEST(Ruvia, db_postgresql_live_prepared_ranges_keep_canonical_native_text) {
    using namespace ruvia;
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
    constexpr std::string_view sql =
        "SELECT span AS \"Native Range\", spans AS \"Native Multirange\" "
        "FROM (VALUES (0, '[1,3]'::int4range, $1::int4multirange), "
        "(1, NULL, NULL), (2, '(3,4)'::int4range, '{}'::int4multirange), "
        "(3, '(,0]'::int4range, '{[10,),(,0]}'::int4multirange)) AS samples(pos, span, spans) ORDER BY pos";
    constexpr std::string_view input = "{[8,9],(0,2],[3,4)}";
    constexpr std::array<std::string_view, 2> names{"Native Range", "Native Multirange"};
    using text_fields = std::array<std::optional<std::string_view>, 2>;
    constexpr std::array expected{
        text_fields{"[1,4)", "{[1,4),[8,10)}"},
        text_fields{std::nullopt, std::nullopt},
        text_fields{"empty", "{}"},
        text_fields{"(,1)", "{(,1),[10,)}"},
    };

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        const auto check_row = [&](const db_row& row, std::size_t pos) {
            SCOPED_TRACE(pos);
            for (std::size_t column = 0; column < names.size(); ++column) {
                SCOPED_TRACE(names[column]);
                const auto field = row.at(names[column]);
                const auto text = expected[pos][column];
                EXPECT_EQ(field.type(), text ? db_value_type::string : db_value_type::null);
                EXPECT_EQ(field.as<std::string_view>(), text);
            }
        };
        for (int execution = 0; execution < 3; ++execution) {
            const auto rows = co_await db.query(sql, input);
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            EXPECT_EQ(rows.size(), expected.size());
            for (std::size_t pos = 0; pos < (std::min)(rows.size(), expected.size()); ++pos) {
                check_row(rows[pos], pos);
            }
        }
        auto stream = co_await db.query_stream(sql, input);
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        for (std::size_t pos = 0; pos < expected.size(); ++pos) {
            const auto row = co_await stream.read();
            if (!row) {
                ADD_FAILURE() << "Missing streamed range row " << pos;
                co_return;
            }
            check_row(*row, pos);
        }
        EXPECT_FALSE(co_await stream.read());
    });
}

TEST(Ruvia, db_postgresql_live_prepared_daterange_distinguishes_infinite_dates_from_open_bounds) {
    using namespace ruvia;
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
    constexpr std::string_view sql =
        R"(SELECT span AS "Booking Dates" FROM (VALUES (0, $1::daterange), (1, NULL), )"
        "(2, '[2024-02-28,2024-02-29]'::daterange)) AS samples(pos, span) ORDER BY pos";
    constexpr std::array<std::string_view, 1> names{"Booking Dates"};
    const auto check_row = [&](const db_row& row, std::optional<std::string_view> expected) {
        ASSERT_EQ(row.size(), names.size());
        EXPECT_TRUE(std::ranges::equal(row.column_names(), names));
        const auto field = row.at(names.front());
        EXPECT_EQ(field.type(), expected ? db_value_type::string : db_value_type::null);
        EXPECT_EQ(field.as<std::string_view>(), expected);
    };
    const auto expected_rows = [](std::string_view first) {
        return std::array<std::optional<std::string_view>, 3>{first, std::nullopt, "[2024-02-28,2024-03-01)"};
    };
    const auto check_buffered = [&](const db_rows& rows, std::string_view first) {
        EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
        const auto expected = expected_rows(first);
        ASSERT_EQ(rows.size(), expected.size());
        for (std::size_t pos = 0; pos < expected.size(); ++pos) {
            SCOPED_TRACE(pos);
            check_row(rows[pos], expected[pos]);
        }
    };

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        (void)co_await db.execute("SET DateStyle = 'ISO, MDY'");
        check_buffered(co_await db.query(sql, "[,)"), "(,)");
        const auto typed = co_await db.query(sql, "[-infinity,infinity]");
        check_buffered(typed, "[-infinity,infinity]");
        check_buffered(co_await db.query(sql, "(,infinity)"), "(,infinity)");

        const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", sql);
        EXPECT_EQ(plans.size(), 1U);
        if (!plans.empty()) {
            EXPECT_GE(plans.front().at("executions").as<std::int64_t>().value_or(0), 2);
        }

        auto stream = co_await db.query_stream(sql, "[-infinity,)");
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        for (const auto expected : expected_rows("[-infinity,)")) {
            const auto row = co_await stream.read();
            if (!row) {
                ADD_FAILURE() << "Missing streamed date range row";
                co_return;
            }
            check_row(*row, expected);
        }
        EXPECT_FALSE(co_await stream.read());
        check_buffered(typed, "[-infinity,infinity]");
    });
}

TEST(Ruvia, db_postgresql_live_prepared_quoted_aliases_keep_exact_names_and_positions) {
    using namespace ruvia;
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
    constexpr std::array<std::string_view, 4> names{"MixedCase", "mixedcase", R"(Étiquette "Prix $5")", "MixedCase"};
    const auto statement_for = [&](int input) {
        db_query source;
        source.select(db_expr::value(input).cast(db_data_type::integer).as(names[2]));
        const auto value = db_expr::table_column("samples", names[2]);
        db_query query;
        query.select({value.as(names[0]),
                         db_expr::raw_sql(R"(samples."Étiquette ""Prix $5""" + 1)").as(names[1]),
                         value.as(names[2]),
                         (value + 2).as(names[3])})
            .from(source, "samples")
            .where(value > 0);
        return query.compile(db_driver::postgresql);
    };
    const auto check_row = [&](const db_row& row, int input) {
        ASSERT_EQ(row.size(), names.size());
        EXPECT_TRUE(std::ranges::equal(row.column_names(), names));
        EXPECT_EQ(row[0].as<int>(), input);
        EXPECT_EQ(row[1].as<int>(), input + 1);
        EXPECT_EQ(row[2].as<int>(), input);
        EXPECT_EQ(row[3].as<int>(), input + 2);
        EXPECT_EQ(row.at(names[1]).as<int>(), input + 1);
        EXPECT_EQ(row.at(names[2]).as<int>(), input);
        EXPECT_EQ(row.find("MIXEDCASE").status_, unique_lookup_status::absent);
        EXPECT_EQ(row.find(names[0]).status_, unique_lookup_status::repeated);
    };

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        for (const int input : {4, 7, 12, 0}) {
            const auto statement = statement_for(input);
            const auto rows = co_await db.query(statement.sql(), statement.params());
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            EXPECT_EQ(rows.size(), input == 0 ? 0U : 1U);
            if (!rows.empty()) {
                check_row(rows.front(), input);
            }
        }

        const auto statement = statement_for(15);
        const auto plans = co_await db.query("SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1", statement.sql());
        EXPECT_EQ(plans.size(), 1U);
        if (!plans.empty()) {
            EXPECT_GE(plans.front().at("executions").as<int>().value_or(0), 2);
        }
        auto stream = co_await db.query_stream(statement.sql(), statement.params());
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        const auto row = co_await stream.read();
        EXPECT_TRUE(row);
        if (row) {
            check_row(*row, 15);
        }
        EXPECT_FALSE(co_await stream.read());
    });
}

TEST(Ruvia, db_postgresql_live_prepared_statement_errors_leave_the_session_reusable) {
    using namespace ruvia;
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
    db_client client(attachment.loop(), {.driver_ = db_driver::postgresql, .port_ = port_number(port), .username_ = "ruvia", .password_ = "ruvia", .tls_ = {.mode_ = client_tls_mode::disabled}, .database_ = "ruvia", .pool_size_per_worker_ = 1});
    constexpr std::string_view insert = "INSERT INTO pg_temp.prepared_diagnostics (id, label) VALUES ($1, $2)";
    constexpr std::string_view select = R"(SELECT id AS "Native Id", label AS "Native Label" FROM pg_temp.prepared_diagnostics WHERE id = $1)";
    constexpr std::string_view independent = R"(SELECT id AS "Native Id", pg_backend_pid() AS "Backend PID" FROM pg_temp.prepared_diagnostics WHERE id >= $1 ORDER BY id)";
    constexpr std::string_view plans = "SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1";
    const std::array<std::string_view, 2> names{"Native Id", "Backend PID"};
    const auto check_select = [](const db_rows& rows, int id, std::string_view label) {
        ASSERT_EQ(rows.size(), 1U);
        EXPECT_TRUE(std::ranges::equal(rows.column_names(), std::array<std::string_view, 2>{"Native Id", "Native Label"}));
        EXPECT_EQ(rows.front().at("Native Id").as<int>(), id);
        EXPECT_EQ(rows.front().at("Native Label").as<std::string_view>(), label);
    };
    const auto executions = [](const db_rows& rows) {
        EXPECT_EQ(rows.size(), 1U);
        return rows.empty() ? 0 : rows.front().at("executions").as<int>().value_or(0);
    };
    const auto check_error = [](const db_error& failure, std::string_view sql_state) {
        EXPECT_EQ(failure.code(), backend_error_code::command_failed);
        EXPECT_EQ(failure.driver(), db_driver::postgresql);
        EXPECT_EQ(failure.sqlstate(), sql_state);
    };

    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        (void)co_await db.execute("CREATE TEMP TABLE prepared_diagnostics (id integer CONSTRAINT prepared_diagnostics_pk PRIMARY KEY, label text)");
        (void)co_await db.execute(insert, 1, "first");
        (void)co_await db.execute(insert, 2, "second");
        EXPECT_GE(executions(co_await db.query(plans, insert)), 1);
        try {
            (void)co_await db.execute(insert, 1, "ordinary duplicate");
            ADD_FAILURE() << "A prepared insert accepted a duplicate primary key";
        } catch (const db_error& failure) {
            check_error(failure, "23505");
            EXPECT_EQ(failure.constraint_name(), "prepared_diagnostics_pk");
        }
        (void)co_await db.execute(insert, 3, "third");

        check_select(co_await db.query(select, 1), 1, "first");
        check_select(co_await db.query(select, 2), 2, "second");
        check_select(co_await db.query(select, 3), 3, "third");
        EXPECT_GE(executions(co_await db.query(plans, select)), 2);
        (void)co_await db.query(independent, 2);
        const auto initial = co_await db.query(independent, 3);
        const auto backend_pid = initial.empty() ? std::optional<int>{} : initial.front().at("Backend PID").as<int>();
        EXPECT_TRUE(backend_pid);
        const auto executions_before = executions(co_await db.query(plans, independent));
        EXPECT_GE(executions_before, 1);

        (void)co_await db.execute("ALTER TABLE pg_temp.prepared_diagnostics RENAME COLUMN label TO renamed_label");
        try {
            (void)co_await db.query(select, 1);
            ADD_FAILURE() << "A prepared select read a renamed column";
        } catch (const db_error& failure) {
            check_error(failure, "42703");
            EXPECT_FALSE(failure.constraint_name());
        }

        co_await db.in_transaction([&](db_transaction& transaction) -> task<void> {
            const auto recovered = co_await transaction.query(independent, 3);
            EXPECT_EQ(recovered.size(), 1U);
            EXPECT_TRUE(std::ranges::equal(recovered.column_names(), names));
            if (!recovered.empty()) {
                EXPECT_EQ(recovered.front().at("Native Id").as<int>(), 3);
                EXPECT_EQ(recovered.front().at("Backend PID").as<int>(), backend_pid);
            }
            co_await transaction.commit();
        });
        EXPECT_EQ(executions(co_await db.query(plans, independent)), executions_before + 1);

        auto stream = co_await db.query_stream(independent, 2);
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        for (const int id : {2, 3}) {
            const auto row = co_await stream.read();
            EXPECT_TRUE(row);
            if (row) {
                EXPECT_TRUE(std::ranges::equal(row->column_names(), names));
                EXPECT_EQ(row->at("Native Id").as<int>(), id);
                EXPECT_EQ(row->at("Backend PID").as<int>(), backend_pid);
            }
        }
        EXPECT_FALSE(co_await stream.read());
        (void)co_await db.execute("ALTER TABLE pg_temp.prepared_diagnostics RENAME COLUMN renamed_label TO label");
        check_select(co_await db.query(select, 2), 2, "second");
    });
}

TEST(Ruvia, db_postgresql_rejected_stream_transaction_does_not_reach_the_next_owner) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    constexpr std::string_view cached_sql = "SELECT current_setting('transaction_read_only') AS v WHERE $1::integer > 0";
    for (const bool next_is_transaction : {false, true}) {
        std::vector<peer_type::postgres_reply> original({{.rows_ = std::vector<std::string>({std::string("off")})}, {.rows_ = std::vector<std::string>({std::string("off")})}, {.column_ = std::string(""), .command_ = std::string("BEGIN"), .status_ = 'T'}});
        std::vector<peer_type::postgres_reply> replacement{};
        if (next_is_transaction) {
            const peer_type::postgres_reply begin{.column_ = "", .command_ = "BEGIN", .status_ = 'T'};
            original.push_back(begin);
            replacement.push_back(begin);
        }
        // The original session is still read-only after a nested BEGIN; a
        // fresh connection must also prepare the cached statement anew.
        original.push_back({.rows_ = {"on"}, .status_ = 'T'});
        replacement.push_back({.rows_ = {"off"}, .status_ = next_is_transaction ? 'T' : 'I'});
        if (next_is_transaction) {
            const peer_type::postgres_reply commit{.column_ = "", .command_ = "COMMIT"};
            original.push_back(commit);
            replacement.push_back(commit);
        }
        peer_type peer(std::vector<std::vector<peer_type::postgres_reply>>({std::vector<peer_type::postgres_reply>(std::move(original)), std::vector<peer_type::postgres_reply>(std::move(replacement))}));
        decltype(auto) context = test::new_test_io_context();
        auto attachment = event_loop_attachment(context, {.queue_capacity_ = 8});
        auto config = peer.config();
        config.pool_size_per_worker_ = 1;
        db_client client(attachment.loop(), config);
        test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
            const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            // Second use creates a named statement owned by this session.
            for (int iteration = 0; iteration < 2; ++iteration) {
                const auto rows = co_await executor.query(cached_sql, 1);
                EXPECT_EQ(rows.size(), std::size_t{1});
                if (!rows.empty()) {
                    EXPECT_TRUE(rows[0].at("v").as<std::string_view>() == "off");
                }
            }
            auto stream = co_await executor.query_stream("BEGIN READ ONLY");
            bool rejected = false;
            try {
                (void)co_await stream.read();
            } catch (const std::invalid_argument&) {
                rejected = true;
            }
            EXPECT_TRUE(rejected);
            EXPECT_TRUE(!stream.active());
            if (next_is_transaction) {
                co_await executor.in_transaction([&](db_transaction& transaction) -> task<void> {
                    const auto rows = co_await transaction.query(cached_sql, 1);
                    EXPECT_EQ(rows.size(), std::size_t{1});
                    if (!rows.empty()) {
                        EXPECT_TRUE(rows[0].at("v").as<std::string_view>() == "off");
                    }
                    co_await transaction.commit();
                    EXPECT_TRUE(!transaction.active());
                });
            } else {
                const auto rows = co_await executor.query(cached_sql, 1);
                EXPECT_EQ(rows.size(), std::size_t{1});
                if (!rows.empty()) {
                    EXPECT_TRUE(rows[0].at("v").as<std::string_view>() == "off");
                }
            }
        });
        EXPECT_EQ(peer.startups(), std::size_t{2});
    }
}

TEST(Ruvia, db_postgresql_rejected_idle_stream_preserves_cached_results_and_connection) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    constexpr std::string_view cached_sql = "SELECT v FROM records WHERE id > $1";
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("before")})}, {.rows_ = std::vector<std::string>({std::string("prepared")})}, {.column_ = std::string(""), .command_ = std::string("UPDATE 1")}, {.rows_ = std::vector<std::string>({std::string("after-a"), std::string("after-b")}), .command_ = std::string("SELECT 2")}}));
    decltype(auto) context = test::new_test_io_context();
    auto attachment = event_loop_attachment(context, {.queue_capacity_ = 8});
    auto config = peer.config();
    config.pool_size_per_worker_ = 1;
    db_client client(attachment.loop(), config);
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        for (int iteration = 0; iteration < 2; ++iteration) {
            const auto rows = co_await executor.query(cached_sql, iteration);
            EXPECT_EQ(rows.size(), std::size_t{1});
        }
        auto stream = co_await executor.query_stream("UPDATE records SET v = 'changed'");
        bool rejected = false;
        try {
            (void)co_await stream.read();
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        EXPECT_TRUE(rejected);
        EXPECT_TRUE(!stream.active());
        const auto rows = co_await executor.query(cached_sql, 0);
        EXPECT_EQ(rows.size(), std::size_t{2});
        if (rows.size() == 2) {
            EXPECT_TRUE(rows[0].at("v").as<std::string_view>() == "after-a");
            EXPECT_TRUE(rows[1].at("v").as<std::string_view>() == "after-b");
        }
    });
    EXPECT_EQ(peer.startups(), std::size_t{1});
    EXPECT_TRUE((pipeline_test::parsed_sql(peer) == std::vector<std::string>({std::string(cached_sql), std::string(cached_sql), std::string("UPDATE records SET v = 'changed'")})));
}

TEST(Ruvia, db_postgresql_exhausted_stream_allows_concurrent_pipeline_reuse) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("stream")})}, {.rows_ = std::vector<std::string>({std::string("first")}), .batch_ = 3}, {.rows_ = std::vector<std::string>({std::string("second")})}, {.column_ = std::string(""), .command_ = std::string("UPDATE 2")}}));
    decltype(auto) context = test::new_test_io_context();
    auto attachment = event_loop_attachment(context, {.queue_capacity_ = 8});
    auto config = peer.config();
    config.pool_size_per_worker_ = 1;
    db_client client(attachment.loop(), config);
    std::array<pipeline_test::outcome, 3> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        auto stream = co_await executor.query_stream("SELECT v FROM streamed");
        const auto row = co_await stream.read();
        EXPECT_TRUE(row && row->at("v").as<std::string_view>() == "stream");
        EXPECT_TRUE(!(co_await stream.read()));
        task_scope statements(connected.worker());
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM first", outcomes[0]));
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM second", outcomes[1]));
        statements.spawn(pipeline_test::execute(executor, "UPDATE records SET v = 'done'", outcomes[2]));
        co_await statements.join();
    });
    for (const auto& result : outcomes) {
        EXPECT_TRUE(!result.error_.has_value());
    }
    EXPECT_TRUE(outcomes[0].value_ == "first");
    EXPECT_TRUE(outcomes[1].value_ == "second");
    EXPECT_EQ(outcomes[2].affected_rows_, std::uint64_t{2});
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

// Concurrent statements on a pool of one connection are all sent before the
// first reply arrives -- the peer answers nothing until it has read all four
// -- and each caller gets its own result.
TEST(Ruvia, db_postgresql_concurrent_statements_are_pipelined_on_one_connection) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("a")}), .batch_ = 4}, {.rows_ = std::vector<std::string>({std::string("b")})}, {.column_ = std::string(""), .command_ = std::string("UPDATE 3")}, {.rows_ = std::vector<std::string>({std::string("d")})}}));
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    std::array<pipeline_test::outcome, 4> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        // A client that waited for each reply would time out instead.
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        task_scope statements(connected.worker());
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM a", outcomes[0]));
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM b", outcomes[1]));
        statements.spawn(pipeline_test::execute(executor, "UPDATE c SET v = 1", outcomes[2]));
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM d", outcomes[3]));
        co_await statements.join();
    });
    for (const auto& result : outcomes) {
        EXPECT_TRUE(!result.error_.has_value());
    }
    EXPECT_TRUE(outcomes[0].value_ == "a");
    EXPECT_TRUE(outcomes[1].value_ == "b");
    EXPECT_EQ(outcomes[2].affected_rows_, std::uint64_t{3});
    EXPECT_TRUE(outcomes[3].value_ == "d");
    EXPECT_TRUE((pipeline_test::parsed_sql(peer) == std::vector<std::string>({std::string("SELECT v FROM a"), std::string("SELECT v FROM b"), std::string("UPDATE c SET v = 1"), std::string("SELECT v FROM d")})));
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

// Each statement ends in its own Sync, so a statement the server rejects
// fails alone; the others and the connection are unaffected.
TEST(Ruvia, db_postgresql_failed_pipelined_statement_does_not_fail_the_others) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("a")}), .batch_ = 3}, {.error_ = std::string("duplicate key value violates unique constraint"), .sql_state_ = std::string("23505")}, {.rows_ = std::vector<std::string>({std::string("c")})}, {.rows_ = std::vector<std::string>({std::string("d")})}}));
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    std::array<pipeline_test::outcome, 4> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        task_scope statements(connected.worker());
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM a", outcomes[0]));
        statements.spawn(pipeline_test::execute(executor, "INSERT INTO jobs (key) VALUES ('a')", outcomes[1]));
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM c", outcomes[2]));
        co_await statements.join();
        co_await pipeline_test::query(executor, "SELECT v FROM d", outcomes[3]);
    });
    EXPECT_TRUE(outcomes[0].value_ == "a");
    EXPECT_TRUE(outcomes[1].error_ == backend_error_code::command_failed);
    EXPECT_TRUE(outcomes[1].sql_state_ == "23505");
    EXPECT_TRUE(outcomes[2].value_ == "c");
    EXPECT_TRUE(outcomes[3].value_ == "d");
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

TEST(Ruvia, db_postgresql_deferred_constraint_failure_at_sync_stays_in_its_flight) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    std::vector<peer_type::postgres_reply> replies{
        {.rows_ = {"before"}, .batch_ = 4},
        {.column_ = "", .command_ = "INSERT 0 1", .error_ = "duplicate key value violates unique constraint", .sql_state_ = "23505", .sync_fails_ = true},
        {.rows_ = {"duplicate"}, .command_ = "INSERT 0 1", .error_ = "duplicate key value violates unique constraint", .sql_state_ = "23505", .sync_fails_ = true},
        {.rows_ = {"after"}},
        {.rows_ = {"reused"}},
    };
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::move(replies));
    decltype(auto) context = test::new_test_io_context();
    auto attachment = event_loop_attachment(context, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    std::array<pipeline_test::outcome, 5> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        task_scope statements(connected.worker());
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM records WHERE id = 1", outcomes[0]));
        statements.spawn(pipeline_test::execute(executor, "INSERT INTO records (v) VALUES ('duplicate')", outcomes[1]));
        statements.spawn(pipeline_test::query(executor, "INSERT INTO records (v) VALUES ('duplicate') RETURNING v", outcomes[2]));
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM records WHERE id = 2", outcomes[3]));
        co_await statements.join();
        co_await pipeline_test::query(executor, "SELECT v FROM records WHERE id = 3", outcomes[4]);
    });
    EXPECT_EQ(outcomes[0].value_, "before");
    EXPECT_TRUE(outcomes[1].error_ == backend_error_code::command_failed);
    EXPECT_EQ(outcomes[1].sql_state_, "23505");
    EXPECT_TRUE(outcomes[2].error_ == backend_error_code::command_failed);
    EXPECT_EQ(outcomes[2].sql_state_, "23505");
    EXPECT_EQ(outcomes[3].value_, "after");
    EXPECT_EQ(outcomes[4].value_, "reused");
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

TEST(Ruvia, db_postgresql_stream_sql_errors_preserve_connection) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    for (const bool deferred : {false, true}) {
        std::vector<peer_type::postgres_reply> replies{
            {.rows_ = deferred ? std::vector<std::string>{"duplicate"} : std::vector<std::string>{}, .command_ = "INSERT 0 1", .error_ = "duplicate key value violates unique constraint", .sql_state_ = "23505", .sync_fails_ = deferred},
            {.rows_ = {"reused"}},
        };
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept, std::move(replies));
        decltype(auto) context = test::new_test_io_context();
        auto attachment = event_loop_attachment(context, {.queue_capacity_ = 8});
        auto config = peer.config();
        config.pool_size_per_worker_ = 1;
        db_client client(attachment.loop(), config);
        test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
            const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            auto stream = co_await executor.query_stream("INSERT INTO records (v) VALUES ('duplicate') RETURNING v");
            if (deferred) {
                const auto row = co_await stream.read();
                EXPECT_TRUE(row && row->at("v").as<std::string_view>() == "duplicate");
            }
            try {
                (void)co_await stream.read();
                ADD_FAILURE() << "stream ended without reporting the SQL error";
            } catch (const db_error& error) {
                EXPECT_EQ(error.driver(), db_driver::postgresql);
                EXPECT_TRUE(error.code() == backend_error_code::command_failed);
                EXPECT_EQ(error.sqlstate(), "23505");
            }
            EXPECT_FALSE(stream.active());
            pipeline_test::outcome result;
            co_await pipeline_test::query(executor, "SELECT v FROM records", result);
            EXPECT_EQ(result.value_, "reused");
        });
        EXPECT_EQ(peer.startups(), std::size_t{1});
    }
}

TEST(Ruvia, db_postgresql_stream_preserves_sql_error_if_connection_drops_before_ready) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    std::vector<peer_type::postgres_reply> replies{
        {.error_ = "division by zero", .sql_state_ = "22012", .disconnect_before_ready_ = true},
        {.rows_ = {"reconnected"}},
    };
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept, std::move(replies));
    decltype(auto) context = test::new_test_io_context();
    auto attachment = event_loop_attachment(context);
    db_client client(attachment.loop(), peer.config());
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        auto stream = co_await db.query_stream("SELECT 1 / 0");
        try {
            (void)co_await stream.read();
            ADD_FAILURE() << "stream ended without reporting the SQL error";
        } catch (const db_error& error) {
            EXPECT_EQ(error.code(), backend_error_code::command_failed);
            EXPECT_EQ(error.driver(), db_driver::postgresql);
            EXPECT_EQ(error.sqlstate(), "22012");
        }
        EXPECT_FALSE(stream.active());
        pipeline_test::outcome result;
        co_await pipeline_test::query(db, "SELECT v FROM records", result);
        EXPECT_EQ(result.value_, "reconnected");
    });
    EXPECT_EQ(peer.startups(), std::size_t{2});
}

TEST(Ruvia, db_postgresql_stream_drain_interruption_takes_precedence_over_sql_error) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    for (const auto interruption : {backend_error_code::cancelled, backend_error_code::timeout, backend_error_code::closing}) {
        std::vector<peer_type::postgres_reply> replies{
            {.error_ = "division by zero", .sql_state_ = "22012", .hold_ = 1, .ready_after_hold_ = true},
            {.rows_ = {"reconnected"}},
        };
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept, std::move(replies));
        decltype(auto) context = test::new_test_io_context();
        auto attachment = event_loop_attachment(context);
        auto config = peer.config();
        config.pool_size_per_worker_ = 1;
        db_client client(attachment.loop(), config);
        stop_source stop;
        test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
            const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            auto stream = co_await db.query_stream("SELECT 1 / 0");
            // Startup has already received ErrorResponse. Post the interrupt so
            // it runs after this read suspends while waiting for ReadyForQuery.
            operation_options options;
            if (interruption == backend_error_code::cancelled) {
                options.stop_token_ = stop.token();
                asio::post(context, [&stop] {
                    stop.request_stop();
                });
            } else if (interruption == backend_error_code::closing) {
                asio::post(context, [&connected] {
                    connected.request_stop();
                });
            } else {
                options.timeout_ = std::chrono::milliseconds(20);
            }
            try {
                (void)co_await stream.read(options);
                ADD_FAILURE() << "stream ended without reporting the interruption";
            } catch (const db_error& error) {
                EXPECT_EQ(error.code(), interruption);
            }
            EXPECT_FALSE(stream.active());
            peer.release_hold(1);
            if (interruption != backend_error_code::closing) {
                pipeline_test::outcome result;
                co_await pipeline_test::query(db, "SELECT v FROM records", result);
                EXPECT_EQ(result.value_, "reconnected");
            }
        });
        EXPECT_EQ(peer.startups(), interruption == backend_error_code::closing ? std::size_t{1} : std::size_t{2});
    }
}

// A pending statement whose caller stops it, or whose timeout passes, leaves
// alone with its usual error -- whether it was reading the connection's
// results (the first) or waiting for another statement to read them (the
// second): the statements around it get their results, its own results are
// discarded, and the connection is kept.
TEST(Ruvia, db_postgresql_abandoned_pipelined_statement_does_not_affect_the_others) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    constexpr std::array<std::string_view, 3> sql{"SELECT v FROM a", "SELECT v FROM b", "SELECT v FROM c"};
    constexpr std::array<std::string_view, 3> values{"a", "b", "c"};
    for (const std::size_t abandoned_index : {std::size_t{0}, std::size_t{1}}) {
        for (const bool cancel : {true, false}) {
            peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("a")}), .deferred_ = true, .batch_ = 3}, {.rows_ = std::vector<std::string>({std::string("b")})}, {.rows_ = std::vector<std::string>({std::string("c")})}, {.rows_ = std::vector<std::string>({std::string("d")})}}));
            decltype(auto) context_value = test::new_test_io_context();
            auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
            db_client client(attachment.loop(), peer.config());
            std::array<pipeline_test::outcome, 4> outcomes;
            test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
                const auto executor = connected.executor();
                stop_source stop;
                const auto abandoning = cancel ? executor.with_options({.stop_token_ = stop.token()}) : executor.with_options({.timeout_ = std::chrono::milliseconds(100)});
                task_scope others(connected.worker());
                task_scope abandoned(connected.worker());
                for (std::size_t index = 0; index < sql.size(); ++index) {
                    if (index == abandoned_index) {
                        abandoned.spawn(pipeline_test::query(abandoning, sql[index], outcomes[index]));
                    } else {
                        others.spawn(pipeline_test::query(executor, sql[index], outcomes[index]));
                    }
                }
                stop.request_stop();
                // The peer answers nothing before the statement has left.
                co_await abandoned.join();
                peer.release_replies();
                co_await others.join();
                co_await pipeline_test::query(executor, "SELECT v FROM d", outcomes[3]);
            });
            for (std::size_t index = 0; index < sql.size(); ++index) {
                if (index == abandoned_index) {
                    EXPECT_TRUE(outcomes[index].error_ == (cancel ? backend_error_code::cancelled : backend_error_code::timeout));
                    EXPECT_TRUE(outcomes[index].value_.empty());
                } else {
                    EXPECT_TRUE(outcomes[index].value_ == values[index]);
                }
            }
            EXPECT_TRUE(outcomes[3].value_ == "d");
            EXPECT_EQ(peer.startups(), std::size_t{1});
        }
    }
}

// Once every pending statement has been abandoned nobody reads their results,
// so the connection is closed and the next statement connects again.
TEST(Ruvia, db_postgresql_connection_is_closed_when_every_pipelined_statement_is_abandoned) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("a")}), .deferred_ = true, .batch_ = 2}, {.rows_ = std::vector<std::string>({std::string("b")})}, {.rows_ = std::vector<std::string>({std::string("c")})}}));
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    std::array<pipeline_test::outcome, 3> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor();
        stop_source stop;
        const auto stoppable = executor.with_options({.stop_token_ = stop.token()});
        task_scope statements(connected.worker());
        statements.spawn(pipeline_test::query(stoppable, "SELECT v FROM a", outcomes[0]));
        statements.spawn(pipeline_test::query(stoppable, "SELECT v FROM b", outcomes[1]));
        stop.request_stop();
        co_await statements.join();
        peer.release_replies();
        co_await pipeline_test::query(executor, "SELECT v FROM c", outcomes[2]);
    });
    EXPECT_TRUE(outcomes[0].error_ == backend_error_code::cancelled);
    EXPECT_TRUE(outcomes[1].error_ == backend_error_code::cancelled);
    EXPECT_TRUE(outcomes[2].value_ == "c");
    EXPECT_EQ(peer.startups(), std::size_t{2});
}

// While a transaction waits for the only connection, shared statements stop
// joining its group, so the group drains to the transaction; statements that
// arrive meanwhile follow it.
TEST(Ruvia, db_postgresql_waiting_transaction_is_not_starved_by_pipelined_statements) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("a")}), .deferred_ = true}, {.column_ = std::string(""), .command_ = std::string("BEGIN"), .status_ = 'T'}, {.column_ = std::string(""), .command_ = std::string("COMMIT")}, {.rows_ = std::vector<std::string>({std::string("b")})}, {.rows_ = std::vector<std::string>({std::string("c")})}, {.rows_ = std::vector<std::string>({std::string("d")})}}));
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    std::array<pipeline_test::outcome, 5> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        task_scope work(connected.worker());
        work.spawn(pipeline_test::query(executor, "SELECT v FROM a", outcomes[0]));
        work.spawn(pipeline_test::begin_and_commit(executor, outcomes[4]));
        work.spawn(pipeline_test::query(executor, "SELECT v FROM b", outcomes[1]));
        work.spawn(pipeline_test::query(executor, "SELECT v FROM c", outcomes[2]));
        work.spawn(pipeline_test::query(executor, "SELECT v FROM d", outcomes[3]));
        peer.release_replies();
        co_await work.join();
    });
    EXPECT_TRUE(outcomes[4].value_ == "committed");
    EXPECT_TRUE(outcomes[0].value_ == "a");
    EXPECT_TRUE(outcomes[1].value_ == "b");
    EXPECT_TRUE(outcomes[2].value_ == "c");
    EXPECT_TRUE(outcomes[3].value_ == "d");
    EXPECT_TRUE((pipeline_test::parsed_sql(peer) == std::vector<std::string>({std::string("SELECT v FROM a"), std::string("BEGIN"), std::string("COMMIT"), std::string("SELECT v FROM b"), std::string("SELECT v FROM c"), std::string("SELECT v FROM d")})));
}

// Statements and transactions keep their arrival order: statements that
// arrived before a transaction run before it, sharing a connection with one
// another, even when more transactions arrive while they wait. Arrival order:
// a (founds a group), T1, b, c, T2, T3.
TEST(Ruvia, db_postgresql_statements_keep_their_order_against_later_transactions) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    const peer_type::postgres_reply begin{.column_ = "", .command_ = "BEGIN", .status_ = 'T'};
    const peer_type::postgres_reply commit{.column_ = "", .command_ = "COMMIT"};
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("a")}), .deferred_ = true}, begin, commit, {.rows_ = std::vector<std::string>({std::string("b")})}, {.rows_ = std::vector<std::string>({std::string("c")})}, begin, commit, begin, commit}));
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    std::array<pipeline_test::outcome, 6> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        task_scope work(connected.worker());
        work.spawn(pipeline_test::query(executor, "SELECT v FROM a", outcomes[0]));
        work.spawn(pipeline_test::begin_and_commit(executor, outcomes[3]));
        work.spawn(pipeline_test::query(executor, "SELECT v FROM b", outcomes[1]));
        work.spawn(pipeline_test::query(executor, "SELECT v FROM c", outcomes[2]));
        work.spawn(pipeline_test::begin_and_commit(executor, outcomes[4]));
        work.spawn(pipeline_test::begin_and_commit(executor, outcomes[5]));
        peer.release_replies();
        co_await work.join();
    });
    EXPECT_TRUE(outcomes[0].value_ == "a");
    EXPECT_TRUE(outcomes[1].value_ == "b");
    EXPECT_TRUE(outcomes[2].value_ == "c");
    for (std::size_t index = 3; index < outcomes.size(); ++index) {
        EXPECT_TRUE(outcomes[index].value_ == "committed");
    }
    // The second transaction parses BEGIN and COMMIT as named statements; the
    // third only binds them.
    EXPECT_TRUE((pipeline_test::parsed_sql(peer) == std::vector<std::string>({std::string("SELECT v FROM a"), std::string("BEGIN"), std::string("COMMIT"), std::string("SELECT v FROM b"), std::string("SELECT v FROM c"), std::string("BEGIN"), std::string("COMMIT")})));
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

// A lost connection fails every statement still in flight on it, whether or
// not statements ahead of them already got their results.
TEST(Ruvia, db_postgresql_lost_connection_fails_every_pipelined_statement) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    for (const bool first_answered : {false, true}) {
        std::vector<peer_type::postgres_reply> replies{};
        if (first_answered) {
            replies.push_back({.rows_ = {"a"}});
        }
        replies.push_back({.batch_ = first_answered ? std::size_t{2} : std::size_t{3}, .drop_ = true});
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::move(replies));
        decltype(auto) context_value = test::new_test_io_context();
        auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
        db_client client(attachment.loop(), peer.config());
        std::array<pipeline_test::outcome, 3> outcomes;
        test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
            const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            task_scope statements(connected.worker());
            statements.spawn(pipeline_test::query(executor, "SELECT v FROM a", outcomes[0]));
            statements.spawn(pipeline_test::execute(executor, "UPDATE b SET v = 1", outcomes[1]));
            statements.spawn(pipeline_test::query(executor, "SELECT v FROM c", outcomes[2]));
            co_await statements.join();
        });
        if (first_answered) {
            EXPECT_TRUE(outcomes[0].value_ == "a");
        } else {
            EXPECT_TRUE(outcomes[0].error_ == backend_error_code::io_error);
        }
        EXPECT_TRUE(outcomes[1].error_ == backend_error_code::io_error);
        EXPECT_TRUE(outcomes[2].error_ == backend_error_code::io_error);
    }
}

// A result the protocol cannot continue from (COPY) fails the statements from
// there on; the one answered before it keeps its result, and the next
// statement connects again.
TEST(Ruvia, db_postgresql_protocol_failure_fails_the_pipelined_statements_after_it) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("a")}), .batch_ = 3}, {.copy_ = peer_type::postgres_copy_direction::input}, {.rows_ = std::vector<std::string>({std::string("c")})}, {.rows_ = std::vector<std::string>({std::string("d")})}}));
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    std::array<pipeline_test::outcome, 4> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        task_scope statements(connected.worker());
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM a", outcomes[0]));
        statements.spawn(pipeline_test::query(executor, "COPY records FROM STDIN", outcomes[1]));
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM c", outcomes[2]));
        co_await statements.join();
        co_await pipeline_test::query(executor, "SELECT v FROM d", outcomes[3]);
    });
    EXPECT_TRUE(outcomes[0].value_ == "a");
    EXPECT_TRUE(outcomes[1].error_ == backend_error_code::protocol_error);
    EXPECT_TRUE(outcomes[2].error_ == backend_error_code::protocol_error);
    EXPECT_TRUE(outcomes[3].value_ == "d");
    EXPECT_EQ(peer.startups(), std::size_t{2});
}

// More statements than one connection keeps in flight wait for room in FIFO
// order: none starves, and each is sent in the order its caller arrived.
TEST(Ruvia, db_postgresql_statements_beyond_pipeline_depth_are_sent_in_arrival_order) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    constexpr std::size_t statement_count = 64;
    std::vector<peer_type::postgres_reply> replies{};
    std::vector<std::string> sql{};
    for (std::size_t index = 0; index < statement_count; ++index) {
        replies.push_back({.rows_ = {std::string(std::to_string(index))}});
        sql.push_back("SELECT v FROM t" + std::string(std::to_string(index)));
    }
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::move(replies));
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    std::vector<pipeline_test::outcome> outcomes(statement_count);
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        task_scope statements(connected.worker());
        for (std::size_t index = 0; index < statement_count; ++index) {
            statements.spawn(pipeline_test::query(executor, sql[index], outcomes[index]));
        }
        co_await statements.join();
    });
    for (std::size_t index = 0; index < statement_count; ++index) {
        EXPECT_TRUE(!outcomes[index].error_.has_value());
        EXPECT_TRUE(outcomes[index].value_ == std::string(std::to_string(index)));
    }
    EXPECT_TRUE(pipeline_test::parsed_sql(peer) == sql);
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

// A statement waiting for room is bounded like an acquire: it times out after
// the acquire timeout, while the statements already in flight complete.
TEST(Ruvia, db_postgresql_statement_waiting_for_pipeline_room_times_out_like_an_acquire) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    constexpr std::size_t statement_count = 64;
    std::vector<peer_type::postgres_reply> replies{};
    std::vector<std::string> sql{};
    for (std::size_t index = 0; index < statement_count; ++index) {
        replies.push_back({.rows_ = {std::string(std::to_string(index))}, .deferred_ = index == 0});
        sql.push_back("SELECT v FROM t" + std::string(std::to_string(index)));
    }
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::move(replies));
    auto config = peer.config();
    config.acquire_timeout_ = std::chrono::milliseconds(100);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), config);
    std::vector<pipeline_test::outcome> outcomes(statement_count);
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor();
        task_scope statements(connected.worker());
        for (std::size_t index = 0; index < statement_count; ++index) {
            statements.spawn(pipeline_test::query(executor, sql[index], outcomes[index]));
        }
        // Worker timers fire in deadline order, so every waiting statement has
        // timed out before the replies are released.
        (void)co_await sleep_for(connected.worker(), std::chrono::milliseconds(200));
        peer.release_replies();
        co_await statements.join();
    });
    std::size_t completed = 0;
    while (completed < statement_count && !outcomes[completed].error_.has_value()) {
        EXPECT_TRUE(outcomes[completed].value_ == std::string(std::to_string(completed)));
        ++completed;
    }
    EXPECT_TRUE(completed > 0);
    EXPECT_TRUE(completed < statement_count);
    for (std::size_t index = completed; index < statement_count; ++index) {
        EXPECT_TRUE(outcomes[index].error_ == backend_error_code::timeout);
    }
    EXPECT_EQ(peer.postgres_parses().size(), completed);
}

// A cached statement found stale while others are in flight behind it runs
// once more, sent again behind them; the statement after it is unaffected.
TEST(Ruvia, db_postgresql_stale_pipelined_statement_is_retried_behind_the_others) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    constexpr std::string_view cached_sql = "SELECT v FROM records WHERE id = $1";
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("a")})}, {.rows_ = std::vector<std::string>({std::string("b")})}, {.error_ = std::string("prepared statement does not exist"), .sql_state_ = std::string("26000"), .routine_ = std::string("FetchPreparedStatement"), .batch_ = 2}, {.rows_ = std::vector<std::string>({std::string("d")})}, {.rows_ = std::vector<std::string>({std::string("e")})}}));
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    std::array<pipeline_test::outcome, 4> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        // Unnamed on its first use, parsed as a named statement on its second.
        co_await pipeline_test::query_id(executor, cached_sql, 1, outcomes[0]);
        co_await pipeline_test::query_id(executor, cached_sql, 1, outcomes[1]);
        task_scope statements(connected.worker());
        statements.spawn(pipeline_test::query_id(executor, cached_sql, 2, outcomes[2]));
        statements.spawn(pipeline_test::query_id(executor, cached_sql, 3, outcomes[3]));
        co_await statements.join();
    });
    EXPECT_TRUE(outcomes[0].value_ == "a");
    EXPECT_TRUE(outcomes[1].value_ == "b");
    EXPECT_TRUE(outcomes[2].value_ == "e");
    EXPECT_TRUE(outcomes[3].value_ == "d");
    // The retry runs unnamed: the stale statement is parsed again on its next use.
    EXPECT_EQ(peer.postgres_parses().size(), std::size_t{3});
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

// A Parse that fails leaves no server statement, so a statement sent behind it
// that binds the same name finds none (26000): that one runs again, unnamed,
// while the failed Parse reaches its own caller.
TEST(Ruvia, db_postgresql_failed_parse_makes_later_binds_of_its_name_run_again) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    constexpr std::string_view cached_sql = "SELECT v FROM records WHERE id = $1";
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("a")})}, {.error_ = std::string("relation \"records\" does not exist"), .sql_state_ = std::string("42P01"), .batch_ = 2, .parse_fails_ = true}, {}, {.rows_ = std::vector<std::string>({std::string("c")})}}));
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    std::array<pipeline_test::outcome, 3> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        co_await pipeline_test::query_id(executor, cached_sql, 1, outcomes[0]);
        // The second use parses the named statement; the third binds it.
        task_scope statements(connected.worker());
        statements.spawn(pipeline_test::query_id(executor, cached_sql, 2, outcomes[1]));
        statements.spawn(pipeline_test::query_id(executor, cached_sql, 3, outcomes[2]));
        co_await statements.join();
    });
    EXPECT_TRUE(outcomes[0].value_ == "a");
    EXPECT_TRUE(outcomes[1].error_ == backend_error_code::command_failed);
    EXPECT_TRUE(outcomes[1].sql_state_ == "42P01");
    EXPECT_TRUE(outcomes[2].value_ == "c");
    // Unnamed, the failed named Parse, and the retry unnamed again.
    EXPECT_EQ(peer.postgres_parses().size(), std::size_t{3});
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

// close() reaches statements in every phase -- reading the results, waiting
// for the reader, and parked beyond the pipeline depth -- and the client
// still shuts down cleanly.
TEST(Ruvia, db_postgresql_close_ends_pipelined_statements_in_every_phase) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    constexpr std::size_t statement_count = 40;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("x")}), .deferred_ = true}}));
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    std::vector<pipeline_test::outcome> outcomes(statement_count);
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor();
        task_scope statements(connected.worker());
        for (auto& result : outcomes) {
            statements.spawn(pipeline_test::query(executor, "SELECT v FROM t", result));
        }
        connected.request_stop();
        co_await statements.join();
    });
    for (const auto& result : outcomes) {
        EXPECT_TRUE(result.error_ == backend_error_code::cancelled || result.error_ == backend_error_code::closing);
    }
}

// A read timeout means the connection made no progress: every statement in
// flight on it fails, and the next statement connects again.
TEST(Ruvia, db_postgresql_read_timeout_fails_every_pipelined_statement) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("a")}), .deferred_ = true, .batch_ = 3}, {.rows_ = std::vector<std::string>({std::string("b")})}, {.rows_ = std::vector<std::string>({std::string("c")})}, {.rows_ = std::vector<std::string>({std::string("d")})}}));
    auto config = peer.config();
    config.read_timeout_ = std::chrono::milliseconds(100);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), config);
    std::array<pipeline_test::outcome, 4> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor();
        task_scope statements(connected.worker());
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM a", outcomes[0]));
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM b", outcomes[1]));
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM c", outcomes[2]));
        // The peer answers only once every statement has failed.
        co_await statements.join();
        peer.release_replies();
        co_await pipeline_test::query(executor, "SELECT v FROM d", outcomes[3]);
    });
    for (std::size_t index = 0; index < 3; ++index) {
        EXPECT_TRUE(outcomes[index].error_ == backend_error_code::timeout);
    }
    EXPECT_TRUE(outcomes[3].value_ == "d");
    EXPECT_EQ(peer.startups(), std::size_t{2});
}

// A transaction that stops waiting no longer holds back the statements that
// arrived after it: they join the group in flight at once.
TEST(Ruvia, db_postgresql_cancelled_waiting_transaction_lets_later_statements_join) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("a")}), .deferred_ = true}, {.rows_ = std::vector<std::string>({std::string("b")})}, {.rows_ = std::vector<std::string>({std::string("c")})}}));
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    std::array<pipeline_test::outcome, 4> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        stop_source stop;
        task_scope work(connected.worker());
        work.spawn(pipeline_test::query(executor, "SELECT v FROM a", outcomes[0]));
        work.spawn(pipeline_test::begin_and_commit(executor.with_options({.stop_token_ = stop.token()}), outcomes[3]));
        work.spawn(pipeline_test::query(executor, "SELECT v FROM b", outcomes[1]));
        work.spawn(pipeline_test::query(executor, "SELECT v FROM c", outcomes[2]));
        stop.request_stop();
        peer.release_replies();
        co_await work.join();
    });
    EXPECT_TRUE(outcomes[0].value_ == "a");
    EXPECT_TRUE(outcomes[1].value_ == "b");
    EXPECT_TRUE(outcomes[2].value_ == "c");
    EXPECT_TRUE(outcomes[3].error_ == backend_error_code::cancelled);
    EXPECT_TRUE((pipeline_test::parsed_sql(peer) == std::vector<std::string>({std::string("SELECT v FROM a"), std::string("SELECT v FROM b"), std::string("SELECT v FROM c")})));
}

// A statement waiting behind a transaction that is cancelled leaves its place;
// the statement behind it still follows the transaction.
TEST(Ruvia, db_postgresql_cancelled_statement_waiting_behind_a_transaction_leaves_its_place) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("a")}), .deferred_ = true}, {.column_ = std::string(""), .command_ = std::string("BEGIN"), .status_ = 'T'}, {.column_ = std::string(""), .command_ = std::string("COMMIT")}, {.rows_ = std::vector<std::string>({std::string("c")})}}));
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    std::array<pipeline_test::outcome, 4> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        stop_source stop;
        task_scope work(connected.worker());
        work.spawn(pipeline_test::query(executor, "SELECT v FROM a", outcomes[0]));
        work.spawn(pipeline_test::begin_and_commit(executor, outcomes[3]));
        work.spawn(pipeline_test::query(executor.with_options({.stop_token_ = stop.token()}), "SELECT v FROM b", outcomes[1]));
        work.spawn(pipeline_test::query(executor, "SELECT v FROM c", outcomes[2]));
        stop.request_stop();
        peer.release_replies();
        co_await work.join();
    });
    EXPECT_TRUE(outcomes[0].value_ == "a");
    EXPECT_TRUE(outcomes[1].error_ == backend_error_code::cancelled);
    EXPECT_TRUE(outcomes[2].value_ == "c");
    EXPECT_TRUE(outcomes[3].value_ == "committed");
    EXPECT_TRUE((pipeline_test::parsed_sql(peer) == std::vector<std::string>({std::string("SELECT v FROM a"), std::string("BEGIN"), std::string("COMMIT"), std::string("SELECT v FROM c")})));
}

// Two connections, each with a statement held in flight. A transaction gets
// the first connection to free up; once it has, the statement that arrived
// after it joins the group still busy on the other connection rather than
// waiting for a connection of its own.
TEST(Ruvia, db_postgresql_served_transaction_lets_a_later_statement_join_the_other_connection) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    // Connections are scripted in accept order; whichever statement each one
    // carries answers "first".
    peer_type peer(std::vector<std::vector<ruvia::test::backend_startup_peer::postgres_reply>>({std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("first")}), .hold_ = 1}, {.column_ = std::string(""), .command_ = std::string("BEGIN"), .status_ = 'T'}, {.column_ = std::string(""), .command_ = std::string("COMMIT")}, {.rows_ = std::vector<std::string>({std::string("on the first connection")})}}), std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("first")}), .hold_ = 2}, {.rows_ = std::vector<std::string>({std::string("on the second connection")})}})}));
    auto config = peer.config();
    config.pool_size_per_worker_ = 2;
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), config);
    std::array<pipeline_test::outcome, 4> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        task_scope statements(connected.worker());
        task_scope transactions(connected.worker());
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM a", outcomes[0]));
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM b", outcomes[1]));
        transactions.spawn(pipeline_test::begin_and_commit(executor, outcomes[3]));
        statements.spawn(pipeline_test::query(executor, "SELECT v FROM c", outcomes[2]));
        peer.release_hold(1);
        co_await transactions.join();
        peer.release_hold(2);
        co_await statements.join();
    });
    EXPECT_TRUE(outcomes[0].value_ == "first");
    EXPECT_TRUE(outcomes[1].value_ == "first");
    EXPECT_TRUE(outcomes[2].value_ == "on the second connection");
    EXPECT_TRUE(outcomes[3].value_ == "committed");
    EXPECT_EQ(peer.startups(), std::size_t{2});
}

// A group whose oldest statement was abandoned is stalled behind it: a new
// statement is not sent behind that one but waits for room elsewhere, here
// until its own timeout.
TEST(Ruvia, db_postgresql_statement_is_not_sent_behind_an_abandoned_one) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("a")}), .deferred_ = true, .batch_ = 2}, {.rows_ = std::vector<std::string>({std::string("b")})}, {.rows_ = std::vector<std::string>({std::string("d")})}}));
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    std::array<pipeline_test::outcome, 4> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor();
        const auto short_lived = executor.with_options({.timeout_ = std::chrono::milliseconds(100)});
        task_scope statements(connected.worker());
        {
            task_scope abandoned(connected.worker());
            abandoned.spawn(pipeline_test::query(short_lived, "SELECT v FROM a", outcomes[0]));
            statements.spawn(pipeline_test::query(executor, "SELECT v FROM b", outcomes[1]));
            co_await abandoned.join();
        }
        co_await pipeline_test::query(short_lived, "SELECT v FROM c", outcomes[2]);
        peer.release_replies();
        co_await statements.join();
        co_await pipeline_test::query(executor, "SELECT v FROM d", outcomes[3]);
    });
    EXPECT_TRUE(outcomes[0].error_ == backend_error_code::timeout);
    EXPECT_TRUE(outcomes[1].value_ == "b");
    EXPECT_TRUE(outcomes[2].error_ == backend_error_code::timeout);
    EXPECT_TRUE(outcomes[3].value_ == "d");
    // The statement that timed out waiting was never sent.
    EXPECT_TRUE((pipeline_test::parsed_sql(peer) == std::vector<std::string>({std::string("SELECT v FROM a"), std::string("SELECT v FROM b"), std::string("SELECT v FROM d")})));
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

// A statement that leaves its connection inside a transaction block (BEGIN
// through execute()) must not hand that block to the next caller: the
// connection is closed when its group dissolves.
TEST(Ruvia, db_postgresql_connection_left_inside_a_transaction_block_is_closed) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.column_ = std::string(""), .command_ = std::string("BEGIN"), .status_ = 'T'}, {.rows_ = std::vector<std::string>({std::string("fresh")})}}));
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    std::array<pipeline_test::outcome, 2> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        co_await pipeline_test::execute(executor, "BEGIN", outcomes[0]);
        co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[1]);
    });
    EXPECT_TRUE(!outcomes[0].error_.has_value());
    EXPECT_TRUE(outcomes[1].value_ == "fresh");
    EXPECT_EQ(peer.startups(), std::size_t{2});
}

// A transaction stopped while it waits leaves the lease queue at once, though
// its own resumption comes a turn later. A connection released in between
// goes to the statement that waited behind it, not to a transaction that
// arrives after that statement.
TEST(Ruvia, db_postgresql_connection_released_after_a_waiting_transaction_stops_goes_to_the_parked_statement) {
    using namespace ruvia;
    using pipeline_test::peer_type;
    // The held stream's connection is closed when abandoned, so
    // the rest run on a second connection.
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("h1"), std::string("h2")}), .batch_ = 1}, {.rows_ = std::vector<std::string>({std::string("s")})}, {.column_ = std::string(""), .command_ = std::string("BEGIN"), .status_ = 'T'}, {.column_ = std::string(""), .command_ = std::string("COMMIT")}}));
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), peer.config());
    std::array<pipeline_test::outcome, 3> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        std::optional<db_stream_result> held(co_await executor.query_stream("SELECT v FROM held"));
        stop_source stop;
        task_scope work(connected.worker());
        work.spawn(pipeline_test::begin_and_commit(executor.with_options({.stop_token_ = stop.token()}), outcomes[2]));
        work.spawn(pipeline_test::query(executor, "SELECT v FROM s", outcomes[0]));
        // All in one turn: the stop, the release and a later transaction.
        stop.request_stop();
        held.reset();
        work.spawn(pipeline_test::begin_and_commit(executor, outcomes[1]));
        co_await work.join();
    });
    EXPECT_TRUE(outcomes[0].value_ == "s");
    EXPECT_TRUE(outcomes[1].value_ == "committed");
    EXPECT_TRUE(outcomes[2].error_ == backend_error_code::cancelled);
    EXPECT_TRUE((pipeline_test::parsed_sql(peer) == std::vector<std::string>({std::string("SELECT v FROM held"), std::string("SELECT v FROM s"), std::string("BEGIN"), std::string("COMMIT")})));
    EXPECT_EQ(peer.startups(), std::size_t{2});
}
