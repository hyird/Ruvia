#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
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

#include "db/mariadb_statements_support.h"
#include "db_pipeline_harness.h"
#include "ruvia/db_client.h"
#include "ruvia/db_query.h"
#include "ruvia/db_schema.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "worker_task_fixture.h"

namespace mariadb_statement_test {
namespace {
using pipeline_test::peer_type;
using reply = peer_type::maria_reply;
using column = peer_type::maria_column;
using binary_row = std::vector<std::optional<std::string>>;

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

void expect_commands(peer_type& peer, std::initializer_list<std::string_view> expected) {
    const auto commands = peer.maria_commands();
    ASSERT_EQ(commands.size(), expected.size());
    std::size_t index = 0;
    for (const auto command : expected) {
        EXPECT_EQ(commands[index], command) << "command " << index;
        ++index;
    }
}

[[nodiscard]] std::string little(std::uint64_t value, int width) {
    std::string bytes;
    for (int i = 0; i < width; ++i) {
        bytes.push_back(static_cast<char>((value >> (8 * i)) & 255));
    }
    return bytes;
}

[[nodiscard]] std::string real(double value) {
    return little(std::bit_cast<std::uint64_t>(value), 8);
}

[[nodiscard]] std::string single(float value) {
    return little(std::bit_cast<std::uint32_t>(value), 4);
}

[[nodiscard]] std::string text(std::string_view value) {
    std::string bytes(1, static_cast<char>(value.size()));
    bytes.append(value);
    return bytes;
}

[[nodiscard]] std::string datetime(unsigned year, unsigned month, unsigned day, unsigned hour = 0, unsigned minute = 0, unsigned second = 0, unsigned microsecond = 0) {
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

[[nodiscard]] std::string time(bool negative, unsigned days, unsigned hour, unsigned minute, unsigned second, unsigned microsecond = 0) {
    std::string bytes(1, negative ? '\1' : '\0');
    bytes += little(days, 4);
    bytes += std::string({static_cast<char>(hour), static_cast<char>(minute), static_cast<char>(second)});
    if (microsecond != 0) {
        bytes += little(microsecond, 4);
    }
    return static_cast<char>(bytes.size()) + bytes;
}

ruvia::task<void> twice(ruvia::db_executor executor, std::string_view sql, std::optional<ruvia::db_rows>& prepared) {
    (void)co_await executor.query(sql);
    prepared.emplace(co_await executor.query(sql));
}

[[nodiscard]] std::optional<ruvia::db_rows> prepared_result(std::string_view sql, reply binary) {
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

[[nodiscard]] std::optional<std::string> first_v(const ruvia::db_rows& rows) {
    return rows.empty() ? std::nullopt : rows.front().at("v").as<std::string>();
}

[[nodiscard]] std::string first_row(const ruvia::db_rows& rows) {
    if (rows.empty()) {
        return "<no rows>";
    }
    std::string joined;
    for (std::size_t f = 0; f < rows.front().size(); ++f) {
        joined += f == 0 ? "" : "|";
        joined += rows.front()[f].as<std::string>().value_or("");
    }
    return joined;
}

template <typename... param_types>
ruvia::task<void> query_with(ruvia::db_executor executor, std::string_view sql, pipeline_test::outcome& result, param_types... params) {
    try {
        result.value_ = first_row(co_await executor.query(sql, params...));
    } catch (const ruvia::db_error& error) {
        pipeline_test::record_failure(error, result);
    }
}

template <typename... param_types>
ruvia::task<void> execute_with(ruvia::db_executor executor, std::string_view sql, pipeline_test::outcome& result, param_types... params) {
    try {
        result.affected_rows_ = (co_await executor.execute(sql, params...)).affected_rows();
    } catch (const ruvia::db_error& error) {
        pipeline_test::record_failure(error, result);
    }
}

}  // namespace
}  // namespace mariadb_statement_test

TEST(Ruvia, db_mariadb_binary_protocol_decoding_and_parameter_binding) {
    using namespace ruvia;
    using namespace mariadb_statement_test;

    // 1. Handle reuse (parameterized 1st hit vs parameterless 2nd hit) & native parameter types.
    {
        peer_type peer({{.rows_ = {"a"}}, {.rows_ = {"b"}}, {.rows_ = {"c"}}, {.rows_ = {"d"}}, {.rows_ = {"e"}}}, peer_type::after_startup::idle);
        std::array<pipeline_test::outcome, 5> out;
        with_scripted_mariadb(peer, [&](const db_executor ex) -> task<void> {
            for (std::size_t i = 0; i < 3; ++i) {
                co_await pipeline_test::query_id(ex, "SELECT v FROM t WHERE id = ?", 7, out[i]);
            }
            co_await pipeline_test::query(ex, "SELECT v FROM t", out[3]);
            co_await pipeline_test::query(ex, "SELECT v FROM t", out[4]);
        });
        EXPECT_TRUE(out[0].value_ == "a" && out[1].value_ == "b" && out[2].value_ == "c" && out[3].value_ == "d" && out[4].value_ == "e");
        expect_commands(peer, {"prepare:SELECT v FROM t WHERE id = ?", "execute:1:i:7", "execute:1:i:7", "execute:1:i:7", "query:SELECT v FROM t", "prepare:SELECT v FROM t", "execute:2:"});
    }
    {
        peer_type peer(std::vector<reply>(13, reply{.rows_ = {"v"}}), peer_type::after_startup::idle);
        const std::string with_nul("a\0b", 3);
        std::array<pipeline_test::outcome, 11> out;
        with_scripted_mariadb(peer, [&](const db_executor ex) -> task<void> {
            for (int i = 0; i < 2; ++i) {
                const auto r = co_await ex.query("SELECT v FROM t WHERE a = ? AND b = ? AND c = ? AND d <=> ? AND e = ? AND f = ?",
                    std::int64_t{42}, std::string_view("it's"), 1.5, nullptr, true, std::uint64_t{7});
                EXPECT_EQ(r.front().at("v").raw_text(), "v");
            }
            constexpr std::string_view sql = "SELECT v FROM t WHERE a = ?";
            co_await query_with(ex, sql, out[0], std::int64_t{5});
            co_await query_with(ex, sql, out[1], std::int64_t{-1});
            co_await query_with(ex, sql, out[2], (std::numeric_limits<std::int64_t>::min)());
            co_await query_with(ex, sql, out[3], (std::numeric_limits<std::uint64_t>::max)());
            co_await query_with(ex, sql, out[4], std::uint64_t{7});
            co_await query_with(ex, sql, out[5], 1.5);
            co_await query_with(ex, sql, out[6], -2.5);
            co_await query_with(ex, sql, out[7], -0.0);
            co_await query_with(ex, sql, out[8], std::string_view(with_nul));
            co_await query_with(ex, sql, out[9], decimal("-0.0000000000000000000000000001"));
            co_await query_with(ex, sql, out[10], decimal("0.00"));
        });
        for (const auto& r : out) {
            EXPECT_EQ(r.value_, "v");
        }
        expect_commands(peer, {
                                  "prepare:SELECT v FROM t WHERE a = ? AND b = ? AND c = ? AND d <=> ? AND e = ? AND f = ?",
                                  "execute:1:i:42,s:it's,d:1.5,null,t:1,u:7",
                                  "execute:1:i:42,s:it's,d:1.5,null,t:1,u:7",
                                  "prepare:SELECT v FROM t WHERE a = ?",
                                  "execute:2:i:5",
                                  "execute:2:i:-1",
                                  "execute:2:i:-9223372036854775808",
                                  "prepare:SELECT v FROM t WHERE a = ?",
                                  "execute:3:u:18446744073709551615",
                                  "execute:3:u:7",
                                  "prepare:SELECT v FROM t WHERE a = ?",
                                  "execute:4:d:1.5",
                                  "execute:4:d:-2.5",
                                  "execute:4:d:-0",
                                  "prepare:SELECT v FROM t WHERE a = ?",
                                  std::string("execute:5:s:") + with_nul,
                                  "prepare:SELECT v FROM t WHERE a = ?",
                                  "execute:6:s:-0.0000000000000000000000000001",
                                  "execute:6:s:0.00",
                              });
    }
    {
        const ruvia::utc_seconds seconds = std::chrono::sys_days(std::chrono::year{2024} / 2 / 29);
        const auto millis = seconds + std::chrono::milliseconds(123);
        const auto micros = seconds + std::chrono::microseconds(123456);
        constexpr std::string_view plain = "2024-02-29T00:00:00.123456Z";
        const db_value ts(micros);
        const std::array params{db_value(seconds), db_value(millis), ts, db_value(plain)};
        EXPECT_TRUE(ts.type() == db_value_type::utc_microseconds && ts.utc_microseconds_value() == micros);
        constexpr std::string_view sql = "SELECT CAST(? AS DATETIME(6)), CAST(? AS DATETIME(6)), CAST(? AS DATETIME(6)), ?";
        peer_type peer(std::vector<reply>(4, reply{.rows_ = {"v"}}), peer_type::after_startup::idle);
        with_scripted_mariadb(peer, [&](const db_executor ex) -> task<void> {
            (void)co_await ex.query(sql, params);
            (void)co_await ex.query(sql, seconds, millis, ts, plain);
            auto stream = co_await ex.query_stream(sql, std::span<const db_value>(params));
            EXPECT_TRUE(co_await stream.read());
            EXPECT_FALSE(co_await stream.read());
            db_query q;
            q.select(db_expr::value(ts).cast(db_type_definition{.data_type_ = db_data_type::timestamp}));
            (void)co_await ex.query(q);
        });
        std::vector<std::string> bound;
        for (const auto& cmd : peer.maria_commands()) {
            if (cmd.starts_with("execute:")) {
                bound.push_back(cmd.substr(cmd.find(':', std::string_view("execute:").size()) + 1));
            }
        }
        const std::string exp = "dt:2024-02-29,dt:2024-02-29T00:00:00.123000,dt:2024-02-29T00:00:00.123456,s:2024-02-29T00:00:00.123456Z";
        EXPECT_EQ(bound, (std::vector<std::string>{exp, exp, exp, "dt:2024-02-29T00:00:00.123456"}));
    }

    // 2. Binary DOUBLE/FLOAT exact IEEE-754 decoding, non-finite rejection, and double->float range boundaries.
    {
        const std::vector<double> ds{0.1, 1e20, -0.000123, 2.5e300, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()};
        const std::vector<float> fs{0.1F, 3.1415927F, -1.17549435e-38F, 2.5F, std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN()};
        constexpr double limit = std::numeric_limits<float>::max(), tiny = std::numeric_limits<float>::denorm_min();
        const double above = std::nextafter(limit, std::numeric_limits<double>::infinity());
        const std::array<double, 6> bounds{limit, -limit, tiny, above, -above, tiny / 4};
        std::vector<binary_row> rows;
        for (std::size_t i = 0; i < ds.size(); ++i) {
            rows.push_back({real(ds[i]), single(fs[i]), real(bounds[i])});
        }
        const auto res = prepared_result("SELECT d, f, edge FROM reals",
            {.columns_ = {{.name_ = "d", .type_ = type_double, .decimals_ = not_fixed, .length_ = 22}, {.name_ = "f", .type_ = type_float, .decimals_ = not_fixed, .length_ = 12}, {.name_ = "edge", .type_ = type_double, .decimals_ = not_fixed, .length_ = 22}},
                .binary_rows_ = std::move(rows)});
        ASSERT_TRUE(res && res->size() == ds.size());
        for (std::size_t i = 0; i < 4; ++i) {
            EXPECT_DOUBLE_EQ((*res)[i].at("d").as<double>().value(), ds[i]);
            EXPECT_FLOAT_EQ((*res)[i].at("f").as<float>().value(), fs[i]);
        }
        EXPECT_TRUE((*res)[0].at("d").as<std::string>() == "0.1" && (*res)[0].at("f").as<std::string>() == "0.1");
        for (std::size_t i = 4; i < ds.size(); ++i) {
            EXPECT_THROW((void)(*res)[i].at("d").as<double>(), conversion_error);
            EXPECT_THROW((void)(*res)[i].at("f").as<float>(), conversion_error);
        }
        for (std::size_t i = 0; i < bounds.size(); ++i) {
            const auto f = (*res)[i].at("edge");
            if (i < 3) {
                EXPECT_EQ(f.as<float>(), static_cast<float>(bounds[i]));
            } else {
                try {
                    (void)f.as<float>();
                    ADD_FAILURE();
                } catch (const conversion_error& e) {
                    EXPECT_EQ(e.code(), conversion_error::code_type::out_of_range);
                }
            }
        }
    }

    // 3. All binary scalar/temporal/AUTO_SEC_PART_DIGITS/BIT/ZEROFILL/YEAR columns.
    {
        constexpr std::uint8_t auto_digits = 39;
        const auto res = prepared_result("SELECT * FROM typed",
            {
                .columns_ = {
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
                    {.name_ = "bits", .type_ = type_bit, .flags_ = unsigned_flag, .length_ = 12},
                    {.name_ = "adt", .type_ = type_datetime, .decimals_ = auto_digits, .length_ = 26},
                    {.name_ = "at", .type_ = type_time, .decimals_ = auto_digits, .length_ = 17},
                },
                .binary_rows_ = {
                    {real(1.5), single(1.5F), little(42, 4), datetime(2001, 2, 3, 4, 5, 6, 789000), time(true, 34, 22, 59, 59, 500000), time(false, 1, 1, 0, 0), datetime(0, 0, 0), text("-1.5000000000"), little(18446744073709551615ULL, 8), little(static_cast<std::uint64_t>(INT64_MIN), 8), text(std::string("\0\xff\x10", 3)), text(std::string_view("\0\xbc", 2)), datetime(1970, 1, 1, 0, 0, 1, 500000), time(false, 0, 0, 0, 1, 500000)},
                    {real(std::numeric_limits<double>::infinity()), single(0.1F), little(0, 4), datetime(0, 0, 0), time(true, 0, 0, 0, 0, 500000), time(false, 34, 22, 59, 59), datetime(2024, 2, 29), text("0.0000000001"), little(0, 8), little(7, 8), text(""), std::nullopt, datetime(1970, 1, 1, 0, 0, 1), time(false, 0, 1, 2, 3)},
                },
            });
        ASSERT_TRUE(res && res->size() == 2U);
        const auto r0 = (*res)[0], r1 = (*res)[1];
        EXPECT_TRUE(r0.at("z").raw_text() == "00000042" && r0.at("z").as<std::uint32_t>() == 42U);
        EXPECT_TRUE(r0.at("dt3").type() == db_value_type::utc_microseconds && !r0.at("dt3").raw_text() && r0.at("dt3").as<std::string>() == "2001-02-03T04:05:06.789000Z");
        EXPECT_EQ(r0.at("dt3").as<utc_microseconds>(), std::chrono::sys_days{std::chrono::year{2001} / 2 / 3} + std::chrono::hours{4} + std::chrono::minutes{5} + std::chrono::seconds{6} + std::chrono::milliseconds{789});
        EXPECT_TRUE(r0.at("t3").raw_text() == "-838:59:59.500" && r0.at("t").raw_text() == "25:00:00" && r0.at("da").raw_text() == "0000-00-00");
        EXPECT_TRUE(r0.at("de").type() == db_value_type::decimal && !r0.at("de").raw_text() && r0.at("de").as<std::string>() == "-1.5000000000");
        EXPECT_TRUE(r0.at("bu").as<std::uint64_t>() == UINT64_MAX && r0.at("b").as<std::int64_t>() == INT64_MIN);
        EXPECT_TRUE(r0.at("bl").type() == db_value_type::bytes && std::ranges::equal(*r0.at("bl").raw_bytes(), as_bytes(std::string_view("\0\xff\x10", 3))));
        EXPECT_TRUE(r0.at("bits").type() == db_value_type::bytes && std::ranges::equal(*r0.at("bits").raw_bytes(), std::array{std::byte{0}, std::byte{0xbc}}));
        EXPECT_TRUE(r0.at("adt").as<std::string>() == "1970-01-01T00:00:01.500000Z" && r0.at("at").raw_text() == "00:00:01.500000");
        EXPECT_THROW((void)r1.at("dd").as<double>(), conversion_error);
        EXPECT_TRUE(r1.at("z").raw_text() == "00000000" && r1.at("dt3").raw_text() == "0000-00-00 00:00:00.000" && r1.at("t3").raw_text() == "-00:00:00.500" && r1.at("t").raw_text() == "838:59:59");
        EXPECT_TRUE(r1.at("da").type() == db_value_type::civil_date && r1.at("da").as<civil_date>() == (std::chrono::year{2024} / 2 / 29));
        EXPECT_TRUE(r1.at("bits").is_null() && r1.at("adt").as<std::string>() == "1970-01-01T00:00:01.000000Z" && r1.at("at").raw_text() == "01:02:03");
    }
    {
        const reply zbin{
            .columns_ = {{.name_ = "f", .type_ = type_float, .flags_ = unsigned_flag | zerofill_flag, .decimals_ = 3, .length_ = 7}, {.name_ = "d", .type_ = type_double, .flags_ = unsigned_flag | zerofill_flag, .decimals_ = 3, .length_ = 7}, {.name_ = "n", .type_ = type_newdecimal, .flags_ = unsigned_flag | zerofill_flag, .decimals_ = 3, .length_ = 8}},
            .binary_rows_ = {{single(1.25F), real(1.25), text("0001.250")}, {std::nullopt, real(0.0), text("0000.000")}},
        };
        const std::vector<column> y_pad{{.name_ = "y", .type_ = type_year, .flags_ = unsigned_flag | zerofill_flag, .length_ = 4}};
        const std::vector<column> y_plain{{.name_ = "y", .type_ = type_year, .flags_ = unsigned_flag, .length_ = 4}};
        peer_type peer({{.rows_ = {"001.250"}}, zbin, zbin, {.rows_ = {"0000"}}, {.columns_ = y_pad, .binary_rows_ = {{little(0, 2)}, {little(2155, 2)}}}, {.rows_ = {"0"}}, {.columns_ = y_plain, .binary_rows_ = {{little(0, 2)}, {little(2026, 2)}}}}, peer_type::after_startup::idle);
        std::optional<db_rows> yp, yu;
        with_scripted_mariadb(peer, [&](const db_executor ex) -> task<void> {
            (void)co_await ex.query("SELECT f, d, n FROM fixed_values");
            const auto r = co_await ex.query("SELECT f, d, n FROM fixed_values");
            EXPECT_TRUE(r.size() == 2U && r[0].at("f").raw_text() == "001.250" && r[0].at("d").raw_text() == "001.250" && r[0].at("n").raw_text() == "0001.250" && r[1].at("f").is_null() && r[1].at("d").raw_text() == "000.000");
            auto st = co_await ex.query_stream("SELECT f, d, n FROM fixed_values WHERE ?", true);
            const auto s0 = co_await st.read();
            EXPECT_TRUE(s0 && s0->at("f").raw_text() == "001.250" && s0->at("d").as<double>() == 1.25);
            const auto s1 = co_await st.read();
            EXPECT_TRUE(s1 && s1->at("f").is_null() && s1->at("d").raw_text() == "000.000");
            EXPECT_FALSE(co_await st.read());
            co_await twice(ex, "SELECT y FROM t", yp);
            co_await twice(ex, "SELECT MIN(y) AS y FROM t", yu);
        });
        ASSERT_TRUE(yp && yu);
        EXPECT_EQ(values(*yp), (std::vector<std::optional<std::string>>{"0000", "2155"}));
        EXPECT_TRUE((*yu)[0].at("y").type() == db_value_type::unsigned_value && (*yu)[0].at("y").as<std::uint16_t>() == 0U && (*yu)[1].at("y").as<std::uint16_t>() == 2026U);
    }
}

TEST(Ruvia, db_mariadb_prepared_cache_errors_eviction_concurrency_and_streaming) {
    using namespace ruvia;
    using namespace mariadb_statement_test;

    // 1. 1295 unsupported prepare falls back to text; 1243 stale retries once; 4025 error stays on statement.
    {
        peer_type peer({{.rows_ = {"a"}}, {.error_ = "Not supported", .code_ = 1295, .sql_state_ = "HY000", .prepare_fails_ = true}, {.rows_ = {"b"}}, {.rows_ = {"c"}}}, peer_type::after_startup::idle);
        const auto out = repeat_query<3>(peer, "SHOW v");
        EXPECT_TRUE(out[0].value_ == "a" && out[1].value_ == "b" && out[2].value_ == "c");
        expect_commands(peer, {"query:SHOW v", "prepare:SHOW v", "query:SHOW v", "query:SHOW v"});
    }
    {
        const reply unknown{.error_ = "Unknown prepared statement handler", .code_ = 1243, .sql_state_ = "HY000"};
        peer_type peer({{.rows_ = {"a"}}, {.rows_ = {"b"}}, unknown, {.rows_ = {"c"}}, unknown, unknown}, peer_type::after_startup::idle);
        const auto out = repeat_query<4>(peer, "SELECT v FROM t");
        EXPECT_TRUE(out[0].value_ == "a" && out[1].value_ == "b" && out[2].value_ == "c" && out[3].error_ == backend_error_code::command_failed);
        expect_commands(peer, {"query:SELECT v FROM t", "prepare:SELECT v FROM t", "execute:1:", "execute:1:", "close:1", "prepare:SELECT v FROM t", "execute:2:", "execute:2:", "close:2", "prepare:SELECT v FROM t", "execute:3:"});
    }
    {
        peer_type peer({{.column_ = "", .affected_rows_ = 1}, {.column_ = "", .error_ = "CONSTRAINT failed", .code_ = 4025, .sql_state_ = "23000"}, {.column_ = "", .affected_rows_ = 1}}, peer_type::after_startup::reaccept);
        std::array<pipeline_test::outcome, 3> out;
        with_scripted_mariadb(peer, [&](const db_executor ex) -> task<void> {
            for (auto& r : out) {
                co_await pipeline_test::execute(ex, "INSERT INTO t (v) VALUES (1)", r);
            }
        });
        EXPECT_TRUE(out[0].affected_rows_ == 1U && out[1].error_ == backend_error_code::command_failed && out[1].sql_state_ == "23000" && out[2].affected_rows_ == 1U && peer.startups() == 1U);
        expect_commands(peer, {"query:INSERT INTO t (v) VALUES (1)", "prepare:INSERT INTO t (v) VALUES (1)", "execute:1:", "execute:1:"});
    }

    // 2. Concurrent arrival falls back to pipelined text; transaction reuses cached handle; 2-conn concurrent binary exec + wide binary stream.
    {
        peer_type peer({{.rows_ = {"a"}}, {.rows_ = {"b"}}, {.rows_ = {"c"}, .hold_ = 1}, {.rows_ = {"d"}, .batch_ = 2}, {.rows_ = {"e"}}}, peer_type::after_startup::idle);
        std::array<pipeline_test::outcome, 5> out;
        with_scripted_mariadb(peer, [&](const db_executor ex) -> task<void> {
            co_await pipeline_test::query(ex, "SELECT v FROM t", out[0]);
            co_await pipeline_test::query(ex, "SELECT v FROM t", out[1]);
            task_group g(ex.worker());
            for (std::size_t i = 2; i < out.size(); ++i) {
                g.spawn(pipeline_test::query(ex, "SELECT v FROM t", out[i]));
            }
            peer.release_hold(1);
            co_await g.join();
        });
        EXPECT_TRUE(out[0].value_ == "a" && out[2].value_ == "c" && out[4].value_ == "e");
        expect_commands(peer, {"query:SELECT v FROM t", "prepare:SELECT v FROM t", "execute:1:", "execute:1:", "query:SELECT v FROM t", "query:SELECT v FROM t"});
    }
    {
        peer_type peer({{.column_ = "", .status_ = 3}, {.rows_ = {"a"}, .status_ = 3}, {.rows_ = {"b"}, .status_ = 3}, {.column_ = ""}}, peer_type::after_startup::idle);
        with_scripted_mariadb(peer, [&](const db_executor ex) -> task<void> {
            co_await ex.in_transaction([](db_transaction& tx) -> task<void> {
                const auto r0 = co_await tx.query("SELECT v FROM t WHERE id = ?", std::int64_t{3});
                const auto r1 = co_await tx.query("SELECT v FROM t WHERE id = ?", std::int64_t{3});
                EXPECT_TRUE(r0.front().at("v").raw_text() == "a" && r1.front().at("v").raw_text() == "b");
                co_await tx.commit();
            });
        });
        expect_commands(peer, {"query:START TRANSACTION", "prepare:SELECT v FROM t WHERE id = ?", "execute:1:i:3", "execute:1:i:3", "query:COMMIT"});
    }
    {
        peer_type peer({{.rows_ = {"warm0"}}, {.rows_ = {"p0"}, .hold_ = 1}, {.rows_ = {"p1"}, .hold_ = 1}, {.rows_ = {"after"}}}, peer_type::after_startup::reaccept, 2);
        std::array<pipeline_test::outcome, 2> warm, par;
        with_scripted_mariadb(peer, [&](const db_executor ex) -> task<void> {
            co_await query_with(ex, "SELECT v FROM t WHERE id = ?", warm[0], std::int64_t{10});
            task_group g(ex.worker());
            g.spawn(query_with(ex, "SELECT v FROM t WHERE id = ?", par[0], std::int64_t{11}));
            g.spawn(query_with(ex, "SELECT v FROM t WHERE id = ?", par[1], std::int64_t{12}));
            (void)co_await sleep_for(ex.worker(), std::chrono::milliseconds(30));
            peer.release_hold(1);
            co_await g.join();
            co_await query_with(ex, "SELECT v FROM t WHERE id = ?", warm[1], std::int64_t{13});
        }, 2);
        EXPECT_TRUE(warm[0].value_ == "warm0" && warm[1].value_ == "after" && peer.maria_queries().empty());
        EXPECT_TRUE((par[0].value_ == "p0" && par[1].value_ == "p1") || (par[0].value_ == "p1" && par[1].value_ == "p0"));
    }
    {
        const std::string wide(600, 'w');
        std::string bin_wide(1, '\xfc');
        bin_wide.append(little(wide.size(), 2)).append(wide);
        peer_type peer({{.columns_ = {{.name_ = "id", .type_ = type_longlong, .length_ = 20}, {.name_ = "payload", .type_ = type_blob, .length_ = 65535}}, .binary_rows_ = {{little(static_cast<std::uint64_t>(-99), 8), bin_wide}, {little(42, 8), text("short")}}}, {.rows_ = {"reused"}}}, peer_type::after_startup::idle);
        pipeline_test::outcome after;
        with_scripted_mariadb(peer, [&](const db_executor ex) -> task<void> {
            auto st = co_await ex.query_stream("SELECT id, payload FROM items WHERE k = ?", std::string_view("alpha"));
            const auto r0 = co_await st.read();
            EXPECT_TRUE(r0 && r0->at("id").as<std::int64_t>() == -99 && r0->at("payload").raw_text() == wide);
            const auto r1 = co_await st.read();
            EXPECT_TRUE(r1 && r1->at("id").as<std::int64_t>() == 42 && r1->at("payload").raw_text() == "short");
            EXPECT_FALSE(co_await st.read());
            co_await pipeline_test::query(ex, "SELECT v FROM after_stream", after);
        });
        EXPECT_TRUE(after.value_ == "reused" && peer.startups() == 1U);
        expect_commands(peer, {"prepare:SELECT id, payload FROM items WHERE k = ?", "execute:1:s:alpha", "close:1", "query:SELECT v FROM after_stream"});
    }

    // 3. LRU eviction (129 statements) vs text-only statements taking 0 cache slots + RETURNING/(SELECT) preparing.
    {
        constexpr std::size_t n = 129;
        peer_type peer(std::vector<reply>(n * 2, reply{.rows_ = {"v"}}), peer_type::after_startup::idle);
        with_scripted_mariadb(peer, [](const db_executor ex) -> task<void> {
            for (std::size_t i = 0; i < n; ++i) {
                const auto sql = "SELECT v FROM t" + std::to_string(i);
                for (int u = 0; u < 2; ++u) {
                    const auto r = co_await ex.query(sql);
                    EXPECT_EQ(r.front().at("v").raw_text(), "v");
                }
            }
        });
        const auto cmds = peer.maria_commands();
        EXPECT_TRUE(cmds.size() == n * 3 + 1 && cmds[cmds.size() - 3] == "close:1" && cmds[cmds.size() - 2] == "prepare:SELECT v FROM t128");
    }
    {
        constexpr std::array<std::string_view, 3> text_only{"/* note */ CALL p()", "/*!100000 SELECT v FROM t */", "LOAD XML INFILE 'x' INTO TABLE t"};
        std::vector<reply> replies(12, reply{.rows_ = {"v"}});
        replies[7] = {.rows_ = {"*"}};
        peer_type peer(std::move(replies), peer_type::after_startup::idle);
        with_scripted_mariadb(peer, [&](const db_executor ex) -> task<void> {
            for (const auto sql : text_only) {
                for (int u = 0; u < 2; ++u) {
                    EXPECT_EQ(first_v(co_await ex.query(sql)), "v");
                }
            }
            for (int u = 0; u < 2; ++u) {
                EXPECT_EQ(first_v(co_await ex.query("INSERT INTO t (v) VALUES (1) RETURNING v")), "v");
            }
            for (int u = 0; u < 3; ++u) {
                EXPECT_EQ(first_v(co_await ex.query("(SELECT v FROM t)")), "v");
            }
        });
        expect_commands(peer, {
                                  "query:/* note */ CALL p()",
                                  "query:/* note */ CALL p()",
                                  "query:/*!100000 SELECT v FROM t */",
                                  "query:/*!100000 SELECT v FROM t */",
                                  "query:LOAD XML INFILE 'x' INTO TABLE t",
                                  "query:LOAD XML INFILE 'x' INTO TABLE t",
                                  "query:INSERT INTO t (v) VALUES (1) RETURNING v",
                                  "query:SELECT @@session_track_system_variables",
                                  "prepare:INSERT INTO t (v) VALUES (1) RETURNING v",
                                  "execute:1:",
                                  "query:(SELECT v FROM t)",
                                  "prepare:(SELECT v FROM t)",
                                  "execute:2:",
                                  "execute:2:",
                              });
    }
    {
        constexpr std::size_t cached = 128, calls = 130;
        std::vector<reply> replies(cached * 2 + calls * 2 + 1 + cached, reply{.rows_ = {"v"}});
        replies[cached * 2 + calls * 2] = {.rows_ = {std::string(server_tracked_list)}};
        peer_type peer(std::move(replies), peer_type::after_startup::idle);
        with_scripted_mariadb(peer, [](const db_executor ex) -> task<void> {
            for (std::size_t i = 0; i < cached; ++i) {
                const auto sql = "SELECT v FROM t" + std::to_string(i);
                (void)co_await ex.query(sql);
                (void)co_await ex.query(sql);
            }
            for (std::size_t i = 0; i < calls; ++i) {
                const auto sql = "CALL p" + std::to_string(i) + "()";
                (void)co_await ex.query(sql);
                (void)co_await ex.query(sql);
            }
            for (std::size_t i = 0; i < cached; ++i) {
                EXPECT_EQ(first_v(co_await ex.query("SELECT v FROM t" + std::to_string(i))), "v");
            }
        });
        const auto cmds = peer.maria_commands();
        EXPECT_EQ(cmds.size(), cached * 3 + calls * 2 + 1 + cached);
        EXPECT_TRUE(std::ranges::none_of(cmds, [](const std::string& c) {
            return c.starts_with("close:");
        }));
        EXPECT_EQ(cmds[cached * 3 + calls * 2], "query:SELECT @@session_track_system_variables");
        EXPECT_EQ(cmds.back(), "execute:128:");
    }

    // 4. CR_NEW_STMT_METADATA shape change (outside & inside tx), mid-row error reset (1690 & 1242), and abandoned 15MB prepare.
    {
        const std::vector<column> one{{.name_ = "v"}}, two{{.name_ = "v"}, {.name_ = "w"}};
        peer_type peer({{.rows_ = {"1"}}, {.columns_ = one, .binary_rows_ = {{text("1")}}}, {.columns_ = two, .binary_rows_ = {{text("2"), text("2")}}}, {.columns_ = two, .binary_rows_ = {{text("3"), text("2")}}}}, peer_type::after_startup::reaccept);
        std::array<pipeline_test::outcome, 4> out;
        with_scripted_mariadb(peer, [&](const db_executor ex) -> task<void> {
            for (auto& r : out) {
                co_await query_with(ex, "SELECT NEXTVAL(s), t.* FROM t", r);
            }
        });
        EXPECT_TRUE(out[0].value_ == "1" && out[1].value_ == "1" && out[2].error_ == backend_error_code::command_failed && out[3].value_ == "3|2" && peer.startups() == 1U);
        expect_commands(peer, {"query:SELECT NEXTVAL(s), t.* FROM t", "prepare:SELECT NEXTVAL(s), t.* FROM t", "execute:1:", "execute:1:", "close:1", "prepare:SELECT NEXTVAL(s), t.* FROM t", "execute:2:"});
    }
    {
        const std::vector<column> one{{.name_ = "v"}}, two{{.name_ = "v"}, {.name_ = "w"}};
        peer_type peer({{.column_ = "", .status_ = 3}, {.rows_ = {"1"}, .status_ = 3}, {.status_ = 3, .columns_ = one, .binary_rows_ = {{text("1")}}}, {.status_ = 3, .columns_ = two, .binary_rows_ = {{text("1"), text("2")}}}, {.column_ = ""}, {.rows_ = {"after"}}}, peer_type::after_startup::reaccept);
        std::optional<std::error_code> failure;
        pipeline_test::outcome after;
        with_scripted_mariadb(peer, [&](const db_executor ex) -> task<void> {
            try {
                co_await ex.in_transaction([](db_transaction& tx) -> task<void> {
                    for (int u = 0; u < 3; ++u) {
                        (void)co_await tx.query("SELECT * FROM t");
                    }
                    co_await tx.commit();
                });
            } catch (const db_error& e) {
                failure = e.code();
            }
            co_await pipeline_test::query(ex, "SELECT * FROM t", after);
        });
        EXPECT_TRUE(failure == backend_error_code::command_failed && after.value_ == "after" && peer.startups() == 1U);
        expect_commands(peer, {"query:START TRANSACTION", "query:SELECT * FROM t", "prepare:SELECT * FROM t", "execute:1:", "execute:1:", "query:ROLLBACK", "close:1", "prepare:SELECT * FROM t", "execute:2:"});
    }
    {
        const reply unknown{.error_ = "Unknown prepared statement handler", .code_ = 1243, .sql_state_ = "HY000"};
        peer_type peer({{.rows_ = {"1"}}, {.rows_ = {"2"}, .error_ = "DOUBLE out of range", .code_ = 1690, .sql_state_ = "22003", .error_after_rows_ = true}, {.rows_ = {"b"}}, {.rows_ = {"b"}}, unknown, {.rows_ = {"b"}}}, peer_type::after_startup::reaccept);
        std::array<pipeline_test::outcome, 5> out;
        with_scripted_mariadb(peer, [&](const db_executor ex) -> task<void> {
            co_await pipeline_test::query(ex, "SELECT v * 3 FROM t", out[0]);
            co_await pipeline_test::query(ex, "SELECT v * 3 FROM t", out[1]);
            for (std::size_t i = 2; i < 5; ++i) {
                co_await pipeline_test::query(ex, "SELECT v FROM u", out[i]);
            }
        });
        EXPECT_TRUE(out[1].error_ == backend_error_code::command_failed && out[1].sql_state_ == "22003" && out[4].value_ == "b" && peer.startups() == 1U);
        expect_commands(peer, {"query:SELECT v * 3 FROM t", "prepare:SELECT v * 3 FROM t", "execute:1:", "reset:1", "query:SELECT v FROM u", "prepare:SELECT v FROM u", "execute:2:", "execute:2:", "close:2", "prepare:SELECT v FROM u", "execute:3:"});
    }
    {
        peer_type peer({{.rows_ = {"1"}}, {.rows_ = {"2"}, .error_ = "Subquery > 1 row", .code_ = 1242, .sql_state_ = "21000", .error_after_rows_ = true}, {.rows_ = {"3"}}, {.rows_ = {"f1"}}, {.rows_ = {"f2"}}}, peer_type::after_startup::reaccept);
        std::array<pipeline_test::outcome, 5> out;
        with_scripted_mariadb(peer, [&](const db_executor ex) -> task<void> {
            co_await pipeline_test::query(ex, "SELECT (SELECT v FROM t)", out[0]);
            co_await pipeline_test::query(ex, "SELECT (SELECT v FROM t)", out[1]);
            task_group g(ex.worker());
            g.spawn(pipeline_test::query(ex, "SELECT (SELECT v FROM t)", out[2]));
            g.spawn(pipeline_test::query(ex, "SELECT v FROM f1", out[3]));
            g.spawn(pipeline_test::query(ex, "SELECT v FROM f2", out[4]));
            co_await g.join();
        });
        EXPECT_TRUE(out[1].error_ == backend_error_code::command_failed && out[1].sql_state_ == "21000" && out[2].value_ == "3" && out[3].value_ == "f1" && out[4].value_ == "f2");
        expect_commands(peer, {"query:SELECT (SELECT v FROM t)", "prepare:SELECT (SELECT v FROM t)", "execute:1:", "reset:1", "execute:1:", "query:SELECT v FROM f1", "query:SELECT v FROM f2"});
    }
    {
        std::string sql("SELECT v FROM t /* ");
        sql.append(std::size_t{15} * 1024 * 1024, 'x').append(" */");
        peer_type peer({{.rows_ = {"text"}}, {.rows_ = {"second"}, .read_hold_ = 1}, {.rows_ = {"third"}}}, peer_type::after_startup::idle);
        std::array<pipeline_test::outcome, 4> out;
        test::run_db_client(peer.config(db_driver::mariadb), {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
            const auto ex = c.executor().with_options({.timeout_ = std::chrono::seconds(20)});
            co_await pipeline_test::query(ex, sql, out[0]);
            stop_source stop;
            task_group first(c.worker()), second(c.worker());
            first.spawn(pipeline_test::query(ex.with_options({.stop_token_ = stop.token()}), sql, out[1]));
            second.spawn(pipeline_test::query(ex, "SELECT v FROM t", out[2]));
            stop.request_stop();
            co_await first.join();
            peer.release_hold(1);
            co_await second.join();
            co_await pipeline_test::query(ex, "SELECT v FROM t", out[3]);
        });
        const auto cmds = peer.maria_commands();
        EXPECT_TRUE(out[0].value_ == "text" && out[1].error_ == backend_error_code::cancelled && out[2].value_ == "second" && out[3].value_ == "third" && peer.startups() == 1U);
        EXPECT_TRUE(cmds.size() == 5U && cmds[1] == "prepare:" + sql && cmds[2] == "query:SELECT v FROM t" && cmds[3] == "prepare:SELECT v FROM t" && cmds[4] == "execute:2:");
    }
}

TEST(Ruvia, db_mariadb_session_tracking_invalidation_charsets_and_call_recheck) {
    using namespace ruvia;
    using namespace mariadb_statement_test;

    // 1. Tracked sql_mode invalidation via SET and via refused rowless query_stream.
    for (const bool via_stream : {false, true}) {
        peer_type peer({{.rows_ = {"0"}}, {.rows_ = {"0"}}, {.column_ = "", .status_ = 514, .tracked_ = {{"sql_mode", "PIPES_AS_CONCAT,NO_BACKSLASH_ESCAPES"}}}, {.rows_ = {"ab"}, .status_ = 514}, {.rows_ = {"ab"}, .status_ = 514}}, peer_type::after_startup::idle);
        bool refused = false;
        with_scripted_mariadb(peer, [&](const db_executor ex) -> task<void> {
            (void)co_await ex.query("SELECT 'a' || 'b' AS v");
            (void)co_await ex.query("SELECT 'a' || 'b' AS v");
            if (via_stream) {
                try {
                    (void)co_await ex.query_stream("SET SESSION sql_mode = 'PIPES_AS_CONCAT,NO_BACKSLASH_ESCAPES'");
                } catch (const std::invalid_argument&) {
                    refused = true;
                }
            } else {
                (void)co_await ex.execute("SET SESSION sql_mode = 'PIPES_AS_CONCAT,NO_BACKSLASH_ESCAPES'");
            }
            EXPECT_EQ(first_v(co_await ex.query("SELECT 'a' || 'b' AS v")), "ab");
            EXPECT_EQ(first_v(co_await ex.query("SELECT 'a' || 'b' AS v")), "ab");
        });
        EXPECT_TRUE(refused == via_stream && peer.startups() == 1U && peer.maria_session_setups() == 1U);
        expect_commands(peer, {"query:SELECT 'a' || 'b' AS v", "prepare:SELECT 'a' || 'b' AS v", "execute:1:", "query:SET SESSION sql_mode = 'PIPES_AS_CONCAT,NO_BACKSLASH_ESCAPES'", "query:SELECT 'a' || 'b' AS v", "close:1", "prepare:SELECT 'a' || 'b' AS v", "execute:2:"});
    }

    // 2. USE & parameterized SET are never cached; tracked change from parameterized SET retires cached handle.
    {
        peer_type peer({{.rows_ = {"a"}}, {.rows_ = {"b"}}, {.column_ = ""}, {.column_ = ""}, {.column_ = ""}, {.column_ = "", .tracked_ = {{"sql_mode", "PIPES_AS_CONCAT"}}}, {.rows_ = {"c"}}, {.rows_ = {"d"}}}, peer_type::after_startup::idle);
        std::array<pipeline_test::outcome, 2> set_out;
        with_scripted_mariadb(peer, [&](const db_executor ex) -> task<void> {
            (void)co_await ex.query("SELECT v FROM t");
            (void)co_await ex.query("SELECT v FROM t");
            (void)co_await ex.execute("USE other");
            (void)co_await ex.execute("USE other");
            co_await execute_with(ex, "SET SESSION sql_mode = ?", set_out[0], std::string_view("STRICT_TRANS_TABLES"));
            co_await execute_with(ex, "SET SESSION sql_mode = ?", set_out[1], std::string_view("PIPES_AS_CONCAT"));
            EXPECT_EQ(first_v(co_await ex.query("SELECT v FROM t")), "c");
            EXPECT_EQ(first_v(co_await ex.query("SELECT v FROM t")), "d");
        });
        expect_commands(peer, {"query:SELECT v FROM t", "prepare:SELECT v FROM t", "execute:1:", "query:USE other", "query:USE other", "prepare:SET SESSION sql_mode = ?", "execute:2:s:STRICT_TRANS_TABLES", "close:2", "prepare:SET SESSION sql_mode = ?", "execute:3:s:PIPES_AS_CONCAT", "close:3", "query:SELECT v FROM t", "close:1", "prepare:SELECT v FROM t", "execute:4:"});
    }

    // 3. Non-utf8mb4 charset runs parameterless as text & parameterized as transient one-shot; utf8mb4 restores caching.
    {
        const std::vector<std::pair<std::string, std::string>> gbk{{"character_set_client", "gbk"}, {"character_set_connection", "gbk"}, {"character_set_results", "gbk"}};
        const std::vector<std::pair<std::string, std::string>> utf8{{"character_set_client", "utf8mb4"}, {"character_set_connection", "utf8mb4"}, {"character_set_results", "utf8mb4"}};
        peer_type peer({{.column_ = "", .tracked_ = gbk}, {.rows_ = {"v"}}, {.rows_ = {"v"}}, {.column_ = "", .tracked_ = utf8}, {.rows_ = {"v"}}, {.rows_ = {"v"}}}, peer_type::after_startup::idle);
        with_scripted_mariadb(peer, [](const db_executor ex) -> task<void> {
            (void)co_await ex.execute("SET NAMES gbk");
            (void)co_await ex.query("SELECT v FROM t");
            (void)co_await ex.query("SELECT v FROM t");
            (void)co_await ex.execute("SET NAMES utf8mb4");
            (void)co_await ex.query("SELECT v FROM t");
            (void)co_await ex.query("SELECT v FROM t");
        });
        expect_commands(peer, {"query:SET NAMES gbk", "query:SELECT v FROM t", "query:SELECT v FROM t", "query:SET NAMES utf8mb4", "query:SELECT v FROM t", "prepare:SELECT v FROM t", "execute:1:"});
    }
    const std::string invalid(
        "a\xff"
        "b");
    for (const auto* var : {"character_set_client", "character_set_connection"}) {
        peer_type peer({{.rows_ = {"a"}}, {.rows_ = {"b"}}, {.column_ = "", .tracked_ = {{var, "gbk"}}}, {.rows_ = {"x"}}, {.rows_ = {"x"}}, {.column_ = "", .tracked_ = {{var, "utf8mb4"}}}, {.rows_ = {"y"}}, {.rows_ = {"y"}}}, peer_type::after_startup::idle);
        with_scripted_mariadb(peer, [&](const db_executor ex) -> task<void> {
            (void)co_await ex.query("SELECT v FROM t");
            (void)co_await ex.query("SELECT v FROM t");
            (void)co_await ex.execute(std::string("SET SESSION ") + var + " = gbk");
            (void)co_await ex.query("SELECT ? AS v", std::string_view(invalid));
            (void)co_await ex.query("SELECT ? AS v", std::string_view(invalid));
            (void)co_await ex.execute(std::string("SET SESSION ") + var + " = utf8mb4");
            (void)co_await ex.query("SELECT ? AS v", std::string_view(invalid));
            (void)co_await ex.query("SELECT ? AS v", std::string_view(invalid));
        });
        expect_commands(peer, {
                                  "query:SELECT v FROM t",
                                  "prepare:SELECT v FROM t",
                                  "execute:1:",
                                  std::string("query:SET SESSION ") + var + " = gbk",
                                  "close:1",
                                  "prepare:SELECT ? AS v",
                                  std::string("execute:2:s:") + invalid,
                                  "close:2",
                                  "prepare:SELECT ? AS v",
                                  std::string("execute:3:s:") + invalid,
                                  "close:3",
                                  std::string("query:SET SESSION ") + var + " = utf8mb4",
                                  "prepare:SELECT ? AS v",
                                  std::string("execute:4:s:") + invalid,
                                  std::string("execute:4:s:") + invalid,
                              });
    }

    // 4. Untracked server / disabled tracking runs text; unrelated variables keep cache; CALL rechecks tracked list.
    {
        peer_type peer(std::vector<reply>(3, reply{.rows_ = {"v"}}), peer_type::after_startup::idle, 1, false);
        const auto out = repeat_query<3>(peer, "SELECT v FROM t");
        EXPECT_TRUE(out[2].value_ == "v" && peer.maria_session_setups() == 0U && peer.maria_commands() == std::vector<std::string>(3, "query:SELECT v FROM t"));
    }
    {
        peer_type peer({{.rows_ = {"v"}}, {.rows_ = {"v"}}, {.column_ = ""}, {.rows_ = {"v"}}, {.rows_ = {"v"}}}, peer_type::after_startup::idle);
        with_scripted_mariadb(peer, [](const db_executor ex) -> task<void> {
            (void)co_await ex.query("SELECT v FROM t");
            (void)co_await ex.query("SELECT v FROM t");
            (void)co_await ex.execute("SET SESSION session_track_system_variables = ''");
            (void)co_await ex.query("SELECT v FROM t");
            (void)co_await ex.query("SELECT v FROM t");
        });
        expect_commands(peer, {"query:SELECT v FROM t", "prepare:SELECT v FROM t", "execute:1:", "query:SET SESSION session_track_system_variables = ''", "query:SELECT v FROM t", "query:SELECT v FROM t"});
    }
    {
        peer_type peer({{.rows_ = {"a"}}, {.rows_ = {"b"}}, {.column_ = "", .affected_rows_ = 1, .tracked_ = {{"last_gtid", "0-1-5"}}}, {.column_ = "", .tracked_ = {{"autocommit", "OFF"}}}, {.rows_ = {"c"}}}, peer_type::after_startup::idle);
        with_scripted_mariadb(peer, [](const db_executor ex) -> task<void> {
            (void)co_await ex.query("SELECT v FROM t");
            (void)co_await ex.query("SELECT v FROM t");
            EXPECT_EQ((co_await ex.execute("INSERT INTO t (v) VALUES ('w')")).affected_rows(), 1U);
            (void)co_await ex.execute("SET autocommit = 0");
            EXPECT_EQ(first_v(co_await ex.query("SELECT v FROM t")), "c");
        });
        expect_commands(peer, {"query:SELECT v FROM t", "prepare:SELECT v FROM t", "execute:1:", "query:INSERT INTO t (v) VALUES ('w')", "query:SET autocommit = 0", "execute:1:"});
    }
    {
        peer_type peer({{.rows_ = {"a"}}, {.rows_ = {"b"}}, {.column_ = ""}, {.rows_ = {std::string(server_tracked_list)}}, {.rows_ = {"c"}}, {.column_ = ""}, {.rows_ = {"time_zone"}}, {.rows_ = {"d"}}, {.rows_ = {"e"}}}, peer_type::after_startup::idle);
        with_scripted_mariadb(peer, [](const db_executor ex) -> task<void> {
            (void)co_await ex.query("SELECT v FROM t");
            (void)co_await ex.query("SELECT v FROM t");
            (void)co_await ex.execute("CALL p()");
            EXPECT_EQ(first_v(co_await ex.query("SELECT v FROM t")), "c");
            (void)co_await ex.execute("CALL p()");
            EXPECT_EQ(first_v(co_await ex.query("SELECT v FROM t")), "d");
            EXPECT_EQ(first_v(co_await ex.query("SELECT v FROM t")), "e");
        });
        expect_commands(peer, {"query:SELECT v FROM t", "prepare:SELECT v FROM t", "execute:1:", "query:CALL p()", "query:SELECT @@session_track_system_variables", "execute:1:", "query:CALL p()", "query:SELECT @@session_track_system_variables", "query:SELECT v FROM t", "query:SELECT v FROM t"});
    }
}
