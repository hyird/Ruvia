#include "ruvia/http_message.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <string_view>

#include "ruvia/http_field_syntax.h"

namespace ruvia {

namespace {

constexpr auto method_tokens = std::to_array<std::string_view>({"GET", "POST", "PUT", "DELETE", "PATCH", "HEAD", "OPTIONS", "CONNECT"});
static_assert(method_tokens.size() == static_cast<std::size_t>(http_known_method::unknown));

}  // namespace

http_known_method classify_http_method(std::string_view method) noexcept {
    const auto match = std::ranges::find(method_tokens, method);
    return static_cast<http_known_method>(match - method_tokens.begin());
}

std::string_view known_http_method_token(http_known_method method) noexcept {
    const auto index = static_cast<std::size_t>(method);
    return index < method_tokens.size() ? method_tokens[index] : std::string_view{};
}

bool is_valid_http_method_token(std::string_view method) noexcept {
    return is_valid_http_header_name(method);
}

bool is_http_method_safe(std::string_view method) noexcept {
    return method == "GET" || method == "HEAD" || method == "OPTIONS" || method == "TRACE" || method == "QUERY";
}

bool is_http_method_idempotent(std::string_view method) noexcept {
    return is_http_method_safe(method) || method == "PUT" || method == "DELETE";
}

}  // namespace ruvia
