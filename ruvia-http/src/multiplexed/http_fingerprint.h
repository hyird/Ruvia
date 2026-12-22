#pragma once

#include <array>
#include <cstddef>
#include <string_view>

#include "ruvia/decimal_text.h"

namespace ruvia::detail {

template <typename buffer_type, typename integer_type>
[[nodiscard]] inline bool append_fingerprint_decimal(buffer_type& output, integer_type value) noexcept {
    std::array<char, max_decimal_size> digits{};
    return output.append(format_decimal(digits, value));
}

// Both formats use the first byte after ':' except that HTTP/3 distinguishes
// :protocol (pr) from :path (p). Observers can see unvalidated field names.
template <typename field_type, typename buffer_type>
[[nodiscard]] inline bool append_fingerprint_field(const field_type& field, std::size_t remaining, std::string_view protocol_token, buffer_type& order, bool& saw_regular) noexcept {
    const auto name = field.name_;
    if (name.size() > remaining || field.value_.size() > remaining - name.size()) {
        return false;
    }
    if (!name.starts_with(':')) {
        saw_regular = true;
        return true;
    }
    if (saw_regular) {
        return false;
    }
    if (name.size() > 1) {
        if (!order.empty() && !order.push_back(',')) {
            return false;
        }
        if (!order.append(name == ":protocol" ? protocol_token : name.substr(1, 1))) {
            return false;
        }
    }
    return true;
}

}  // namespace ruvia::detail
