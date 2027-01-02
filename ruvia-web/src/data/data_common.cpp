#include "ruvia/data_common.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include "data/transaction_retry.h"

namespace ruvia {

std::error_code make_error_code(backend_error_code code) noexcept {
    if (code == backend_error_code::timeout) {
        return std::make_error_code(std::errc::timed_out);
    }
    if (code == backend_error_code::cancelled) {
        return std::make_error_code(std::errc::operation_canceled);
    }
    class backend_category final : public std::error_category {
    public:
        [[nodiscard]] const char* name() const noexcept override {
            return "ruvia.backend";
        }

        [[nodiscard]] std::string message(int value) const override {
            switch (static_cast<backend_error_code>(value)) {
                case backend_error_code::not_configured:
                    return "backend is not configured";
                case backend_error_code::connect_failed:
                    return "backend connection failed";
                case backend_error_code::io_error:
                    return "backend I/O failed";
                case backend_error_code::protocol_error:
                    return "backend protocol error";
                case backend_error_code::command_failed:
                    return "backend command failed";
                case backend_error_code::timeout:
                    return "backend operation timed out";
                case backend_error_code::cancelled:
                    return "backend operation cancelled";
                case backend_error_code::closing:
                    return "backend is closing";
            }
            return "unknown backend error";
        }
    };
    static const backend_category category;
    return {static_cast<int>(code), category};
}

namespace detail {

timeout_duration::duration_type transaction_retry_jitter(timeout_duration::duration_type base, timeout_duration::duration_type maximum, std::uint32_t attempt, const void* owner) noexcept {
    using duration = timeout_duration::duration_type;
    if (base == duration::zero()) {
        return duration::zero();
    }
    const auto ticks = static_cast<std::uint64_t>(base.count());
    const auto limit = static_cast<std::uint64_t>(maximum.count());
    // Saturate before shifting, even for retries beyond the tick width.
    const auto cap = attempt < 64 && ticks <= (limit >> attempt) ? ticks << attempt : limit;
    auto seed = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) ^
        (static_cast<std::uint64_t>(attempt) * 0x9e3779b97f4a7c15ULL) ^
        reinterpret_cast<std::uintptr_t>(owner);
    seed += 0x9e3779b97f4a7c15ULL;
    seed = (seed ^ (seed >> 30)) * 0xbf58476d1ce4e5b9ULL;
    seed = (seed ^ (seed >> 27)) * 0x94d049bb133111ebULL;
    seed ^= (seed >> 31);
    return duration(static_cast<duration::rep>(seed % (cap + 1)));
}

namespace {

std::optional<civil_date> try_parse_db_calendar_date(std::string_view text, std::size_t year_size, bool before_common_era) noexcept {
    if (text.size() < year_size + 6 || text[year_size] != '-' || text[year_size + 3] != '-') {
        return std::nullopt;
    }
    int year = 0;
    int month = 0;
    int day = 0;
    if (!parse_fixed_digits(text, 0, year_size, year) || !parse_fixed_digits(text, year_size + 1, 2, month) ||
        !parse_fixed_digits(text, year_size + 4, 2, day) || (before_common_era && (year == 0 || year_size != 4)) ||
        (year_size == 5 && (year < 10000 || year > static_cast<int>((std::chrono::year::max)())))) {
        return std::nullopt;
    }
    const civil_date date{std::chrono::year{before_common_era ? 1 - year : year}, std::chrono::month{static_cast<unsigned>(month)}, std::chrono::day{static_cast<unsigned>(day)}};
    if (!date.ok()) {
        return std::nullopt;
    }
    return date;
}

}  // namespace

std::optional<civil_date> try_parse_db_date(std::string_view text) noexcept {
    // PostgreSQL ISO DATE uses BC eras and unpadded years above 9999.
    const bool bc = text.ends_with(" BC");
    if (bc) {
        text.remove_suffix(3);
    }
    if (text.size() != 10 && text.size() != 11) {
        return std::nullopt;
    }
    return try_parse_db_calendar_date(text, text.size() - 6, bc);
}

std::optional<utc_microseconds> try_parse_db_timestamp_utc(std::string_view text) noexcept {
    // PostgreSQL applies the session offset before rendering ISO timestamptz.
    // The local year can cross either end of the four-digit UTC year range.
    const bool before_common_era = text.ends_with(" BC");
    if (before_common_era) {
        text.remove_suffix(3);
    }
    const bool expanded_year = text.starts_with("10000-");
    const bool postgresql_era = expanded_year || before_common_era;
    const std::size_t year_size = expanded_year ? 5 : 4;
    const auto clock_start = year_size + 7;
    if (text.size() < clock_start + 8 ||
        (text[clock_start - 1] != ' ' && (postgresql_era || (text[clock_start - 1] != 'T' && text[clock_start - 1] != 't'))) ||
        text[clock_start + 2] != ':' || text[clock_start + 5] != ':') {
        return std::nullopt;
    }
    const auto date = try_parse_db_calendar_date(text, year_size, before_common_era);
    if (!date) {
        return std::nullopt;
    }
    int hh = 0;
    int mm = 0;
    int ss = 0;
    if (!parse_fixed_digits(text, clock_start, 2, hh) || !parse_fixed_digits(text, clock_start + 3, 2, mm) || !parse_fixed_digits(text, clock_start + 6, 2, ss)) {
        return std::nullopt;
    }
    if (hh > 23 || mm > 59 || ss > 59) {
        return std::nullopt;
    }
    auto pos = clock_start + 8;
    std::int64_t subsecond_micros = 0;
    if (pos < text.size() && text[pos] == '.') {
        ++pos;
        std::size_t frac_digits = 0;
        while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
            if (frac_digits < 6) {
                subsecond_micros = subsecond_micros * 10 + (text[pos] - '0');
            }
            ++frac_digits;
            ++pos;
        }
        if (frac_digits == 0 || frac_digits > 9) {
            return std::nullopt;
        }
        while (frac_digits++ < 6) {
            subsecond_micros *= 10;
        }
    }
    // ISO TIMESTAMP has no offset; ISO TIMESTAMPTZ uses a numeric offset.
    if (postgresql_era && pos != text.size() && text[pos] != '+' && text[pos] != '-') {
        return std::nullopt;
    }
    int tz_offset_seconds = 0;
    if (pos < text.size()) {
        if (text[pos] == 'Z' || text[pos] == 'z') {
            ++pos;
        } else if (text[pos] == '+' || text[pos] == '-') {
            const bool neg = text[pos] == '-';
            ++pos;
            int tz_h = 0;
            int tz_m = 0;
            int tz_s = 0;
            const auto rem = text.size() - pos;
            if (!parse_fixed_digits(text, pos, 2, tz_h) || tz_h > 23) {
                return std::nullopt;
            }
            if (rem == 4) {
                if (!parse_fixed_digits(text, pos + 2, 2, tz_m) || tz_m > 59) {
                    return std::nullopt;
                }
            } else if ((rem == 5 || rem == 8) && text[pos + 2] == ':') {
                if (!parse_fixed_digits(text, pos + 3, 2, tz_m) || tz_m > 59) {
                    return std::nullopt;
                }
                // PostgreSQL can emit seconds in historical UTC offsets.
                if (rem == 8 && (text[pos + 5] != ':' || !parse_fixed_digits(text, pos + 6, 2, tz_s) || tz_s > 59)) {
                    return std::nullopt;
                }
            } else if (rem != 2) {
                return std::nullopt;
            }
            pos += rem;
            tz_offset_seconds = (tz_h * 3600 + tz_m * 60 + tz_s) * (neg ? -1 : 1);
        } else {
            return std::nullopt;
        }
    }
    if (pos != text.size()) {
        return std::nullopt;
    }
    const auto day_micros = std::chrono::time_point_cast<std::chrono::microseconds>(std::chrono::sys_days{*date});
    const auto offset_seconds = static_cast<std::int64_t>(hh) * 3600 + static_cast<std::int64_t>(mm) * 60 + static_cast<std::int64_t>(ss - tz_offset_seconds);
    const auto total_micros = day_micros + std::chrono::microseconds{offset_seconds * 1'000'000 + subsecond_micros};
    // Even a four-digit local year can cross a UTC boundary after applying the offset.
    constexpr auto utc_begin = std::chrono::sys_days{std::chrono::year{0} / 1 / 1};
    constexpr auto utc_end = std::chrono::sys_days{std::chrono::year{10000} / 1 / 1};
    if (total_micros < utc_begin || total_micros >= utc_end) {
        return std::nullopt;
    }
    return total_micros;
}

}  // namespace detail

}  // namespace ruvia
