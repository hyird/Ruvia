#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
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

#include "db/pipeline_test_support.h"
#include "db_pipeline_harness.h"
#include "ruvia/db_entity_codec.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_pg_query.h"
#include "ruvia/db_query.h"
#include "ruvia/model_containers.h"

namespace pipeline_test {
enum class shape_state : std::uint8_t { cold,
    quoted,
    null_label };
RUVIA_ENUM(shape_state, RUVIA_ENUM_VALUE(shape_state::cold, "cold"), RUVIA_ENUM_VALUE(shape_state::quoted, R"(comma,quote"slash\)"), RUVIA_ENUM_VALUE(shape_state::null_label, "NULL"));
using shape_states = ruvia::model_array<std::optional<shape_state>>;
RUVIA_MODEL(prepared_shape,
    RUVIA_REQUIRED_FIELD(point, std::string, RUVIA_NULLABLE),
    RUVIA_REQUIRED_FIELD(states, shape_states, RUVIA_NULLABLE),
    RUVIA_REQUIRED_FIELD(score, int, RUVIA_NULLABLE),
    RUVIA_REQUIRED_FIELD(state, shape_state, RUVIA_NULLABLE));
}  // namespace pipeline_test

namespace {
using namespace ruvia;
using pipeline_test::plan_executions;
using pipeline_test::plan_query;

void expect_text_field(const db_field& f, std::optional<std::string_view> expected) {
    EXPECT_EQ(f.type(), expected ? db_value_type::string : db_value_type::null);
    EXPECT_EQ(f.is_null(), !expected);
    EXPECT_EQ(f.as<std::string_view>(), expected);
}
}  // namespace

TEST(Ruvia, db_postgresql_live_unnest_temporal_eras) {
    using namespace std::chrono;
    constexpr std::array dates{year{-1} / 1 / 2, year{0} / 2 / 29, year{2024} / 2 / 29, year{10000} / 1 / 2};
    std::array<utc_microseconds, dates.size()> stamps;
    for (std::size_t i = 0; i < dates.size(); ++i) {
        stamps[i] = sys_days{dates[i]} + 12h + 123456us;
    }

    pg_unnest_batch batch;
    batch.add_column("d", "date", std::span<const civil_date>(dates));
    auto invalid = dates;
    invalid.back() = year{10000} / 2 / 30;
    EXPECT_THROW(batch.add_column("invalid_day", "date", std::span<const civil_date>(invalid)), std::invalid_argument);
    batch.add_column("plain", "timestamp", std::span<const utc_microseconds>(stamps));
    batch.add_column("zoned", "timestamptz", std::span<const utc_microseconds>(stamps));
    ASSERT_EQ(batch.column_count(), 3U);
    ASSERT_EQ(batch.params().size(), 3U);

    pipeline_test::run_prepared(db_driver::postgresql, {}, [&](const db_executor db) -> task<void> {
        (void)co_await db.execute("SET TIME ZONE 'Asia/Kolkata'");
        // Compare extended timestamps on the server: the mapped timestamp domain is four-digit.
        const auto sql = "SELECT d, ARRAY[d] AS dates, plain = d + TIME '12:00:00.123456' AS local_ok, zoned AT TIME ZONE 'UTC' = plain AS utc_ok FROM " + batch.unnest_sql() + " ORDER BY d";
        const auto rows = co_await db.query(sql, batch.params());
        EXPECT_EQ(rows.size(), dates.size());
        for (std::size_t i = 0; i < (std::min)(dates.size(), rows.size()); ++i) {
            EXPECT_EQ(rows[i].at("d").as<civil_date>(), dates[i]);
            EXPECT_EQ(decode_db_field<std::vector<civil_date>>(rows[i].at("dates")), std::vector{dates[i]});
            EXPECT_EQ(rows[i].at("local_ok").as<bool>(), true);
            EXPECT_EQ(rows[i].at("utc_ok").as<bool>(), true);
        }
    });
}

TEST(Ruvia, db_postgresql_live_prepared_temporal_intervals_and_infinities) {
    using namespace std::chrono;
    const utc_microseconds modern = sys_days(year{2024} / 2 / 29) + 123456us;
    const utc_microseconds hist = sys_days(year{1900} / 1 / 1) + 123456us;
    const utc_microseconds before_ep = utc_microseconds{} - 1us;
    const utc_microseconds first_ad = sys_days(year{1} / 1 / 1) + 123456us;
    const utc_microseconds last_4d = sys_days(year{9999} / 12 / 31) + days{1} - 1us;
    constexpr std::string_view text = "\\x00805cff \xc3\xa9";
    std::array<std::byte, 256> bin{};
    for (std::size_t i = 0; i < bin.size(); ++i) {
        bin[i] = static_cast<std::byte>(i);
    }
    constexpr auto big = std::numeric_limits<std::uint64_t>::max();
    const decimal exact("-1234567890.123456789");

    pipeline_test::run_prepared(db_driver::postgresql, {}, [&](const db_executor db) -> task<void> {
        (void)co_await db.execute("SET DateStyle = 'ISO, MDY'");
        (void)co_await db.execute("SET bytea_output = 'hex'");
        (void)co_await db.execute("SET TIME ZONE 'Asia/Kolkata'");

        // 1. Timestamps, timestamptz across zones, dates, bytea (hex & escape), BC / year-10000 eras.
        constexpr std::string_view ts_sql = "SELECT $1::timestamp AS plain, $2::timestamptz AS zoned, $2::timestamptz::text AS ztxt, $3::date AS day, $4::numeric AS big, $5::float8 AS real, $6::text AS text, $7 AS bin, NULL::bytea AS miss, ''::bytea AS emp, $8::numeric AS exact";
        struct tcase {
            utc_microseconds ts;
            civil_date d;
            std::string_view ztxt;
        };
        const auto check_ts = [&](const db_row& r, const tcase& c) {
            EXPECT_TRUE(r.at("day").as<civil_date>() == c.d && r.at("plain").as<utc_microseconds>() == c.ts && r.at("plain").as<ruvia::utc_seconds>() == floor<seconds>(c.ts));
            EXPECT_TRUE(r.at("zoned").type() == db_value_type::utc_microseconds && !r.at("zoned").raw_text() && r.at("ztxt").raw_text() == c.ztxt && r.at("zoned").as<utc_microseconds>() == c.ts);
            EXPECT_TRUE(r.at("big").as<std::uint64_t>() == big && r.at("real").as<double>() == -1.25 && r.at("exact").as<decimal>() == exact && r.at("text").raw_text() == text);
            const auto rb = r.at("bin").raw_bytes(), eb = r.at("emp").raw_bytes();
            EXPECT_TRUE(rb && std::ranges::equal(*rb, bin) && r.at("miss").is_null() && eb && eb->empty());
        };
        for (const auto& c : std::array{tcase{modern, year{2024} / 2 / 29, "2024-02-29 05:30:00.123456+05:30"}, tcase{hist, year{1900} / 1 / 1, "1900-01-01 05:21:10.123456+05:21:10"}, tcase{before_ep, year{1969} / 12 / 31, "1970-01-01 05:29:59.999999+05:30"}, tcase{last_4d, year{9999} / 12 / 31, "10000-01-01 05:29:59.999999+05:30"}}) {
            const auto rows = co_await db.query(ts_sql, c.ts, c.ts, c.d, big, -1.25, text, byte_view(bin), exact);
            if (!rows.empty()) {
                check_ts(rows.front(), c);
            }
        }
        EXPECT_GE(plan_executions(co_await db.query(plan_query, ts_sql)), 2);

        (void)co_await db.execute("SET TIME ZONE 'America/St_Johns'");
        (void)co_await db.execute("SET bytea_output = 'escape'");
        const tcase sj{first_ad, year{1} / 1 / 1, "0001-12-31 20:29:08.123456-03:30:52 BC"};
        auto sj_s = co_await db.query_stream(ts_sql, sj.ts, sj.ts, sj.d, big, -1.25, text, byte_view(bin), exact);
        if (const auto r = co_await sj_s.read(); r) {
            check_ts(*r, sj);
        }
        EXPECT_FALSE(co_await sj_s.read());

        const auto era_bind = co_await db.query("SELECT $1::timestamp = TIMESTAMP '0001-02-29 12:00:00 BC' AS leap, $2::timestamptz = TIMESTAMPTZ '0002-01-02 00:00:00+00 BC' AS past, $3::timestamp = TIMESTAMP '10000-01-02 00:00:00' AS fut", utc_microseconds(sys_days{year{0} / 2 / 29} + hours{12}), utc_microseconds(sys_days{year{-1} / 1 / 2}), utc_microseconds(sys_days{year{10000} / 1 / 2}));
        EXPECT_TRUE(!era_bind.empty() && era_bind.front().at("leap").as<bool>() == true && era_bind.front().at("past").as<bool>() == true && era_bind.front().at("fut").as<bool>() == true);
        const auto eras = co_await db.query("SELECT TIMESTAMPTZ '0001-02-29 12:00:00+00 BC' AS leap, TIMESTAMPTZ '0002-01-02 00:00:00+00 BC' AS past, TIMESTAMPTZ '10000-01-02 00:00:00+00' AS fut");
        EXPECT_EQ(eras.front().at("leap").as<utc_microseconds>(), sys_days{year{0} / 2 / 29} + hours{12});
        EXPECT_THROW((void)eras.front().at("past").as<utc_microseconds>(), conversion_error);
        EXPECT_THROW((void)eras.front().at("fut").as<utc_microseconds>(), conversion_error);

        // 2. BC leap day dates & out-of-range dates + temporal infinities distinct from NULL.
        constexpr std::string_view bc_sql = "SELECT stamp::date AS day, stamp, ARRAY[stamp::date] AS days FROM (SELECT $1::timestamp + step * INTERVAL '1 day' AS stamp FROM generate_series(0, 2) AS step) AS s ORDER BY stamp";
        constexpr std::array bc_dates{year{0} / 2 / 28, year{0} / 2 / 29, year{0} / 3 / 1};
        for (int i = 0; i < 3; ++i) {
            const auto rows = co_await db.query(bc_sql, "0001-02-28 23:59:59.123456 BC");
            EXPECT_EQ(rows.size(), 3U);
            for (std::size_t p = 0; p < (std::min)(rows.size(), std::size_t{3}); ++p) {
                EXPECT_TRUE(rows[p].at("day").as<civil_date>() == bc_dates[p] && decode_db_field<std::vector<civil_date>>(rows[p].at("days")) == std::vector{bc_dates[p]});
                EXPECT_THROW((void)rows[p].at("stamp").as<civil_date>(), conversion_error);
                EXPECT_THROW((void)rows[p].at("day").as<utc_microseconds>(), conversion_error);
            }
        }
        const auto out_d = co_await db.query("SELECT DATE '0002-12-31 BC' AS past, DATE '10000-01-01' AS fut, DATE '65537-01-02' AS beyond");
        EXPECT_TRUE(out_d.front().at("past").as<civil_date>() == (year{-1} / 12 / 31) && out_d.front().at("fut").as<civil_date>() == (year{10000} / 1 / 1) && out_d.front().at("beyond").raw_text() == "65537-01-02");
        const auto bounds = co_await db.query(
            "SELECT ARRAY[DATE '32767-12-31'] AS last_day, ARRAY[DATE '65537-01-02'] AS beyond, "
            "'9999-12-31 23:59:59-00:00:01'::text AS overflow, '0000-01-01 00:00:00+00:00:01'::text AS underflow");
        EXPECT_EQ(decode_db_field<std::vector<civil_date>>(bounds.front().at("last_day")), std::vector{year{32767} / 12 / 31});
        EXPECT_THROW((void)decode_db_field<std::vector<civil_date>>(bounds.front().at("beyond")), conversion_error);
        EXPECT_THROW((void)bounds.front().at("overflow").as<utc_microseconds>(), conversion_error);
        EXPECT_THROW((void)bounds.front().at("underflow").as<utc_microseconds>(), conversion_error);
        const auto past_text = out_d.front().at("past").try_as<std::string>();
        EXPECT_TRUE(!past_text && past_text.error().code() == conversion_error::code_type::out_of_range);

        (void)co_await db.execute("SET TIME ZONE 'UTC'");
        constexpr std::string_view wide_sql = "SELECT $1::timestamptz AS stamp";
        std::string wide_stamp = "10000-01-02 00:00:00.123+00";
        for (int i = 0; i < 4; ++i) {
            const auto rows = co_await db.query(wide_sql, wide_stamp);
            wide_stamp = rows.front().at("stamp").as<std::string>().value();
            EXPECT_EQ(wide_stamp, "10000-01-02 00:00:00.123+00");
        }
        EXPECT_GE(plan_executions(co_await db.query(plan_query, wide_sql)), 2);
        constexpr std::string_view inf_sql = "SELECT day::date AS day, plain::timestamp AS plain, zoned::timestamptz AS zoned FROM (VALUES (0, $1::text, $1::text, $1::text), (1, NULL, NULL, NULL), (2, $2::text, $2::text, $2::text)) AS s(p, day, plain, zoned) ORDER BY p";
        const auto inf_rows = co_await db.query(inf_sql, "infinity", "-infinity");
        EXPECT_EQ(inf_rows.size(), 3U);
        if (inf_rows.size() == 3U) {
            EXPECT_EQ(inf_rows[0].at("day").as<std::string_view>(), "infinity");
            EXPECT_THROW((void)inf_rows[0].at("day").as<civil_date>(), conversion_error);
            EXPECT_THROW((void)inf_rows[0].at("zoned").as<utc_microseconds>(), conversion_error);
            EXPECT_TRUE(inf_rows[1].at("day").is_null() && !inf_rows[1].at("plain").as<utc_microseconds>().has_value());
            const std::string fallback = "unknown";
            EXPECT_EQ(inf_rows[1].get_or<std::string_view>("day", fallback).data(), fallback.data());
            EXPECT_EQ(inf_rows[2].at("plain").as<std::string_view>(), "-infinity");
        }

        // 3. timetz wall clock & offset across SET TIME ZONE; interval & interval[] across IntervalStyle.
        constexpr std::string_view tz_sql = "SELECT clock, EXTRACT(TIMEZONE FROM clock)::integer AS off, DATE '2024-02-29' + clock AS inst FROM (VALUES ($1::text::time with time zone)) AS s(clock)";
        constexpr std::string_view clk = "01:15:42.123456+05:45";
        constexpr auto clk_inst = sys_days{year{2024} / 2 / 28} + hours{19} + minutes{30} + seconds{42} + 123456us;
        for (int i = 0; i < 3; ++i) {
            const auto r = co_await db.query(tz_sql, clk);
            EXPECT_TRUE(r.front().at("clock").raw_text() == clk && r.front().at("off").as<int>() == 20700 && r.front().at("inst").as<utc_microseconds>() == clk_inst);
            EXPECT_THROW((void)r.front().at("clock").as<utc_microseconds>(), conversion_error);
        }
        (void)co_await db.execute("SET TIME ZONE INTERVAL '-03:30' HOUR TO MINUTE");
        auto tz_s = co_await db.query_stream(tz_sql, clk);
        if (const auto r = co_await tz_s.read(); r) {
            EXPECT_TRUE(r->at("clock").raw_text() == clk && r->at("inst").as<utc_microseconds>() == clk_inst);
        }
        EXPECT_FALSE(co_await tz_s.read());

        constexpr std::string_view iv_sql = "SELECT '1 year 2 mons 3 days 04:05:06.123456'::interval AS span, '-0.000001 seconds'::interval AS neg, '23:59:59.999999'::time(3) AS clock, '24:00:00-03:30'::timetz AS zoned WHERE $1::integer > 0";
        for (const auto& [style, exp_span, exp_neg] : std::array{
                 std::tuple{"postgres", "1 year 2 mons 3 days 04:05:06.123456", "-00:00:00.000001"},
                 std::tuple{"postgres_verbose", "@ 1 year 2 mons 3 days 4 hours 5 mins 6.123456 secs", "@ 0.000001 secs ago"},
                 std::tuple{"sql_standard", "+1-2 +3 +4:05:06.123456", "-0:00:00.000001"},
                 std::tuple{"iso_8601", "P1Y2M3DT4H5M6.123456S", "PT-0.000001S"},
             }) {
            (void)co_await db.query("SELECT set_config('IntervalStyle', $1, false)", style);
            const auto r = co_await db.query(iv_sql, 1);
            EXPECT_TRUE(r.front().at("span").raw_text() == exp_span && r.front().at("neg").raw_text() == exp_neg && r.front().at("clock").raw_text() == "24:00:00" && r.front().at("zoned").raw_text() == "24:00:00-03:30");
        }
        constexpr std::string_view iva_sql = "SELECT ARRAY[make_interval(days => $1::integer, secs => -0.125), NULL, make_interval(secs => -3600.5)] AS d";
        (void)co_await db.execute("SET plan_cache_mode = 'force_generic_plan'");
        (void)co_await db.execute("SET IntervalStyle = 'postgres'");
        (void)co_await db.query(iva_sql, 3);
        const auto iva_pg = co_await db.query(iva_sql, 3);
        (void)co_await db.execute("SET IntervalStyle = 'iso_8601'");
        const auto iva_iso = co_await db.query(iva_sql, 3);
        EXPECT_EQ(iva_pg.front().at("d").raw_text(), R"({"3 days -00:00:00.125",NULL,-01:00:00.5})");
        EXPECT_EQ(iva_iso.front().at("d").raw_text(), "{P3DT-0.125S,NULL,PT-1H-0.5S}");
    });
}

TEST(Ruvia, db_postgresql_live_prepared_numeric_floats_identity_and_uuid) {
    pipeline_test::run_prepared(db_driver::postgresql, {}, [](const db_executor db) -> task<void> {
        // 1. Numeric/decimal conversions, limits, scale, overflow, NaN/Infinity, and cast rounding.
        constexpr auto min_i64 = std::numeric_limits<std::int64_t>::min(), max_i64 = std::numeric_limits<std::int64_t>::max();
        constexpr auto max_u64 = std::numeric_limits<std::uint64_t>::max();
        constexpr float tiny_f = std::numeric_limits<float>::denorm_min();
        constexpr double tiny_d = std::numeric_limits<double>::denorm_min();
        const decimal exact("1234567890123456789.123456789");
        constexpr std::string_view num_sql =
            "SELECT $1::bigint AS si, $1::bigint::numeric AS sn, $2::numeric AS un, $2::numeric + 1 AS beyond_u, $3::real AS sf, $4::float8 AS df, "
            "$5::numeric(28,9) AS exact, $5::numeric(29,10) AS padded, $6::numeric AS miss, 0.000::numeric AS z, 1.25::numeric AS frac, "
            "-0.0000000000000000000000000001::numeric AS smallest, 1234567890123456789.12340000::numeric AS scaled, "
            "12345678901234567890123456789::numeric AS over, '1234x'::text AS bad, 'NaN'::numeric AS nan, 'Infinity'::numeric AS pinf, '-Infinity'::numeric AS ninf";
        const auto check_err = []<typename t>(const db_field& f, conversion_error::code_type c) {
            try {
                (void)f.as<t>();
                ADD_FAILURE();
            } catch (const conversion_error& e) {
                EXPECT_EQ(e.code(), c);
            }
        };
        for (const auto sv : {min_i64, max_i64, std::int64_t{0}}) {
            const auto rows = co_await db.query(num_sql, sv, max_u64, tiny_f, tiny_d, exact, nullptr);
            const auto r = rows.front();
            EXPECT_TRUE(r.at("si").as<std::int64_t>() == sv && r.at("sn").as<std::int64_t>() == sv && r.at("un").as<std::uint64_t>() == max_u64);
            EXPECT_TRUE(r.at("sf").as<float>() == tiny_f && r.at("df").as<double>() == tiny_d && r.at("exact").as<decimal>() == exact);
            EXPECT_TRUE(r.at("scaled").as<decimal>()->scale() == 8 && r.at("z").as<decimal>() == decimal{} && r.at("smallest").as<decimal>() == decimal("-0.0000000000000000000000000001"));
            EXPECT_TRUE(r.at("miss").is_null() && !r.at("miss").as<decimal>().has_value());
            check_err.template operator()<std::int64_t>(r.at("un"), conversion_error::code_type::out_of_range);
            check_err.template operator()<std::uint64_t>(r.at("beyond_u"), conversion_error::code_type::out_of_range);
            check_err.template operator()<decimal>(r.at("padded"), conversion_error::code_type::out_of_range);
            check_err.template operator()<decimal>(r.at("over"), conversion_error::code_type::out_of_range);
            check_err.template operator()<std::int64_t>(r.at("frac"), conversion_error::code_type::invalid_format);
            check_err.template operator()<decimal>(r.at("bad"), conversion_error::code_type::invalid_format);
            for (const auto* col : {"nan", "pinf", "ninf"}) {
                check_err.template operator()<decimal>(r.at(col), conversion_error::code_type::invalid_format);
                check_err.template operator()<double>(r.at(col), conversion_error::code_type::invalid_format);
            }
        }
        EXPECT_GE(plan_executions(co_await db.query(plan_query, num_sql)), 2);

        for (const auto& [u, sh, rnd] : std::array{std::tuple{9007199254740993ULL, "0.001234", "0.00123"}, std::tuple{9223372036854775809ULL, "-0.005555", "-0.00556"}, std::tuple{18446744073709551614ULL, "0", "0.00000"}}) {
            db_query q;
            q.select({db_expr::value(u).cast({.data_type_ = db_data_type::numeric, .precision_ = 20}).as("u"), db_expr::value(decimal(sh)).cast({.data_type_ = db_data_type::numeric, .precision_ = 3, .scale_ = 5}).as("s")});
            const auto c = q.compile(db_driver::postgresql);
            const auto rows = co_await db.query(c.sql(), c.params());
            EXPECT_TRUE(rows.front().at("u").as<std::uint64_t>() == u && rows.front().at("s").as<decimal>()->to_string() == rnd);
        }

        // 2. Float8 signed zero (-0.0 vs +0.0) & generated IDENTITY smallint/integer/bigint.
        constexpr std::string_view f8_sql = "SELECT r AS v, pg_catalog.float8send(r) AS bits FROM (VALUES (1, $1::float8), (2, NULL::float8), (3, $2::float8)) AS s(p, r) ORDER BY p";
        for (int i = 0; i < 3; ++i) {
            const auto rows = co_await db.query(f8_sql, -0.0, 0.0);
            EXPECT_EQ(rows.size(), 3U);
            if (rows.size() == 3U) {
                EXPECT_TRUE(std::signbit(*rows[0].at("v").as<double>()) && (*rows[0].at("bits").raw_bytes())[0] == std::byte{0x80});
                EXPECT_TRUE(rows[1].at("v").is_null() && !std::signbit(*rows[2].at("v").as<double>()));
            }
        }

        (void)co_await db.execute("CREATE TEMP TABLE id_samples (k text PRIMARY KEY, s smallint GENERATED ALWAYS AS IDENTITY (START WITH 30000), i integer GENERATED ALWAYS AS IDENTITY (START WITH 70000), w bigint GENERATED ALWAYS AS IDENTITY (START WITH 9007199254740993))");
        for (std::size_t idx = 0; idx < 3; ++idx) {
            const auto r = co_await db.query("INSERT INTO id_samples (k) VALUES ($1) RETURNING s, i, w", "k" + std::to_string(idx));
            EXPECT_TRUE(r.front().at("s").as<std::int16_t>() == static_cast<std::int16_t>(30000 + idx) && r.front().at("i").as<std::int32_t>() == static_cast<std::int32_t>(70000 + idx) && r.front().at("w").as<std::int64_t>() == 9007199254740993LL + static_cast<std::int64_t>(idx));
        }

        // 3. UUID (binary OID, nil, text fallback, uuid_send) and uuid[].
        constexpr std::array octets{std::byte{0x00}, std::byte{0x11}, std::byte{0x22}, std::byte{0x33}, std::byte{0x44}, std::byte{0x55}, std::byte{0x76}, std::byte{0x77}, std::byte{0x88}, std::byte{0x99}, std::byte{0xaa}, std::byte{0xbb}, std::byte{0xcc}, std::byte{0xdd}, std::byte{0xee}, std::byte{0xff}};
        constexpr uuid known{octets}, nil{};
        constexpr std::string_view u_sql = "SELECT id, uuid_send(id) AS wire, ARRAY[id, NULL::uuid, '00000000-0000-0000-0000-000000000000'::uuid] AS ids FROM (VALUES (1, $1::uuid), (2, $2::uuid), (3, NULL::uuid)) AS s(p, id) ORDER BY p";
        for (const bool typed : {true, false}) {
            const db_value p1 = typed ? db_value(known) : db_value(nullptr);
            const db_value p2 = typed ? db_value(nil) : db_value("{00112233-4455-7677-8899-AABBCCDDEEFF}");
            for (int iter = 0; iter < 3; ++iter) {
                const auto rows = co_await db.query(u_sql, p1, p2);
                EXPECT_EQ(rows.size(), 3U);
                if (rows.size() == 3U) {
                    const auto& krow = typed ? rows[0] : rows[1];
                    EXPECT_TRUE(krow.at("id").type() == db_value_type::uuid && krow.at("id").as<uuid>() == known && std::ranges::equal(*krow.at("wire").raw_bytes(), octets));
                    const auto arr = decode_db_field<std::vector<std::optional<uuid>>>(krow.at("ids"));
                    EXPECT_EQ(arr, (std::vector<std::optional<uuid>>{known, std::nullopt, nil}));
                    EXPECT_TRUE(rows[2].at("id").is_null());
                }
            }
        }
        auto us = co_await db.query_stream(u_sql, known, nil);
        const auto ur = co_await us.read();
        EXPECT_TRUE(ur && ur->at("id").as<uuid>() == known);
        co_await us.close();
    });
}

TEST(Ruvia, db_postgresql_live_prepared_text_json_bytea_arrays_and_native_fallbacks) {
    using namespace std::string_view_literals;
    pipeline_test::run_prepared(db_driver::postgresql, {}, [](const db_executor db) -> task<void> {
        // 1. Text/JSON/JSONB/bytea (hex & escape) + 11-param typed binding + 130-column wide bytea spill.
        std::array<std::byte, 258> payload{std::byte{0x5c}, std::byte{0x78}};
        for (std::size_t i = 0; i < 256; ++i) {
            payload[i + 2] = static_cast<std::byte>(i);
        }
        constexpr fixed_string mixed_sql = "SELECT ARRAY[$1::bigint,$2::bigint,$3::bigint,$4::bigint,$5::bigint,$6::bigint,$7::bigint,$8::bigint,$9::bigint] AS nums, $10::bytea AS bin, $11::float8 AS dbl";
        const auto mixed = co_await db.query<mixed_sql>(-1, 2U, 3, 4U, 5, 6U, 7, 8U, -9, byte_view(payload), 10.25);
        EXPECT_TRUE(mixed.front().at("nums").raw_text() == "{-1,2,3,4,5,6,7,8,-9}" && std::ranges::equal(*mixed.front().at("bin").raw_bytes(), payload) && mixed.front().at("dbl").as<double>() == 10.25);

        constexpr std::string_view txt = " \xc3\xa9 e\xcc\x81 \xf0\x9f\x98\x80\n\\x00 ";
        constexpr std::string_view js = "{ \"word\" : \"\xc3\xa9 e\\u0301 \\uD83D\\uDE00\" }";
        constexpr std::string_view jb = "{\"word\": \"\xc3\xa9 e\xcc\x81 \xf0\x9f\x98\x80\"}";
        (void)co_await db.execute("CREATE TEMP TABLE prep_docs (id int PRIMARY KEY, plain text, orig json, norm jsonb, bin bytea)");
        (void)co_await db.execute("INSERT INTO prep_docs VALUES ($1,$2,$3,$4,$5)", 1, txt, js, js, byte_view(payload));
        (void)co_await db.execute("INSERT INTO prep_docs VALUES ($1,$2,$3,$4,$5)", 2, std::string_view{}, "\"\"", "\"\"", byte_view{});
        (void)co_await db.execute("INSERT INTO prep_docs VALUES ($1,$2,$3,$4,$5)", 3, nullptr, "null", "null", nullptr);
        (void)co_await db.execute("INSERT INTO prep_docs VALUES ($1,$2,$3,$4,$5)", 4, nullptr, nullptr, nullptr, nullptr);
        for (const auto* mode : {"SET bytea_output = 'hex'", "SET bytea_output = 'escape'"}) {
            (void)co_await db.execute(mode);
            const auto rows = co_await db.query("SELECT plain, orig, norm, bin FROM prep_docs ORDER BY id");
            EXPECT_EQ(rows.size(), 4U);
            if (rows.size() == 4U) {
                EXPECT_TRUE(rows[0].at("plain").raw_text() == txt && rows[0].at("orig").raw_text() == js && rows[0].at("norm").raw_text() == jb && std::ranges::equal(*rows[0].at("bin").raw_bytes(), payload));
                EXPECT_TRUE(rows[1].at("plain").raw_text() == "" && rows[1].at("bin").raw_bytes()->empty());
                EXPECT_TRUE(rows[2].at("orig").raw_text() == "null" && rows[3].at("orig").is_null() && rows[3].at("bin").is_null());
            }
        }
        std::string wide = "SELECT chr(92) || 'x00ff'";
        for (std::size_t c = 1; c < 130; ++c) {
            wide.append((c == 63 || c == 64 || c == 129) ? ", decode('00ff', 'hex')" : ", chr(92) || 'x00ff'");
        }
        const auto wrows = co_await db.query(wide);
        EXPECT_EQ(wrows.front().size(), 130U);
        if (wrows.front().size() == 130U) {
            EXPECT_TRUE(wrows.front()[63].type() == db_value_type::bytes && wrows.front()[64].type() == db_value_type::bytes && wrows.front()[129].type() == db_value_type::bytes && wrows.front()[0].raw_text() == "\\x00ff");
        }

        // 2. Table-driven native PG text-fallback & canonical-text types (buffered reuse + stream + NULL).
        (void)co_await db.execute("SET lc_monetary = 'C'");
        (void)co_await db.execute("SET search_path = pg_catalog");
        (void)co_await db.execute("SET DateStyle = 'ISO, MDY'");
        (void)co_await db.execute("CREATE TEMP TABLE comp_res (id integer, label text)");
        struct native_case {
            std::string_view sql;
            std::string_view param;
            std::string_view expected;
            db_value_type type = db_value_type::string;
        };
        const std::array native_cases{
            native_case{"SELECT v FROM (VALUES (0,$1::text::xml),(1,NULL)) AS s(p,v) ORDER BY p", "<note>caf\xc3\xa9</note>", "<note>caf\xc3\xa9</note>"},
            native_case{"SELECT v FROM (VALUES (0,$1::\"char\"),(1,NULL)) AS s(p,v) ORDER BY p", "", ""},
            native_case{"SELECT v FROM (VALUES (0,$1::timestamp),(1,NULL)) AS s(p,v) ORDER BY p", "294276-12-31 23:59:59.999999", "294276-12-31 23:59:59.999999"},
            native_case{"SELECT v FROM (VALUES (0,$1::timestamp),(1,NULL)) AS s(p,v) ORDER BY p", "0002-01-02 00:00:00.12 BC", "0002-01-02 00:00:00.12 BC"},
            native_case{"SELECT v FROM (VALUES (0,$1::time),(1,NULL)) AS s(p,v) ORDER BY p", "03:04:05.000120", "03:04:05.00012"},
            native_case{"SELECT v FROM (VALUES (0,$1::time),(1,NULL)) AS s(p,v) ORDER BY p", "24:00:00", "24:00:00"},
            native_case{"SELECT v FROM (VALUES (0,$1::oid),(1,NULL)) AS s(p,v) ORDER BY p", "4294967295", "4294967295", db_value_type::unsigned_value},
            native_case{"SELECT v FROM (VALUES (0,$1::tid),(1,NULL)) AS s(p,v) ORDER BY p", "(12,3)", "(12,3)"},
            native_case{"SELECT v FROM (VALUES (0,ROW(7,$1::text)::pg_temp.comp_res),(1,NULL)) AS s(p,v) ORDER BY p", "", R"((7,""))"},
            native_case{"SELECT v FROM (VALUES (0,$1::numeric::money),(1,NULL)) AS s(p,v) ORDER BY p", "1234567.8", "$1,234,567.80"},
            native_case{"SELECT v FROM (VALUES (0,$1::varbit::bit(10)),(1,NULL)) AS s(p,v) ORDER BY p", "00101", "0010100000"},
            native_case{"SELECT v FROM (VALUES (0,$1::pg_lsn),(1,NULL)) AS s(p,v) ORDER BY p", "0000000a/000bcdef", "A/BCDEF"},
            native_case{"SELECT v FROM (VALUES (0,$1::pg_snapshot),(1,NULL)) AS s(p,v) ORDER BY p", "04294967300:04294967310:04294967300", "4294967300:4294967310:4294967300"},
            native_case{"SELECT v FROM (VALUES (0,$1::text::jsonpath),(1,NULL)) AS s(p,v) ORDER BY p", "lax $.items[0].name", R"($."items"[0]."name")"},
            native_case{"SELECT v FROM (VALUES (0,$1::regconfig),(1,NULL)) AS s(p,v) ORDER BY p", "pg_catalog.english", "english"},
            native_case{"SELECT v FROM (VALUES (0,$1::regdictionary),(1,NULL)) AS s(p,v) ORDER BY p", "pg_catalog.english_stem", "english_stem"},
            native_case{"SELECT v FROM (VALUES (0,$1::tsvector),(1,NULL)) AS s(p,v) ORDER BY p", "beta:2B alpha:3D,1A", "'alpha':1A,3 'beta':2B"},
            native_case{"SELECT v FROM (VALUES (0,$1::jsonb),(1,NULL)) AS s(p,v) ORDER BY p", R"([{"label":"a","id":1}])", R"([{"id": 1, "label": "a"}])"},
            native_case{"SELECT v FROM (VALUES (0,$1::inet),(1,NULL)) AS s(p,v) ORDER BY p", "127.0.0.42/32", "127.0.0.42"},
            native_case{"SELECT v FROM (VALUES (0,$1::cidr),(1,NULL)) AS s(p,v) ORDER BY p", "127.0.0.0/24", "127.0.0.0/24"},
            native_case{"SELECT v FROM (VALUES (0,$1::inet),(1,NULL)) AS s(p,v) ORDER BY p", "2001:db8:0:0:0:0:0:42/64", "2001:db8::42/64"},
            native_case{"SELECT v FROM (VALUES (0,$1::inet),(1,NULL)) AS s(p,v) ORDER BY p", "::1/128", "::1"},
            native_case{"SELECT v FROM (VALUES (0,$1::inet),(1,NULL)) AS s(p,v) ORDER BY p", "::c000:201/120", "::192.0.2.1/120"},
            native_case{"SELECT v FROM (VALUES (0,$1::cidr),(1,NULL)) AS s(p,v) ORDER BY p", "::c000:201/128", "::192.0.2.1/128"},
            native_case{"SELECT v FROM (VALUES (0,$1::cidr),(1,NULL)) AS s(p,v) ORDER BY p", "2001:db8::1/128", "2001:db8::1/128"},
            native_case{"SELECT v FROM (VALUES (0,$1::macaddr),(1,NULL)) AS s(p,v) ORDER BY p", "08-00-2B-01-02-03", "08:00:2b:01:02:03"},
            native_case{"SELECT v FROM (VALUES (0,$1::macaddr8),(1,NULL)) AS s(p,v) ORDER BY p", "08-00-2B-01-02-03", "08:00:2b:ff:fe:01:02:03"},
            native_case{"SELECT v FROM (VALUES (0,$1::int4multirange),(1,NULL)) AS s(p,v) ORDER BY p", "{[8,9],(0,2],[3,4)}", "{[1,4),[8,10)}"},
            native_case{"SELECT v FROM (VALUES (0,$1::daterange),(1,NULL)) AS s(p,v) ORDER BY p", "[-infinity,infinity]", "[-infinity,infinity]"},
            native_case{"SELECT v FROM (VALUES (0,$1::path),(1,NULL)) AS s(p,v) ORDER BY p", " [ ( 1.25, -2 ), ( 3, 4.5 ) ] ", "[(1.25,-2),(3,4.5)]"},
            native_case{"SELECT v FROM (VALUES (0,$1::box[]),(1,NULL)) AS s(p,v) ORDER BY p", R"sql([-1:0][4:5]={{"(1,2),(3,4)";NULL};{NULL;"(-3,-4),(-1,-2)"}})sql", "[-1:0][4:5]={{(3,4),(1,2);NULL};{NULL;(-1,-2),(-3,-4)}}"},
        };
        for (const auto& nc : native_cases) {
            SCOPED_TRACE(nc.sql);
            for (int iter = 0; iter < 3; ++iter) {
                const auto rows = co_await db.query(nc.sql, nc.param);
                EXPECT_EQ(rows.size(), 2U);
                if (rows.size() == 2U) {
                    EXPECT_TRUE(rows[0].at("v").type() == nc.type && rows[0].at("v").as<std::string>() == nc.expected && rows[1].at("v").is_null());
                }
            }
            EXPECT_GE(plan_executions(co_await db.query(plan_query, nc.sql)), 2);
            auto st = co_await db.query_stream(nc.sql, nc.param);
            const auto r0 = co_await st.read();
            EXPECT_TRUE(r0 && r0->at("v").as<std::string>() == nc.expected);
            const auto r1 = co_await st.read();
            EXPECT_TRUE(r1 && r1->at("v").is_null());
            EXPECT_FALSE(co_await st.read());
        }

        // 3. Prepared text[], bytea[], numeric[], and date[] bounds, 2D rejection, and hex/escape bytea[] decoding.
        using text_arr = std::vector<std::optional<std::string>>;
        using bytea_arr = std::vector<std::optional<std::vector<std::byte>>>;
        const auto t_arr = co_await db.query(R"(SELECT '[-1:0][4:5]={{NULL,""},{"NULL","a,b"}}'::text[] AS d2, '[0:2]={NULL,"","NULL"}'::text[] AS d1, ARRAY[]::text[] AS emp, NULL::text[] AS miss)");
        EXPECT_THROW((void)decode_db_field<text_arr>(t_arr.front().at("d2")), conversion_error);
        EXPECT_EQ(decode_db_field<text_arr>(t_arr.front().at("d1")), (text_arr{std::nullopt, "", "NULL"}));
        EXPECT_TRUE(decode_db_field<text_arr>(t_arr.front().at("emp")).empty() && !decode_db_field<std::optional<text_arr>>(t_arr.front().at("miss")).has_value());

        constexpr std::string_view ba_in = "{\"\\\\x 00 aB\tff\", NULL, \"\\\\x \r\n\", \"\\\\x5C\r\n27 \"}";
        for (const auto* mode : {"SET bytea_output = 'escape'", "SET bytea_output = 'hex'"}) {
            (void)co_await db.execute(mode);
            const auto ba = co_await db.query("SELECT $1::text::bytea[] AS nat, $1::text AS txt", ba_in);
            for (const auto* col : {"nat", "txt"}) {
                const auto dec = decode_db_field<bytea_arr>(ba.front().at(col));
                EXPECT_EQ(dec.size(), 4U);
                if (dec.size() == 4U) {
                    EXPECT_TRUE(as_chars(*dec[0]) == "\0\xab\xff"sv && !dec[1].has_value() && as_chars(*dec[2]).empty() && as_chars(*dec[3]) == "\\'"sv);
                }
            }
        }
        const auto bad_ba = co_await db.query("SELECT $1::text AS v", R"({"\\x0 a"})");
        EXPECT_THROW((void)decode_db_field<std::vector<std::vector<std::byte>>>(bad_ba.front().at("v")), conversion_error);

        constexpr std::string_view nd_sql = "SELECT $1::numeric[] AS nums, $2::date[] AS dates";
        for (const auto& [ns, ds] : std::array{std::pair{"{9007199254740993.125,NULL,-0.000000001}", "{2024-02-29,1969-12-31,NULL}"}, std::pair{"[0:2]={9007199254740993.125,NULL,-0.000000001}", "[4:6]={2024-02-29,1969-12-31,NULL}"}, std::pair{"[-3:-1]={9007199254740993.125,NULL,-0.000000001}", "[-1:1]={2024-02-29,1969-12-31,NULL}"}}) {
            const auto r = co_await db.query(nd_sql, ns, ds);
            EXPECT_EQ(decode_db_field<std::vector<std::optional<decimal>>>(r.front().at("nums")), (std::vector<std::optional<decimal>>{decimal("9007199254740993.125"), std::nullopt, decimal("-0.000000001")}));
            EXPECT_EQ(decode_db_field<std::vector<std::optional<civil_date>>>(r.front().at("dates")), (std::vector<std::optional<civil_date>>{std::chrono::year{2024} / 2 / 29, std::chrono::year{1969} / 12 / 31, std::nullopt}));
        }
        const auto d2_num = co_await db.query(nd_sql, "[-1:0][4:5]={{1,2},{3,4}}", nullptr);
        EXPECT_THROW((void)decode_db_field<std::vector<std::optional<decimal>>>(d2_num.front().at("nums")), conversion_error);
    });
}

TEST(Ruvia, db_postgresql_live_prepared_custom_types_aliases_and_error_recovery) {
    using namespace pipeline_test;
    pipeline_test::run_prepared(db_driver::postgresql, {}, [](const db_executor db) -> task<void> {
        // 1. Custom domain/enum/composite + ALTER TABLE ADD COLUMN result shape change (buffered & streamed).
        (void)co_await db.execute("CREATE DOMAIN pg_temp.shape_score AS integer CHECK (VALUE >= 0)");
        (void)co_await db.execute(R"(CREATE TYPE pg_temp.shape_state AS ENUM ('cold', 'comma,quote"slash\', 'NULL'))");
        (void)co_await db.execute("CREATE TYPE pg_temp.shape_point AS (amount pg_temp.shape_score, label text)");
        (void)co_await db.execute("CREATE TEMP TABLE prepared_shapes (id integer PRIMARY KEY, score pg_temp.shape_score, state pg_temp.shape_state, point pg_temp.shape_point, states pg_temp.shape_state[])");
        (void)co_await db.execute(R"(INSERT INTO prepared_shapes VALUES (1,42,'comma,quote"slash\',ROW(5,'a,b'),ARRAY['cold',NULL,'NULL','comma,quote"slash\']::pg_temp.shape_state[]),(2,0,'NULL',ROW(NULL,''),'{}'),(3,NULL,NULL,ROW(NULL,NULL),NULL),(4,NULL,NULL,NULL,NULL))");
        constexpr std::string_view sel = "SELECT * FROM prepared_shapes WHERE id >= $1 ORDER BY id";
        (void)co_await db.query(sel, 4);
        const auto before = co_await db.query(sel, 1);
        EXPECT_EQ(before.column_names().size(), 5U);
        (void)co_await db.execute("ALTER TABLE prepared_shapes ADD COLUMN note text");
        const auto after = co_await db.query(sel, 1);
        EXPECT_TRUE(after.column_names().size() == 6U && after.column_names()[5] == "note" && before[0].find("note").status_ == unique_lookup_status::absent && after[0].at("note").is_null());
        const auto typed = decode_db_rows<prepared_shape>(after);
        shape_states exp_states;
        exp_states.push_back(shape_state::cold);
        exp_states.push_back(std::nullopt);
        exp_states.push_back(shape_state::null_label);
        exp_states.push_back(shape_state::quoted);
        EXPECT_TRUE(typed.size() == 4U && typed[0].get<"score">() == 42 && typed[0].get<"state">() == shape_state::quoted && typed[0].has_value<"point">() && typed[0].get<"point">() == R"((5,"a,b"))" && typed[0].has_value<"states">() && typed[0].get<"states">() == exp_states);
        EXPECT_TRUE(typed[1].get<"state">() == shape_state::null_label && typed[1].has_value<"states">() && typed[1].get<"states">().empty() && typed[2].is_null<"score">() && typed[3].is_null<"point">());
        auto st = co_await db.query_stream(sel, 1);
        EXPECT_EQ(st.column_names().size(), 6U);
        const auto sr0 = co_await st.read();
        if (sr0) {
            const auto decoded = decode_db_row<prepared_shape>(*sr0);
            EXPECT_TRUE(decoded.has_value<"states">());
            if (const auto* states = decoded.try_get<"states">()) {
                EXPECT_EQ(*states, exp_states);
            }
        } else {
            ADD_FAILURE();
        }
        co_await st.close();

        // 2. Quoted mixed-case, Unicode, and duplicate aliases preserve positions & lookup status.
        constexpr std::array<std::string_view, 4> qnames{"MixedCase", "mixedcase", R"(Étiquette "Prix $5")", "MixedCase"};
        db_query src, q;
        src.select(db_expr::value(7).cast(db_data_type::integer).as(qnames[2]));
        const auto v = db_expr::table_column("s", qnames[2]);
        q.select({v.as(qnames[0]), db_expr::raw_sql(R"(s."Étiquette ""Prix $5""" + 1)").as(qnames[1]), v.as(qnames[2]), (v + 2).as(qnames[3])}).from(src, "s");
        const auto qc = q.compile(db_driver::postgresql);
        const auto qrows = co_await db.query(qc.sql(), qc.params());
        EXPECT_TRUE(std::ranges::equal(qrows.column_names(), qnames));
        const auto qr = qrows.front();
        EXPECT_TRUE(qr[0].as<int>() == 7 && qr[1].as<int>() == 8 && qr[2].as<int>() == 7 && qr[3].as<int>() == 9);
        EXPECT_TRUE(qr.find("MIXEDCASE").status_ == unique_lookup_status::absent && qr.find(qnames[0]).status_ == unique_lookup_status::repeated);

        // 3. Prepared statement error recovery: 23505 constraint name, ALTER RENAME -> 42703, same-PID independent reuse, rename back.
        (void)co_await db.execute("CREATE TEMP TABLE prep_diag (id integer CONSTRAINT prep_diag_pk PRIMARY KEY, label text)");
        constexpr std::string_view ins = "INSERT INTO pg_temp.prep_diag VALUES ($1, $2)";
        constexpr std::string_view sel_d = "SELECT id, label FROM pg_temp.prep_diag WHERE id = $1";
        constexpr std::string_view indep = "SELECT id, pg_backend_pid() AS pid FROM pg_temp.prep_diag WHERE id >= $1 ORDER BY id";
        (void)co_await db.execute(ins, 1, "first");
        (void)co_await db.execute(ins, 2, "second");
        try {
            (void)co_await db.execute(ins, 1, "dup");
            ADD_FAILURE();
        } catch (const db_error& e) {
            EXPECT_TRUE(e.sqlstate() == "23505" && e.constraint_name() == "prep_diag_pk");
        }
        (void)co_await db.execute(ins, 3, "third");
        (void)co_await db.query(sel_d, 1);
        (void)co_await db.query(sel_d, 2);
        (void)co_await db.query(indep, 2);
        const auto r_indep = co_await db.query(indep, 3);
        const auto pid = r_indep.front().at("pid").as<int>();
        const auto execs_before = plan_executions(co_await db.query(plan_query, indep));
        (void)co_await db.execute("ALTER TABLE pg_temp.prep_diag RENAME COLUMN label TO renamed_label");
        try {
            (void)co_await db.query(sel_d, 1);
            ADD_FAILURE();
        } catch (const db_error& e) {
            EXPECT_TRUE(e.sqlstate() == "42703" && !e.constraint_name());
        }
        co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
            const auto rec = co_await tx.query(indep, 3);
            EXPECT_TRUE(!rec.empty() && rec.front().at("pid").as<int>() == pid);
            co_await tx.commit();
        });
        EXPECT_EQ(plan_executions(co_await db.query(plan_query, indep)), execs_before + 1);
        (void)co_await db.execute("ALTER TABLE pg_temp.prep_diag RENAME COLUMN renamed_label TO label");
        const auto back = co_await db.query(sel_d, 2);
        expect_text_field(back.front().at("label"), "second");
    });
}
