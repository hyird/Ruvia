#pragma once

#include <chrono>
#include <span>

#include "ruvia/decimal_text.h"
#include "ruvia/http_date.h"

namespace ruvia::detail {

// The caller supplies a valid date in years 0000..9999.
inline void write_civil_date(std::span<char, civil_date_wire_size> out, std::chrono::year_month_day date) noexcept {
    write_padded_decimal(out.first<4>(), static_cast<unsigned>(static_cast<int>(date.year())));
    out[4] = '-';
    write_padded_decimal(out.subspan<5, 2>(), static_cast<unsigned>(date.month()));
    out[7] = '-';
    write_padded_decimal(out.last<2>(), static_cast<unsigned>(date.day()));
}

}  // namespace ruvia::detail
