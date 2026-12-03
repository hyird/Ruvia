#pragma once

#include <cstddef>
#include <string>
#include <string_view>

#include "ruvia/client_tls.h"
#include "ruvia/dns_resolver.h"
#include "ruvia/failure_report.h"
#include "ruvia/http_io_buffer.h"

// Shared client host/TLS validation, error text, small-buffer retention and
// ASCII comparison helpers used by outbound data clients (DB, Redis) without
// pulling in the HTTP client pool or HTTP protocol headers.
namespace ruvia::detail {

inline void clear_string_retaining_small(std::string& target, std::size_t retained_bytes = http_retained_string_bytes) noexcept {
    http_clear_string_retaining_small(target, retained_bytes);
}

[[nodiscard]] constexpr bool client_ascii_equals_ignore_case(std::string_view left, std::string_view right) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t index = 0; index < left.size(); ++index) {
        const auto a = static_cast<unsigned char>(left[index]);
        const auto b = static_cast<unsigned char>(right[index]);
        const auto la = (a >= 'A' && a <= 'Z') ? static_cast<unsigned char>(a - 'A' + 'a') : a;
        const auto lb = (b >= 'A' && b <= 'Z') ? static_cast<unsigned char>(b - 'A' + 'a') : b;
        if (la != lb) {
            return false;
        }
    }
    return true;
}

}  // namespace ruvia::detail
