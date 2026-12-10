#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "backend_client_fixture.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_query.h"
#include "ruvia/db_schema.h"
#include "ruvia/event_loop.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_scope.h"
#include "worker_task_fixture.h"

namespace mariadb_statement_test {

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

[[nodiscard]] inline ruvia::db_config config(peer_type& peer) {
    auto value = peer.config();
    value.driver_ = ruvia::db_driver::mariadb;
    value.username_ = "test";
    return value;
}

[[nodiscard]] inline std::string little(std::uint64_t value, int width) {
    std::string bytes{};
    for (int index = 0; index < width; ++index) {
        bytes.push_back(static_cast<char>((value >> (8 * index)) & 255));
    }
    return bytes;
}

[[nodiscard]] inline std::string real(double value) {
    std::uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return little(bits, 8);
}

[[nodiscard]] inline std::string single(float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return little(bits, 4);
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
inline ruvia::task<void> twice(ruvia::db_executor executor, std::string_view sql, std::optional<ruvia::db_rows>& text, std::optional<ruvia::db_rows>& prepared) {
    text.emplace(co_await executor.query(sql));
    prepared.emplace(co_await executor.query(sql));
}

[[nodiscard]] inline std::vector<std::optional<std::string>> values(const ruvia::db_rows& rows) {
    std::vector<std::optional<std::string>> result{};
    for (std::size_t row = 0; row < rows.size(); ++row) {
        for (std::size_t field = 0; field < rows[row].size(); ++field) {
            result.push_back(rows[row][field].as<std::string>());
        }
    }
    return result;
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

template <typename run_type>
void with_live_mariadb(run_type&& run, std::size_t pool_size = 1) {
    using namespace ruvia;
    const auto* port_text = std::getenv("RUVIA_MARIA_PREPARED_PORT");
    if (port_text == nullptr) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance (database, user and password: ruvia)";
    }
    const std::string_view port_string(port_text);
    std::uint16_t port = 0;
    const auto [end, error] = std::from_chars(port_string.data(), port_string.data() + port_string.size(), port);
    ASSERT_EQ(error, std::errc{});
    ASSERT_EQ(end, port_string.data() + port_string.size());
    ASSERT_NE(port, 0);

    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    const db_config live_config{
        .driver_ = db_driver::mariadb,
        .port_ = port_number(port),
        .username_ = "ruvia",
        .password_ = "ruvia",
        .tls_ = {.mode_ = client_tls_mode::disabled},
        .database_ = "ruvia",
        .pool_size_per_worker_ = pool_size,
    };
    db_client client(attachment.loop(), live_config);
    test::drive_backend_client(attachment, client, std::forward<run_type>(run));
}

}  // namespace mariadb_statement_test

// Parameterized statements prepare and execute in the binary protocol from
// their first use and reuse the cached handle afterwards; parameterless
// statements prepare on their second hit.
TEST(Ruvia, db_mariadb_repeated_statement_runs_prepared_and_reuses_cached_handle) {
    using namespace ruvia;
    using mariadb_statement_test::peer_type;
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({
                       {.rows_ = std::vector<std::string>({std::string("a")})},
                       {.rows_ = std::vector<std::string>({std::string("b")})},
                       {.rows_ = std::vector<std::string>({std::string("c")})},
                       {.rows_ = std::vector<std::string>({std::string("d")})},
                       {.rows_ = std::vector<std::string>({std::string("e")})},
                   }),
        peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), mariadb_statement_test::config(peer));
    std::array<pipeline_test::outcome, 5> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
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
    EXPECT_TRUE((peer.maria_commands() == std::vector<std::string>({
                                              std::string("prepare:SELECT v FROM t WHERE id = ?"),
                                              std::string("execute:1:i:7"),
                                              std::string("execute:1:i:7"),
                                              std::string("execute:1:i:7"),
                                              std::string("query:SELECT v FROM t"),
                                              std::string("prepare:SELECT v FROM t"),
                                              std::string("execute:2:"),
                                          })));
}

// Parameters travel in the binary protocol with their exact native C++ types,
// including unsigned BIGINT.
TEST(Ruvia, db_mariadb_prepared_parameters_keep_their_types) {
    using namespace ruvia;
    using mariadb_statement_test::peer_type;
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("a")})}, {.rows_ = std::vector<std::string>({std::string("b")})}}), peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), mariadb_statement_test::config(peer));
    std::array<std::string, 2> results{std::string(), std::string()};
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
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
    const auto commands = peer.maria_commands();
    ASSERT_EQ(commands.size(), std::size_t{3});
    EXPECT_EQ(commands[0], "prepare:SELECT v FROM t WHERE a = ? AND b = ? AND c = ? AND d <=> ? AND e = ? AND f = ?");
    EXPECT_EQ(commands[1], "execute:1:i:42,s:it's,d:1.5,null,t:1,u:7");
    EXPECT_EQ(commands[2], "execute:1:i:42,s:it's,d:1.5,null,t:1,u:7");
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
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({
                       {.rows_ = std::vector<std::string>({std::string("x")})},
                       {.columns_ = std::vector<ruvia::test::backend_startup_peer::maria_column>({
                            {.name_ = std::string("d"), .type_ = type_double, .decimals_ = not_fixed, .length_ = 22},
                            {.name_ = std::string("f"), .type_ = type_float, .decimals_ = not_fixed, .length_ = 12},
                            {.name_ = std::string("edge"), .type_ = type_double, .decimals_ = not_fixed, .length_ = 22},
                        }),
                           .binary_rows_ = std::vector<std::vector<std::optional<std::string>>>(rows)},
                   }),
        peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), config(peer));
    std::optional<db_rows> text_rows;
    std::optional<db_rows> prepared_rows;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        co_await twice(connected.executor().with_options({.timeout_ = std::chrono::seconds(5)}), "SELECT d, f, edge FROM reals", text_rows, prepared_rows);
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
    const std::vector<column> columns({{.name_ = std::string("dd"), .type_ = type_double, .decimals_ = 6, .length_ = 20}, {.name_ = std::string("fd"), .type_ = type_float, .decimals_ = 3, .length_ = 9}, {.name_ = std::string("z"), .type_ = type_long, .flags_ = unsigned_flag | zerofill_flag, .length_ = 8}, {.name_ = std::string("dt3"), .type_ = type_datetime, .decimals_ = 3, .length_ = 23}, {.name_ = std::string("t3"), .type_ = type_time, .decimals_ = 3, .length_ = 14}, {.name_ = std::string("t"), .type_ = type_time, .length_ = 10}, {.name_ = std::string("da"), .type_ = type_date, .length_ = 10}, {.name_ = std::string("de"), .type_ = type_newdecimal, .decimals_ = 10, .length_ = 32}, {.name_ = std::string("bu"), .type_ = type_longlong, .flags_ = unsigned_flag, .length_ = 20}, {.name_ = std::string("b"), .type_ = type_longlong, .length_ = 20}, {.name_ = std::string("bl"), .type_ = type_blob, .flags_ = 128, .length_ = 65535}, {.name_ = std::string("n"), .type_ = type_double, .decimals_ = not_fixed, .length_ = 22}});
    const std::vector<binary_row> rows({binary_row({std::string(real(1.5)), std::string(single(1.5F)), std::string(little(42, 4)), std::string(datetime(2001, 2, 3, 4, 5, 6, 789000)), std::string(time(true, 34, 22, 59, 59, 500000)), std::string(time(false, 1, 1, 0, 0)), std::string(datetime(0, 0, 0)), std::string(text("-1.5000000000")), std::string(little(18446744073709551615ULL, 8)), std::string(little(static_cast<std::uint64_t>(INT64_MIN), 8)), std::string(text(std::string("\0\xff\x10", 3))), std::nullopt}), binary_row({std::string(real(123456789.125)), std::string(single(0.1F)), std::string(little(0, 4)), std::string(datetime(0, 0, 0)), std::string(time(true, 0, 0, 0, 0, 500000)), std::string(time(false, 34, 22, 59, 59)), std::string(datetime(2024, 2, 29)), std::string(text("0.0000000001")), std::string(little(0, 8)), std::string(little(7, 8)), std::string(text("")), std::string(real(0.1))})});
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("x")})}, {.columns_ = std::vector<ruvia::test::backend_startup_peer::maria_column>(columns), .binary_rows_ = std::vector<std::vector<std::optional<std::string>>>(rows)}}), peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), config(peer));
    std::optional<db_rows> text_rows;
    std::optional<db_rows> prepared_rows;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        co_await twice(connected.executor().with_options({.timeout_ = std::chrono::seconds(5)}), "SELECT * FROM typed", text_rows, prepared_rows);
    });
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
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), config(peer));
    std::optional<db_rows> rows;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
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
    peer_type peer(std::vector<reply>({text_reply, binary_reply, binary_reply, binary_reply}), peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), config(peer));
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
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
    using mariadb_statement_test::peer_type;
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("a")})}, {.error_ = std::string("This command is not supported in the prepared statement protocol yet"), .code_ = 1295, .sql_state_ = std::string("HY000"), .prepare_fails_ = true}, {.rows_ = std::vector<std::string>({std::string("b")})}, {.rows_ = std::vector<std::string>({std::string("c")})}}), peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), mariadb_statement_test::config(peer));
    std::array<pipeline_test::outcome, 3> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        for (auto& result : outcomes) {
            co_await pipeline_test::query(executor, "SHOW v", result);
        }
    });
    EXPECT_TRUE(outcomes[0].value_ == "a");
    EXPECT_TRUE(outcomes[1].value_ == "b");
    EXPECT_TRUE(outcomes[2].value_ == "c");
    EXPECT_TRUE((peer.maria_commands() == std::vector<std::string>({std::string("query:SHOW v"), std::string("prepare:SHOW v"), std::string("query:SHOW v"), std::string("query:SHOW v")})));
}

// A statement the server no longer holds is prepared and run once more; the
// handle it dropped is closed on the server.
TEST(Ruvia, db_mariadb_stale_prepared_statement_is_prepared_again_once) {
    using namespace ruvia;
    using mariadb_statement_test::peer_type;
    const peer_type::maria_reply unknown{.error_ = "Unknown prepared statement handler", .code_ = 1243, .sql_state_ = "HY000"};
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("a")})}, {.rows_ = std::vector<std::string>({std::string("b")})}, unknown, {.rows_ = std::vector<std::string>({std::string("c")})}, unknown, unknown}), peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), mariadb_statement_test::config(peer));
    std::array<pipeline_test::outcome, 4> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        for (auto& result : outcomes) {
            co_await pipeline_test::query(executor, "SELECT v FROM t", result);
        }
    });
    EXPECT_TRUE(outcomes[0].value_ == "a");
    EXPECT_TRUE(outcomes[1].value_ == "b");
    EXPECT_TRUE(outcomes[2].value_ == "c");
    // Stale again on its retry: the error reaches the caller.
    EXPECT_TRUE(outcomes[3].error_ == backend_error_code::command_failed);
    EXPECT_TRUE((peer.maria_commands() == std::vector<std::string>({std::string("query:SELECT v FROM t"), std::string("prepare:SELECT v FROM t"), std::string("execute:1:"), std::string("execute:1:"), std::string("close:1"), std::string("prepare:SELECT v FROM t"), std::string("execute:2:"), std::string("execute:2:"), std::string("close:2"), std::string("prepare:SELECT v FROM t"), std::string("execute:3:")})));
}

// A cached statement alone on its connection runs prepared; the statements
// arriving while it runs wait for its response, then go out together as
// pipelined text, since the binary protocol cannot share the connection. The
// peer holds the prepared execution's response until the others have
// arrived, so the first is still running when they do.
TEST(Ruvia, db_mariadb_cached_statements_arriving_together_run_as_pipelined_text) {
    using namespace ruvia;
    using mariadb_statement_test::peer_type;
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("a")})}, {.rows_ = std::vector<std::string>({std::string("b")})}, {.rows_ = std::vector<std::string>({std::string("c")}), .hold_ = 1}, {.rows_ = std::vector<std::string>({std::string("d")}), .batch_ = 2}, {.rows_ = std::vector<std::string>({std::string("e")})}}), peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), mariadb_statement_test::config(peer));
    std::array<pipeline_test::outcome, 5> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[0]);
        co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[1]);
        task_scope together(connected.worker());
        for (std::size_t index = 2; index < outcomes.size(); ++index) {
            together.spawn(pipeline_test::query(executor, "SELECT v FROM t", outcomes[index]));
        }
        peer.release_hold(1);
        co_await together.join();
    });
    for (std::size_t index = 0; index < outcomes.size(); ++index) {
        EXPECT_TRUE(outcomes[index].value_ == std::string(1, static_cast<char>('a' + index)));
    }
    EXPECT_TRUE((peer.maria_commands() == std::vector<std::string>({std::string("query:SELECT v FROM t"), std::string("prepare:SELECT v FROM t"), std::string("execute:1:"), std::string("execute:1:"), std::string("query:SELECT v FROM t"), std::string("query:SELECT v FROM t")})));
}

// Inside a transaction a parameterized statement prepares on its first use and
// reuses the cached handle on subsequent executions.
TEST(Ruvia, db_mariadb_transaction_statement_runs_prepared_and_reuses_handle) {
    using namespace ruvia;
    using mariadb_statement_test::peer_type;
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.column_ = std::string(""), .status_ = 3}, {.rows_ = std::vector<std::string>({std::string("a")}), .status_ = 3}, {.rows_ = std::vector<std::string>({std::string("b")}), .status_ = 3}, {.column_ = std::string("")}}), peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), mariadb_statement_test::config(peer));
    std::array<std::string, 2> results{std::string(), std::string()};
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        co_await connected.executor().with_options({.timeout_ = std::chrono::seconds(5)}).in_transaction([&](db_transaction& transaction) -> task<void> {
            for (auto& result : results) {
                const auto rows = co_await transaction.query("SELECT v FROM t WHERE id = ?", std::int64_t{3});
                result = std::string(rows.front().at("v").raw_text().value_or(""));
            }
            co_await transaction.commit();
        });
    });
    EXPECT_TRUE(results[0] == "a");
    EXPECT_TRUE(results[1] == "b");
    EXPECT_TRUE((peer.maria_commands() == std::vector<std::string>({std::string("query:START TRANSACTION"), std::string("prepare:SELECT v FROM t WHERE id = ?"), std::string("execute:1:i:3"), std::string("execute:1:i:3"), std::string("query:COMMIT")})));
}

// The least recently used statement is closed on the server when a new one
// needs its room.
TEST(Ruvia, db_mariadb_least_recently_used_prepared_statement_is_closed_for_a_new_one) {
    using namespace ruvia;
    using mariadb_statement_test::peer_type;
    constexpr std::size_t statements = 129;
    std::vector<peer_type::maria_reply> replies(statements * 2, peer_type::maria_reply{.rows_ = std::vector<std::string>({std::string("v")})});
    peer_type peer(std::move(replies), peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), mariadb_statement_test::config(peer));
    std::size_t failures = 0;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        for (std::size_t index = 0; index < statements; ++index) {
            const auto sql = "SELECT v FROM t" + std::string(std::to_string(index));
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
    using mariadb_statement_test::peer_type;
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.column_ = std::string(""), .affected_rows_ = 1}, {.column_ = std::string(""), .error_ = std::string("CONSTRAINT `t.v` failed for `db`.`t`"), .code_ = 4025, .sql_state_ = std::string("23000")}, {.column_ = std::string(""), .affected_rows_ = 1}}), peer_type::after_startup::reaccept);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), mariadb_statement_test::config(peer));
    std::array<pipeline_test::outcome, 3> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        for (auto& result : outcomes) {
            co_await pipeline_test::execute(executor, "INSERT INTO t (v) VALUES (1)", result);
        }
    });
    EXPECT_EQ(outcomes[0].affected_rows_, std::uint64_t{1});
    EXPECT_TRUE(outcomes[1].error_ == backend_error_code::command_failed);
    EXPECT_TRUE(outcomes[1].sql_state_ == "23000");
    EXPECT_EQ(outcomes[2].affected_rows_, std::uint64_t{1});
    EXPECT_TRUE((peer.maria_commands() == std::vector<std::string>({std::string("query:INSERT INTO t (v) VALUES (1)"), std::string("prepare:INSERT INTO t (v) VALUES (1)"), std::string("execute:1:"), std::string("execute:1:")})));
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

// Negative signed integers, INT64_MIN, unsigned BIGINT up to UINT64_MAX,
// negative and signed-zero doubles, and strings with embedded NUL bytes all
// execute natively in the binary protocol keyed by parameter type.
TEST(Ruvia, db_mariadb_all_parameter_types_and_edge_values_execute_in_binary_protocol) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    constexpr std::string_view sql = "SELECT v FROM t WHERE a = ?";
    peer_type peer(std::vector<reply>(9, reply{.rows_ = std::vector<std::string>({std::string("v")})}), peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), config(peer));
    std::array<pipeline_test::outcome, 9> outcomes;
    const std::string with_nul("a\0b", 3);
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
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
    EXPECT_TRUE((peer.maria_commands() == std::vector<std::string>({
                                              std::string("prepare:SELECT v FROM t WHERE a = ?"),
                                              std::string("execute:1:i:5"),
                                              std::string("execute:1:i:-1"),
                                              std::string("execute:1:i:-9223372036854775808"),
                                              std::string("prepare:SELECT v FROM t WHERE a = ?"),
                                              std::string("execute:2:u:18446744073709551615"),
                                              std::string("execute:2:u:7"),
                                              std::string("prepare:SELECT v FROM t WHERE a = ?"),
                                              std::string("execute:3:d:1.5"),
                                              std::string("execute:3:d:-2.5"),
                                              std::string("execute:3:d:-0"),
                                              std::string("prepare:SELECT v FROM t WHERE a = ?"),
                                              std::string("execute:4:s:") + with_nul,
                                          })));
}

TEST(Ruvia, db_mariadb_live_prepared_affected_rows_and_empty_selects) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        (void)co_await db.execute("CREATE TEMPORARY TABLE prepared_affected_rows (id INT PRIMARY KEY, v INT NOT NULL)");
        (void)co_await db.execute("INSERT INTO prepared_affected_rows VALUES (1, 7), (2, 8)");

        // MariaDB reports changed, not matched, rows without CLIENT_FOUND_ROWS.
        constexpr std::string_view update = "UPDATE prepared_affected_rows SET v = ? WHERE id >= ?";
        EXPECT_EQ((co_await db.execute(update, 8, 1)).affected_rows(), 1U);
        EXPECT_EQ((co_await db.execute(update, 8, 1)).affected_rows(), 0U);
        EXPECT_EQ((co_await db.execute(update, 8, 3)).affected_rows(), 0U);

        constexpr std::string_view upsert = "INSERT INTO prepared_affected_rows VALUES (?, ?) ON DUPLICATE KEY UPDATE v = VALUES(v)";
        EXPECT_EQ((co_await db.execute(upsert, 3, 9)).affected_rows(), 1U);
        EXPECT_EQ((co_await db.execute(upsert, 3, 8)).affected_rows(), 2U);
        EXPECT_EQ((co_await db.execute(upsert, 3, 8)).affected_rows(), 0U);

        constexpr std::string_view select = "SELECT id, v FROM prepared_affected_rows WHERE id = ?";
        const auto empty = co_await db.query(select, 4);
        EXPECT_TRUE(empty.empty());
        constexpr std::array<std::string_view, 2> names{"id", "v"};
        EXPECT_TRUE(std::ranges::equal(empty.column_names(), names));
        for (const auto id : {4, 3}) {
            SCOPED_TRACE(id);
            try {
                (void)co_await db.execute(select, id);
                ADD_FAILURE() << "execute() accepted a SELECT result set";
            } catch (const std::invalid_argument&) {
            }
        }
        try {
            (void)co_await db.query(update, 8, 3);
            ADD_FAILURE() << "query() accepted an UPDATE without a result set";
        } catch (const std::invalid_argument&) {
        }

        // The temporary table also ensures these results came from the same session.
        EXPECT_EQ((co_await db.execute(update, 10, 3)).affected_rows(), 1U);
        const auto rows = co_await db.query(select, 3);
        EXPECT_EQ(mariadb_statement_test::values(rows), (std::vector<std::optional<std::string>>{"3", "10"}));
        const auto status = co_await db.query("SHOW SESSION STATUS WHERE Variable_name IN ('Com_stmt_execute', 'Com_stmt_prepare')");
        EXPECT_EQ(mariadb_statement_test::values(status), (std::vector<std::optional<std::string>>{"Com_stmt_execute", "12", "Com_stmt_prepare", "3"}));

        (void)co_await db.execute("CREATE TEMPORARY TABLE insert_metadata (id INT AUTO_INCREMENT PRIMARY KEY, v INT NOT NULL) AUTO_INCREMENT=40");
        const auto text_insert = co_await db.execute("INSERT INTO insert_metadata (v) VALUES (20), (21)");
        EXPECT_EQ(text_insert.affected_rows(), 2U);
        EXPECT_EQ(text_insert.last_insert_id(), 40U);
        const auto prepared_insert = co_await db.execute("INSERT INTO insert_metadata (v) VALUES (?)", 22);
        EXPECT_EQ(prepared_insert.affected_rows(), 1U);
        EXPECT_EQ(prepared_insert.last_insert_id(), 42U);
    });
}

TEST(Ruvia, db_mariadb_live_cached_prepared_select_refreshes_metadata_after_ddl) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        const auto table = test::isolated_name("prepared_reparse");
        const auto select = "SELECT t.id AS item_id, t.* FROM " + table + " AS t WHERE t.id >= ? ORDER BY t.id";
        const auto drop_table = "DROP TABLE IF EXISTS " + table;
        (void)co_await db.execute(drop_table);
        (void)co_await db.execute("CREATE TABLE " + table + " (id INT PRIMARY KEY, amount INT NULL)");

        std::exception_ptr failure;
        try {
            (void)co_await db.execute("INSERT INTO " + table + " VALUES (1, 42), (2, NULL)");
            constexpr std::array<std::string_view, 3> initial_names{"item_id", "id", "amount"};
            constexpr std::array<std::string_view, 4> added_names{"item_id", "id", "note", "amount"};
            constexpr std::array<std::string_view, 4> retyped_names{"item_id", "id", "note", "quantity"};
            constexpr std::array<std::string_view, 3> final_names{"item_id", "id", "quantity"};
            constexpr auto large_quantity = std::uint64_t{1} << 63;
            const auto check_rows = [&](const db_rows& rows, std::span<const std::string_view> names, db_value_type amount_type, auto expected_amount) {
                const auto actual_names = rows.column_names();
                ASSERT_EQ(actual_names.size(), names.size());
                for (std::size_t i = 0; i < names.size(); ++i) {
                    ASSERT_EQ(actual_names[i], names[i]) << "column " << i;
                }
                ASSERT_EQ(rows.size(), 2U);
                EXPECT_EQ(rows[0].at("item_id").as<int>(), 1);
                EXPECT_EQ(rows[1].at("item_id").as<int>(), 2);
                if (names.size() == added_names.size()) {
                    EXPECT_EQ(rows[0].at("note").raw_text(), "ready");
                    EXPECT_TRUE(rows[1].at("note").is_null());
                }
                const auto amount = names.back();
                EXPECT_EQ(rows[0].at(amount).type(), amount_type);
                EXPECT_EQ(rows[0].at(amount).as<decltype(expected_amount)>(), expected_amount);
                EXPECT_TRUE(rows[1].at(amount).is_null());
            };

            const auto expect_width_change = [&]() -> task<void> {
                try {
                    (void)co_await db.query(select, 1);
                    ADD_FAILURE() << "The cached statement accepted a different column count";
                } catch (const db_error& error) {
                    EXPECT_EQ(error.code(), backend_error_code::command_failed);
                    EXPECT_EQ(error.vendor_code(), 2057);  // CR_NEW_STMT_METADATA
                }
            };
            const auto session_before = co_await db.query("SELECT CONNECTION_ID() AS session_id");
            check_rows(co_await db.query(select, 1), initial_names, db_value_type::signed_value, 42);

            // Keep the prepared handle on one session without a transaction
            // or a DDL-blocking metadata lock between calls.
            (void)co_await db.execute("ALTER TABLE " + table + " ADD COLUMN note VARCHAR(12) NULL AFTER id");
            (void)co_await db.execute("UPDATE " + table + " SET note = 'ready' WHERE id = 1");
            co_await expect_width_change();
            const auto added = co_await db.query(select, 1);
            check_rows(added, added_names, db_value_type::signed_value, 42);

            const auto before = co_await db.query(
                "SHOW STATUS WHERE Variable_name IN ('Com_stmt_execute', 'Com_stmt_prepare', 'Com_stmt_reprepare')");
            (void)co_await db.execute("ALTER TABLE " + table + " CHANGE COLUMN amount quantity BIGINT UNSIGNED NULL");
            (void)co_await db.execute("UPDATE " + table + " SET quantity = 9223372036854775808 WHERE id = 1");
            for (int use = 0; use < 3; ++use) {
                SCOPED_TRACE(use);
                check_rows(co_await db.query(select, 1), retyped_names, db_value_type::unsigned_value, large_quantity);
            }
            const auto after = co_await db.query(
                "SHOW SESSION STATUS WHERE Variable_name IN ('Com_stmt_execute', 'Com_stmt_prepare', 'Com_stmt_reprepare')");
            // MariaDB counts the automatic reprepare in both totals: three
            // client executions without replay and only one new client prepare.
            EXPECT_EQ(after[0].at("Value").as<int>(), before[0].at("Value").as<int>().value() + 4);
            EXPECT_EQ(after[1].at("Value").as<int>(), before[1].at("Value").as<int>().value() + 2);
            EXPECT_EQ(after[2].at("Value").as<int>(), before[2].at("Value").as<int>().value() + 1);
            check_rows(added, added_names, db_value_type::signed_value, 42);

            (void)co_await db.execute("ALTER TABLE " + table + " DROP COLUMN note");
            co_await expect_width_change();
            check_rows(co_await db.query(select, 1), final_names, db_value_type::unsigned_value, large_quantity);
            const auto session_after = co_await db.query("SELECT CONNECTION_ID() AS session_id");
            EXPECT_EQ(session_after[0].at("session_id").as<std::uint64_t>(), session_before[0].at("session_id").as<std::uint64_t>());
        } catch (...) {
            failure = std::current_exception();
        }
        (void)co_await db.execute(drop_table);
        if (failure != nullptr) {
            std::rethrow_exception(failure);
        }
    });
}

TEST(Ruvia, db_mariadb_live_cached_prepared_select_refreshes_types_without_renaming_aliases) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        const auto table = test::isolated_name("prepared_retype");
        const auto drop_table = "DROP TABLE IF EXISTS " + table;
        const auto select =
            "SELECT amount AS item, real_value AS fraction, data_value AS payload, instant AS moment, padded AS padded_item "
            "FROM " +
            table + " WHERE id >= ? ORDER BY id";
        (void)co_await db.execute(drop_table);
        (void)co_await db.execute(
            "CREATE TABLE " + table + " (id INT PRIMARY KEY, amount INT, real_value DECIMAL(8,3), data_value VARCHAR(12), instant DATETIME, padded INT)");

        std::exception_ptr failure;
        try {
            (void)co_await db.execute(
                "INSERT INTO " + table + " VALUES (1, 42, 1.250, 'hello', '2024-02-29 12:03:04', 42), (2, NULL, NULL, NULL, NULL, NULL)");
            const auto check_rows = [](const db_rows& rows, bool retyped) {
                constexpr std::array<std::string_view, 5> names{"item", "fraction", "payload", "moment", "padded_item"};
                ASSERT_TRUE(std::ranges::equal(rows.column_names(), names));
                ASSERT_EQ(rows.size(), 2U);
                const auto row = rows[0];
                EXPECT_EQ(row.at("item").type(), retyped ? db_value_type::unsigned_value : db_value_type::signed_value);
                EXPECT_EQ(row.at("item").as<std::uint64_t>(), retyped ? std::uint64_t{1} << 63 : 42U);
                EXPECT_EQ(row.at("fraction").type(), retyped ? db_value_type::double_ : db_value_type::decimal);
                EXPECT_EQ(row.at("fraction").as<double>(), 1.25);
                EXPECT_EQ(row.at("payload").type(), retyped ? db_value_type::bytes : db_value_type::string);
                if (retyped) {
                    EXPECT_FALSE(row.at("payload").raw_text().has_value());
                    EXPECT_TRUE(row.at("payload").raw_bytes() && std::ranges::equal(*row.at("payload").raw_bytes(), as_bytes(std::string_view("hello"))));
                } else {
                    EXPECT_EQ(row.at("payload").raw_text(), "hello");
                }
                EXPECT_EQ(row.at("moment").type(), db_value_type::utc_microseconds);
                EXPECT_FALSE(row.at("moment").raw_text().has_value());
                EXPECT_EQ(row.at("moment").as<std::string>(), retyped ? "2024-02-29T12:03:04.123000Z" : "2024-02-29T12:03:04.000000Z");
                EXPECT_EQ(row.at("padded_item").type(), retyped ? db_value_type::string : db_value_type::signed_value);
                EXPECT_EQ(row.at("padded_item").as<std::string>(), retyped ? "00042" : "42");
                for (const auto name : names) {
                    EXPECT_TRUE(rows[1].at(name).is_null()) << name;
                }
            };
            check_rows(co_await db.query(select, 1), false);
            const auto before = co_await db.query(
                "SHOW STATUS WHERE Variable_name IN ('Com_stmt_prepare', 'Com_stmt_reprepare', 'Resultset_metadata_skipped')");
            (void)co_await db.execute(
                "ALTER TABLE " + table +
                " MODIFY amount BIGINT UNSIGNED, MODIFY real_value DOUBLE, MODIFY data_value VARBINARY(12), "
                "MODIFY instant DATETIME(6), MODIFY padded INT(5) ZEROFILL");
            (void)co_await db.execute("UPDATE " + table + " SET amount = 9223372036854775808, instant = '2024-02-29 12:03:04.123000' WHERE id = 1");
            for (int use = 0; use < 3; ++use) {
                SCOPED_TRACE(use);
                check_rows(co_await db.query(select, 1), true);
            }
            const auto after = co_await db.query(
                "SHOW SESSION STATUS WHERE Variable_name IN ('Com_stmt_prepare', 'Com_stmt_reprepare', 'Resultset_metadata_skipped')");
            // The only prepare is the server's automatic reprepare. The
            // following executions reuse it with omitted result metadata.
            EXPECT_EQ(after[0].at("Value").as<int>(), before[0].at("Value").as<int>().value() + 1);
            EXPECT_EQ(after[1].at("Value").as<int>(), before[1].at("Value").as<int>().value() + 1);
            EXPECT_GE(after[2].at("Value").as<int>(), before[2].at("Value").as<int>().value() + 2);
        } catch (...) {
            failure = std::current_exception();
        }
        (void)co_await db.execute(drop_table);
        if (failure != nullptr) {
            std::rethrow_exception(failure);
        }
    });
}

TEST(Ruvia, db_mariadb_live_prepared_pipeline_orders_nullable_aliases_like_transactions) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE prepared_pipeline_order (id INT PRIMARY KEY, tier INT, score INT) ENGINE=InnoDB");
        (void)co_await db.execute(
            "INSERT INTO prepared_pipeline_order VALUES (1, NULL, 10), (2, 1, 7), (3, 1, NULL), (4, NULL, NULL), (5, 1, 7), (6, 2, 99)");
        const auto make_page = [](int first_id) {
            const auto id = db_expr::column("id");
            db_query page;
            page.select({id.as("item_id"), db_expr::column("tier").as("bucket"), db_expr::column("score").as("rank_score")})
                .from("prepared_pipeline_order")
                .where(id >= first_id)
                .order_by(db_expr::column("bucket"), order_direction::asc, db_nulls_order::last)
                .add_order_by(db_expr::column("rank_score"), order_direction::desc, db_nulls_order::first)
                .add_order_by(id)
                .limit(5);
            return page;
        };
        struct ranked_row final {
            int id_;
            std::optional<int> bucket_;
            std::optional<int> score_;
        };
        constexpr std::array<ranked_row, 5> all{{{3, 1, {}}, {2, 1, 7}, {5, 1, 7}, {6, 2, 99}, {4, {}, {}}}};
        constexpr std::array<ranked_row, 4> tail{{{3, 1, {}}, {5, 1, 7}, {6, 2, 99}, {4, {}, {}}}};
        const auto expect_page = [](const db_rows& rows, std::span<const ranked_row> expected) {
            constexpr std::array<std::string_view, 3> columns{"item_id", "bucket", "rank_score"};
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), columns));
            ASSERT_EQ(rows.size(), expected.size());
            for (std::size_t i = 0; i < expected.size(); ++i) {
                SCOPED_TRACE(i);
                EXPECT_EQ(rows[i].at("item_id").as<int>(), expected[i].id_);
                EXPECT_EQ(rows[i].at("bucket").as<int>(), expected[i].bucket_);
                EXPECT_EQ(rows[i].at("rank_score").as<int>(), expected[i].score_);
            }
        };
        constexpr std::string_view insert = "INSERT INTO prepared_pipeline_order VALUES (?, ?, ?)";
        const auto duplicate = [insert](auto commands) -> task<void> {
            try {
                (void)co_await commands.execute(insert, 2, 9, 9);
                ADD_FAILURE() << "MariaDB accepted a duplicate primary key";
            } catch (const db_error& error) {
                EXPECT_EQ(error.code(), backend_error_code::command_failed);
                EXPECT_EQ(error.vendor_code(), 1062);
                EXPECT_EQ(error.sqlstate(), "23000");
            }
        };
        const auto first_page = make_page(1);
        const auto tail_page = make_page(3);
        const auto before = co_await db.query("SHOW SESSION STATUS LIKE 'Com_stmt_execute'");
        // Prime the prepared handles before joining the shared lane concurrently.
        expect_page(co_await db.query(first_page), all);
        co_await duplicate(db);
        const auto collect = [&](const db_query& page, std::span<const ranked_row> expected) -> task<void> {
            expect_page(co_await db.query(page), expected);
        };
        task_scope queries(connected.worker());
        queries.spawn(collect(first_page, all));
        queries.spawn(duplicate(db));
        queries.spawn(collect(tail_page, tail));
        co_await queries.join();
        const auto after = co_await db.query("SHOW SESSION STATUS WHERE Variable_name = 'Com_stmt_execute'");
        EXPECT_EQ(after[0].at("Value").as<int>(), before[0].at("Value").as<int>().value() + 5);

        co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
            expect_page(co_await tx.query(first_page), all);
            expect_page(co_await tx.query(tail_page), tail);
            EXPECT_EQ((co_await tx.execute(insert, 7, 0, nullptr)).affected_rows(), 1U);
            constexpr std::array<ranked_row, 5> staged{{{7, 0, {}}, {3, 1, {}}, {2, 1, 7}, {5, 1, 7}, {6, 2, 99}}};
            expect_page(co_await tx.query(first_page), staged);
            co_await tx.rollback();
        });
        // The temporary table survives the successful rollback, but its staged row does not.
        expect_page(co_await db.query(first_page), all);

        // A direct error without a savepoint rolls back the transaction
        // before the connection returns to the shared lane.
        constexpr std::string_view session = "SELECT @@in_transaction AS in_tx WHERE ? = 1";
        co_await db.in_transaction([&](db_transaction& failed) -> task<void> {
            EXPECT_EQ((co_await failed.execute(insert, 7, 0, nullptr)).affected_rows(), 1U);
            co_await duplicate(failed.with_options({}));
            EXPECT_FALSE(failed.active());
            if (failed.active()) {
                co_await failed.rollback();
            }
        });
        const auto recovered = co_await db.query(session, 1);
        EXPECT_EQ(recovered[0].at("in_tx").as<int>(), 0);
        expect_page(co_await db.query(first_page), all);
    });
}

TEST(Ruvia, db_mariadb_live_prepared_cancellation_retires_session_after_transaction) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        // Hold the second lease throughout so session identity is meaningful
        // on both sides of the cancellation.
        co_await db.in_transaction([&](db_transaction& observer) -> task<void> {
            constexpr std::string_view session = "SELECT CONNECTION_ID() AS id, @@in_transaction AS in_tx, @@autocommit AS autocommit WHERE ? = 1";
            for (const bool exclusive : {false, true}) {
                SCOPED_TRACE(exclusive ? "exclusive" : "shared");
                std::uint64_t id = 0;
                const auto observe_session = [&](bool blocked) -> task<bool> {
                    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
                    do {
                        const auto rows = co_await observer.query("SELECT STATE FROM information_schema.PROCESSLIST WHERE ID = ?", id);
                        if (blocked ? !rows.empty() && rows[0].at("STATE").raw_text() == "User lock" : rows.empty()) {
                            co_return true;
                        }
                        (void)co_await sleep_for(connected.worker(), std::chrono::milliseconds(10));
                    } while (std::chrono::steady_clock::now() < deadline);
                    co_return false;
                };
                const auto wait = [](std::string gate_name, auto commands) -> task<void> {
                    try {
                        // Only a cancellation should end the wait in this test.
                        (void)co_await commands.query("SELECT GET_LOCK(?, 25)", gate_name);
                        ADD_FAILURE() << "The blocked MariaDB query completed without cancellation";
                    } catch (const db_error& error) {
                        EXPECT_EQ(error.code(), backend_error_code::cancelled);
                    }
                };
                bool entered = false;
                std::string gate;
                if (exclusive) {
                    co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
                        const auto before = co_await tx.query(session, 1);
                        id = before[0].at("id").as<std::uint64_t>().value();
                        EXPECT_EQ(before[0].at("in_tx").as<int>(), 1);
                        gate = "ruvia_prepared_cancel_" + std::to_string(id);
                        const auto locked = co_await observer.query("SELECT GET_LOCK(?, 0) AS acquired", gate);
                        EXPECT_EQ(locked[0].at("acquired").as<int>(), 1);
                        stop_source stop;
                        task_scope pending(connected.worker());
                        pending.spawn(wait(gate, tx.with_options({.stop_token_ = stop.token()})));
                        entered = co_await observe_session(true);
                        EXPECT_TRUE(entered) << "The prepared statement never reached the server lock wait";
                        stop.request_stop();
                        co_await pending.join();
                        EXPECT_FALSE(tx.active());
                        if (tx.active()) {
                            co_await tx.rollback();
                        }
                    });
                } else {
                    co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
                        const auto before = co_await tx.query(session, 1);
                        id = before[0].at("id").as<std::uint64_t>().value();
                        EXPECT_EQ(before[0].at("in_tx").as<int>(), 1);
                        co_await tx.commit();
                    });
                    gate = "ruvia_prepared_cancel_" + std::to_string(id);
                    const auto locked = co_await observer.query("SELECT GET_LOCK(?, 0) AS acquired", gate);
                    EXPECT_EQ(locked[0].at("acquired").as<int>(), 1);
                    stop_source stop;
                    task_scope pending(connected.worker());
                    pending.spawn(wait(gate, db.with_options({.stop_token_ = stop.token()})));
                    entered = co_await observe_session(true);
                    EXPECT_TRUE(entered) << "The prepared statement never reached the server lock wait";
                    stop.request_stop();
                    co_await pending.join();
                }
                const auto released = co_await observer.query("SELECT RELEASE_LOCK(?) AS released", gate);
                EXPECT_EQ(released[0].at("released").as<int>(), 1);
                if (!entered) {
                    co_await observer.rollback();
                    co_return;
                }
                EXPECT_TRUE(co_await observe_session(false));
                const auto after = co_await db.query(session, 1);
                EXPECT_NE(after[0].at("id").as<std::uint64_t>(), id);
                EXPECT_EQ(after[0].at("in_tx").as<int>(), 0);
                EXPECT_EQ(after[0].at("autocommit").as<int>(), 1);
            }
            co_await observer.rollback();
        });
    }, 2);
}

TEST(Ruvia, db_mariadb_live_prepared_retry_after_nested_savepoint_constraint_failure) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE prepared_savepoint_rows ("
            "id BIGINT UNSIGNED PRIMARY KEY, payload VARCHAR(32) NOT NULL CHECK (CHAR_LENGTH(payload) > 0)) ENGINE=InnoDB");
        constexpr fixed_string insert = "INSERT INTO prepared_savepoint_rows VALUES (?, ?)";
        constexpr std::string_view select = "SELECT id, payload FROM prepared_savepoint_rows ORDER BY id";
        constexpr auto scratch_id = std::numeric_limits<std::uint64_t>::max();
        constexpr auto retry_id = scratch_id - 1;

        co_await db.in_transaction([&](db_transaction& transaction) -> task<void> {
            (void)co_await transaction.execute<insert>(std::uint64_t{1}, std::string_view("original"));
            co_await transaction.savepoint("batch");
            (void)co_await transaction.execute<insert>(std::uint64_t{2}, std::string_view("staged"));
            try {
                co_await transaction.in_savepoint("attempt", [&]() -> task<void> {
                    (void)co_await transaction.execute<insert>(scratch_id, std::string_view("discarded"));
                    (void)co_await transaction.execute<insert>(retry_id, std::string_view{});
                });
                ADD_FAILURE() << "MariaDB accepted a row violating the CHECK constraint";
            } catch (const db_error& error) {
                EXPECT_EQ(error.code(), backend_error_code::command_failed);
                EXPECT_EQ(error.vendor_code(), 4025);
                EXPECT_EQ(error.sqlstate(), "23000");
            }

            const auto recovered = co_await transaction.query(select);
            EXPECT_EQ(mariadb_statement_test::values(recovered), (std::vector<std::optional<std::string>>{"1", "original", "2", "staged"}));

            // The failed scope rolls back its writes without discarding the outer savepoint.
            co_await transaction.rollback_to_savepoint("batch");
            EXPECT_EQ((co_await transaction.execute<insert>(retry_id, std::string_view("retried"))).affected_rows(), 1U);
            co_await transaction.release_savepoint("batch");
            co_await transaction.commit();
        });

        // The temporary table proves the pool returned the same connection.
        // The counters show both savepoints were released and the prepared handle stayed cached.
        EXPECT_EQ((co_await db.execute<insert>(scratch_id, std::string_view("pooled"))).affected_rows(), 1U);
        const auto status = co_await db.query(
            "SHOW SESSION STATUS WHERE Variable_name IN ('Com_release_savepoint', 'Com_stmt_execute', 'Com_stmt_prepare')");
        EXPECT_EQ(mariadb_statement_test::values(status), (std::vector<std::optional<std::string>>{"Com_release_savepoint", "2", "Com_stmt_execute", "6", "Com_stmt_prepare", "1"}));
        const auto committed = co_await db.query(select);
        EXPECT_EQ(mariadb_statement_test::values(committed), (std::vector<std::optional<std::string>>{"1", "original", std::to_string(retry_id), "retried", std::to_string(scratch_id), "pooled"}));
    });
}

TEST(Ruvia, db_mariadb_live_nested_savepoints_release_before_outer_rollback_and_reuse) {
    using namespace ruvia;
    using mariadb_statement_test::values;
    using fields = std::vector<std::optional<std::string>>;
    mariadb_statement_test::with_live_mariadb([](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        (void)co_await db.execute("CREATE TEMPORARY TABLE prepared_savepoint_order (id INT PRIMARY KEY) ENGINE=InnoDB");
        constexpr std::string_view insert = "INSERT INTO prepared_savepoint_order VALUES (?)";
        constexpr std::string_view select = "SELECT id FROM prepared_savepoint_order ORDER BY id";
        (void)co_await db.execute(insert, 1);

        for (const bool commit : {false, true}) {
            SCOPED_TRACE(commit ? "commit" : "rollback");
            bool tx_active = true;
            co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
                co_await tx.savepoint("outer_stage");
                (void)co_await tx.execute(insert, 2);
                const auto kept = co_await tx.in_savepoint("inner_stage", [&]() -> task<db_exec_result> {
                    (void)co_await tx.execute(insert, 3);
                    co_await tx.rollback_to_savepoint("inner_stage");
                    co_return co_await tx.execute(insert, 4);
                });
                EXPECT_EQ(kept.affected_rows(), 1U);
                EXPECT_EQ(values(co_await tx.query(select)), (fields{"1", "2", "4"}));

                // Releasing the inner savepoint preserves its writes until the
                // outer savepoint is rolled back.
                co_await tx.rollback_to_savepoint("outer_stage");
                EXPECT_EQ(values(co_await tx.query(select)), (fields{"1"}));
                (void)co_await tx.execute(insert, 5);
                co_await tx.release_savepoint("outer_stage");
                if (commit) {
                    co_await tx.commit();
                } else {
                    co_await tx.rollback();
                }
                tx_active = tx.active();
            });
            EXPECT_FALSE(tx_active);

            // The temporary table survives only on the original connection.
            EXPECT_EQ(values(co_await db.query(select)), (commit ? fields{"1", "5"} : fields{"1"}));
        }
        const auto releases = co_await db.query("SHOW SESSION STATUS LIKE 'Com_release_savepoint'");
        EXPECT_EQ(values(releases), (fields{"Com_release_savepoint", "4"}));
    });
}

TEST(Ruvia, db_mariadb_live_prepared_values_keep_types_and_lengths_on_reuse) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](db_client& connected) -> task<void> {
        const std::string wide_text = std::string(70 * 1024, 'w') + "\xF0\x9F\x8C\x8D";
        constexpr std::string_view short_text = "\xC3\xA9";
        std::vector<std::byte> wide_bytes(70 * 1024, std::byte{0xff});
        wide_bytes.back() = std::byte{0};
        constexpr std::array short_bytes{std::byte{0}, std::byte{0xff}, std::byte{0x80}};
        const auto db = connected.executor();
        const auto check = [](const db_row& row, std::string_view expected_text, byte_view expected_bytes, double expected_real) {
            EXPECT_EQ(row[0].type(), db_value_type::string);
            EXPECT_EQ(row[0].raw_text(), expected_text);
            EXPECT_EQ(row[1].type(), db_value_type::bytes);
            const auto raw = row[1].raw_bytes();
            ASSERT_TRUE(raw.has_value());
            EXPECT_TRUE(std::ranges::equal(*raw, expected_bytes));
            EXPECT_TRUE(row[2].is_null());
            EXPECT_EQ(row[3].type(), db_value_type::double_);
            const auto real = row[3].as<double>();
            ASSERT_TRUE(real.has_value());
            EXPECT_EQ(*real, expected_real);
            EXPECT_EQ(std::signbit(*real), std::signbit(expected_real));
        };
        const auto check_result = [&check](const db_rows& rows, std::string_view text, byte_view bytes, double real) {
            ASSERT_EQ(rows.size(), std::size_t{1});
            check(rows.front(), text, bytes, real);
        };
        constexpr std::string_view sql = "SELECT ?, ?, ?, ?";
        const auto wide = co_await db.query(sql, std::string_view(wide_text), byte_view(wide_bytes), nullptr, -0.0);
        const auto empty = co_await db.query(sql, std::string_view{}, byte_view{}, nullptr, 0.0);
        const auto small = co_await db.query(sql, short_text, byte_view(short_bytes), nullptr, -1.25);
        // MariaDB's binary result encoder normalizes negative zero; the
        // parameter's sign bit is independently checked by the wire test above.
        check_result(wide, wide_text, wide_bytes, 0.0);
        check_result(empty, {}, {}, 0.0);
        check_result(small, short_text, short_bytes, -1.25);
        const auto status = co_await db.query(
            "SHOW SESSION STATUS WHERE Variable_name IN ('Com_stmt_execute', 'Com_stmt_prepare')");
        const std::vector<std::optional<std::string>> expected_status{"Com_stmt_execute", "3", "Com_stmt_prepare", "1"};
        EXPECT_EQ(mariadb_statement_test::values(status), expected_status);
        auto stream = co_await db.query_stream(sql, std::string_view(wide_text), byte_view(wide_bytes), nullptr, -0.0);
        if (const auto row = co_await stream.read()) {
            check(*row, wide_text, wide_bytes, 0.0);
        } else {
            ADD_FAILURE() << "Prepared query returned no row";
        }
        EXPECT_FALSE((co_await stream.read()).has_value());
        const auto after_stream = co_await db.query(sql, short_text, byte_view(short_bytes), nullptr, -1.25);
        check_result(after_stream, short_text, short_bytes, -1.25);

        (void)co_await db.execute("CREATE TEMPORARY TABLE prepared_binary_types (bits BIT(12), fraction FLOAT)");
        (void)co_await db.execute("INSERT INTO prepared_binary_types VALUES (0xabc, ?)", 0.125);
        const auto typed = co_await db.query("SELECT bits, fraction FROM prepared_binary_types WHERE fraction = ?", 0.125);
        if (typed.size() == 1) {
            const auto row = typed.front();
            EXPECT_EQ(row[0].type(), db_value_type::bytes);
            const auto bits = row[0].raw_bytes();
            constexpr std::array expected_bits{std::byte{0x0a}, std::byte{0xbc}};
            EXPECT_TRUE(bits && std::ranges::equal(*bits, expected_bits));
            EXPECT_EQ(row[1].type(), db_value_type::double_);
            EXPECT_EQ(row[1].as<float>(), 0.125F);
        } else {
            ADD_FAILURE() << "Prepared BIT/FLOAT query returned " << typed.size() << " rows";
        }
    });
}

TEST(Ruvia, db_mariadb_live_prepared_unsigned_keys_preserve_fixed_width_nullable_results) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE prepared_unsigned_keys (id BIGINT UNSIGNED PRIMARY KEY, "
            "amount DECIMAL(30, 10), flags BIT(64), marker BINARY(4))");
        constexpr auto signed_max = static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)());
        constexpr auto unsigned_max = (std::numeric_limits<std::uint64_t>::max)();
        struct expected_row final {
            std::uint64_t id_;
            std::string_view id_text_;
            std::optional<std::string_view> amount_;
            std::uint64_t flags_;
            std::string_view flag_bytes_;
        };
        constexpr std::array<expected_row, 5> expected{{
            {0, "0", "0.0000000000", 0, std::string_view("\0\0\0\0\0\0\0\0", 8)},
            {signed_max, "9223372036854775807", "-9223372036854775807.0000000001", 1, std::string_view("\0\0\0\0\0\0\0\x01", 8)},
            {signed_max + 1, "9223372036854775808", std::nullopt, 0, {}},
            {unsigned_max - 1, "18446744073709551614", "18446744073709551614.0000000001", signed_max + 1, std::string_view("\x80\0\0\0\0\0\0\0", 8)},
            {unsigned_max, "18446744073709551615", "18446744073709551615.0000000000", unsigned_max, "\xff\xff\xff\xff\xff\xff\xff\xff"},
        }};
        for (const auto& row : expected) {
            if (row.amount_) {
                (void)co_await db.execute("INSERT INTO prepared_unsigned_keys VALUES (?, ?, ?, 'x')", row.id_, *row.amount_, row.flags_);
            } else {
                (void)co_await db.execute("INSERT INTO prepared_unsigned_keys VALUES (?, NULL, NULL, NULL)", row.id_);
            }
        }

        constexpr std::string_view select = "SELECT id AS item_id, amount, flags, marker FROM prepared_unsigned_keys WHERE id = ?";
        constexpr std::array<std::string_view, 4> names{"item_id", "amount", "flags", "marker"};
        const auto check = [](const db_row& row, const expected_row& expected_value) {
            const auto id = row.at("item_id");
            EXPECT_EQ(id.type(), db_value_type::unsigned_value);
            EXPECT_EQ(id.as<std::uint64_t>(), expected_value.id_);
            EXPECT_EQ(id.as<std::string>(), expected_value.id_text_);
            if (expected_value.id_ > signed_max) {
                EXPECT_THROW((void)id.as<std::int64_t>(), conversion_error);
            }
            if (!expected_value.amount_) {
                for (const auto name : {"amount", "flags", "marker"}) {
                    EXPECT_TRUE(row.at(name).is_null()) << name;
                    EXPECT_FALSE(row.at(name).raw_text()) << name;
                    EXPECT_FALSE(row.at(name).raw_bytes()) << name;
                }
                return;
            }
            EXPECT_EQ(row.at("amount").type(), expected_value.id_ == 0 ? db_value_type::decimal : db_value_type::string);
            EXPECT_EQ(row.at("amount").as<std::string>(), expected_value.amount_);
            EXPECT_EQ(row.at("flags").type(), db_value_type::bytes);
            EXPECT_TRUE(row.at("flags").raw_bytes() && std::ranges::equal(*row.at("flags").raw_bytes(), as_bytes(expected_value.flag_bytes_)));
            EXPECT_EQ(row.at("marker").type(), db_value_type::bytes);
            EXPECT_TRUE(row.at("marker").raw_bytes() && std::ranges::equal(*row.at("marker").raw_bytes(), as_bytes(std::string_view("x\0\0\0", 4))));
        };
        for (const auto& row : expected) {
            SCOPED_TRACE(row.id_);
            const auto rows = co_await db.query(select, row.id_);
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            EXPECT_EQ(rows.size(), 1U);
            if (rows.size() == 1) {
                check(rows.front(), row);
            }
        }
        const auto buffered_status = co_await db.query("SHOW SESSION STATUS WHERE Variable_name IN ('Com_stmt_execute', 'Com_stmt_prepare')");
        EXPECT_EQ(mariadb_statement_test::values(buffered_status), (std::vector<std::optional<std::string>>{"Com_stmt_execute", "10", "Com_stmt_prepare", "3"}));

        for (const auto& row : expected) {
            SCOPED_TRACE(row.id_);
            auto stream = co_await db.query_stream(select, row.id_);
            EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
            if (const auto streamed = co_await stream.read()) {
                check(*streamed, row);
                EXPECT_FALSE(co_await stream.read());
            } else {
                ADD_FAILURE() << "Prepared stream did not find the indexed key";
            }
        }
        const auto streamed_status = co_await db.query("SHOW SESSION STATUS LIKE 'Com_stmt_execute'");
        EXPECT_EQ(mariadb_statement_test::values(streamed_status), (std::vector<std::optional<std::string>>{"Com_stmt_execute", "15"}));
    });
}

TEST(Ruvia, db_mariadb_live_bit_widths_preserve_raw_bytes_in_text_and_prepared_results) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE native_bit_widths (id INT PRIMARY KEY, "
            "b1 BIT(1), b8 BIT(8), b9 BIT(9), b17 BIT(17))");
        (void)co_await db.execute(
            "INSERT INTO native_bit_widths VALUES (1, 1, 165, 451, 66214), "
            "(2, 0, 0, 3, 165), (3, NULL, NULL, NULL, NULL)");

        constexpr std::array<std::string_view, 4> names{"b1", "b8", "b9", "b17"};
        using expected_row = std::array<std::optional<std::string_view>, names.size()>;
        constexpr std::array expected{
            expected_row{"\x01", "\xa5", "\x01\xc3", "\x01\x02\xa6"},
            expected_row{std::string_view("\0", 1), std::string_view("\0", 1), std::string_view("\0\x03", 2), std::string_view("\0\0\xa5", 3)},
            expected_row{},
        };
        constexpr std::string_view select = "SELECT b1, b8, b9, b17 FROM native_bit_widths ORDER BY id";
        // The first parameterless execution uses COM_QUERY, the second uses MYSQL_STMT.
        for (const bool prepared : {false, true}) {
            SCOPED_TRACE(prepared ? "prepared protocol" : "text protocol");
            const auto rows = co_await db.query(select);
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            EXPECT_EQ(rows.size(), expected.size());
            for (std::size_t i = 0; i < (std::min)(rows.size(), expected.size()); ++i) {
                SCOPED_TRACE(i);
                const auto& row = rows[i];
                for (std::size_t j = 0; j < names.size(); ++j) {
                    SCOPED_TRACE(names[j]);
                    const auto field = row.at(names[j]);
                    const auto raw = field.raw_bytes();
                    if (const auto value = expected[i][j]) {
                        if (prepared) {
                            EXPECT_EQ(field.type(), db_value_type::bytes);
                        }
                        EXPECT_TRUE(raw && std::ranges::equal(*raw, as_bytes(*value)));
                    } else {
                        EXPECT_TRUE(field.is_null());
                        EXPECT_FALSE(raw);
                    }
                }
            }
        }
    });
}

TEST(Ruvia, db_mariadb_live_boolean_and_tinyint_truth_values_in_text_and_prepared_results) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE native_truth_values (id INT PRIMARY KEY, flag BOOLEAN, signal_value TINYINT(1))");
        (void)co_await db.execute(
            "INSERT INTO native_truth_values VALUES (1, TRUE, 1), (2, FALSE, 0), (3, NULL, NULL), (4, TRUE, -2)");

        constexpr std::string_view select =
            "SELECT flag AS stored_flag, signal_value AS stored_signal, signal_value = TRUE AS equals_true, "
            "signal_value IS TRUE AS is_truthy FROM native_truth_values ORDER BY id";
        constexpr std::array<std::string_view, 4> names{"stored_flag", "stored_signal", "equals_true", "is_truthy"};
        using expected_row = std::array<std::optional<std::int64_t>, names.size()>;
        constexpr std::array expected{
            expected_row{1, 1, 1, 1},
            expected_row{0, 0, 0, 0},
            expected_row{std::nullopt, std::nullopt, std::nullopt, 0},
            expected_row{1, -2, 0, 1},
        };
        const auto check = [&](const db_rows& rows, bool prepared) {
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            ASSERT_EQ(rows.size(), expected.size());
            for (std::size_t i = 0; i < expected.size(); ++i) {
                SCOPED_TRACE(i);
                for (std::size_t j = 0; j < names.size(); ++j) {
                    SCOPED_TRACE(names[j]);
                    const auto field = rows[i].at(names[j]);
                    const auto value = expected[i][j];
                    EXPECT_EQ(field.as<std::int64_t>(), value);
                    if (!value) {
                        EXPECT_TRUE(field.is_null());
                        EXPECT_FALSE(field.raw_text());
                        EXPECT_FALSE(field.as<bool>().has_value());
                        continue;
                    }
                    EXPECT_EQ(field.as<std::string>(), std::to_string(*value));
                    if (!prepared) {
                        EXPECT_EQ(field.type(), db_value_type::string);
                    } else if (j < 2) {
                        EXPECT_EQ(field.type(), db_value_type::signed_value);
                    } else {
                        EXPECT_TRUE(field.type() == db_value_type::signed_value || field.type() == db_value_type::unsigned_value);
                    }
                    if (*value == 0 || *value == 1) {
                        EXPECT_EQ(field.as<bool>(), *value == 1);
                    } else {
                        // SQL IS TRUE accepts nonzero integers; C++ boolean conversion accepts only 0 and 1.
                        EXPECT_THROW((void)field.as<bool>(), conversion_error);
                    }
                }
            }
        };
        check(co_await db.query(select), false);
        check(co_await db.query(select), true);
    });
}

TEST(Ruvia, db_mariadb_live_prepared_numeric_pages_respect_ordinal_null_order) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        db_schema schema({.driver_ = db_driver::mariadb});
        schema.create_table({
            .name_ = "prepared_numeric_pages",
            .columns_ = {
                {.name_ = "id", .type_ = {.data_type_ = db_data_type::big_int}},
                {.name_ = "amount", .type_ = {.data_type_ = db_data_type::numeric, .precision_ = 65, .scale_ = 38}, .nullable_ = true},
                {.name_ = "weight", .type_ = {.data_type_ = db_data_type::double_}, .nullable_ = true},
            },
            .temporary_ = true,
        });
        const auto migrations = schema.compile("prepared_numeric_pages");
        (void)co_await db.execute(migrations.front().sql());
        constexpr std::string_view insert = "INSERT INTO prepared_numeric_pages VALUES (?, ?, ?)";
        constexpr std::int64_t wide_id = 9007199254740993;
        constexpr std::string_view lower = "9007199254740992.00000000000000000000000000000000000001";
        constexpr std::string_view upper = "9007199254740992.00000000000000000000000000000000000002";
        (void)co_await db.execute(insert, wide_id, lower, 1.25);
        (void)co_await db.execute(insert, 7, nullptr, 2.5);
        (void)co_await db.execute(insert, 8, upper, nullptr);
        (void)co_await db.execute(insert, 3, std::string_view("1"), -3.125);

        const auto id = db_expr::column("id");
        const auto amount = db_expr::case_when({{id > 0, db_expr::column("amount")}});
        db_query query;
        query.select({id.as("row_id"), amount.as("3"), db_expr::column("weight")})
            .from("prepared_numeric_pages")
            .where(id >= 3)
            .limit(2);

        const auto check_ascending = [&](const db_rows& rows) {
            ASSERT_EQ(rows.size(), 2U);
            EXPECT_EQ(rows[0].at("row_id").as<std::int64_t>(), wide_id);
            EXPECT_EQ(rows[0].at("3").raw_text(), lower);
            EXPECT_EQ(rows[0].at("weight").as<double>(), 1.25);
            EXPECT_EQ(rows[1].at("row_id").as<std::int64_t>(), 8);
            EXPECT_EQ(rows[1].at("3").raw_text(), upper);
            EXPECT_TRUE(rows[1].at("weight").is_null());
        };
        const auto check_descending = [&](const db_rows& rows) {
            ASSERT_EQ(rows.size(), 2U);
            EXPECT_EQ(rows[0].at("row_id").as<std::int64_t>(), 7);
            EXPECT_TRUE(rows[0].at("3").is_null());
            EXPECT_EQ(rows[0].at("weight").as<double>(), 2.5);
            EXPECT_EQ(rows[1].at("row_id").as<std::int64_t>(), 8);
            EXPECT_EQ(rows[1].at("3").raw_text(), upper);
        };
        // The alias "3" names projection two, not the third projection.
        const std::array orders{db_expr::column("3"), db_expr::raw_sql(" (+02) "), db_expr::value(2), db_expr::value(std::uint64_t{2})};
        for (std::size_t i = 0; i < orders.size(); ++i) {
            SCOPED_TRACE(i);
            query.order_by(orders[i], order_direction::asc, db_nulls_order::last).offset(1);
            check_ascending(co_await db.query(query));
            query.order_by(orders[i], order_direction::desc, db_nulls_order::first).offset(0);
            check_descending(co_await db.query(query));
        }
        // A bound double is a scalar constant, not a positional sort key.
        query.order_by(db_expr::value(2.0), order_direction::asc, db_nulls_order::last).add_order_by(id).offset(1);
        const auto scalar_order = co_await db.query(query);
        EXPECT_EQ(scalar_order.size(), 2U);
        if (scalar_order.size() == 2U) {
            EXPECT_EQ(scalar_order[0].at("row_id").as<std::int64_t>(), 7);
            EXPECT_EQ(scalar_order[1].at("row_id").as<std::int64_t>(), 8);
        }

        db_query wildcard;
        wildcard.select({db_expr::star()}).from("prepared_numeric_pages").order_by(db_expr::value(2), order_direction::asc, db_nulls_order::last);
        EXPECT_THROW((void)wildcard.compile(db_driver::mariadb), std::invalid_argument);
        wildcard.order_by(db_expr::value(2), order_direction::asc, db_nulls_order::first).limit(1);
        const auto native_null_order = co_await db.query(wildcard);
        EXPECT_EQ(native_null_order.size(), 1U);
        if (!native_null_order.empty()) {
            EXPECT_EQ(native_null_order[0].at("id").as<std::int64_t>(), 7);
        }
    });
}

TEST(Ruvia, db_mariadb_live_buffered_and_streamed_prepared_payloads_match) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](db_client& connected) -> task<void> {
        const auto db = connected.executor();

        // Exercise the same prepared SELECT in both modes with variable-width
        // columns on either side of the stream's initial result buffer size.
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE prepared_payloads ("
            "id INT PRIMARY KEY, payload BLOB, token VARBINARY(1200), amount DECIMAL(65,38))");
        constexpr std::array lengths{257U, 0U, 0U, 256U, 1025U, 255U};
        constexpr std::size_t null_id = 2;
        constexpr std::array<std::string_view, 2> amounts{
            "-123456789012345678901234567.00012345678901234567890123456789000000",
            "0.00000000000000000000000000000000000001",
        };
        const auto make_bytes = [](std::size_t length, unsigned int step) {
            std::vector<std::byte> result(length);
            for (std::size_t i = 0; i < length; ++i) {
                result[i] = static_cast<std::byte>((i * step) % 256);
            }
            return result;
        };
        constexpr std::string_view insert = "INSERT INTO prepared_payloads VALUES (?, ?, ?, ?)";
        std::array<std::vector<std::byte>, lengths.size()> payloads;
        std::array<std::vector<std::byte>, lengths.size()> tokens;
        for (std::size_t id = 0; id < lengths.size(); ++id) {
            if (id == null_id) {
                (void)co_await db.execute(insert, id, nullptr, nullptr, nullptr);
                continue;
            }
            payloads[id] = make_bytes(lengths[id], 11);
            tokens[id] = make_bytes(lengths[id], 13);
            (void)co_await db.execute(insert, id, byte_view(payloads[id]), byte_view(tokens[id]), amounts[id % amounts.size()]);
        }
        constexpr std::array<std::string_view, 4> names{"id", "payload", "token", "amount"};
        const auto check_payload = [&](const db_row& row, std::size_t id) {
            SCOPED_TRACE(id);
            EXPECT_TRUE(std::ranges::equal(row.column_names(), names));
            EXPECT_EQ(row.at("id").as<std::size_t>(), id);
            if (id == null_id) {
                for (const auto name : {"payload", "token", "amount"}) {
                    EXPECT_TRUE(row.at(name).is_null()) << name;
                    EXPECT_FALSE(row.at(name).raw_text().has_value()) << name;
                    EXPECT_FALSE(row.at(name).raw_bytes().has_value()) << name;
                }
                return;
            }
            EXPECT_EQ(row.at("payload").type(), db_value_type::bytes);
            EXPECT_EQ(row.at("token").type(), db_value_type::bytes);
            const auto payload = row.at("payload").raw_bytes();
            const auto token = row.at("token").raw_bytes();
            EXPECT_TRUE(payload && std::ranges::equal(*payload, payloads[id]));
            EXPECT_TRUE(token && std::ranges::equal(*token, tokens[id]));
            EXPECT_EQ(row.at("amount").type(), db_value_type::string);
            EXPECT_EQ(row.at("amount").raw_text(), amounts[id % amounts.size()]);
        };
        constexpr std::string_view payload_query = "SELECT id, payload, token, amount FROM prepared_payloads WHERE id >= ? ORDER BY id";
        for (const auto first : {std::size_t{0}, std::size_t{3}, lengths.size(), std::size_t{1}}) {
            SCOPED_TRACE(first);
            const auto buffered = co_await db.query(payload_query, first);
            EXPECT_EQ(buffered.size(), lengths.size() - first);
            for (std::size_t i = 0; i < (std::min)(buffered.size(), lengths.size() - first); ++i) {
                SCOPED_TRACE("buffered");
                check_payload(buffered[i], first + i);
            }
            auto streamed = co_await db.query_stream(payload_query, first);
            EXPECT_TRUE(std::ranges::equal(streamed.column_names(), names));
            for (std::size_t id = first; id < lengths.size(); ++id) {
                SCOPED_TRACE("streamed");
                const auto row = co_await streamed.read();
                if (!row) {
                    ADD_FAILURE() << "Premature EOF before row " << id;
                    break;
                }
                check_payload(*row, id);
            }
            if (streamed.active()) {
                EXPECT_FALSE(co_await streamed.read());
            }
            EXPECT_FALSE(streamed.active());
            EXPECT_TRUE(std::ranges::equal(streamed.column_names(), names));
        }
    });
}

TEST(Ruvia, db_mariadb_live_prepared_float_and_double_round_trip) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE prepared_reals (id INT PRIMARY KEY, f FLOAT, d DOUBLE)");
        // MariaDB 11.8 stores both zero signs as positive zero in these columns.
        const std::array<std::pair<std::optional<float>, std::optional<double>>, 5> expected{{
            {1.0F, 1.0},
            {std::nextafter(1.0F, 2.0F), std::nextafter(1.0, 2.0)},
            {std::nullopt, -1.2345678901234567},
            {-0.1F, std::nullopt},
            {0.0F, 0.0},
        }};
        const auto before = co_await db.query("SHOW SESSION STATUS LIKE 'Com_stmt_execute'");
        constexpr std::string_view insert = "INSERT INTO prepared_reals VALUES (?, ?, ?)";
        for (std::size_t id = 0; id < expected.size(); ++id) {
            const auto& [f, d] = expected[id];
            (void)co_await db.execute(insert, id, f ? db_value(*f) : db_value(nullptr), d ? db_value(*d) : db_value(nullptr));
        }

        const auto check_real = []<typename real_type>(const db_field& field, std::optional<real_type> expected_value) {
            if (!expected_value) {
                EXPECT_EQ(field.type(), db_value_type::null);
                EXPECT_TRUE(field.is_null());
                EXPECT_FALSE(field.raw_text());
                EXPECT_FALSE(field.as<real_type>());
                return;
            }
            EXPECT_EQ(field.type(), db_value_type::double_);
            const auto value = field.as<real_type>();
            ASSERT_TRUE(value);
            EXPECT_EQ(*value, *expected_value);
            EXPECT_EQ(std::signbit(*value), std::signbit(*expected_value));

            // The field's decimal representation must also round-trip at
            // the column's own precision rather than collapsing adjacent values.
            const auto text = field.as<std::string>();
            ASSERT_TRUE(text);
            real_type parsed{};
            const auto [end, error] = std::from_chars(text->data(), text->data() + text->size(), parsed);
            EXPECT_EQ(error, std::errc{});
            EXPECT_EQ(end, text->data() + text->size());
            EXPECT_EQ(parsed, *expected_value);
            EXPECT_EQ(std::signbit(parsed), std::signbit(*expected_value));
        };
        const auto check_row = [&](const db_row& row, std::size_t id) {
            SCOPED_TRACE(id);
            EXPECT_EQ(row.at("id").as<std::size_t>(), id);
            check_real(row.at("f"), expected[id].first);
            check_real(row.at("d"), expected[id].second);
        };
        constexpr std::string_view select = "SELECT id, f, d FROM prepared_reals WHERE id >= ? ORDER BY id";
        {
            SCOPED_TRACE("buffered");
            const auto rows = co_await db.query(select, 0);
            EXPECT_EQ(rows.size(), expected.size());
            for (std::size_t id = 0; id < (std::min)(rows.size(), expected.size()); ++id) {
                check_row(rows[id], id);
            }
        }
        {
            SCOPED_TRACE("streamed");
            auto stream = co_await db.query_stream(select, 0);
            for (std::size_t id = 0; id < expected.size(); ++id) {
                const auto row = co_await stream.read();
                if (!row) {
                    ADD_FAILURE() << "Premature EOF before real row " << id;
                    break;
                }
                check_row(*row, id);
            }
            if (stream.active()) {
                EXPECT_FALSE(co_await stream.read());
            }
        }

        // Read the counter with different SQL so the read itself stays on
        // COM_QUERY. The inserts and both SELECT modes must execute natively.
        const auto after = co_await db.query("SHOW SESSION STATUS WHERE Variable_name = 'Com_stmt_execute'");
        EXPECT_EQ(before.size(), 1U);
        EXPECT_EQ(after.size(), 1U);
        if (before.size() == 1 && after.size() == 1) {
            const auto start = before.front()[1].as<std::size_t>();
            EXPECT_TRUE(start);
            if (start) {
                EXPECT_EQ(after.front()[1].as<std::size_t>(), *start + expected.size() + 2);
            }
        }
    });
}

TEST(Ruvia, db_mariadb_live_prepared_fixed_binary_padding_distinguishes_empty_and_null) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE prepared_binary_widths ("
            "id INT PRIMARY KEY, fixed_bytes BINARY(255), varying_bytes VARBINARY(255))");
        constexpr std::array raw{std::byte{0xff}, std::byte{0}, std::byte{0x20}};
        std::array<std::byte, 255> padded{};
        std::ranges::copy(raw, padded.begin());
        constexpr std::array<std::byte, 255> empty_padded{};
        constexpr std::string_view insert = "INSERT INTO prepared_binary_widths VALUES (?, ?, ?)";
        (void)co_await db.execute(insert, 0, byte_view(raw), byte_view(raw));
        (void)co_await db.execute(insert, 1, byte_view{}, byte_view{});
        (void)co_await db.execute(insert, 2, nullptr, byte_view{});
        (void)co_await db.execute(insert, 3, byte_view{}, nullptr);
        (void)co_await db.execute(insert, 4, byte_view(raw), byte_view(raw));

        constexpr std::array<std::string_view, 3> names{"row_id", "padded", "unpadded"};
        const auto check_bytes = [](const db_field& field, std::optional<byte_view> expected) {
            EXPECT_EQ(field.type(), expected ? db_value_type::bytes : db_value_type::null);
            const auto actual = field.raw_bytes();
            if (expected) {
                EXPECT_TRUE(actual && std::ranges::equal(*actual, *expected));
            } else {
                EXPECT_FALSE(actual);
            }
        };
        const std::array<std::optional<byte_view>, 5> fixed{byte_view(padded), byte_view(empty_padded), std::nullopt, byte_view(empty_padded), byte_view(padded)};
        const std::array<std::optional<byte_view>, 5> varying{byte_view(raw), byte_view{}, byte_view{}, std::nullopt, byte_view(raw)};
        const auto check_row = [&](const db_row& row, std::size_t id) {
            SCOPED_TRACE(id);
            ASSERT_TRUE(std::ranges::equal(row.column_names(), names));
            EXPECT_EQ(row.at("row_id").as<std::size_t>(), id);
            check_bytes(row.at("padded"), fixed[id]);
            check_bytes(row.at("unpadded"), varying[id]);
        };
        constexpr std::string_view select =
            "SELECT id AS row_id, fixed_bytes AS padded, varying_bytes AS unpadded "
            "FROM prepared_binary_widths WHERE id >= ? ORDER BY id";
        for (const auto first : {std::size_t{0}, std::size_t{1}}) {
            SCOPED_TRACE(first);
            const auto buffered = co_await db.query(select, first);
            EXPECT_EQ(buffered.size(), fixed.size() - first);
            for (std::size_t i = 0; i < (std::min)(buffered.size(), fixed.size() - first); ++i) {
                SCOPED_TRACE("buffered");
                check_row(buffered[i], first + i);
            }

            auto stream = co_await db.query_stream(select, first);
            EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
            for (std::size_t id = first; id < fixed.size(); ++id) {
                SCOPED_TRACE("streamed");
                const auto row = co_await stream.read();
                if (!row) {
                    ADD_FAILURE() << "Premature EOF before row " << id;
                    break;
                }
                check_row(*row, id);
            }
            if (stream.active()) {
                EXPECT_FALSE(co_await stream.read());
            }
        }
    });
}

TEST(Ruvia, db_mariadb_live_prepared_char_and_binary_casts_keep_result_types_and_lengths) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        constexpr std::string_view sql =
            "SELECT CAST(? AS CHAR(3) CHARACTER SET utf8mb4) COLLATE utf8mb4_bin AS utf8_text, "
            "CAST(? AS BINARY(5)) AS padded, CAST(? AS BINARY) AS unpadded, "
            "CAST(? AS CHAR CHARACTER SET binary) AS binary_charset, "
            "CAST(NULL AS CHAR) AS missing_text, CAST(NULL AS BINARY(5)) AS missing_bytes";
        constexpr std::array<std::string_view, 6> names{"utf8_text", "padded", "unpadded", "binary_charset", "missing_text", "missing_bytes"};
        constexpr std::string_view text("\xC3\xA9 \0z", 5);
        constexpr std::string_view truncated("\xC3\xA9 \0", 4);
        constexpr std::array raw{std::byte{0xff}, std::byte{0}, std::byte{0x20}};
        const std::vector wide(300, std::byte{0x20});

        const auto check = [&](const db_row& row, std::string_view input_text, byte_view expected_bytes) {
            ASSERT_TRUE(std::ranges::equal(row.column_names(), names));
            EXPECT_EQ(row.at("utf8_text").type(), db_value_type::string);
            EXPECT_EQ(row.at("utf8_text").raw_text(), input_text.empty() ? std::string_view{} : truncated);

            std::array<std::byte, 5> padded{};
            std::ranges::copy(expected_bytes.first((std::min)(expected_bytes.size(), padded.size())), padded.begin());
            const auto check_bytes = [&](std::string_view name, byte_view expected) {
                SCOPED_TRACE(name);
                const auto field = row.at(name);
                EXPECT_EQ(field.type(), db_value_type::bytes);
                const auto actual = field.raw_bytes();
                EXPECT_TRUE(actual && std::ranges::equal(*actual, expected));
            };
            check_bytes("padded", byte_view(padded));
            check_bytes("unpadded", expected_bytes);
            check_bytes("binary_charset", as_bytes(input_text));
            for (const auto name : {"missing_text", "missing_bytes"}) {
                SCOPED_TRACE(name);
                EXPECT_EQ(row.at(name).type(), db_value_type::null);
                EXPECT_FALSE(row.at(name).raw_text());
                EXPECT_FALSE(row.at(name).raw_bytes());
            }
        };

        for (const auto input : {byte_view(raw), byte_view{}, byte_view(wide)}) {
            SCOPED_TRACE(input.size());
            const auto input_text = input.empty() ? std::string_view{} : text;
            // Result classification comes from the cast, not the bound type.
            const auto rows = co_await db.query(sql, as_bytes(input_text), input, input, input_text);
            EXPECT_EQ(rows.size(), 1U);
            if (rows.size() == 1) {
                check(rows.front(), input_text, input);
            }
        }

        // All three buffered executions use one native statement, despite
        // changing result lengths and going through an empty value.
        const auto status = co_await db.query(
            "SHOW SESSION STATUS WHERE Variable_name IN ('Com_stmt_execute', 'Com_stmt_prepare')");
        EXPECT_EQ(mariadb_statement_test::values(status), (std::vector<std::optional<std::string>>{"Com_stmt_execute", "3", "Com_stmt_prepare", "1"}));

        auto stream = co_await db.query_stream(sql, as_bytes(text), byte_view(wide), byte_view(wide), text);
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        if (const auto row = co_await stream.read()) {
            check(*row, text, byte_view(wide));
            EXPECT_FALSE(co_await stream.read());
        } else {
            ADD_FAILURE() << "Prepared cast query returned no row";
        }
    });
}

TEST(Ruvia, db_mariadb_live_prepared_decimal_parameters_preserve_sign_scale_and_precision) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        constexpr std::string_view sql =
            "SELECT amount, amount = 12345678901234567890.12345678 AS exact_match, "
            "amount = 12345678901234567890.12345679 AS adjacent_match "
            "FROM (SELECT CAST(? AS DECIMAL(28,8)) AS amount) AS bound";

        struct decimal_case final {
            std::optional<decimal> input_;
            std::optional<std::string_view> result_;
            bool exact_match_ = false;
            bool adjacent_match_ = false;
        };
        const std::array cases{
            decimal_case{decimal("12345678901234567890.12345678"), "12345678901234567890.12345678", true},
            decimal_case{decimal(-7), "-7.00000000"},
            decimal_case{std::nullopt, std::nullopt},
            decimal_case{decimal("12345678901234567890.12345679"), "12345678901234567890.12345679", false, true},
            decimal_case{decimal("0.125"), "0.12500000"},
            decimal_case{decimal("-12345678901234567890.12345678"), "-12345678901234567890.12345678"},
            decimal_case{std::nullopt, std::nullopt},
            decimal_case{decimal(0), "0.00000000"},
        };

        for (std::size_t i = 0; i < cases.size(); ++i) {
            SCOPED_TRACE(i);
            const auto& expected = cases[i];
            const auto rows = co_await db.query(sql, expected.input_ ? db_value(*expected.input_) : db_value(nullptr));
            const auto check = [&] {
                ASSERT_EQ(rows.size(), 1U);
                const auto row = rows.front();
                EXPECT_EQ(row.at("amount").template as<std::string>(), expected.result_);
                EXPECT_EQ(row.at("amount").template as<decimal>(), expected.input_);
                if (expected.input_) {
                    EXPECT_EQ(row.at("amount").type(), db_value_type::decimal);
                    EXPECT_FALSE(row.at("amount").raw_text().has_value());
                    EXPECT_EQ(row.at("exact_match").template as<bool>(), expected.exact_match_);
                    EXPECT_EQ(row.at("adjacent_match").template as<bool>(), expected.adjacent_match_);
                } else {
                    EXPECT_TRUE(row.at("amount").is_null());
                    EXPECT_TRUE(row.at("exact_match").is_null());
                    EXPECT_TRUE(row.at("adjacent_match").is_null());
                }
            };
            check();
        }

        // Decimal text and SQL NULL have distinct binding signatures, but a
        // change of decimal length, sign or scale must reuse the same statement.
        const auto status = co_await db.query(
            "SHOW SESSION STATUS WHERE Variable_name IN ('Com_stmt_execute', 'Com_stmt_prepare')");
        EXPECT_EQ(mariadb_statement_test::values(status),
            (std::vector<std::optional<std::string>>{"Com_stmt_execute", std::to_string(cases.size()), "Com_stmt_prepare", "2"}));
    });
}

TEST(Ruvia, db_mariadb_live_prepared_text_preserves_nulls_charsets_and_binary_values) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        constexpr std::string_view accent = "\xC3\xA9";
        constexpr std::string_view latin1_accent = "\xE9";
        const std::string wide = std::string(64, 'x') + "\xE6\xBC\xA2" + std::string(64, 'y') + "\xF0\x9F\x8C\x8D" + std::string(128, 'z');
        constexpr std::array raw{std::byte{0}, std::byte{0xff}, std::byte{0x80}, std::byte{0}};
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE prepared_text (id INT PRIMARY KEY, "
            "txt TEXT CHARACTER SET utf8mb4 COLLATE utf8mb4_bin, "
            "legacy VARCHAR(8) CHARACTER SET latin1 COLLATE latin1_bin, payload VARBINARY(8))");
        constexpr std::string_view insert = "INSERT INTO prepared_text VALUES (?, ?, ?, ?)";
        (void)co_await db.execute(insert, 0, wide, accent, byte_view(raw));
        (void)co_await db.execute(insert, 1, std::string_view{}, std::string_view{}, byte_view{});
        (void)co_await db.execute(insert, 2, nullptr, nullptr, nullptr);
        (void)co_await db.execute(insert, 3, accent, accent, byte_view(raw));
        constexpr std::string_view status = "SHOW SESSION STATUS LIKE 'Com_stmt_execute'";
        const auto before = co_await db.query(status);

        // A binary collation still denotes text, unlike VARBINARY. The
        // long UTF-8 value also exceeds the stream's initial column buffer.
        constexpr std::string_view select = "SELECT id, txt, legacy, payload FROM prepared_text WHERE id >= ? ORDER BY id";
        constexpr std::array<std::string_view, 4> names{"id", "txt", "legacy", "payload"};
        const auto check = [&](const db_row& row, int id, std::string_view expected_legacy, std::string_view expected_accent) {
            SCOPED_TRACE(id);
            EXPECT_EQ(row.at("id").as<int>(), id);
            if (id == 2) {
                for (const auto name : {"txt", "legacy", "payload"}) {
                    EXPECT_TRUE(row.at(name).is_null()) << name;
                    EXPECT_FALSE(row.at(name).raw_text()) << name;
                    EXPECT_FALSE(row.at(name).raw_bytes()) << name;
                }
                return;
            }
            EXPECT_EQ(row.at("txt").type(), db_value_type::string);
            const auto text = id == 0 ? std::string_view(wide) : expected_accent;
            EXPECT_EQ(row.at("txt").raw_text(), id == 1 ? std::string_view{} : text);
            EXPECT_EQ(row.at("legacy").type(), db_value_type::string);
            EXPECT_EQ(row.at("legacy").raw_text(), id == 1 ? std::string_view{} : expected_legacy);
            EXPECT_EQ(row.at("payload").type(), db_value_type::bytes);
            const auto bytes = row.at("payload").raw_bytes();
            EXPECT_TRUE(bytes && std::ranges::equal(*bytes, id == 1 ? byte_view{} : byte_view(raw)));
        };
        const auto check_results = [&](int first, std::string_view expected_legacy, std::string_view expected_accent) -> task<void> {
            SCOPED_TRACE(first);
            const auto rows = co_await db.query(select, first);
            EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
            EXPECT_EQ(rows.size(), static_cast<std::size_t>(4 - first));
            for (std::size_t index = 0; index < rows.size(); ++index) {
                check(rows[index], first + static_cast<int>(index), expected_legacy, expected_accent);
            }
            auto stream = co_await db.query_stream(select, first);
            EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
            for (int id = first; id < 4; ++id) {
                const auto row = co_await stream.read();
                if (!row) {
                    ADD_FAILURE() << "Premature EOF before row " << id;
                    break;
                }
                check(*row, id, expected_legacy, expected_accent);
            }
            if (stream.active()) {
                EXPECT_FALSE(co_await stream.read());
            }
            EXPECT_FALSE(stream.active());
            EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        };
        (void)co_await db.execute("SET character_set_results = utf8mb4");
        co_await check_results(0, accent, accent);
        co_await check_results(4, accent, accent);
        co_await check_results(1, accent, accent);
        (void)co_await db.execute("SET collation_connection = utf8mb4_bin, character_set_results = NULL");
        co_await check_results(0, latin1_accent, accent);
        (void)co_await db.execute("SET character_set_results = latin1");
        co_await check_results(1, latin1_accent, latin1_accent);
        (void)co_await db.execute("SET character_set_results = utf8mb4");
        co_await check_results(0, accent, accent);

        const auto after = co_await db.query(status);
        EXPECT_EQ(before.size(), std::size_t{1});
        EXPECT_EQ(after.size(), std::size_t{1});
        if (before.size() == 1 && after.size() == 1) {
            const auto start = before.front()[1].as<unsigned int>();
            EXPECT_TRUE(start);
            if (start) {
                EXPECT_EQ(after.front()[1].as<unsigned int>(), *start + 12);  // Both modes for each of the six queries.
            }
        }
    });
}

TEST(Ruvia, db_mariadb_live_multibyte_substring_of_coalesced_text_stays_nullable) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE native_text_scalars (id INT PRIMARY KEY, "
            "preferred VARCHAR(16) CHARACTER SET utf8mb4 COLLATE utf8mb4_bin, "
            "alternate VARCHAR(16) CHARACTER SET utf8mb4 COLLATE utf8mb4_bin)");
        (void)co_await db.execute(
            "INSERT INTO native_text_scalars VALUES "
            "(1, '\xC3\xA9\xE6\xBC\xA2\xF0\x9F\x8C\x8D!', 'ignored'), "
            "(2, '', 'ignored'), (3, NULL, 'x\xC3\xA9z'), (4, NULL, NULL)");

        constexpr std::string_view select =
            "SELECT SUBSTRING(COALESCE(preferred, alternate), 2, 2) AS `Selected Text` "
            "FROM native_text_scalars ORDER BY id";
        static constexpr std::array<std::string_view, 1> names{"Selected Text"};
        static constexpr std::array<std::optional<std::string_view>, 4> expected{
            "\xE6\xBC\xA2\xF0\x9F\x8C\x8D",
            "",
            "\xC3\xA9z",
            std::nullopt,
        };
        const auto check = [](const db_rows& rows) -> void {
            ASSERT_TRUE(std::ranges::equal(rows.column_names(), names));
            ASSERT_EQ(rows.size(), expected.size());
            for (std::size_t i = 0; i < expected.size(); ++i) {
                SCOPED_TRACE(i);
                const auto field = rows[i].at(names.front());
                EXPECT_EQ(field.type(), expected[i] ? db_value_type::string : db_value_type::null);
                EXPECT_EQ(field.raw_text(), expected[i]);
            }
        };

        // The first use runs as text; the second executes the prepared statement.
        check(co_await db.query(select));
        check(co_await db.query(select));
        const auto status = co_await db.query("SHOW SESSION STATUS LIKE 'Com_stmt_execute'");
        EXPECT_EQ(mariadb_statement_test::values(status), (std::vector<std::optional<std::string>>{"Com_stmt_execute", "1"}));
    });
}

TEST(Ruvia, db_mariadb_live_multibyte_concat_ws_and_trim_distinguish_blank_and_null) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE native_text_join (id INT PRIMARY KEY, "
            "separator_text VARCHAR(8), first_text VARCHAR(16), second_text VARCHAR(16)) "
            "DEFAULT CHARACTER SET utf8mb4 COLLATE utf8mb4_bin");
        (void)co_await db.execute(
            "INSERT INTO native_text_join VALUES "
            "(1, ' \xC2\xB7 ', ' \xC3\xA9 ', '\xE6\xBC\xA2\xF0\x9F\x8C\x8D'), "
            "(2, '\xC2\xB7', '   ', '\xE6\xBC\xA2'), "
            "(3, '\xC2\xB7', NULL, '\xE6\xBC\xA2'), "
            "(4, '\xC2\xB7', NULL, NULL), "
            "(5, NULL, ' \xC3\xA9 ', '\xE6\xBC\xA2')");

        constexpr std::string_view select =
            "SELECT CONCAT_WS(TRIM(separator_text), TRIM(first_text), second_text) AS `Joined Text`, "
            "TRIM(first_text) AS `Trimmed Text` FROM native_text_join ORDER BY id LIMIT ?";
        constexpr auto text_select = select.substr(0, select.rfind(" LIMIT ?"));
        static constexpr std::array<std::string_view, 2> names{"Joined Text", "Trimmed Text"};
        static constexpr std::array<std::array<std::optional<std::string_view>, 2>, 5> expected{{
            {"\xC3\xA9\xC2\xB7\xE6\xBC\xA2\xF0\x9F\x8C\x8D", "\xC3\xA9"},
            {"\xC2\xB7\xE6\xBC\xA2", ""},
            {"\xE6\xBC\xA2", std::nullopt},
            {"", std::nullopt},
            {std::nullopt, "\xC3\xA9"},
        }};
        const auto check = [](const db_row& row, std::size_t index) -> void {
            SCOPED_TRACE(index);
            for (std::size_t column = 0; column < names.size(); ++column) {
                SCOPED_TRACE(names[column]);
                const auto& value = expected[index][column];
                const auto field = row.at(names[column]);
                EXPECT_EQ(field.type(), value ? db_value_type::string : db_value_type::null);
                EXPECT_EQ(field.raw_text(), value);
            }
        };
        const auto check_rows = [](const db_rows& rows, const auto& check_row) -> void {
            ASSERT_TRUE(std::ranges::equal(rows.column_names(), names));
            ASSERT_EQ(rows.size(), expected.size());
            for (std::size_t i = 0; i < expected.size(); ++i) {
                check_row(rows[i], i);
            }
        };

        check_rows(co_await db.query(text_select), check);
        check_rows(co_await db.query(select, expected.size()), check);
        auto stream = co_await db.query_stream(select, expected.size());
        EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
        for (std::size_t i = 0; i < expected.size(); ++i) {
            const auto row = co_await stream.read();
            if (!row) {
                ADD_FAILURE() << "Premature EOF before row " << i;
                break;
            }
            check(*row, i);
        }
        if (stream.active()) {
            EXPECT_FALSE(co_await stream.read());
        }
        const auto status = co_await db.query("SHOW SESSION STATUS LIKE 'Com_stmt_execute'");
        EXPECT_EQ(mariadb_statement_test::values(status), (std::vector<std::optional<std::string>>{"Com_stmt_execute", "2"}));
    });
}

TEST(Ruvia, db_mariadb_live_multibyte_padding_counts_characters_in_text_and_prepared_results) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE native_text_padding (id INT PRIMARY KEY, "
            "source_text VARCHAR(16), target_chars INT) "
            "DEFAULT CHARACTER SET utf8mb4 COLLATE utf8mb4_bin");
        (void)co_await db.execute(
            "INSERT INTO native_text_padding VALUES "
            "(1, '\xC3\xA9', 4), "
            "(2, '\xF0\x9F\x8C\x8D\xC3\xA9z', 2), "
            "(3, '', 1), "
            "(4, NULL, 1)");

        // The first row takes one full pad and only its first character again.
        constexpr std::string_view select =
            "SELECT LPAD(source_text, target_chars, '\xE6\xBC\xA2\xF0\x9F\x8C\x8D') AS `Left Padded`, "
            "RPAD(source_text, target_chars, '\xE6\xBC\xA2\xF0\x9F\x8C\x8D') AS `Right Padded` "
            "FROM native_text_padding ORDER BY id";
        static constexpr std::array<std::string_view, 2> names{"Left Padded", "Right Padded"};
        static constexpr std::array<std::array<std::optional<std::string_view>, 2>, 4> expected{{
            {"\xE6\xBC\xA2\xF0\x9F\x8C\x8D\xE6\xBC\xA2\xC3\xA9", "\xC3\xA9\xE6\xBC\xA2\xF0\x9F\x8C\x8D\xE6\xBC\xA2"},
            {"\xF0\x9F\x8C\x8D\xC3\xA9", "\xF0\x9F\x8C\x8D\xC3\xA9"},
            {"\xE6\xBC\xA2", "\xE6\xBC\xA2"},
            {std::nullopt, std::nullopt},
        }};
        const auto check = [](const db_rows& rows) -> void {
            ASSERT_TRUE(std::ranges::equal(rows.column_names(), names));
            ASSERT_EQ(rows.size(), expected.size());
            for (std::size_t i = 0; i < expected.size(); ++i) {
                SCOPED_TRACE(i);
                for (std::size_t column = 0; column < names.size(); ++column) {
                    SCOPED_TRACE(names[column]);
                    const auto& value = expected[i][column];
                    const auto field = rows[i].at(names[column]);
                    EXPECT_EQ(field.type(), value ? db_value_type::string : db_value_type::null);
                    EXPECT_EQ(field.raw_text(), value);
                }
            }
        };

        check(co_await db.query(select));  // Text protocol.
        check(co_await db.query(select));  // Prepared protocol.
        const auto status = co_await db.query("SHOW SESSION STATUS LIKE 'Com_stmt_execute'");
        EXPECT_EQ(mariadb_statement_test::values(status), (std::vector<std::optional<std::string>>{"Com_stmt_execute", "1"}));
    });
}

TEST(Ruvia, db_mariadb_live_prepared_text_and_blob_preserve_embedded_nuls_on_reuse) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE prepared_nul_payloads (id INT PRIMARY KEY, "
            "body TEXT CHARACTER SET utf8mb4 COLLATE utf8mb4_bin, payload BLOB)");

        // Both widths share more than the initial stream buffer, with a NUL
        // before that boundary and distinct suffixes after it.
        const auto prefix = std::string(255, 'p') + '\0' + "suffix:";
        const auto text = prefix + "\xC3\xA9";
        const auto binary = prefix + '\xff';
        const auto wide_text = prefix + std::string(36 * 1024, 't') + '\0' + "end";
        const auto wide_binary = prefix + std::string(36 * 1024, '\xff') + '\0';
        struct payload_row final {
            std::optional<std::string_view> text_;
            std::optional<std::string_view> binary_;
        };
        constexpr std::string_view empty;
        const std::array payloads{
            payload_row{text, binary},
            payload_row{wide_text, wide_binary},
            payload_row{empty, empty},
            payload_row{empty, empty},
            payload_row{std::nullopt, binary},
            payload_row{text, std::nullopt},
        };
        const auto as_bytes = [](std::string_view value) {
            return std::as_bytes(std::span(value));
        };
        constexpr std::string_view insert = "INSERT INTO prepared_nul_payloads VALUES (?, ?, ?)";
        for (std::size_t id = 0; id < payloads.size(); ++id) {
            const auto& [body, blob] = payloads[id];
            (void)co_await db.execute(insert, id, body ? db_value(*body) : db_value(nullptr), blob ? db_value(as_bytes(*blob)) : db_value(nullptr));
        }

        constexpr std::array<std::string_view, 3> names{"row_key", "body_alias", "payload_alias"};
        const auto check_row = [&](const db_row& row, std::size_t id) {
            SCOPED_TRACE(id);
            ASSERT_TRUE(std::ranges::equal(row.column_names(), names));
            EXPECT_EQ(row.at("row_key").as<std::size_t>(), id);
            const auto& expected = payloads[id];
            EXPECT_EQ(row.at("body_alias").type(), expected.text_ ? db_value_type::string : db_value_type::null);
            EXPECT_EQ(row.at("body_alias").raw_text(), expected.text_);
            const auto blob = row.at("payload_alias");
            EXPECT_EQ(blob.type(), expected.binary_ ? db_value_type::bytes : db_value_type::null);
            const auto raw = blob.raw_bytes();
            if (expected.binary_) {
                EXPECT_TRUE(raw && std::ranges::equal(*raw, as_bytes(*expected.binary_)));
            } else {
                EXPECT_FALSE(raw);
            }
        };
        constexpr std::string_view select =
            "SELECT id AS row_key, body AS body_alias, payload AS payload_alias "
            "FROM prepared_nul_payloads WHERE id >= ? AND id < ? ORDER BY id";

        const auto buffered = co_await db.query(select, std::size_t{0}, payloads.size());
        EXPECT_TRUE(std::ranges::equal(buffered.column_names(), names));
        EXPECT_EQ(buffered.size(), payloads.size());
        for (std::size_t id = 0; id < (std::min)(buffered.size(), payloads.size()); ++id) {
            check_row(buffered[id], id);
        }

        auto streamed = co_await db.query_stream(select, std::size_t{0}, payloads.size());
        EXPECT_TRUE(std::ranges::equal(streamed.column_names(), names));
        for (std::size_t id = 0; id < payloads.size(); ++id) {
            const auto row = co_await streamed.read();
            if (!row) {
                ADD_FAILURE() << "Premature EOF before row " << id;
                break;
            }
            check_row(*row, id);
        }
        if (streamed.active()) {
            EXPECT_FALSE(co_await streamed.read());
        }
        EXPECT_FALSE(streamed.active());
        EXPECT_TRUE(std::ranges::equal(streamed.column_names(), names));

        auto partial = co_await db.query_stream(select, std::size_t{1}, payloads.size());
        if (const auto row = co_await partial.read()) {
            check_row(*row, 1);
        } else {
            ADD_FAILURE() << "Missing wide row before early close";
        }
        co_await partial.close();
        EXPECT_FALSE(partial.active());
        EXPECT_TRUE(std::ranges::equal(partial.column_names(), names));

        // The same session must still have its temporary table and the
        // same prepared query must return two non-NULL zero-length values.
        const auto narrow = co_await db.query(select, std::size_t{2}, std::size_t{4});
        EXPECT_EQ(narrow.size(), 2U);
        for (std::size_t i = 0; i < (std::min)(narrow.size(), std::size_t{2}); ++i) {
            check_row(narrow[i], 2 + i);
        }
        if (buffered.size() > 1) {
            check_row(buffered[1], 1);
        }
        const auto status = co_await db.query("SHOW SESSION STATUS WHERE Variable_name IN ('Com_stmt_close', 'Com_stmt_execute', 'Com_stmt_prepare')");
        // Both streams close their handles, while both buffered SELECTs
        // reuse one. The INSERT has three different parameter type signatures.
        EXPECT_EQ(mariadb_statement_test::values(status),
            (std::vector<std::optional<std::string>>{"Com_stmt_close", "2", "Com_stmt_execute", std::to_string(payloads.size() + 4), "Com_stmt_prepare", "6"}));
    });
}

TEST(Ruvia, db_mariadb_live_blob_family_keeps_text_and_bytes_distinct) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE native_blob_family (id INT PRIMARY KEY, "
            "tiny_text TINYTEXT, medium_text MEDIUMTEXT, long_text LONGTEXT, "
            "tiny_blob TINYBLOB, medium_blob MEDIUMBLOB, long_blob LONGBLOB) "
            "DEFAULT CHARACTER SET utf8mb4 COLLATE utf8mb4_bin");

        // The TINYTEXT value fits exactly 255 bytes, including the final
        // multibyte character. The LONG columns have large declared lengths
        // but need only small buffers for the values in these rows.
        const auto tiny_text = std::string(251, 't') + "\xF0\x9F\x8C\x8D";
        const auto medium_text = std::string(257, 'm') + "\xC3\xA9";
        const std::array<std::string_view, 3> text{tiny_text, medium_text, "\xE6\xBC\xA2"};
        const std::array bytes{
            std::string_view("a\0\xff", 3),
            std::string_view("\0b\x80\0", 4),
            std::string_view("\xff\0c", 3),
        };
        const auto as_bytes = [](std::string_view value) {
            return std::as_bytes(std::span(value));
        };
        (void)co_await db.execute("INSERT INTO native_blob_family VALUES (0, ?, ?, ?, ?, ?, ?)",
            text[0], text[1], text[2], as_bytes(bytes[0]), as_bytes(bytes[1]), as_bytes(bytes[2]));
        (void)co_await db.execute(
            "INSERT INTO native_blob_family VALUES (1, '', '', '', X'', X'', X''), "
            "(2, NULL, NULL, NULL, NULL, NULL, NULL)");

        constexpr std::array<std::string_view, 7> names{
            "id", "tiny_text", "medium_text", "long_text", "tiny_blob", "medium_blob", "long_blob"
        };
        const auto check_row = [&](const db_row& row, int id, bool prepared) {
            SCOPED_TRACE(id);
            ASSERT_TRUE(std::ranges::equal(row.column_names(), names));
            EXPECT_EQ(row.at("id").as<int>(), id);
            for (std::size_t i = 0; i < text.size(); ++i) {
                const auto text_name = names[i + 1];
                const auto blob_name = names[i + 1 + text.size()];
                const auto body = row.at(text_name);
                const auto blob = row.at(blob_name);
                if (id == 2) {
                    EXPECT_TRUE(body.is_null()) << text_name;
                    EXPECT_TRUE(blob.is_null()) << blob_name;
                    EXPECT_FALSE(body.raw_text()) << text_name;
                    EXPECT_FALSE(blob.raw_bytes()) << blob_name;
                } else {
                    EXPECT_EQ(body.type(), db_value_type::string) << text_name;
                    EXPECT_EQ(body.raw_text(), id == 0 ? text[i] : std::string_view{}) << text_name;
                    if (prepared) {
                        EXPECT_EQ(blob.type(), db_value_type::bytes) << blob_name;
                    }
                    const auto raw = blob.raw_bytes();
                    EXPECT_TRUE(raw && std::ranges::equal(*raw, as_bytes(id == 0 ? bytes[i] : std::string_view{}))) << blob_name;
                }
            }
        };

        constexpr std::string_view select =
            "SELECT id, tiny_text, medium_text, long_text, tiny_blob, medium_blob, long_blob "
            "FROM native_blob_family ORDER BY id";
        constexpr int row_count = 3;
        const auto check_buffered = [&](const db_rows& rows, bool prepared) {
            ASSERT_EQ(rows.size(), static_cast<std::size_t>(row_count));
            for (int id = 0; id < row_count; ++id) {
                check_row(rows[static_cast<std::size_t>(id)], id, prepared);
            }
        };
        {
            SCOPED_TRACE("buffered text");
            check_buffered(co_await db.query(select), false);
        }
        {
            SCOPED_TRACE("buffered prepared");
            check_buffered(co_await db.query(select), true);
        }
        {
            SCOPED_TRACE("streamed prepared");
            const auto stream_select = std::string(select) + " LIMIT ?";
            auto stream = co_await db.query_stream(stream_select, row_count);
            EXPECT_TRUE(std::ranges::equal(stream.column_names(), names));
            for (int id = 0; id < row_count; ++id) {
                const auto row = co_await stream.read();
                if (!row) {
                    ADD_FAILURE() << "Premature EOF before row " << id;
                    break;
                }
                check_row(*row, id, true);
            }
            if (stream.active()) {
                EXPECT_FALSE(co_await stream.read());
            }
            EXPECT_FALSE(stream.active());
        }

        // The parameterized INSERT and both prepared SELECTs use the binary protocol.
        const auto status = co_await db.query("SHOW SESSION STATUS LIKE 'Com_stmt_execute'");
        EXPECT_EQ(mariadb_statement_test::values(status),
            (std::vector<std::optional<std::string>>{"Com_stmt_execute", "3"}));
    });
}

TEST(Ruvia, db_mariadb_live_prepared_enum_set_and_json_keep_native_text_and_nulls) {
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE prepared_native_text ("
            "id INT PRIMARY KEY, body TEXT, state ENUM('', 'draft', 'ready'), "
            "tags SET('alpha', 'beta'), document JSON) DEFAULT CHARACTER SET utf8mb4");
        using text = std::optional<std::string_view>;
        struct input final {
            text body_;
            text state_;
            text tags_;
            text document_;
            text hex_;
        };
        constexpr std::array inputs{
            input{"", "", "", "null", ""},
            input{"plain", "draft", "beta,alpha", R"({"label":"plain"})", "706C61696E"},
            input{"A\xC3\xA9\xE6\xBC\xA2\xF0\x9F\x8C\x8D", "ready", "beta", "{\"label\":\"A\xC3\xA9\xE6\xBC\xA2\xF0\x9F\x8C\x8D\"}", "41C3A9E6BCA2F09F8C8D"},
            input{std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt},
            input{"\xE6\xBC\xA2", "draft", "", "[]", "E6BCA2"},
        };
        const auto bind = [](text value) {
            return value ? db_value(*value) : db_value(nullptr);
        };
        constexpr std::string_view insert = "INSERT INTO prepared_native_text VALUES (?, ?, ?, ?, ?)";
        for (std::size_t id = 0; id < inputs.size(); ++id) {
            const auto& in = inputs[id];
            const auto result = co_await db.execute(insert, id, bind(in.body_), bind(in.state_), bind(in.tags_), bind(in.document_));
            EXPECT_EQ(result.affected_rows(), 1U) << id;
        }

        constexpr std::string_view select =
            "SELECT id, body, state, tags, document, HEX(body) AS body_hex "
            "FROM prepared_native_text WHERE id >= ? ORDER BY id";
        static constexpr std::array<std::string_view, 6> names{"id", "body", "state", "tags", "document", "body_hex"};
        const auto check_row = [](const db_row& row, std::size_t id, const input& in) {
            SCOPED_TRACE(id);
            EXPECT_EQ(row.at("id").template as<std::size_t>(), id);
            const std::array<text, 5> expected{in.body_, in.state_, id == 1 ? text("alpha,beta") : in.tags_, in.document_, in.hex_};
            for (std::size_t i = 0; i < expected.size(); ++i) {
                const auto name = names[i + 1];
                EXPECT_EQ(row.at(name).type(), expected[i] ? db_value_type::string : db_value_type::null) << name;
                EXPECT_EQ(row.at(name).raw_text(), expected[i]) << name;
            }
        };
        const auto rows = co_await db.query(select, std::size_t{0});
        EXPECT_TRUE(std::ranges::equal(rows.column_names(), names));
        EXPECT_EQ(rows.size(), inputs.size());
        for (std::size_t id = 0; id < (std::min)(rows.size(), inputs.size()); ++id) {
            check_row(rows[id], id, inputs[id]);
        }
        const auto empty = co_await db.query(select, inputs.size());
        EXPECT_TRUE(empty.empty());
        EXPECT_TRUE(std::ranges::equal(empty.column_names(), names));
        const auto last = co_await db.query(select, inputs.size() - 1);
        EXPECT_EQ(last.size(), 1U);
        EXPECT_TRUE(std::ranges::equal(last.column_names(), names));
        if (last.size() == 1) {
            check_row(last.front(), inputs.size() - 1, inputs.back());
        }
        const auto status = co_await db.query("SHOW SESSION STATUS WHERE Variable_name IN ('Com_stmt_execute', 'Com_stmt_prepare')");
        // Two INSERT signatures (text and NULL), plus one reused SELECT.
        EXPECT_EQ(mariadb_statement_test::values(status),
            (std::vector<std::optional<std::string>>{"Com_stmt_execute", std::to_string(inputs.size() + 3), "Com_stmt_prepare", "3"}));
    });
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
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), config(peer));
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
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

TEST(Ruvia, db_mariadb_live_prepared_signed_temporals_match_text_and_stream) {
    using namespace std::chrono;
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        (void)co_await db.execute("SET SESSION time_zone = '+00:00', sql_mode = 'STRICT_ALL_TABLES,NO_ZERO_DATE,NO_ZERO_IN_DATE'");
        (void)co_await db.execute(
            "CREATE TEMPORARY TABLE prepared_temporals ("
            "id INT PRIMARY KEY, elapsed TIME(6), day DATE, recorded DATETIME(6))");
        constexpr std::string_view insert = "INSERT INTO prepared_temporals VALUES (?, ?, ?, ?)";
        const civil_date before_epoch = year{1969} / 12 / 31;
        const civil_date leap_day = year{2024} / 2 / 29;
        const auto before_midnight = sys_days{before_epoch} + days{1} - microseconds{1};
        const auto after_midnight = sys_days{leap_day} + microseconds{7};
        (void)co_await db.execute(insert, 1, "-00:00:00.000001", before_epoch, before_midnight);
        (void)co_await db.execute(insert, 2, nullptr, nullptr, nullptr);
        (void)co_await db.execute(insert, 3, "838:59:59.000007", leap_day, after_midnight);
        (void)co_await db.execute(insert, 4, "-25:01:02.003400", leap_day, after_midnight);

        const auto check_temporals = [&](const db_row& row, int id, bool native) {
            SCOPED_TRACE(id);
            EXPECT_EQ(row.at("id").as<int>(), id);
            if (id == 2) {
                for (const auto name : {"elapsed", "day", "recorded"}) {
                    EXPECT_TRUE(row.at(name).is_null()) << name;
                    EXPECT_FALSE(row.at(name).raw_text()) << name;
                }
                return;
            }
            constexpr std::array<std::string_view, 4> durations{"-00:00:00.000001", "", "838:59:59.000007", "-25:01:02.003400"};
            EXPECT_EQ(row.at("elapsed").raw_text(), durations[static_cast<std::size_t>(id - 1)]);
            const auto expected = id == 1 ? before_midnight : after_midnight;
            EXPECT_EQ(row.at("day").type(), native ? db_value_type::civil_date : db_value_type::string);
            EXPECT_EQ(row.at("day").as<std::string>(), id == 1 ? "1969-12-31" : "2024-02-29");
            EXPECT_EQ(row.at("day").as<civil_date>(), id == 1 ? before_epoch : leap_day);
            EXPECT_EQ(row.at("recorded").type(), native ? db_value_type::utc_microseconds : db_value_type::string);
            if (native) {
                EXPECT_FALSE(row.at("recorded").raw_text().has_value());
            } else {
                EXPECT_EQ(row.at("recorded").raw_text(), id == 1 ? "1969-12-31 23:59:59.999999" : "2024-02-29 00:00:00.000007");
            }
            EXPECT_EQ(row.at("recorded").as<utc_microseconds>(), expected);
            EXPECT_EQ(row.at("recorded").as<utc_milliseconds>(), floor<milliseconds>(expected));
            EXPECT_EQ(row.at("recorded").as<ruvia::utc_seconds>(), floor<seconds>(expected));
        };
        const auto check_rows = [&](const db_rows& rows, bool native) {
            ASSERT_EQ(rows.size(), 4U);
            for (int id = 1; id <= 4; ++id) {
                check_temporals(rows[static_cast<std::size_t>(id - 1)], id, native);
            }
        };

        // The first parameterless query provides the text baseline. The
        // parameterized query uses MYSQL_STMT in both buffered and stream modes.
        check_rows(co_await db.query("SELECT id, elapsed, day, recorded FROM prepared_temporals ORDER BY id"), false);
        const auto before = co_await db.query("SHOW SESSION STATUS LIKE 'Com_stmt_execute'");
        constexpr std::string_view query = "SELECT id, elapsed, day, recorded FROM prepared_temporals WHERE id >= ? ORDER BY id";
        check_rows(co_await db.query(query, 1), true);
        auto stream = co_await db.query_stream(query, 1);
        for (int id = 1; id <= 4; ++id) {
            const auto row = co_await stream.read();
            if (!row) {
                ADD_FAILURE() << "Premature EOF before temporal row " << id;
                break;
            }
            check_temporals(*row, id, true);
        }
        if (stream.active()) {
            EXPECT_FALSE(co_await stream.read());
        }
        EXPECT_FALSE(stream.active());

        // Use a different SQL string so the counter read itself stays on COM_QUERY.
        const auto after = co_await db.query("SHOW SESSION STATUS WHERE Variable_name = 'Com_stmt_execute'");
        EXPECT_EQ(before.size(), 1U);
        EXPECT_EQ(after.size(), 1U);
        if (before.size() == 1 && after.size() == 1) {
            const auto start = before.front()[1].as<unsigned int>();
            EXPECT_TRUE(start);
            if (start) {
                EXPECT_EQ(after.front()[1].as<unsigned int>(), *start + 2);
            }
        }
    });
}

TEST(Ruvia, db_mariadb_live_prepared_temporal_casts_keep_declared_precision_on_reuse) {
    using namespace std::chrono;
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        constexpr std::string_view query = "SELECT CAST(? AS TIME(3)) AS elapsed, CAST(? AS DATETIME(2)) AS recorded";
        const utc_microseconds whole = sys_days{year{2024} / 2 / 29} + hours{12} + minutes{34} + seconds{56};
        const auto fractional = whole + milliseconds{40};
        const auto check_case = [&](std::string_view text_sql, std::array<db_value, 2> params,
                                    std::optional<std::string_view> elapsed, std::optional<std::string_view> recorded,
                                    std::optional<utc_microseconds> instant) -> task<void> {
            const auto check = [&](const db_row& row, bool native) {
                EXPECT_EQ(row.at("elapsed").raw_text(), elapsed);
                EXPECT_EQ(row.at("elapsed").is_null(), !elapsed.has_value());
                EXPECT_EQ(row.at("recorded").is_null(), !recorded.has_value());
                if (recorded) {
                    if (native) {
                        EXPECT_EQ(row.at("recorded").type(), db_value_type::utc_microseconds);
                        EXPECT_FALSE(row.at("recorded").raw_text().has_value());
                    } else {
                        EXPECT_EQ(row.at("recorded").type(), db_value_type::string);
                        EXPECT_EQ(row.at("recorded").raw_text(), recorded);
                    }
                }
                EXPECT_EQ(row.at("recorded").as<utc_microseconds>(), instant);
            };
            const auto check_buffered = [&](const db_rows& rows, bool native) {
                ASSERT_EQ(rows.size(), 1U);
                check(rows.front(), native);
            };
            {
                SCOPED_TRACE("text");
                check_buffered(co_await db.query(text_sql), false);
            }
            const std::span<const db_value> bindings(params);
            {
                SCOPED_TRACE("prepared");
                check_buffered(co_await db.query(query, bindings), true);
            }
            {
                SCOPED_TRACE("prepared stream");
                auto stream = co_await db.query_stream(query, bindings);
                if (const auto row = co_await stream.read()) {
                    check(*row, true);
                    EXPECT_FALSE(co_await stream.read());
                } else {
                    ADD_FAILURE() << "No row for " << text_sql;
                }
            }
        };
        const auto before = co_await db.query("SHOW SESSION STATUS LIKE 'Com_stmt_execute'");
        co_await check_case("SELECT CAST('09:10:11.24' AS TIME(3)) AS elapsed, CAST('2024-02-29 12:34:56.04' AS DATETIME(2)) AS recorded",
            {db_value("09:10:11.24"), db_value(fractional)}, "09:10:11.240", "2024-02-29 12:34:56.04", fractional);
        co_await check_case("SELECT CAST(NULL AS TIME(3)) AS elapsed, CAST(NULL AS DATETIME(2)) AS recorded",
            {db_value(nullptr), db_value(nullptr)}, std::nullopt, std::nullopt, std::nullopt);
        co_await check_case("SELECT CAST('09:10:11' AS TIME(3)) AS elapsed, CAST('2024-02-29 12:34:56' AS DATETIME(2)) AS recorded",
            {db_value("09:10:11"), db_value(whole)}, "09:10:11.000", "2024-02-29 12:34:56.00", whole);
        // A different status query itself uses COM_QUERY, so only the six
        // executions of the temporal CASTs count here.
        const auto after = co_await db.query("SHOW SESSION STATUS WHERE Variable_name = 'Com_stmt_execute'");
        if (before.size() == 1 && after.size() == 1) {
            const auto count = before.front().at("Value").as<unsigned>();
            EXPECT_TRUE(count);
            if (count) {
                EXPECT_EQ(after.front().at("Value").as<unsigned>(), *count + 6);
            }
        } else {
            ADD_FAILURE() << "Missing MariaDB session statement counters";
        }
    });
}

TEST(Ruvia, db_mariadb_live_prepared_interval_results_keep_calendar_types_and_precision) {
    using namespace std::chrono;
    using namespace ruvia;
    mariadb_statement_test::with_live_mariadb([](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        constexpr std::string_view query =
            "SELECT DATE '2024-01-31' + INTERVAL ? MONTH AS billing_date, "
            "TIMESTAMP '2024-02-29 23:59:59.999998' + INTERVAL ? MICROSECOND AS recorded";
        const auto check = [](const db_row& row, std::string_view date_text, civil_date date,
                               std::string_view timestamp_text, utc_microseconds timestamp, bool native) {
            EXPECT_EQ(row.at("billing_date").type(), native ? db_value_type::civil_date : db_value_type::string);
            if (!native) {
                EXPECT_EQ(row.at("billing_date").raw_text(), date_text);
            } else {
                EXPECT_FALSE(row.at("billing_date").raw_text().has_value());
            }
            EXPECT_EQ(row.at("billing_date").as<civil_date>(), date);
            EXPECT_EQ(row.at("recorded").type(), native ? db_value_type::utc_microseconds : db_value_type::string);
            if (!native) {
                EXPECT_EQ(row.at("recorded").raw_text(), timestamp_text);
            } else {
                EXPECT_FALSE(row.at("recorded").raw_text().has_value());
            }
            EXPECT_EQ(row.at("recorded").as<utc_microseconds>(), timestamp);
        };

        const auto before = co_await db.query("SHOW SESSION STATUS LIKE 'Com_stmt_execute'");
        const auto text = co_await db.query(
            "SELECT DATE '2024-01-31' + INTERVAL 1 MONTH AS billing_date, "
            "TIMESTAMP '2024-02-29 23:59:59.999998' + INTERVAL 5 MICROSECOND AS recorded");
        const auto prepared = co_await db.query(query, 1, 5);
        const auto march = sys_days{year{2024} / 3 / 1};
        if (text.size() != 1) {
            ADD_FAILURE() << "Expected one interval result row, got " << text.size();
        } else {
            check(text.front(), "2024-02-29", year{2024} / 2 / 29, "2024-03-01 00:00:00.000003", march + microseconds{3}, false);
        }
        if (prepared.size() != 1) {
            ADD_FAILURE() << "Expected one interval result row, got " << prepared.size();
        } else {
            check(prepared.front(), "2024-02-29", year{2024} / 2 / 29, "2024-03-01 00:00:00.000003", march + microseconds{3}, true);
        }

        // Reuse the integer bindings with a negative month and an exact
        // midnight: DATETIME(6) must still include all six fractional digits.
        auto stream = co_await db.query_stream(query, -1, 2);
        if (const auto row = co_await stream.read()) {
            check(*row, "2023-12-31", year{2023} / 12 / 31, "2024-03-01 00:00:00.000000", march, true);
            EXPECT_FALSE(co_await stream.read());
        } else {
            ADD_FAILURE() << "Missing streamed interval result";
        }

        const auto nulls = co_await db.query(query, nullptr, nullptr);
        if (nulls.size() == 1) {
            EXPECT_TRUE(nulls.front().at("billing_date").is_null());
            EXPECT_TRUE(nulls.front().at("recorded").is_null());
        } else {
            ADD_FAILURE() << "Missing nullable interval result";
        }
        // Different SQL keeps the counter read on COM_QUERY.
        const auto after = co_await db.query("SHOW SESSION STATUS WHERE Variable_name = 'Com_stmt_execute'");
        if (before.size() == 1 && after.size() == 1) {
            const auto count = before.front().at("Value").as<unsigned>();
            EXPECT_TRUE(count);
            if (count) {
                EXPECT_EQ(after.front().at("Value").as<unsigned>(), *count + 3);
            }
        } else {
            ADD_FAILURE() << "Missing MariaDB session statement counter";
        }
    });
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
            std::vector<reply>({
                {.rows_ = std::vector<std::string>({std::string("warm0")})},
                {.rows_ = std::vector<std::string>({std::string("p0")}), .hold_ = 1},
                {.rows_ = std::vector<std::string>({std::string("p1")}), .hold_ = 1},
                {.rows_ = std::vector<std::string>({std::string("after")})},
            }),
            peer_type::after_startup::reaccept, 2);
        auto cfg = config(peer);
        cfg.pool_size_per_worker_ = 2;
        decltype(auto) context_value = test::new_test_io_context();
        auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
        db_client client(attachment.loop(), cfg);
        std::array<pipeline_test::outcome, 2> warm;
        std::array<pipeline_test::outcome, 2> concurrent;
        test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
            const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            co_await query_with(executor, "SELECT v FROM t WHERE id = ?", warm[0], std::int64_t{10});
            task_scope parallel(connected.worker());
            parallel.spawn(query_with(executor, "SELECT v FROM t WHERE id = ?", concurrent[0], std::int64_t{11}));
            parallel.spawn(query_with(executor, "SELECT v FROM t WHERE id = ?", concurrent[1], std::int64_t{12}));
            (void)co_await sleep_for(connected.worker(), std::chrono::milliseconds(30));
            peer.release_hold(1);
            co_await parallel.join();
            co_await query_with(executor, "SELECT v FROM t WHERE id = ?", warm[1], std::int64_t{13});
        });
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
            std::vector<reply>({
                {
                    .columns_ = std::vector<column>({
                        {.name_ = std::string("id"), .type_ = type_longlong, .length_ = 20},
                        {.name_ = std::string("payload"), .type_ = type_blob, .length_ = 65535},
                    }),
                    .binary_rows_ = std::vector<binary_row>({
                        binary_row({little(static_cast<std::uint64_t>(-99), 8), binary_wide}),
                        binary_row({little(42, 8), text("short")}),
                    }),
                },
                {.rows_ = std::vector<std::string>({std::string("reused")})},
            }),
            peer_type::after_startup::idle);
        decltype(auto) context_value = test::new_test_io_context();
        auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
        db_client client(attachment.loop(), config(peer));
        std::vector<std::pair<std::int64_t, std::string>> streamed;
        pipeline_test::outcome after;
        test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
            const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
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
        EXPECT_TRUE((peer.maria_commands() == std::vector<std::string>({
                                                  std::string("prepare:SELECT id, payload FROM items WHERE k = ?"),
                                                  std::string("execute:1:s:alpha"),
                                                  std::string("close:1"),
                                                  std::string("query:SELECT v FROM after_stream"),
                                              })));
    }
}

// CALL, leading executable comments, and LOAD are never cached as prepared,
// whereas RETURNING and parenthesized SELECT prepare and execute normally.
TEST(Ruvia, db_mariadb_statements_the_binary_protocol_runs_otherwise_are_never_prepared) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    constexpr std::array<std::string_view, 3> text_only{"/* note */ CALL p()", "/*!100000 SELECT v FROM t */", "LOAD XML INFILE 'x' INTO TABLE t"};
    std::vector<reply> replies(12, reply{.rows_ = std::vector<std::string>({std::string("v")})});
    replies[7] = {.rows_ = {"*"}};
    peer_type peer(std::move(replies), peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), config(peer));
    std::array<pipeline_test::outcome, 11> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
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
    EXPECT_TRUE((peer.maria_commands() == expected));
}

// DATETIME and TIME of AUTO_SEC_PART_DIGITS show six fractional digits when
// the value has a fraction and none otherwise; non-finite binary DOUBLEs are
// rejected by as<double>().
TEST(Ruvia, db_mariadb_prepared_auto_fractional_temporals_format_cleanly) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    constexpr std::uint8_t auto_digits = 39;
    const std::vector<column> columns({{.name_ = std::string("dd"), .type_ = type_double, .decimals_ = 6, .length_ = 20}, {.name_ = std::string("dt"), .type_ = type_datetime, .decimals_ = auto_digits, .length_ = 26}, {.name_ = std::string("t"), .type_ = type_time, .decimals_ = auto_digits, .length_ = 17}});
    const std::vector<binary_row> rows({binary_row({std::string(real(std::numeric_limits<double>::infinity())), std::string(datetime(1970, 1, 1, 0, 0, 1, 500000)), std::string(time(false, 0, 0, 0, 1, 500000))}), binary_row({std::string(real(std::numeric_limits<double>::quiet_NaN())), std::string(datetime(1970, 1, 1, 0, 0, 1)), std::string(time(false, 0, 1, 2, 3))}), binary_row({std::string(real(-std::numeric_limits<double>::infinity())), std::string(datetime(2020, 1, 1, 10, 0, 0, 10)), std::string(time(true, 1, 10, 0, 0, 250000))})});
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("x")})}, {.columns_ = std::vector<ruvia::test::backend_startup_peer::maria_column>(columns), .binary_rows_ = std::vector<std::vector<std::optional<std::string>>>(rows)}}), peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), config(peer));
    std::optional<db_rows> text_rows;
    std::optional<db_rows> prepared_rows;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        co_await twice(connected.executor().with_options({.timeout_ = std::chrono::seconds(5)}), "SELECT * FROM auto", text_rows, prepared_rows);
    });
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
    const std::vector<column> padded({{.name_ = std::string("y"), .type_ = type_year, .flags_ = unsigned_flag | zerofill_flag, .length_ = 4}});
    const std::vector<column> plain({{.name_ = std::string("y"), .type_ = type_year, .flags_ = unsigned_flag, .length_ = 4}});
    peer_type peer(
        std::vector<ruvia::test::backend_startup_peer::maria_reply>({
            {.rows_ = std::vector<std::string>({std::string("0000")})},
            {.columns_ = padded, .binary_rows_ = {binary_row({little(0, 2)}), binary_row({little(2155, 2)})}},
            {.rows_ = std::vector<std::string>({std::string("0")})},
            {.columns_ = plain, .binary_rows_ = {binary_row({little(0, 2)}), binary_row({little(2026, 2)})}},
        }),
        peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), config(peer));
    std::optional<db_rows> text_padded;
    std::optional<db_rows> prep_padded;
    std::optional<db_rows> text_plain;
    std::optional<db_rows> prep_plain;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        co_await twice(executor, "SELECT y FROM t", text_padded, prep_padded);
        co_await twice(executor, "SELECT MIN(y) AS y FROM t", text_plain, prep_plain);
    });
    ASSERT_TRUE(prep_padded.has_value());
    EXPECT_TRUE((values(*prep_padded) == std::vector<std::optional<std::string>>({std::string("0000"), std::string("2155")})));
    ASSERT_TRUE(prep_plain.has_value());
    ASSERT_EQ(prep_plain->size(), std::size_t{2});
    EXPECT_EQ((*prep_plain)[0].at("y").type(), db_value_type::unsigned_value);
    EXPECT_EQ((*prep_plain)[0].at("y").as<std::uint16_t>(), std::optional<std::uint16_t>(0));
    EXPECT_EQ((*prep_plain)[1].at("y").as<std::uint16_t>(), std::optional<std::uint16_t>(2026));
    EXPECT_TRUE((peer.maria_commands() == std::vector<std::string>({
                                              std::string("query:SELECT y FROM t"),
                                              std::string("prepare:SELECT y FROM t"),
                                              std::string("execute:1:"),
                                              std::string("query:SELECT MIN(y) AS y FROM t"),
                                              std::string("prepare:SELECT MIN(y) AS y FROM t"),
                                              std::string("execute:2:"),
                                          })));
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
    const std::vector<column> one({{.name_ = std::string("v")}});
    const std::vector<column> two({{.name_ = std::string("v")}, {.name_ = std::string("w")}});
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("1")})}, {.columns_ = std::vector<ruvia::test::backend_startup_peer::maria_column>(one), .binary_rows_ = std::vector<std::vector<std::optional<std::string>>>({std::vector<std::optional<std::string>>({std::string(text("1"))})})}, {.columns_ = std::vector<ruvia::test::backend_startup_peer::maria_column>(two), .binary_rows_ = std::vector<std::vector<std::optional<std::string>>>({std::vector<std::optional<std::string>>({std::string(text("2")), std::string(text("2"))}), std::vector<std::optional<std::string>>({std::string(text("3")), std::string(text("4"))})})}, {.columns_ = std::vector<ruvia::test::backend_startup_peer::maria_column>(two), .binary_rows_ = std::vector<std::vector<std::optional<std::string>>>({std::vector<std::optional<std::string>>({std::string(text("3")), std::string(text("2"))})})}}), peer_type::after_startup::reaccept);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), config(peer));
    std::array<pipeline_test::outcome, 4> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        for (auto& result : outcomes) {
            co_await query_with(executor, "SELECT NEXTVAL(s), t.* FROM t", result);
        }
    });
    EXPECT_TRUE(outcomes[0].value_ == "1");
    EXPECT_TRUE(outcomes[1].value_ == "1");
    EXPECT_TRUE(outcomes[2].error_ == backend_error_code::command_failed);
    EXPECT_TRUE(outcomes[2].value_.empty());
    EXPECT_TRUE(outcomes[3].value_ == "3|2");
    EXPECT_TRUE((peer.maria_commands() == std::vector<std::string>({std::string("query:SELECT NEXTVAL(s), t.* FROM t"), std::string("prepare:SELECT NEXTVAL(s), t.* FROM t"), std::string("execute:1:"), std::string("execute:1:"), std::string("close:1"), std::string("prepare:SELECT NEXTVAL(s), t.* FROM t"), std::string("execute:2:")})));
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

// Inside a transaction the statement whose result changed shape fails as a
// statement, not as a lost connection: the transaction rolls back on the
// same connection, and the statement is prepared anew on its next use.
TEST(Ruvia, db_mariadb_statement_whose_result_changed_shape_fails_inside_a_transaction) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    const std::vector<column> one({{.name_ = std::string("v")}});
    const std::vector<column> two({{.name_ = std::string("v")}, {.name_ = std::string("w")}});
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.column_ = std::string(""), .status_ = 3}, {.rows_ = std::vector<std::string>({std::string("1")}), .status_ = 3}, {.status_ = 3, .columns_ = std::vector<ruvia::test::backend_startup_peer::maria_column>(one), .binary_rows_ = std::vector<std::vector<std::optional<std::string>>>({std::vector<std::optional<std::string>>({std::string(text("1"))})})}, {.status_ = 3, .columns_ = std::vector<ruvia::test::backend_startup_peer::maria_column>(two), .binary_rows_ = std::vector<std::vector<std::optional<std::string>>>({std::vector<std::optional<std::string>>({std::string(text("1")), std::string(text("2"))})})}, {.column_ = std::string("")}, {.rows_ = std::vector<std::string>({std::string("after")})}}), peer_type::after_startup::reaccept);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), config(peer));
    std::vector<std::string> results{};
    std::optional<std::error_code> failure;
    pipeline_test::outcome after;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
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
    EXPECT_TRUE((results == std::vector<std::string>({std::string("1"), std::string("1")})));
    EXPECT_TRUE(failure == backend_error_code::command_failed);
    EXPECT_TRUE(after.value_ == "after");
    EXPECT_TRUE((peer.maria_commands() == std::vector<std::string>({std::string("query:START TRANSACTION"), std::string("query:SELECT * FROM t"), std::string("prepare:SELECT * FROM t"), std::string("execute:1:"), std::string("execute:1:"), std::string("query:ROLLBACK"), std::string("close:1"), std::string("prepare:SELECT * FROM t"), std::string("execute:2:")})));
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
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("text")})}, {.rows_ = std::vector<std::string>({std::string("second")}), .read_hold_ = 1}, {.rows_ = std::vector<std::string>({std::string("third")})}}), peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), config(peer));
    std::array<pipeline_test::outcome, 4> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(20)});
        co_await pipeline_test::query(executor, sql, outcomes[0]);
        stop_source stop;
        const auto stoppable = executor.with_options({.stop_token_ = stop.token()});
        task_scope first(connected.worker());
        task_scope second(connected.worker());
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
        EXPECT_TRUE((std::vector<std::string>(commands.begin() + 2, commands.end()) == std::vector<std::string>({std::string("query:SELECT v FROM t"), std::string("prepare:SELECT v FROM t"), std::string("execute:2:")})));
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
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("1")})}, {.rows_ = std::vector<std::string>({std::string("2")}), .error_ = std::string("DOUBLE value is out of range"), .code_ = 1690, .sql_state_ = std::string("22003"), .error_after_rows_ = true}, {.rows_ = std::vector<std::string>({std::string("b")})}, {.rows_ = std::vector<std::string>({std::string("b")})}, unknown, {.rows_ = std::vector<std::string>({std::string("b")})}}), peer_type::after_startup::reaccept);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), config(peer));
    std::array<pipeline_test::outcome, 5> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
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
    EXPECT_TRUE((peer.maria_commands() == std::vector<std::string>({std::string("query:SELECT v * 3 FROM t"), std::string("prepare:SELECT v * 3 FROM t"), std::string("execute:1:"), std::string("reset:1"), std::string("query:SELECT v FROM u"), std::string("prepare:SELECT v FROM u"), std::string("execute:2:"), std::string("execute:2:"), std::string("close:2"), std::string("prepare:SELECT v FROM u"), std::string("execute:3:")})));
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

// The same prepared statement runs again after its rows failed (1242, a
// subquery returning more than one row): its next execution goes out and
// reads its own response, and the statements behind it get theirs, on the
// same connection.
TEST(Ruvia, db_mariadb_prepared_statement_runs_again_after_its_rows_failed) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("1")})}, {.rows_ = std::vector<std::string>({std::string("2")}), .error_ = std::string("Subquery returns more than 1 row"), .code_ = 1242, .sql_state_ = std::string("21000"), .error_after_rows_ = true}, {.rows_ = std::vector<std::string>({std::string("3")})}, {.rows_ = std::vector<std::string>({std::string("f1")})}, {.rows_ = std::vector<std::string>({std::string("f2")})}}), peer_type::after_startup::reaccept);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), config(peer));
    std::array<pipeline_test::outcome, 5> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        co_await pipeline_test::query(executor, "SELECT (SELECT v FROM t)", outcomes[0]);
        co_await pipeline_test::query(executor, "SELECT (SELECT v FROM t)", outcomes[1]);
        task_scope together(connected.worker());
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
    EXPECT_TRUE((peer.maria_commands() == std::vector<std::string>({std::string("query:SELECT (SELECT v FROM t)"), std::string("prepare:SELECT (SELECT v FROM t)"), std::string("execute:1:"), std::string("reset:1"), std::string("execute:1:"), std::string("query:SELECT v FROM f1"), std::string("query:SELECT v FROM f2")})));
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

// A cached statement keeps the session state it was prepared in, so a change
// the session reports (here sql_mode: PIPES_AS_CONCAT, ANSI_QUOTES) drops
// every cached statement: it is closed on the server, runs as text, and is
// prepared anew under the new state on its second use after the change.
TEST(Ruvia, db_mariadb_session_change_drops_the_cached_statements) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("a")})}, {.rows_ = std::vector<std::string>({std::string("b")})}, {.column_ = std::string(""), .tracked_ = std::vector<std::pair<std::string, std::string>>({{std::string("sql_mode"), std::string("PIPES_AS_CONCAT,ANSI_QUOTES,STRICT_TRANS_TABLES")}})}, {.rows_ = std::vector<std::string>({std::string("c")})}, {.rows_ = std::vector<std::string>({std::string("d")})}}), peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), config(peer));
    std::array<pipeline_test::outcome, 5> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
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
    EXPECT_TRUE((peer.maria_commands() == std::vector<std::string>({std::string("query:SELECT 'a' || 'b' AS v"), std::string("prepare:SELECT 'a' || 'b' AS v"), std::string("execute:1:"), std::string("query:SET SESSION sql_mode = CONCAT(@@sql_mode, ',PIPES_AS_CONCAT,ANSI_QUOTES')"), std::string("query:SELECT 'a' || 'b' AS v"), std::string("close:1"), std::string("prepare:SELECT 'a' || 'b' AS v"), std::string("execute:2:")})));
    EXPECT_EQ(peer.maria_session_setups(), std::size_t{1});
}

// A rowless stream still executed SET before its shape was refused. A
// non-transactional session flag must not retire the connection, and its
// tracked sql_mode change must invalidate statements prepared in the old mode.
TEST(Ruvia, db_mariadb_rowless_stream_preserves_session_changes_and_invalidates_prepared_statements) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("0")})}, {.rows_ = std::vector<std::string>({std::string("0")})}, {.column_ = std::string(""), .status_ = 514, .tracked_ = std::vector<std::pair<std::string, std::string>>({{std::string("sql_mode"), std::string("PIPES_AS_CONCAT,NO_BACKSLASH_ESCAPES")}})}, {.rows_ = std::vector<std::string>({std::string("ab")}), .status_ = 514}, {.rows_ = std::vector<std::string>({std::string("ab")}), .status_ = 514}}), peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), config(peer));
    std::array<pipeline_test::outcome, 4> outcomes;
    bool refused = false;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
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
    EXPECT_TRUE((peer.maria_commands() == std::vector<std::string>({std::string("query:SELECT 'a' || 'b' AS v"), std::string("prepare:SELECT 'a' || 'b' AS v"), std::string("execute:1:"), std::string("query:SET SESSION sql_mode = 'PIPES_AS_CONCAT,NO_BACKSLASH_ESCAPES'"), std::string("query:SELECT 'a' || 'b' AS v"), std::string("close:1"), std::string("prepare:SELECT 'a' || 'b' AS v"), std::string("execute:2:")})));
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

// While the session's client character set is not the utf8mb4 the
// connection opened with, nothing runs prepared: the binary protocol converts
// parameters otherwise than the text protocol does literals. Back on utf8mb4,
// statements are prepared again.
TEST(Ruvia, db_mariadb_statements_run_as_text_while_the_client_character_set_differs) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    const std::vector<std::pair<std::string, std::string>> gbk({{std::string("character_set_client"), std::string("gbk")}, {std::string("character_set_connection"), std::string("gbk")}, {std::string("character_set_results"), std::string("gbk")}});
    const std::vector<std::pair<std::string, std::string>> utf8mb4({{std::string("character_set_client"), std::string("utf8mb4")}, {std::string("character_set_connection"), std::string("utf8mb4")}, {std::string("character_set_results"), std::string("utf8mb4")}});
    std::vector<reply> replies({{.column_ = std::string(""), .tracked_ = std::vector<std::pair<std::string, std::string>>(gbk)}});
    replies.insert(replies.end(), 3, reply{.rows_ = std::vector<std::string>({std::string("v")})});
    replies.push_back({.column_ = "", .tracked_ = utf8mb4});
    replies.insert(replies.end(), 2, reply{.rows_ = std::vector<std::string>({std::string("v")})});
    peer_type peer(std::move(replies), peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), config(peer));
    std::array<pipeline_test::outcome, 7> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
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
    EXPECT_TRUE((peer.maria_commands() == std::vector<std::string>({std::string("query:SET NAMES gbk"), std::string("query:SELECT v FROM t"), std::string("query:SELECT v FROM t"), std::string("query:SELECT v FROM t"), std::string("query:SET NAMES utf8mb4"), std::string("query:SELECT v FROM t"), std::string("prepare:SELECT v FROM t"), std::string("execute:1:")})));
}

// SET and USE are never retained in the statement cache: parameterless USE
// runs via COM_QUERY, and parameterized SET executes as a transient one-shot
// MYSQL_STMT closed right after execution, while its tracked session change
// retires previously cached handles.
TEST(Ruvia, db_mariadb_set_and_use_are_not_cached) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("a")})}, {.rows_ = std::vector<std::string>({std::string("b")})}, {.column_ = std::string("")}, {.column_ = std::string("")}, {.column_ = std::string("")}, {.column_ = std::string(""), .tracked_ = std::vector<std::pair<std::string, std::string>>({{std::string("sql_mode"), std::string("PIPES_AS_CONCAT")}})}, {.rows_ = std::vector<std::string>({std::string("c")})}, {.rows_ = std::vector<std::string>({std::string("d")})}}), peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), config(peer));
    std::array<pipeline_test::outcome, 8> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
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
    EXPECT_TRUE((peer.maria_commands() == std::vector<std::string>({
                                              std::string("query:SELECT v FROM t"),
                                              std::string("prepare:SELECT v FROM t"),
                                              std::string("execute:1:"),
                                              std::string("query:USE other"),
                                              std::string("query:USE other"),
                                              std::string("prepare:SET SESSION sql_mode = ?"),
                                              std::string("execute:2:s:STRICT_TRANS_TABLES"),
                                              std::string("close:2"),
                                              std::string("prepare:SET SESSION sql_mode = ?"),
                                              std::string("execute:3:s:PIPES_AS_CONCAT"),
                                              std::string("close:3"),
                                              std::string("query:SELECT v FROM t"),
                                              std::string("close:1"),
                                              std::string("prepare:SELECT v FROM t"),
                                              std::string("execute:4:"),
                                          })));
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
        std::vector<reply> replies({{.rows_ = std::vector<std::string>({std::string("a")})}, {.rows_ = std::vector<std::string>({std::string("b")})}, {.column_ = std::string(""), .tracked_ = std::vector<std::pair<std::string, std::string>>({{std::string(variable), std::string("gbk")}})}});
        replies.insert(replies.end(), 2, reply{.rows_ = std::vector<std::string>({std::string("x")})});
        replies.push_back({.column_ = "", .tracked_ = {{variable, "utf8mb4"}}});
        replies.insert(replies.end(), 2, reply{.rows_ = std::vector<std::string>({std::string("y")})});
        peer_type peer(std::move(replies), peer_type::after_startup::idle);
        decltype(auto) context_value = test::new_test_io_context();
        auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
        db_client client(attachment.loop(), config(peer));
        std::array<pipeline_test::outcome, 4> outcomes;
        test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
            const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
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
        EXPECT_TRUE((peer.maria_commands() ==
            std::vector<std::string>({
                std::string("query:SELECT v FROM t"),
                std::string("prepare:SELECT v FROM t"),
                std::string("execute:1:"),
                std::string("query:SET SESSION ") + variable + " = gbk",
                std::string("close:1"),
                std::string("prepare:SELECT ? AS v"),
                std::string("execute:2:s:") + invalid,
                std::string("close:2"),
                std::string("prepare:SELECT ? AS v"),
                std::string("execute:3:s:") + invalid,
                std::string("close:3"),
                std::string("query:SET SESSION ") + variable + " = utf8mb4",
                std::string("prepare:SELECT ? AS v"),
                std::string("execute:4:s:") + invalid,
                std::string("execute:4:s:") + invalid,
            })));
    }
}

// A server that does not track its session, or a session whose tracking a
// statement turned off (the server does not report that change), runs nothing
// prepared: a later change of its state could not be heard.
TEST(Ruvia, db_mariadb_untracked_session_runs_nothing_prepared) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    {
        peer_type peer(std::vector<reply>(3, reply{.rows_ = std::vector<std::string>({std::string("v")})}), peer_type::after_startup::idle, 1, false);
        decltype(auto) context_value = test::new_test_io_context();
        auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
        db_client client(attachment.loop(), config(peer));
        std::array<pipeline_test::outcome, 3> outcomes;
        test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
            const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            for (auto& result : outcomes) {
                co_await pipeline_test::query(executor, "SELECT v FROM t", result);
            }
        });
        for (const auto& result : outcomes) {
            EXPECT_TRUE(result.value_ == "v");
        }
        EXPECT_TRUE(peer.maria_session_setups() == 0);
        EXPECT_TRUE((peer.maria_commands() == std::vector<std::string>(3, "query:SELECT v FROM t")));
    }
    {
        std::vector<reply> replies({{.rows_ = std::vector<std::string>({std::string("v")})}, {.rows_ = std::vector<std::string>({std::string("v")})}, {.column_ = std::string("")}});
        replies.insert(replies.end(), 2, reply{.rows_ = std::vector<std::string>({std::string("v")})});
        peer_type peer(std::move(replies), peer_type::after_startup::idle);
        decltype(auto) context_value = test::new_test_io_context();
        auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
        db_client client(attachment.loop(), config(peer));
        std::array<pipeline_test::outcome, 5> outcomes;
        test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
            const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[0]);
            co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[1]);
            co_await pipeline_test::execute(executor, "SET SESSION session_track_system_variables = ''", outcomes[2]);
            co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[3]);
            co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[4]);
        });
        EXPECT_TRUE(!outcomes[2].error_.has_value());
        EXPECT_TRUE(outcomes[3].value_ == "v");
        EXPECT_TRUE(outcomes[4].value_ == "v");
        EXPECT_TRUE((peer.maria_commands() == std::vector<std::string>({std::string("query:SELECT v FROM t"), std::string("prepare:SELECT v FROM t"), std::string("execute:1:"), std::string("query:SET SESSION session_track_system_variables = ''"), std::string("query:SELECT v FROM t"), std::string("query:SELECT v FROM t")})));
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
    std::vector<reply> replies(cached * 2 + calls * 2 + 1 + cached, reply{.rows_ = std::vector<std::string>({std::string("v")})});
    replies[cached * 2 + calls * 2] = {.rows_ = {std::string(server_tracked_list)}};
    peer_type peer(std::move(replies), peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), config(peer));
    std::size_t failures = 0;
    const auto select = [](std::size_t index) {
        return "SELECT v FROM t" + std::string(std::to_string(index));
    };
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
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
            co_await run("CALL p" + std::string(std::to_string(index)) + "()");
            co_await run("CALL p" + std::string(std::to_string(index)) + "()");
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
        unexpected += commands[cached * 3 + calls * 2 + 1 + index] == "execute:" + std::string(std::to_string(index + 1)) + ":" ? 0 : 1;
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
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("a")})}, {.rows_ = std::vector<std::string>({std::string("b")})}, {.column_ = std::string(""), .affected_rows_ = 1, .tracked_ = std::vector<std::pair<std::string, std::string>>({{std::string("last_gtid"), std::string("0-1-5")}})}, {.column_ = std::string(""), .tracked_ = std::vector<std::pair<std::string, std::string>>({{std::string("autocommit"), std::string("OFF")}})}, {.rows_ = std::vector<std::string>({std::string("c")})}}), peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), config(peer));
    std::array<pipeline_test::outcome, 5> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[0]);
        co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[1]);
        co_await pipeline_test::execute(executor, "INSERT INTO t (v) VALUES ('w')", outcomes[2]);
        co_await pipeline_test::execute(executor, "SET autocommit = 0", outcomes[3]);
        co_await pipeline_test::query(executor, "SELECT v FROM t", outcomes[4]);
    });
    EXPECT_TRUE(outcomes[2].affected_rows_ == 1);
    EXPECT_TRUE(outcomes[4].value_ == "c");
    EXPECT_TRUE((peer.maria_commands() == std::vector<std::string>({std::string("query:SELECT v FROM t"), std::string("prepare:SELECT v FROM t"), std::string("execute:1:"), std::string("query:INSERT INTO t (v) VALUES ('w')"), std::string("query:SET autocommit = 0"), std::string("execute:1:")})));
}

// A stored procedure may turn session tracking off without a report, so the
// first prepared execution after a CALL reads the tracked variables back:
// still tracked, the cached statement runs; no longer, every statement runs
// as text on that connection.
TEST(Ruvia, db_mariadb_call_has_the_tracked_variables_read_back) {
    using namespace ruvia;
    using namespace mariadb_statement_test;
    peer_type peer(std::vector<ruvia::test::backend_startup_peer::maria_reply>({{.rows_ = std::vector<std::string>({std::string("a")})}, {.rows_ = std::vector<std::string>({std::string("b")})}, {.column_ = std::string("")}, {.rows_ = std::vector<std::string>({std::string(server_tracked_list)})}, {.rows_ = std::vector<std::string>({std::string("c")})}, {.column_ = std::string("")}, {.rows_ = std::vector<std::string>({std::string("time_zone")})}, {.rows_ = std::vector<std::string>({std::string("d")})}, {.rows_ = std::vector<std::string>({std::string("e")})}}), peer_type::after_startup::idle);
    decltype(auto) context_value = test::new_test_io_context();
    auto attachment = event_loop_attachment(context_value, {.queue_capacity_ = 8});
    db_client client(attachment.loop(), config(peer));
    std::array<pipeline_test::outcome, 7> outcomes;
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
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
    EXPECT_TRUE((peer.maria_commands() == std::vector<std::string>({std::string("query:SELECT v FROM t"), std::string("prepare:SELECT v FROM t"), std::string("execute:1:"), std::string("query:CALL p()"), std::string("query:SELECT @@session_track_system_variables"), std::string("execute:1:"), std::string("query:CALL p()"), std::string("query:SELECT @@session_track_system_variables"), std::string("query:SELECT v FROM t"), std::string("query:SELECT v FROM t")})));
}
