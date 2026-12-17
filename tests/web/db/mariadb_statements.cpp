#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "db_pipeline_harness.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_query.h"
#include "ruvia/db_schema.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_group.h"
#include "web/db/mariadb_statements_support.h"
#include "worker_task_fixture.h"

namespace mariadb_statement_test {
namespace {
using pipeline_test::peer_type;
using reply = peer_type::maria_reply;
using column = peer_type::maria_column;
using binary_row = std::vector<std::optional<std::string>>;

// MariaDB type codes and column flags of the binary protocol.
constexpr std::uint8_t type_long = 3;
constexpr std::uint8_t type_float = 4;
constexpr std::uint8_t type_double = 5;
constexpr std::uint8_t type_longlong = 8;
constexpr std::uint8_t type_date = 10;
constexpr std::uint8_t type_time = 11;
constexpr std::uint8_t type_datetime = 12;
constexpr std::uint8_t type_year = 13;
constexpr std::uint8_t type_bit = 16;
constexpr std::uint8_t type_newdecimal = 0xf6;
constexpr std::uint8_t type_blob = 0xfc;
constexpr std::uint16_t unsigned_flag = 32;
constexpr std::uint16_t zerofill_flag = 64;
constexpr std::uint8_t not_fixed = 31;

// @@session_track_system_variables as MariaDB 11.8 reads it back after the
// client's setup: the same names, sorted.
constexpr std::string_view server_tracked_list =
    "character_set_client,character_set_connection,character_set_results,default_week_format,"
    "div_precision_increment,group_concat_max_len,lc_time_names,max_sort_length,old_mode,session_track_schema,"
    "session_track_system_variables,sql_mode,time_zone";

template <typename run_type>
void with_scripted_mariadb(peer_type& peer, run_type&& run, std::size_t pool_size = 1) {
    auto settings = peer.config(ruvia::db_driver::mariadb);
    settings.pool_size_per_worker_ = pool_size;
    ruvia::test::run_db_client(settings, {.queue_capacity_ = 8}, [&run](ruvia::db_client& connected) {
        return run(connected.executor().with_options({.timeout_ = std::chrono::seconds(5)}));
    });
}

template <std::size_t count>
[[nodiscard]] std::array<pipeline_test::outcome, count> repeat_query(peer_type& peer, std::string_view sql) {
    std::array<pipeline_test::outcome, count> outcomes;
    with_scripted_mariadb(peer, [&](ruvia::db_executor executor) -> ruvia::task<void> {
        for (auto& result : outcomes) {
            co_await pipeline_test::query(executor, sql, result);
        }
    });
    return outcomes;
}

inline void expect_commands(peer_type& peer, std::initializer_list<std::string_view> expected) {
    const auto commands = peer.maria_commands();
    ASSERT_EQ(commands.size(), expected.size());
    std::size_t index = 0;
    for (const auto command : expected) {
        EXPECT_EQ(commands[index], command) << "command " << index;
        ++index;
    }
}

[[nodiscard]] inline std::string little(std::uint64_t value, int width) {
    std::string bytes{};
    for (int index = 0; index < width; ++index) {
        bytes.push_back(static_cast<char>((value >> (8 * index)) & 255));
    }
    return bytes;
}

[[nodiscard]] inline std::string real(double value) {
    return little(std::bit_cast<std::uint64_t>(value), 8);
}

[[nodiscard]] inline std::string single(float value) {
    return little(std::bit_cast<std::uint32_t>(value), 4);
}

[[nodiscard]] inline std::string text(std::string_view value) {
    std::string bytes(1, static_cast<char>(value.size()));
    bytes.append(value);
    return bytes;
}

// DATE, DATETIME and TIMESTAMP: a length, then year, month, day, hour,
// minute, second and microseconds as far as they are not zero.
[[nodiscard]] inline std::string datetime(unsigned year, unsigned month, unsigned day, unsigned hour = 0, unsigned minute = 0, unsigned second = 0, unsigned microsecond = 0) {
    if (year == 0 && month == 0 && day == 0 && hour == 0 && minute == 0 && second == 0 && microsecond == 0) {
        return std::string(1, '\0');
    }
    std::string bytes(little(year, 2) + static_cast<char>(month) + static_cast<char>(day));
    if (hour != 0 || minute != 0 || second != 0 || microsecond != 0) {
        bytes += std::string({static_cast<char>(hour), static_cast<char>(minute), static_cast<char>(second)});
        if (microsecond != 0) {
            bytes += little(microsecond, 4);
        }
    }
    return static_cast<char>(bytes.size()) + bytes;
}

// TIME: a length, then the sign, days, hours, minutes, seconds and
// microseconds.
[[nodiscard]] inline std::string time(bool negative, unsigned days, unsigned hour, unsigned minute, unsigned second, unsigned microsecond = 0) {
    std::string bytes(1, negative ? '\1' : '\0');
    bytes += little(days, 4);
    bytes += std::string({static_cast<char>(hour), static_cast<char>(minute), static_cast<char>(second)});
    if (microsecond != 0) {
        bytes += little(microsecond, 4);
    }
    return static_cast<char>(bytes.size()) + bytes;
}

// Runs `sql` twice alone: the first use as text, the second prepared.
inline ruvia::task<void> twice(ruvia::db_executor executor, std::string_view sql, std::optional<ruvia::db_rows>& prepared) {
    (void)co_await executor.query(sql);
    prepared.emplace(co_await executor.query(sql));
}

[[nodiscard]] inline std::optional<ruvia::db_rows> prepared_result(std::string_view sql, reply binary) {
    std::vector<reply> replies(2);
    replies.front().rows_ = {"x"};
    replies.back() = std::move(binary);
    peer_type peer(std::move(replies), peer_type::after_startup::idle);
    std::optional<ruvia::db_rows> prepared;
    with_scripted_mariadb(peer, [&](ruvia::db_executor executor) {
        return twice(executor, sql, prepared);
    });
    return prepared;
}

// The first row's fields, joined by '|'.
[[nodiscard]] inline std::string first_row(const ruvia::db_rows& rows) {
    if (rows.empty()) {
        return std::string("<no rows>");
    }
    std::string joined{};
    for (std::size_t field = 0; field < rows.front().size(); ++field) {
        joined += field == 0 ? "" : "|";
        joined += rows.front()[field].as<std::string>().value_or("");
    }
    return joined;
}

template <typename... param_types>
inline ruvia::task<void> query_with(ruvia::db_executor executor, std::string_view sql, pipeline_test::outcome& result, param_types... params) {
    try {
        result.value_ = first_row(co_await executor.query(sql, params...));
    } catch (const ruvia::db_error& error) {
        pipeline_test::record_failure(error, result);
    }
}

template <typename... param_types>
inline ruvia::task<void> execute_with(ruvia::db_executor executor, std::string_view sql, pipeline_test::outcome& result, param_types... params) {
    try {
        const auto executed = co_await executor.execute(sql, params...);
        result.affected_rows_ = executed.affected_rows();
    } catch (const ruvia::db_error& error) {
        pipeline_test::record_failure(error, result);
    }
}

}  // namespace
}  // namespace mariadb_statement_test

// Parameterized statements prepare and execute in the binary protocol from
// their first use and reuse the cached handle afterwards; parameterless
// statements prepare on their second hit.
TEST(Ruvia, db_mariadb_repeated_statement_runs_prepared_and_reuses_cached_handle) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    peer_type peer(
        {
            {.rows_ = {"a"}},
            {.rows_ = {"b"}},
            {.rows_ = {"c"}},
            {.rows_ = {"d"}},
            {.rows_ = {"e"}},
        },
        peer_type::after_startup::idle);
    std::array<pipeline_test::outcome, 5> outcomes;
    with_scripted_mariadb(peer, [&](const db_executor executor) -> task<void> {
        for (std::size_t i = 0; i < 3; ++i) {
            co_await pipeline_test::query_id(executor, "SELECT v FROM t WHERE id = ?", 7, outcomes[i]);
        }
        co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[3]);
        co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[4]);
    });
    EXPECT_TRUE(outcomes[0].value_ == "a");
    EXPECT_TRUE(outcomes[1].value_ == "b");
    EXPECT_TRUE(outcomes[2].value_ == "c");
    EXPECT_TRUE(outcomes[3].value_ == "d");
    EXPECT_TRUE(outcomes[4].value_ == "e");
    expect_commands(peer,
        {"prepare:SELECT v FROM t WHERE id = ?", "execute:1:i:7", "execute:1:i:7", "execute:1:i:7",
            "query:SELECT v FROM t",
            "prepare:SELECT v FROM t", "execute:2:"});
}

// Parameters travel in the binary protocol with their exact native C++ types,
// including unsigned BIGINT.
TEST(Ruvia, db_mariadb_prepared_parameters_keep_their_types) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    peer_type peer({{.rows_ = {"a"}}, {.rows_ = {"b"}}}, peer_type::after_startup::idle);
    std::array<std::string, 2> results;
    with_scripted_mariadb(peer, [&](const db_executor executor) -> task<void> {
        for (auto& result : results) {
            const auto rows = co_await executor.query(
                "SELECT v FROM t WHERE a = ? AND b = ? AND c = ? AND d <=> ? "
                "AND e = ? AND f = ?",
                std::int64_t{42}, std::string_view("it's"), 1.5, nullptr, true, std::uint64_t{7});
            result = std::string(rows.front().at("v").raw_text().value_or(""));
        }
    });
    EXPECT_TRUE(results[0] == "a");
    EXPECT_TRUE(results[1] == "b");
    expect_commands(peer,
        {"prepare:SELECT v FROM t WHERE a = ? AND b = ? AND c = ? AND d <=> ? AND e = ? AND f = ?",
            "execute:1:i:42,s:it's,d:1.5,null,t:1,u:7",
            "execute:1:i:42,s:it's,d:1.5,null,t:1,u:7"});
}

// Binary DOUBLE and FLOAT columns decode into typed scalar db_fields with
// exact IEEE-754 values, shortest round-trip std::to_chars text, and strict
// non-finite rejection in as<T>().
TEST(Ruvia, db_mariadb_prepared_reals_decode_as_typed_scalars) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    const std::vector<double> doubles{0.1, 1e20, -0.000123, 2.5e300, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()};
    const std::vector<float> floats{0.1F, 3.1415927F, -1.17549435e-38F, 2.5F, std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN()};
    constexpr double limit = std::numeric_limits<float>::max();
    constexpr double tiny = std::numeric_limits<float>::denorm_min();
    const double above = std::nextafter(limit, std::numeric_limits<double>::infinity());
    const std::array<double, 6> boundaries{limit, -limit, tiny, above, -above, tiny / 4};
    std::vector<binary_row> rows{};
    for (std::size_t index = 0; index < doubles.size(); ++index) {
        rows.push_back(binary_row({real(doubles[index]), single(floats[index]), real(boundaries[index])}));
    }
    const auto prepared_rows = prepared_result("SELECT d, f, edge FROM reals",
        {
            .columns_ = {
                {.name_ = "d", .type_ = type_double, .decimals_ = not_fixed, .length_ = 22},
                {.name_ = "f", .type_ = type_float, .decimals_ = not_fixed, .length_ = 12},
                {.name_ = "edge", .type_ = type_double, .decimals_ = not_fixed, .length_ = 22},
            },
            .binary_rows_ = std::move(rows),
        });
    ASSERT_TRUE(prepared_rows.has_value());
    ASSERT_EQ(prepared_rows->size(), doubles.size());
    for (std::size_t index = 0; index < 4; ++index) {
        const auto row = (*prepared_rows)[index];
        EXPECT_EQ(row.at("d").type(), db_value_type::double_);
        EXPECT_EQ(row.at("f").type(), db_value_type::double_);
        EXPECT_DOUBLE_EQ(row.at("d").as<double>().value(), doubles[index]);
        EXPECT_FLOAT_EQ(row.at("f").as<float>().value(), floats[index]);
    }
    EXPECT_EQ((*prepared_rows)[0].at("d").as<std::string>(), std::optional<std::string>("0.1"));
    EXPECT_EQ((*prepared_rows)[0].at("f").as<std::string>(), std::optional<std::string>("0.1"));
    for (std::size_t index = 4; index < doubles.size(); ++index) {
        EXPECT_THROW((void)(*prepared_rows)[index].at("d").as<double>(), conversion_error);
        EXPECT_THROW((void)(*prepared_rows)[index].at("f").as<float>(), conversion_error);
    }
    for (std::size_t index = 0; index < boundaries.size(); ++index) {
        const auto field = (*prepared_rows)[index].at("edge");
        if (index < 3) {
            EXPECT_EQ(field.as<float>(), static_cast<float>(boundaries[index]));
        } else {
            try {
                (void)field.as<float>();
                ADD_FAILURE() << "Accepted out-of-range double " << boundaries[index];
            } catch (const conversion_error& error) {
                EXPECT_EQ(error.code(), conversion_error::code_type::out_of_range);
            }
        }
    }
}

TEST(Ruvia, db_mariadb_prepared_values_decode_typed_scalars_and_temporals) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    std::vector<column> columns{
        {.name_ = "dd", .type_ = type_double, .decimals_ = 6, .length_ = 20},
        {.name_ = "fd", .type_ = type_float, .decimals_ = 3, .length_ = 9},
        {.name_ = "z", .type_ = type_long, .flags_ = unsigned_flag | zerofill_flag, .length_ = 8},
        {.name_ = "dt3", .type_ = type_datetime, .decimals_ = 3, .length_ = 23},
        {.name_ = "t3", .type_ = type_time, .decimals_ = 3, .length_ = 14},
        {.name_ = "t", .type_ = type_time, .length_ = 10},
        {.name_ = "da", .type_ = type_date, .length_ = 10},
        {.name_ = "de", .type_ = type_newdecimal, .decimals_ = 10, .length_ = 32},
        {.name_ = "bu", .type_ = type_longlong, .flags_ = unsigned_flag, .length_ = 20},
        {.name_ = "b", .type_ = type_longlong, .length_ = 20},
        {.name_ = "bl", .type_ = type_blob, .flags_ = 128, .length_ = 65535},
        {.name_ = "n", .type_ = type_double, .decimals_ = not_fixed, .length_ = 22},
    };
    std::vector<binary_row> rows{
        {real(1.5), single(1.5F), little(42, 4), datetime(2001, 2, 3, 4, 5, 6, 789000), time(true, 34, 22, 59, 59, 500000), time(false, 1, 1, 0, 0), datetime(0, 0, 0), text("-1.5000000000"), little(18446744073709551615ULL, 8), little(static_cast<std::uint64_t>(INT64_MIN), 8), text(std::string("\0\xff\x10", 3)), std::nullopt},
        {real(123456789.125), single(0.1F), little(0, 4), datetime(0, 0, 0), time(true, 0, 0, 0, 0, 500000), time(false, 34, 22, 59, 59), datetime(2024, 2, 29), text("0.0000000001"), little(0, 8), little(7, 8), text(""), real(0.1)},
    };
    const auto prepared_rows = prepared_result("SELECT * FROM typed", {.columns_ = std::move(columns), .binary_rows_ = std::move(rows)});
    ASSERT_TRUE(prepared_rows.has_value());
    ASSERT_EQ(prepared_rows->size(), std::size_t{2});
    const auto r0 = (*prepared_rows)[0];
    EXPECT_DOUBLE_EQ(r0.at("dd").as<double>().value(), 1.5);
    EXPECT_FLOAT_EQ(r0.at("fd").as<float>().value(), 1.5F);
    EXPECT_EQ(r0.at("z").raw_text(), std::optional<std::string_view>("00000042"));
    EXPECT_EQ(r0.at("z").as<std::uint32_t>(), std::optional<std::uint32_t>(42));
    EXPECT_EQ(r0.at("dt3").type(), db_value_type::utc_microseconds);
    EXPECT_FALSE(r0.at("dt3").raw_text().has_value());
    EXPECT_EQ(r0.at("dt3").as<std::string>(), std::optional<std::string>("2001-02-03T04:05:06.789000Z"));
    EXPECT_EQ(r0.at("dt3").as<utc_microseconds>(), std::chrono::sys_days{std::chrono::year{2001} / 2 / 3} + std::chrono::hours{4} + std::chrono::minutes{5} + std::chrono::seconds{6} + std::chrono::milliseconds{789});
    EXPECT_EQ(r0.at("t3").raw_text(), std::optional<std::string_view>("-838:59:59.500"));
    EXPECT_EQ(r0.at("t").raw_text(), std::optional<std::string_view>("25:00:00"));
    EXPECT_EQ(r0.at("da").raw_text(), std::optional<std::string_view>("0000-00-00"));
    EXPECT_EQ(r0.at("de").type(), db_value_type::decimal);
    EXPECT_FALSE(r0.at("de").raw_text().has_value());
    EXPECT_EQ(r0.at("de").as<std::string>(), std::optional<std::string>("-1.5000000000"));
    EXPECT_EQ(r0.at("bu").type(), db_value_type::unsigned_value);
    EXPECT_EQ(r0.at("bu").as<std::uint64_t>(), std::optional<std::uint64_t>(18446744073709551615ULL));
    EXPECT_EQ(r0.at("b").type(), db_value_type::signed_value);
    EXPECT_EQ(r0.at("b").as<std::int64_t>(), std::optional<std::int64_t>(INT64_MIN));
    EXPECT_EQ(r0.at("bl").type(), db_value_type::bytes);
    EXPECT_FALSE(r0.at("bl").raw_text().has_value());
    EXPECT_TRUE(r0.at("bl").raw_bytes() && std::ranges::equal(*r0.at("bl").raw_bytes(), as_bytes(std::string_view("\0\xff\x10", 3))));
    EXPECT_TRUE(r0.at("n").is_null());

    const auto r1 = (*prepared_rows)[1];
    EXPECT_DOUBLE_EQ(r1.at("dd").as<double>().value(), 123456789.125);
    EXPECT_FLOAT_EQ(r1.at("fd").as<float>().value(), 0.1F);
    EXPECT_EQ(r1.at("z").raw_text(), std::optional<std::string_view>("00000000"));
    EXPECT_EQ(r1.at("dt3").raw_text(), std::optional<std::string_view>("0000-00-00 00:00:00.000"));
    EXPECT_EQ(r1.at("t3").raw_text(), std::optional<std::string_view>("-00:00:00.500"));
    EXPECT_EQ(r1.at("t").raw_text(), std::optional<std::string_view>("838:59:59"));
    EXPECT_EQ(r1.at("da").type(), db_value_type::civil_date);
    EXPECT_FALSE(r1.at("da").raw_text().has_value());
    EXPECT_EQ(r1.at("da").as<std::string>(), std::optional<std::string>("2024-02-29"));
    EXPECT_EQ(r1.at("da").as<civil_date>(), std::optional<civil_date>(std::chrono::year{2024} / 2 / 29));
    EXPECT_EQ(r1.at("bu").as<std::uint64_t>(), std::optional<std::uint64_t>(0));
    EXPECT_EQ(r1.at("b").as<std::int64_t>(), std::optional<std::int64_t>(7));
    EXPECT_EQ(r1.at("de").type(), db_value_type::decimal);
    EXPECT_EQ(r1.at("de").as<std::string>(), std::optional<std::string>("0.0000000001"));
    EXPECT_EQ(r1.at("n").type(), db_value_type::double_);
    EXPECT_EQ(r1.at("n").as<double>(), std::optional<double>(0.1));
}

TEST(Ruvia, db_mariadb_prepared_bit_columns_return_bytes) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    std::vector<reply> replies{
        {
            .columns_ = {{.name_ = "bits", .type_ = type_bit, .flags_ = unsigned_flag, .length_ = 12}},
            .binary_rows_ = {{text(std::string_view("\0\xbc", 2))}, {std::nullopt}},
        },
    };
    peer_type peer(std::move(replies), peer_type::after_startup::idle);
    std::optional<db_rows> rows;
    test::run_db_client(peer.config(db_driver::mariadb), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
        rows.emplace(co_await connected.executor().query("SELECT bits FROM values_table WHERE id >= ?", 1));
    });
    ASSERT_TRUE(rows.has_value());
    ASSERT_EQ(rows->size(), std::size_t{2});
    const auto field = rows->front().at("bits");
    EXPECT_EQ(field.type(), db_value_type::bytes);
    constexpr std::array expected{std::byte{0}, std::byte{0xbc}};
    const auto raw = field.raw_bytes();
    EXPECT_TRUE(raw && std::ranges::equal(*raw, expected));
    EXPECT_TRUE((*rows)[1].at("bits").is_null());
}

TEST(Ruvia, db_mariadb_prepared_zerofill_reals_match_text_results) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    const reply text_reply{.rows_ = {"001.250"}};
    const reply binary_reply{
        .columns_ = {{.name_ = "f", .type_ = type_float, .flags_ = unsigned_flag | zerofill_flag, .decimals_ = 3, .length_ = 7}, {.name_ = "d", .type_ = type_double, .flags_ = unsigned_flag | zerofill_flag, .decimals_ = 3, .length_ = 7}, {.name_ = "n", .type_ = type_newdecimal, .flags_ = unsigned_flag | zerofill_flag, .decimals_ = 3, .length_ = 8}},
        .binary_rows_ = {{single(1.25F), real(1.25), text("0001.250")}, {std::nullopt, real(0.0), text("0000.000")}},
    };
    peer_type peer({text_reply, binary_reply, binary_reply, binary_reply}, peer_type::after_startup::idle);
    with_scripted_mariadb(peer, [&](const db_executor executor) -> task<void> {
        constexpr std::string_view sql = "SELECT f, d, n FROM fixed_values";
        const auto text_rows = co_await executor.query(sql);
        const auto expected = text_rows[0][0].raw_text();
        EXPECT_EQ(expected, "001.250");
        const auto check_first = [&](const db_row& row) {
            EXPECT_EQ(row.at("f").raw_text(), expected);
            EXPECT_EQ(row.at("d").raw_text(), expected);
            EXPECT_EQ(row.at("f").as<float>(), 1.25F);
            EXPECT_EQ(row.at("d").as<double>(), 1.25);
            EXPECT_EQ(row.at("n").raw_text(), "0001.250");
        };
        for (int i = 0; i < 2; ++i) {
            const auto rows = co_await executor.query(sql);
            EXPECT_EQ(rows.size(), std::size_t{2});
            if (rows.size() == 2) {
                check_first(rows[0]);
                EXPECT_TRUE(rows[1].at("f").is_null());
                EXPECT_EQ(rows[1].at("d").raw_text(), "000.000");
            }
        }
        auto stream = co_await executor.query_stream("SELECT f, d, n FROM fixed_values WHERE ?", true);
        const auto first = co_await stream.read();
        EXPECT_TRUE(first.has_value());
        if (first) {
            check_first(*first);
        }
        const auto second = co_await stream.read();
        EXPECT_TRUE(second.has_value());
        if (second) {
            EXPECT_TRUE(second->at("f").is_null());
            EXPECT_EQ(second->at("d").raw_text(), "000.000");
        }
        EXPECT_FALSE(co_await stream.read());
    });
}

// A statement the server will not prepare runs as text from then on.
TEST(Ruvia, db_mariadb_statement_the_server_will_not_prepare_runs_as_text) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    peer_type peer(
        {
            {.rows_ = {"a"}},
            {.error_ = "This command is not supported in the prepared statement protocol yet", .code_ = 1295, .sql_state_ = "HY000", .prepare_fails_ = true},
            {.rows_ = {"b"}},
            {.rows_ = {"c"}},
        },
        peer_type::after_startup::idle);
    const auto outcomes = repeat_query<3>(peer, "SHOW v");
    EXPECT_TRUE(outcomes[0].value_ == "a");
    EXPECT_TRUE(outcomes[1].value_ == "b");
    EXPECT_TRUE(outcomes[2].value_ == "c");
    expect_commands(peer, {"query:SHOW v", "prepare:SHOW v", "query:SHOW v", "query:SHOW v"});
}

// A statement the server no longer holds is prepared and run once more; the
// handle it dropped is closed on the server.
TEST(Ruvia, db_mariadb_stale_prepared_statement_is_prepared_again_once) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    const reply unknown{.error_ = "Unknown prepared statement handler", .code_ = 1243, .sql_state_ = "HY000"};
    peer_type peer(
        {
            {.rows_ = {"a"}},
            {.rows_ = {"b"}},
            unknown,
            {.rows_ = {"c"}},
            unknown,
            unknown,
        },
        peer_type::after_startup::idle);
    const auto outcomes = repeat_query<4>(peer, "SELECT v FROM t");
    EXPECT_TRUE(outcomes[0].value_ == "a");
    EXPECT_TRUE(outcomes[1].value_ == "b");
    EXPECT_TRUE(outcomes[2].value_ == "c");
    // Stale again on its retry: the error reaches the caller.
    EXPECT_TRUE(outcomes[3].error_ == backend_error_code::command_failed);
    expect_commands(peer,
        {"query:SELECT v FROM t",
            "prepare:SELECT v FROM t", "execute:1:", "execute:1:", "close:1",
            "prepare:SELECT v FROM t", "execute:2:", "execute:2:", "close:2",
            "prepare:SELECT v FROM t", "execute:3:"});
}

// A cached statement alone on its connection runs prepared; the statements
// arriving while it runs wait for its response, then go out together as
// pipelined text, since the binary protocol cannot share the connection. The
// peer holds the prepared execution's response until the others have
// arrived, so the first is still running when they do.
TEST(Ruvia, db_mariadb_cached_statements_arriving_together_run_as_pipelined_text) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    peer_type peer(
        {
            {.rows_ = {"a"}},
            {.rows_ = {"b"}},
            {.rows_ = {"c"}, .hold_ = 1},
            {.rows_ = {"d"}, .batch_ = 2},
            {.rows_ = {"e"}},
        },
        peer_type::after_startup::idle);
    std::array<pipeline_test::outcome, 5> outcomes;
    with_scripted_mariadb(peer, [&](const db_executor executor) -> task<void> {
        co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[0]);
        co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[1]);
        task_group together(executor.worker());
        for (std::size_t index = 2; index < outcomes.size(); ++index) {
            together.spawn(pipeline_test::query(executor, "SELECT v FROM t", outcomes[index]));
        }
        peer.release_hold(1);
        co_await together.join();
    });
    for (std::size_t index = 0; index < outcomes.size(); ++index) {
        EXPECT_TRUE(outcomes[index].value_ == std::string(1, static_cast<char>('a' + index)));
    }
    expect_commands(peer, {"query:SELECT v FROM t", "prepare:SELECT v FROM t", "execute:1:", "execute:1:", "query:SELECT v FROM t", "query:SELECT v FROM t"});
}

// Inside a transaction a parameterized statement prepares on its first use and
// reuses the cached handle on subsequent executions.
TEST(Ruvia, db_mariadb_transaction_statement_runs_prepared_and_reuses_handle) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    peer_type peer(
        {
            {.column_ = "", .status_ = 3},
            {.rows_ = {"a"}, .status_ = 3},
            {.rows_ = {"b"}, .status_ = 3},
            {.column_ = ""},
        },
        peer_type::after_startup::idle);
    std::array<std::string, 2> results;
    with_scripted_mariadb(peer, [&](const db_executor executor) -> task<void> {
        co_await executor.in_transaction([&](db_transaction& transaction) -> task<void> {
            for (auto& result : results) {
                const auto rows = co_await transaction.query("SELECT v FROM t WHERE id = ?", std::int64_t{3});
                result = std::string(rows.front().at("v").raw_text().value_or(""));
            }
            co_await transaction.commit();
        });
    });
    EXPECT_TRUE(results[0] == "a");
    EXPECT_TRUE(results[1] == "b");
    expect_commands(peer, {"query:START TRANSACTION", "prepare:SELECT v FROM t WHERE id = ?", "execute:1:i:3", "execute:1:i:3", "query:COMMIT"});
}

// The least recently used statement is closed on the server when a new one
// needs its room.
TEST(Ruvia, db_mariadb_least_recently_used_prepared_statement_is_closed_for_a_new_one) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    constexpr std::size_t statements = 129;
    std::vector<reply> replies(statements * 2, reply{.rows_ = {"v"}});
    peer_type peer(std::move(replies), peer_type::after_startup::idle);
    std::size_t failures = 0;
    with_scripted_mariadb(peer, [&](const db_executor executor) -> task<void> {
        for (std::size_t index = 0; index < statements; ++index) {
            const auto sql = "SELECT v FROM t" + std::to_string(index);
            for (int use = 0; use < 2; ++use) {
                pipeline_test::outcome result;
                co_await pipeline_test::query(executor, sql, result);
                failures += result.value_ == "v" ? 0 : 1;
            }
        }
    });
    EXPECT_EQ(failures, std::size_t{0});
    const auto commands = peer.maria_commands();
    EXPECT_EQ(commands.size(), statements * 3 + 1);
    // The first statement's handle goes before the last one is prepared.
    EXPECT_TRUE(commands[commands.size() - 3] == "close:1");
    EXPECT_TRUE(commands[commands.size() - 2] == "prepare:SELECT v FROM t128");
}

// A server error numbered above the client library's range (4025, a violated
// CHECK constraint) is the prepared statement's own failure, as it is for the
// statement run as text; the connection is kept.
TEST(Ruvia, db_mariadb_prepared_server_error_above_the_client_range_is_the_statements_own) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    peer_type peer(
        {
            {.column_ = "", .affected_rows_ = 1},
            {.column_ = "", .error_ = "CONSTRAINT `t.v` failed for `db`.`t`", .code_ = 4025, .sql_state_ = "23000"},
            {.column_ = "", .affected_rows_ = 1},
        },
        peer_type::after_startup::reaccept);
    std::array<pipeline_test::outcome, 3> outcomes;
    with_scripted_mariadb(peer, [&](const db_executor executor) -> task<void> {
        for (auto& result : outcomes) {
            co_await pipeline_test::execute(executor, "INSERT INTO t (v) VALUES (1)", result);
        }
    });
    EXPECT_EQ(outcomes[0].affected_rows_, std::uint64_t{1});
    EXPECT_TRUE(outcomes[1].error_ == backend_error_code::command_failed);
    EXPECT_TRUE(outcomes[1].sql_state_ == "23000");
    EXPECT_EQ(outcomes[2].affected_rows_, std::uint64_t{1});
    expect_commands(peer, {"query:INSERT INTO t (v) VALUES (1)", "prepare:INSERT INTO t (v) VALUES (1)", "execute:1:", "execute:1:"});
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

// Negative signed integers, INT64_MIN, unsigned BIGINT up to UINT64_MAX,
// negative and signed-zero doubles, and strings with embedded NUL bytes all
// execute natively in the binary protocol keyed by parameter type.
TEST(Ruvia, db_mariadb_all_parameter_types_and_edge_values_execute_in_binary_protocol) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    constexpr std::string_view sql = "SELECT v FROM t WHERE a = ?";
    peer_type peer(std::vector<reply>(9, reply{.rows_ = {"v"}}), peer_type::after_startup::idle);
    std::array<pipeline_test::outcome, 9> outcomes;
    const std::string with_nul("a\0b", 3);
    with_scripted_mariadb(peer, [&](const db_executor executor) -> task<void> {
        co_await query_with(executor, sql, outcomes[0], std::int64_t{5});
        co_await query_with(executor, sql, outcomes[1], std::int64_t{-1});
        co_await query_with(executor, sql, outcomes[2], (std::numeric_limits<std::int64_t>::min)());
        co_await query_with(executor, sql, outcomes[3], (std::numeric_limits<std::uint64_t>::max)());
        co_await query_with(executor, sql, outcomes[4], std::uint64_t{7});
        co_await query_with(executor, sql, outcomes[5], 1.5);
        co_await query_with(executor, sql, outcomes[6], -2.5);
        co_await query_with(executor, sql, outcomes[7], -0.0);
        co_await query_with(executor, sql, outcomes[8], std::string_view(with_nul));
    });
    for (const auto& result : outcomes) {
        EXPECT_TRUE(result.value_ == "v");
    }
    expect_commands(peer,
        {"prepare:SELECT v FROM t WHERE a = ?", "execute:1:i:5", "execute:1:i:-1", "execute:1:i:-9223372036854775808",
            "prepare:SELECT v FROM t WHERE a = ?", "execute:2:u:18446744073709551615", "execute:2:u:7",
            "prepare:SELECT v FROM t WHERE a = ?", "execute:3:d:1.5", "execute:3:d:-2.5", "execute:3:d:-0",
            "prepare:SELECT v FROM t WHERE a = ?",
            std::string("execute:4:s:") + with_nul});
}

TEST(Ruvia, db_mariadb_utc_parameters_preserve_precision_without_rewriting_strings) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    const utc_seconds seconds = std::chrono::sys_days(std::chrono::year{2024} / 2 / 29);
    const auto millis = seconds + std::chrono::milliseconds(123);
    const auto micros = seconds + std::chrono::microseconds(123456);
    constexpr std::string_view plain = "2024-02-29T00:00:00.123456Z";
    const db_value timestamp(micros);
    const std::array parameters{db_value(seconds), db_value(millis), timestamp, db_value(plain)};
    EXPECT_EQ(timestamp.type(), db_value_type::utc_microseconds);
    EXPECT_EQ(timestamp.utc_microseconds_value(), micros);
    constexpr std::string_view sql = "SELECT CAST(? AS DATETIME(6)), CAST(? AS DATETIME(6)), CAST(? AS DATETIME(6)), ?";
    peer_type peer(std::vector<reply>(4, reply{.rows_ = {"v"}}), peer_type::after_startup::idle);
    with_scripted_mariadb(peer, [&](const db_executor executor) -> task<void> {
        (void)co_await executor.query(sql, parameters);
        (void)co_await executor.query(sql, seconds, millis, timestamp, plain);
        auto stream = co_await executor.query_stream(sql, std::span<const db_value>(parameters));
        EXPECT_TRUE(co_await stream.read());
        EXPECT_FALSE(co_await stream.read());
        db_query query;
        query.select(db_expr::value(timestamp).cast(db_type_definition{.data_type_ = db_data_type::timestamp}));
        (void)co_await executor.query(query);
    });
    std::vector<std::string> bound_values;
    for (const auto& command : peer.maria_commands()) {
        if (command.starts_with("execute:")) {
            bound_values.push_back(command.substr(command.find(':', std::string_view("execute:").size()) + 1));
        }
    }
    const std::string expected = "dt:2024-02-29,dt:2024-02-29T00:00:00.123000,dt:2024-02-29T00:00:00.123456,s:2024-02-29T00:00:00.123456Z";
    EXPECT_EQ(bound_values, (std::vector<std::string>{expected, expected, expected, "dt:2024-02-29T00:00:00.123456"}));
}

// Multiple pooled connections on the same worker execute cached prepared
// statements concurrently in the binary protocol without disabling MYSQL_STMT,
// and parameterized query_stream() streams binary rows (including columns
// exceeding the initial unbuffered scratch buffer).
TEST(Ruvia, db_mariadb_concurrent_connections_run_prepared_and_parameterized_stream_fetches_binary_rows) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    {
        peer_type peer(
            {
                {.rows_ = {"warm0"}},
                {.rows_ = {"p0"}, .hold_ = 1},
                {.rows_ = {"p1"}, .hold_ = 1},
                {.rows_ = {"after"}},
            },
            peer_type::after_startup::reaccept, 2);
        std::array<pipeline_test::outcome, 2> warm;
        std::array<pipeline_test::outcome, 2> concurrent;
        with_scripted_mariadb(peer, [&](const db_executor executor) -> task<void> {
            co_await query_with(executor, "SELECT v FROM t WHERE id = ?", warm[0], std::int64_t{10});
            task_group parallel(executor.worker());
            parallel.spawn(query_with(executor, "SELECT v FROM t WHERE id = ?", concurrent[0], std::int64_t{11}));
            parallel.spawn(query_with(executor, "SELECT v FROM t WHERE id = ?", concurrent[1], std::int64_t{12}));
            (void)co_await sleep_for(executor.worker(), std::chrono::milliseconds(30));
            peer.release_hold(1);
            co_await parallel.join();
            co_await query_with(executor, "SELECT v FROM t WHERE id = ?", warm[1], std::int64_t{13});
        }, 2);
        EXPECT_EQ(warm[0].value_, "warm0");
        EXPECT_EQ(warm[1].value_, "after");
        EXPECT_TRUE((concurrent[0].value_ == "p0" && concurrent[1].value_ == "p1") || (concurrent[0].value_ == "p1" && concurrent[1].value_ == "p0"));
        EXPECT_EQ(peer.maria_queries().size(), std::size_t{0});
    }
    {
        const std::string wide_payload(600, 'w');
        std::string binary_wide;
        binary_wide.push_back('\xfc');
        binary_wide.append(little(wide_payload.size(), 2));
        binary_wide.append(wide_payload);
        peer_type peer(
            {
                {
                    .columns_ = {
                        {.name_ = "id", .type_ = type_longlong, .length_ = 20},
                        {.name_ = "payload", .type_ = type_blob, .length_ = 65535},
                    },
                    .binary_rows_ = {
                        {little(static_cast<std::uint64_t>(-99), 8), binary_wide},
                        {little(42, 8), text("short")},
                    },
                },
                {.rows_ = {"reused"}},
            },
            peer_type::after_startup::idle);
        std::vector<std::pair<std::int64_t, std::string>> streamed;
        pipeline_test::outcome after;
        with_scripted_mariadb(peer, [&](const db_executor executor) -> task<void> {
            auto stream = co_await executor.query_stream("SELECT id, payload FROM items WHERE k = ?", std::string_view("alpha"));
            while (auto row = co_await stream.read()) {
                streamed.emplace_back(row->at("id").as<std::int64_t>().value(), std::string(row->at("payload").raw_text().value()));
            }
            co_await pipeline_test::query(executor, "SELECT v FROM after_stream", after);
        });
        ASSERT_EQ(streamed.size(), std::size_t{2});
        EXPECT_EQ(streamed[0].first, std::int64_t{-99});
        EXPECT_EQ(streamed[0].second, wide_payload);
        EXPECT_EQ(streamed[1].first, std::int64_t{42});
        EXPECT_EQ(streamed[1].second, "short");
        EXPECT_EQ(after.value_, "reused");
        EXPECT_EQ(peer.startups(), std::size_t{1});
        expect_commands(peer,
            {"prepare:SELECT id, payload FROM items WHERE k = ?", "execute:1:s:alpha", "close:1",
                "query:SELECT v FROM after_stream"});
    }
}

// CALL, leading executable comments, and LOAD are never cached as prepared,
// whereas RETURNING and parenthesized SELECT prepare and execute normally.
TEST(Ruvia, db_mariadb_statements_the_binary_protocol_runs_otherwise_are_never_prepared) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    constexpr std::array<std::string_view, 3> text_only{"/* note */ CALL p()", "/*!100000 SELECT v FROM t */", "LOAD XML INFILE 'x' INTO TABLE t"};
    std::vector<reply> replies(12, reply{.rows_ = {"v"}});
    replies[7] = {.rows_ = {"*"}};
    peer_type peer(std::move(replies), peer_type::after_startup::idle);
    std::array<pipeline_test::outcome, 11> outcomes;
    with_scripted_mariadb(peer, [&](const db_executor executor) -> task<void> {
        auto* result = outcomes.data();
        for (const auto sql : text_only) {
            for (int use = 0; use < 2; ++use) {
                co_await pipeline_test::query(executor, sql, *result++);
            }
        }
        for (int use = 0; use < 2; ++use) {
            co_await pipeline_test::query(executor, "INSERT INTO t (v) VALUES (1) RETURNING v", *result++);
        }
        for (int use = 0; use < 3; ++use) {
            co_await pipeline_test::query(executor, "(SELECT v FROM t)", *result++);
        }
    });
    for (const auto& result : outcomes) {
        EXPECT_TRUE(result.value_ == "v");
    }
    std::vector<std::string> expected{};
    for (const auto sql : text_only) {
        expected.insert(expected.end(), 2, "query:" + std::string(sql));
    }
    expected.insert(expected.end(), {
                                        "query:INSERT INTO t (v) VALUES (1) RETURNING v",
                                        "query:SELECT @@session_track_system_variables",
                                        "prepare:INSERT INTO t (v) VALUES (1) RETURNING v",
                                        "execute:1:",
                                        "query:(SELECT v FROM t)",
                                        "prepare:(SELECT v FROM t)",
                                        "execute:2:",
                                        "execute:2:",
                                    });
    EXPECT_EQ(peer.maria_commands(), expected);
}

// DATETIME and TIME of AUTO_SEC_PART_DIGITS show six fractional digits when
// the value has a fraction and none otherwise; non-finite binary DOUBLEs are
// rejected by as<double>().
TEST(Ruvia, db_mariadb_prepared_auto_fractional_temporals_format_cleanly) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    constexpr std::uint8_t auto_digits = 39;
    std::vector<column> columns{
        {.name_ = "dd", .type_ = type_double, .decimals_ = 6, .length_ = 20},
        {.name_ = "dt", .type_ = type_datetime, .decimals_ = auto_digits, .length_ = 26},
        {.name_ = "t", .type_ = type_time, .decimals_ = auto_digits, .length_ = 17},
    };
    std::vector<binary_row> rows{
        {real(std::numeric_limits<double>::infinity()), datetime(1970, 1, 1, 0, 0, 1, 500000), time(false, 0, 0, 0, 1, 500000)},
        {real(std::numeric_limits<double>::quiet_NaN()), datetime(1970, 1, 1, 0, 0, 1), time(false, 0, 1, 2, 3)},
        {real(-std::numeric_limits<double>::infinity()), datetime(2020, 1, 1, 10, 0, 0, 10), time(true, 1, 10, 0, 0, 250000)},
    };
    const auto prepared_rows = prepared_result("SELECT * FROM auto", {.columns_ = std::move(columns), .binary_rows_ = std::move(rows)});
    ASSERT_TRUE(prepared_rows.has_value());
    ASSERT_EQ(prepared_rows->size(), std::size_t{3});
    EXPECT_THROW((void)(*prepared_rows)[0].at("dd").as<double>(), conversion_error);
    EXPECT_EQ((*prepared_rows)[0].at("dt").type(), db_value_type::utc_microseconds);
    EXPECT_EQ((*prepared_rows)[0].at("dt").as<std::string>(), std::optional<std::string>("1970-01-01T00:00:01.500000Z"));
    EXPECT_EQ((*prepared_rows)[0].at("t").raw_text(), std::optional<std::string_view>("00:00:01.500000"));
    EXPECT_EQ((*prepared_rows)[1].at("dt").type(), db_value_type::utc_microseconds);
    EXPECT_EQ((*prepared_rows)[1].at("dt").as<std::string>(), std::optional<std::string>("1970-01-01T00:00:01.000000Z"));
    EXPECT_EQ((*prepared_rows)[1].at("t").raw_text(), std::optional<std::string_view>("01:02:03"));
    EXPECT_EQ((*prepared_rows)[2].at("dt").type(), db_value_type::utc_microseconds);
    EXPECT_EQ((*prepared_rows)[2].at("dt").as<std::string>(), std::optional<std::string>("2020-01-01T10:00:00.000010Z"));
    EXPECT_EQ((*prepared_rows)[2].at("t").raw_text(), std::optional<std::string_view>("-34:00:00.250000"));
}

// YEAR columns execute natively in MYSQL_STMT without falling back to text:
// ZEROFILL YEAR columns preserve 4-digit padding while plain YEAR columns
// decode directly as unsigned scalar integers.
TEST(Ruvia, db_mariadb_year_columns_execute_natively_in_prepared_protocol) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    const std::vector<column> padded{{.name_ = "y", .type_ = type_year, .flags_ = unsigned_flag | zerofill_flag, .length_ = 4}};
    const std::vector<column> plain{{.name_ = "y", .type_ = type_year, .flags_ = unsigned_flag, .length_ = 4}};
    peer_type peer(
        {
            {.rows_ = {"0000"}},
            {.columns_ = padded, .binary_rows_ = {{little(0, 2)}, {little(2155, 2)}}},
            {.rows_ = {"0"}},
            {.columns_ = plain, .binary_rows_ = {{little(0, 2)}, {little(2026, 2)}}},
        },
        peer_type::after_startup::idle);
    std::optional<db_rows> prep_padded;
    std::optional<db_rows> prep_plain;
    with_scripted_mariadb(peer, [&](const db_executor executor) -> task<void> {
        co_await twice(executor, "SELECT y FROM t", prep_padded);
        co_await twice(executor, "SELECT MIN(y) AS y FROM t", prep_plain);
    });
    ASSERT_TRUE(prep_padded.has_value());
    EXPECT_EQ(values(*prep_padded), (std::vector<std::optional<std::string>>{"0000", "2155"}));
    ASSERT_TRUE(prep_plain.has_value());
    ASSERT_EQ(prep_plain->size(), std::size_t{2});
    EXPECT_EQ((*prep_plain)[0].at("y").type(), db_value_type::unsigned_value);
    EXPECT_EQ((*prep_plain)[0].at("y").as<std::uint16_t>(), std::optional<std::uint16_t>(0));
    EXPECT_EQ((*prep_plain)[1].at("y").as<std::uint16_t>(), std::optional<std::uint16_t>(2026));
    expect_commands(peer,
        {"query:SELECT y FROM t",
            "prepare:SELECT y FROM t", "execute:1:",
            "query:SELECT MIN(y) AS y FROM t",
            "prepare:SELECT MIN(y) AS y FROM t", "execute:2:"});
}

// A table that gained a column since the statement was prepared: the server
// prepares it anew, runs it, and its result has a column the handle was not
// prepared for (CR_NEW_STMT_METADATA). The server has run it, and running it
// again would repeat what it did (NEXTVAL() in a SELECT): the statement fails
// once, as a statement, with its result read past, and is prepared anew on
// its next use.
TEST(Ruvia, db_mariadb_statement_whose_result_changed_shape_fails_once_and_is_prepared_anew) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    const std::vector<column> one{{.name_ = "v"}};
    const std::vector<column> two{{.name_ = "v"}, {.name_ = "w"}};
    peer_type peer(
        {
            {.rows_ = {"1"}},
            {.columns_ = one, .binary_rows_ = {{text("1")}}},
            {.columns_ = two, .binary_rows_ = {{text("2"), text("2")}, {text("3"), text("4")}}},
            {.columns_ = two, .binary_rows_ = {{text("3"), text("2")}}},
        },
        peer_type::after_startup::reaccept);
    std::array<pipeline_test::outcome, 4> outcomes;
    with_scripted_mariadb(peer, [&](const db_executor executor) -> task<void> {
        for (auto& result : outcomes) {
            co_await query_with(executor, "SELECT NEXTVAL(s), t.* FROM t", result);
        }
    });
    EXPECT_TRUE(outcomes[0].value_ == "1");
    EXPECT_TRUE(outcomes[1].value_ == "1");
    EXPECT_TRUE(outcomes[2].error_ == backend_error_code::command_failed);
    EXPECT_TRUE(outcomes[2].value_.empty());
    EXPECT_TRUE(outcomes[3].value_ == "3|2");
    expect_commands(peer,
        {"query:SELECT NEXTVAL(s), t.* FROM t",
            "prepare:SELECT NEXTVAL(s), t.* FROM t", "execute:1:", "execute:1:", "close:1",
            "prepare:SELECT NEXTVAL(s), t.* FROM t", "execute:2:"});
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

// Inside a transaction the statement whose result changed shape fails as a
// statement, not as a lost connection: the transaction rolls back on the
// same connection, and the statement is prepared anew on its next use.
TEST(Ruvia, db_mariadb_statement_whose_result_changed_shape_fails_inside_a_transaction) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    const std::vector<column> one{{.name_ = "v"}};
    const std::vector<column> two{{.name_ = "v"}, {.name_ = "w"}};
    peer_type peer(
        {
            {.column_ = "", .status_ = 3},
            {.rows_ = {"1"}, .status_ = 3},
            {.status_ = 3, .columns_ = one, .binary_rows_ = {{text("1")}}},
            {.status_ = 3, .columns_ = two, .binary_rows_ = {{text("1"), text("2")}}},
            {.column_ = ""},
            {.rows_ = {"after"}},
        },
        peer_type::after_startup::reaccept);
    std::vector<std::string> results{};
    std::optional<std::error_code> failure;
    pipeline_test::outcome after;
    with_scripted_mariadb(peer, [&](const db_executor executor) -> task<void> {
        try {
            co_await executor.in_transaction([&](db_transaction& transaction) -> task<void> {
                for (int use = 0; use < 3; ++use) {
                    results.push_back(first_row(co_await transaction.query("SELECT * FROM t")));
                }
                co_await transaction.commit();
            });
        } catch (const db_error& error) {
            failure = error.code();
        }
        co_await pipeline_test::query(executor, "SELECT * FROM t", after);
    });
    EXPECT_EQ(results, (std::vector<std::string>{"1", "1"}));
    EXPECT_TRUE(failure == backend_error_code::command_failed);
    EXPECT_TRUE(after.value_ == "after");
    expect_commands(peer,
        {"query:START TRANSACTION",
            "query:SELECT * FROM t",
            "prepare:SELECT * FROM t", "execute:1:", "execute:1:",
            "query:ROLLBACK", "close:1",
            "prepare:SELECT * FROM t", "execute:2:"});
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

// A prepare whose command is still being written when its statement is
// stopped is finished by the next statement on the connection, from the
// statement text the connection's cache owns: the stopped caller's text is
// gone by then. The peer reads nothing until the caller has left, so the
// write is suspended when it does.
TEST(Ruvia, db_mariadb_abandoned_prepare_is_finished_from_the_cached_statement_text) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    std::string sql("SELECT v FROM t /* ");
    // More than the socket buffers of both ends hold.
    sql.append(std::size_t{15} * 1024 * 1024, 'x');
    sql.append(" */");
    peer_type peer({{.rows_ = {"text"}}, {.rows_ = {"second"}, .read_hold_ = 1}, {.rows_ = {"third"}}}, peer_type::after_startup::idle);
    std::array<pipeline_test::outcome, 4> outcomes;
    test::run_db_client(peer.config(db_driver::mariadb), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(20)});
        co_await pipeline_test::query(executor, sql, outcomes[0]);
        stop_source stop;
        const auto stoppable = executor.with_options({.stop_token_ = stop.token()});
        task_group first(connected.worker());
        task_group second(connected.worker());
        first.spawn(pipeline_test::query(stoppable, sql, outcomes[1]));
        second.spawn(pipeline_test::query(executor, "SELECT v FROM t", outcomes[2]));
        stop.request_stop();
        co_await first.join();
        peer.release_hold(1);
        co_await second.join();
        co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[3]);
    });
    EXPECT_TRUE(outcomes[0].value_ == "text");
    EXPECT_TRUE(outcomes[1].error_ == backend_error_code::cancelled);
    EXPECT_TRUE(outcomes[2].value_ == "second");
    EXPECT_TRUE(outcomes[3].value_ == "third");
    const auto commands = peer.maria_commands();
    EXPECT_EQ(commands.size(), std::size_t{5});
    if (commands.size() == 5) {
        EXPECT_TRUE(commands[1] == std::string("prepare:") + sql);
        EXPECT_EQ(commands[2], "query:SELECT v FROM t");
        EXPECT_EQ(commands[3], "prepare:SELECT v FROM t");
        EXPECT_EQ(commands[4], "execute:2:");
    }
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

// A prepared statement whose rows end in an error (a DOUBLE out of range)
// fails alone and leaves nothing pending: it is reset to its prepared state,
// and another statement found stale afterwards is still closed on the server
// and prepared anew.
TEST(Ruvia, db_mariadb_prepared_statement_failing_in_its_rows_leaves_the_others_usable) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    const reply unknown{.error_ = "Unknown prepared statement handler", .code_ = 1243, .sql_state_ = "HY000"};
    peer_type peer(
        {
            {.rows_ = {"1"}},
            {.rows_ = {"2"}, .error_ = "DOUBLE value is out of range", .code_ = 1690, .sql_state_ = "22003", .error_after_rows_ = true},
            {.rows_ = {"b"}},
            {.rows_ = {"b"}},
            unknown,
            {.rows_ = {"b"}},
        },
        peer_type::after_startup::reaccept);
    std::array<pipeline_test::outcome, 5> outcomes;
    with_scripted_mariadb(peer, [&](const db_executor executor) -> task<void> {
        co_await pipeline_test::query(executor, "SELECT v * 3 FROM t", outcomes[0]);
        co_await pipeline_test::query(executor, "SELECT v * 3 FROM t", outcomes[1]);
        for (std::size_t index = 2; index < outcomes.size(); ++index) {
            co_await pipeline_test::query(executor, "SELECT v FROM u", outcomes[index]);
        }
    });
    EXPECT_TRUE(outcomes[0].value_ == "1");
    EXPECT_TRUE(outcomes[1].error_ == backend_error_code::command_failed);
    EXPECT_TRUE(outcomes[1].sql_state_ == "22003");
    EXPECT_TRUE(outcomes[2].value_ == "b");
    EXPECT_TRUE(outcomes[3].value_ == "b");
    EXPECT_TRUE(outcomes[4].value_ == "b");
    expect_commands(peer,
        {"query:SELECT v * 3 FROM t",
            "prepare:SELECT v * 3 FROM t", "execute:1:", "reset:1",
            "query:SELECT v FROM u",
            "prepare:SELECT v FROM u", "execute:2:", "execute:2:", "close:2",
            "prepare:SELECT v FROM u", "execute:3:"});
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

// The same prepared statement runs again after its rows failed (1242, a
// subquery returning more than one row): its next execution goes out and
// reads its own response, and the statements behind it get theirs, on the
// same connection.
TEST(Ruvia, db_mariadb_prepared_statement_runs_again_after_its_rows_failed) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    peer_type peer(
        {
            {.rows_ = {"1"}},
            {.rows_ = {"2"}, .error_ = "Subquery returns more than 1 row", .code_ = 1242, .sql_state_ = "21000", .error_after_rows_ = true},
            {.rows_ = {"3"}},
            {.rows_ = {"f1"}},
            {.rows_ = {"f2"}},
        },
        peer_type::after_startup::reaccept);
    std::array<pipeline_test::outcome, 5> outcomes;
    with_scripted_mariadb(peer, [&](const db_executor executor) -> task<void> {
        co_await pipeline_test::query(executor, "SELECT (SELECT v FROM t)", outcomes[0]);
        co_await pipeline_test::query(executor, "SELECT (SELECT v FROM t)", outcomes[1]);
        task_group together(executor.worker());
        together.spawn(pipeline_test::query(executor, "SELECT (SELECT v FROM t)", outcomes[2]));
        together.spawn(pipeline_test::query(executor, "SELECT v FROM f1", outcomes[3]));
        together.spawn(pipeline_test::query(executor, "SELECT v FROM f2", outcomes[4]));
        co_await together.join();
    });
    EXPECT_TRUE(outcomes[0].value_ == "1");
    EXPECT_TRUE(outcomes[1].error_ == backend_error_code::command_failed);
    EXPECT_TRUE(outcomes[1].sql_state_ == "21000");
    EXPECT_TRUE(outcomes[2].value_ == "3");
    EXPECT_TRUE(outcomes[3].value_ == "f1");
    EXPECT_TRUE(outcomes[4].value_ == "f2");
    expect_commands(peer,
        {"query:SELECT (SELECT v FROM t)",
            "prepare:SELECT (SELECT v FROM t)", "execute:1:", "reset:1", "execute:1:",
            "query:SELECT v FROM f1",
            "query:SELECT v FROM f2"});
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

// A cached statement keeps the session state it was prepared in, so a change
// the session reports (here sql_mode: PIPES_AS_CONCAT, ANSI_QUOTES) drops
// every cached statement: it is closed on the server, runs as text, and is
// prepared anew under the new state on its second use after the change.
TEST(Ruvia, db_mariadb_session_change_drops_the_cached_statements) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    peer_type peer(
        {
            {.rows_ = {"a"}},
            {.rows_ = {"b"}},
            {.column_ = "", .tracked_ = {{"sql_mode", "PIPES_AS_CONCAT,ANSI_QUOTES,STRICT_TRANS_TABLES"}}},
            {.rows_ = {"c"}},
            {.rows_ = {"d"}},
        },
        peer_type::after_startup::idle);
    std::array<pipeline_test::outcome, 5> outcomes;
    with_scripted_mariadb(peer, [&](const db_executor executor) -> task<void> {
        co_await pipeline_test::query(executor, "SELECT 'a' || 'b' AS v", outcomes[0]);
        co_await pipeline_test::query(executor, "SELECT 'a' || 'b' AS v", outcomes[1]);
        co_await pipeline_test::execute(executor, "SET SESSION sql_mode = CONCAT(@@sql_mode, ',PIPES_AS_CONCAT,ANSI_QUOTES')", outcomes[2]);
        co_await pipeline_test::query(executor, "SELECT 'a' || 'b' AS v", outcomes[3]);
        co_await pipeline_test::query(executor, "SELECT 'a' || 'b' AS v", outcomes[4]);
    });
    EXPECT_TRUE(outcomes[0].value_ == "a");
    EXPECT_TRUE(outcomes[1].value_ == "b");
    EXPECT_TRUE(!outcomes[2].error_.has_value());
    EXPECT_TRUE(outcomes[3].value_ == "c");
    EXPECT_TRUE(outcomes[4].value_ == "d");
    expect_commands(peer,
        {"query:SELECT 'a' || 'b' AS v",
            "prepare:SELECT 'a' || 'b' AS v", "execute:1:",
            "query:SET SESSION sql_mode = CONCAT(@@sql_mode, ',PIPES_AS_CONCAT,ANSI_QUOTES')",
            "query:SELECT 'a' || 'b' AS v", "close:1",
            "prepare:SELECT 'a' || 'b' AS v", "execute:2:"});
    EXPECT_EQ(peer.maria_session_setups(), std::size_t{1});
}

// A rowless stream still executed SET before its shape was refused. A
// non-transactional session flag must not retire the connection, and its
// tracked sql_mode change must invalidate statements prepared in the old mode.
TEST(Ruvia, db_mariadb_rowless_stream_preserves_session_changes_and_invalidates_prepared_statements) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    peer_type peer(
        {
            {.rows_ = {"0"}},
            {.rows_ = {"0"}},
            {.column_ = "", .status_ = 514, .tracked_ = {{"sql_mode", "PIPES_AS_CONCAT,NO_BACKSLASH_ESCAPES"}}},
            {.rows_ = {"ab"}, .status_ = 514},
            {.rows_ = {"ab"}, .status_ = 514},
        },
        peer_type::after_startup::idle);
    std::array<pipeline_test::outcome, 4> outcomes;
    bool refused = false;
    with_scripted_mariadb(peer, [&](const db_executor executor) -> task<void> {
        co_await pipeline_test::query(executor, "SELECT 'a' || 'b' AS v", outcomes[0]);
        co_await pipeline_test::query(executor, "SELECT 'a' || 'b' AS v", outcomes[1]);
        try {
            (void)co_await executor.query_stream("SET SESSION sql_mode = 'PIPES_AS_CONCAT,NO_BACKSLASH_ESCAPES'");
        } catch (const std::invalid_argument&) {
            refused = true;
        }
        co_await pipeline_test::query(executor, "SELECT 'a' || 'b' AS v", outcomes[2]);
        co_await pipeline_test::query(executor, "SELECT 'a' || 'b' AS v", outcomes[3]);
    });
    EXPECT_TRUE(refused);
    EXPECT_TRUE(outcomes[0].value_ == "0");
    EXPECT_TRUE(outcomes[1].value_ == "0");
    EXPECT_TRUE(outcomes[2].value_ == "ab");
    EXPECT_TRUE(outcomes[3].value_ == "ab");
    expect_commands(peer,
        {"query:SELECT 'a' || 'b' AS v",
            "prepare:SELECT 'a' || 'b' AS v", "execute:1:",
            "query:SET SESSION sql_mode = 'PIPES_AS_CONCAT,NO_BACKSLASH_ESCAPES'",
            "query:SELECT 'a' || 'b' AS v", "close:1",
            "prepare:SELECT 'a' || 'b' AS v", "execute:2:"});
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

// While the session's client character set is not the utf8mb4 the
// connection opened with, nothing runs prepared: the binary protocol converts
// parameters otherwise than the text protocol does literals. Back on utf8mb4,
// statements are prepared again.
TEST(Ruvia, db_mariadb_statements_run_as_text_while_the_client_character_set_differs) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    const std::vector<std::pair<std::string, std::string>> gbk({{"character_set_client", "gbk"}, {"character_set_connection", "gbk"}, {"character_set_results", "gbk"}});
    const std::vector<std::pair<std::string, std::string>> utf8mb4({{"character_set_client", "utf8mb4"}, {"character_set_connection", "utf8mb4"}, {"character_set_results", "utf8mb4"}});
    std::vector<reply> replies{{.column_ = "", .tracked_ = gbk}};
    replies.insert(replies.end(), 3, reply{.rows_ = {"v"}});
    replies.push_back({.column_ = "", .tracked_ = utf8mb4});
    replies.insert(replies.end(), 2, reply{.rows_ = {"v"}});
    peer_type peer(std::move(replies), peer_type::after_startup::idle);
    std::array<pipeline_test::outcome, 7> outcomes;
    with_scripted_mariadb(peer, [&](const db_executor executor) -> task<void> {
        co_await pipeline_test::execute(executor, "SET NAMES gbk", outcomes[0]);
        for (std::size_t index = 1; index < 4; ++index) {
            co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[index]);
        }
        co_await pipeline_test::execute(executor, "SET NAMES utf8mb4", outcomes[4]);
        for (std::size_t index = 5; index < 7; ++index) {
            co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[index]);
        }
    });
    for (const std::size_t index : {1, 2, 3, 5, 6}) {
        EXPECT_TRUE(outcomes[index].value_ == "v");
    }
    expect_commands(peer,
        {"query:SET NAMES gbk",
            "query:SELECT v FROM t",
            "query:SELECT v FROM t",
            "query:SELECT v FROM t",
            "query:SET NAMES utf8mb4",
            "query:SELECT v FROM t",
            "prepare:SELECT v FROM t", "execute:1:"});
}

// SET and USE are never retained in the statement cache: parameterless USE
// runs via COM_QUERY, and parameterized SET executes as a transient one-shot
// MYSQL_STMT closed right after execution, while its tracked session change
// retires previously cached handles.
TEST(Ruvia, db_mariadb_set_and_use_are_not_cached) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    peer_type peer(
        {
            {.rows_ = {"a"}},
            {.rows_ = {"b"}},
            {.column_ = ""},
            {.column_ = ""},
            {.column_ = ""},
            {.column_ = "", .tracked_ = {{"sql_mode", "PIPES_AS_CONCAT"}}},
            {.rows_ = {"c"}},
            {.rows_ = {"d"}},
        },
        peer_type::after_startup::idle);
    std::array<pipeline_test::outcome, 8> outcomes;
    with_scripted_mariadb(peer, [&](const db_executor executor) -> task<void> {
        co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[0]);
        co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[1]);
        co_await pipeline_test::execute(executor, "USE other", outcomes[2]);
        co_await pipeline_test::execute(executor, "USE other", outcomes[3]);
        co_await execute_with(executor, "SET SESSION sql_mode = ?", outcomes[4], std::string_view("STRICT_TRANS_TABLES"));
        co_await execute_with(executor, "SET SESSION sql_mode = ?", outcomes[5], std::string_view("PIPES_AS_CONCAT"));
        co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[6]);
        co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[7]);
    });
    for (std::size_t index = 2; index < 6; ++index) {
        EXPECT_TRUE(!outcomes[index].error_.has_value());
    }
    EXPECT_TRUE(outcomes[6].value_ == "c");
    EXPECT_TRUE(outcomes[7].value_ == "d");
    expect_commands(peer,
        {"query:SELECT v FROM t",
            "prepare:SELECT v FROM t", "execute:1:",
            "query:USE other",
            "query:USE other",
            "prepare:SET SESSION sql_mode = ?", "execute:2:s:STRICT_TRANS_TABLES", "close:2",
            "prepare:SET SESSION sql_mode = ?", "execute:3:s:PIPES_AS_CONCAT", "close:3",
            "query:SELECT v FROM t", "close:1",
            "prepare:SELECT v FROM t", "execute:4:"});
}

// While character_set_client or character_set_connection differs from utf8mb4,
// parameterized statements run as transient one-shot MYSQL_STMTs rather than
// retaining cached handles across character set changes; back on utf8mb4,
// statements cache and reuse handles again.
TEST(Ruvia, db_mariadb_one_character_set_variable_off_utf8mb4_uses_transient_prepared_statements) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    const std::string invalid(
        "a\xff"
        "b");
    for (const auto* variable : {"character_set_client", "character_set_connection"}) {
        std::vector<reply> replies{{.rows_ = {"a"}}, {.rows_ = {"b"}}, {.column_ = "", .tracked_ = {{variable, "gbk"}}}};
        replies.insert(replies.end(), 2, reply{.rows_ = {"x"}});
        replies.push_back({.column_ = "", .tracked_ = {{variable, "utf8mb4"}}});
        replies.insert(replies.end(), 2, reply{.rows_ = {"y"}});
        peer_type peer(std::move(replies), peer_type::after_startup::idle);
        std::array<pipeline_test::outcome, 4> outcomes;
        with_scripted_mariadb(peer, [&](const db_executor executor) -> task<void> {
            pipeline_test::outcome ignored;
            co_await pipeline_test::query(executor, "SELECT v FROM t", ignored);
            co_await pipeline_test::query(executor, "SELECT v FROM t", ignored);
            co_await pipeline_test::execute(executor, std::string("SET SESSION ") + variable + " = gbk", ignored);
            for (std::size_t index = 0; index < 2; ++index) {
                co_await query_with(executor, "SELECT ? AS v", outcomes[index], std::string_view(invalid));
            }
            co_await pipeline_test::execute(executor, std::string("SET SESSION ") + variable + " = utf8mb4", ignored);
            for (std::size_t index = 2; index < 4; ++index) {
                co_await query_with(executor, "SELECT ? AS v", outcomes[index], std::string_view(invalid));
            }
        });
        EXPECT_TRUE(outcomes[0].value_ == "x");
        EXPECT_TRUE(outcomes[1].value_ == "x");
        EXPECT_TRUE(outcomes[2].value_ == "y");
        EXPECT_TRUE(outcomes[3].value_ == "y");
        expect_commands(peer,
            {"query:SELECT v FROM t",
                "prepare:SELECT v FROM t", "execute:1:",
                std::string("query:SET SESSION ") + variable + " = gbk",
                "close:1",
                "prepare:SELECT ? AS v",
                std::string("execute:2:s:") + invalid,
                "close:2",
                "prepare:SELECT ? AS v",
                std::string("execute:3:s:") + invalid,
                "close:3",
                std::string("query:SET SESSION ") + variable + " = utf8mb4",
                "prepare:SELECT ? AS v",
                std::string("execute:4:s:") + invalid,
                std::string("execute:4:s:") + invalid});
    }
}

// A server that does not track its session, or a session whose tracking a
// statement turned off (the server does not report that change), runs nothing
// prepared: a later change of its state could not be heard.
TEST(Ruvia, db_mariadb_untracked_session_runs_nothing_prepared) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    {
        peer_type peer(std::vector<reply>(3, reply{.rows_ = {"v"}}), peer_type::after_startup::idle, 1, false);
        const auto outcomes = repeat_query<3>(peer, "SELECT v FROM t");
        for (const auto& result : outcomes) {
            EXPECT_TRUE(result.value_ == "v");
        }
        EXPECT_TRUE(peer.maria_session_setups() == 0);
        EXPECT_EQ(peer.maria_commands(), std::vector<std::string>(3, "query:SELECT v FROM t"));
    }
    {
        std::vector<reply> replies{{.rows_ = {"v"}}, {.rows_ = {"v"}}, {.column_ = ""}};
        replies.insert(replies.end(), 2, reply{.rows_ = {"v"}});
        peer_type peer(std::move(replies), peer_type::after_startup::idle);
        std::array<pipeline_test::outcome, 5> outcomes;
        with_scripted_mariadb(peer, [&](const db_executor executor) -> task<void> {
            co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[0]);
            co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[1]);
            co_await pipeline_test::execute(executor, "SET SESSION session_track_system_variables = ''", outcomes[2]);
            co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[3]);
            co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[4]);
        });
        EXPECT_TRUE(!outcomes[2].error_.has_value());
        EXPECT_TRUE(outcomes[3].value_ == "v");
        EXPECT_TRUE(outcomes[4].value_ == "v");
        expect_commands(peer,
            {"query:SELECT v FROM t",
                "prepare:SELECT v FROM t", "execute:1:",
                "query:SET SESSION session_track_system_variables = ''",
                "query:SELECT v FROM t",
                "query:SELECT v FROM t"});
    }
}

// A statement that never runs prepared is remembered as such without taking
// one of the cache's places, also on its second use: a full cache of
// prepared statements outlives any number of CALLs, none evicted or closed.
// The first prepared execution after them reads the tracked variables back,
// since a procedure may have changed them unreported.
TEST(Ruvia, db_mariadb_statements_that_run_as_text_take_no_cache_places) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    constexpr std::size_t cached = 128;
    constexpr std::size_t calls = 130;
    std::vector<reply> replies(cached * 2 + calls * 2 + 1 + cached, reply{.rows_ = {"v"}});
    replies[cached * 2 + calls * 2] = {.rows_ = {std::string(server_tracked_list)}};
    peer_type peer(std::move(replies), peer_type::after_startup::idle);
    std::size_t failures = 0;
    const auto select = [](std::size_t index) {
        return "SELECT v FROM t" + std::to_string(index);
    };
    with_scripted_mariadb(peer, [&](const db_executor executor) -> task<void> {
        const auto run = [&](std::string sql) -> task<void> {
            pipeline_test::outcome result;
            co_await pipeline_test::query(executor, sql, result);
            failures += result.value_ == "v" ? 0 : 1;
        };
        for (std::size_t index = 0; index < cached; ++index) {
            co_await run(select(index));
            co_await run(select(index));
        }
        for (std::size_t index = 0; index < calls; ++index) {
            co_await run("CALL p" + std::to_string(index) + "()");
            co_await run("CALL p" + std::to_string(index) + "()");
        }
        for (std::size_t index = 0; index < cached; ++index) {
            co_await run(select(index));
        }
    });
    EXPECT_EQ(failures, std::size_t{0});
    const auto commands = peer.maria_commands();
    EXPECT_EQ(commands.size(), std::size_t{cached * 3 + calls * 2 + 1 + cached});
    EXPECT_TRUE(std::ranges::none_of(commands, [](const std::string& command) {
        return command.starts_with("close:");
    }));
    EXPECT_TRUE(commands[cached * 3 + calls * 2] == "query:SELECT @@session_track_system_variables");
    std::size_t unexpected = 0;
    for (std::size_t index = 0; index < cached; ++index) {
        unexpected += commands[cached * 3 + calls * 2 + 1 + index] == "execute:" + std::to_string(index + 1) + ":" ? 0 : 1;
    }
    EXPECT_EQ(unexpected, std::size_t{0});
}

// Reports of variables no statement depends on leave the cache alone: with
// binary logging on, the server reports last_gtid after every committed
// write, and a cache dropped on each would close and prepare its statements
// anew all the time.
TEST(Ruvia, db_mariadb_reports_of_other_variables_keep_the_cached_statements) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    peer_type peer(
        {
            {.rows_ = {"a"}},
            {.rows_ = {"b"}},
            {.column_ = "", .affected_rows_ = 1, .tracked_ = {{"last_gtid", "0-1-5"}}},
            {.column_ = "", .tracked_ = {{"autocommit", "OFF"}}},
            {.rows_ = {"c"}},
        },
        peer_type::after_startup::idle);
    std::array<pipeline_test::outcome, 5> outcomes;
    with_scripted_mariadb(peer, [&](const db_executor executor) -> task<void> {
        co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[0]);
        co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[1]);
        co_await pipeline_test::execute(executor, "INSERT INTO t (v) VALUES ('w')", outcomes[2]);
        co_await pipeline_test::execute(executor, "SET autocommit = 0", outcomes[3]);
        co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[4]);
    });
    EXPECT_TRUE(outcomes[2].affected_rows_ == 1);
    EXPECT_TRUE(outcomes[4].value_ == "c");
    expect_commands(peer,
        {"query:SELECT v FROM t",
            "prepare:SELECT v FROM t", "execute:1:",
            "query:INSERT INTO t (v) VALUES ('w')",
            "query:SET autocommit = 0", "execute:1:"});
}

// A stored procedure may turn session tracking off without a report, so the
// first prepared execution after a CALL reads the tracked variables back:
// still tracked, the cached statement runs; no longer, every statement runs
// as text on that connection.
TEST(Ruvia, db_mariadb_call_has_the_tracked_variables_read_back) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    peer_type peer(
        {
            {.rows_ = {"a"}},
            {.rows_ = {"b"}},
            {.column_ = ""},
            {.rows_ = {std::string(server_tracked_list)}},
            {.rows_ = {"c"}},
            {.column_ = ""},
            {.rows_ = {"time_zone"}},
            {.rows_ = {"d"}},
            {.rows_ = {"e"}},
        },
        peer_type::after_startup::idle);
    std::array<pipeline_test::outcome, 7> outcomes;
    with_scripted_mariadb(peer, [&](const db_executor executor) -> task<void> {
        co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[0]);
        co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[1]);
        co_await pipeline_test::execute(executor, "CALL p()", outcomes[2]);
        co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[3]);
        co_await pipeline_test::execute(executor, "CALL p()", outcomes[4]);
        co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[5]);
        co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[6]);
    });
    EXPECT_TRUE(outcomes[3].value_ == "c");
    EXPECT_TRUE(outcomes[5].value_ == "d");
    EXPECT_TRUE(outcomes[6].value_ == "e");
    expect_commands(peer,
        {"query:SELECT v FROM t",
            "prepare:SELECT v FROM t", "execute:1:",
            "query:CALL p()",
            "query:SELECT @@session_track_system_variables", "execute:1:",
            "query:CALL p()",
            "query:SELECT @@session_track_system_variables",
            "query:SELECT v FROM t",
            "query:SELECT v FROM t"});
}
