#pragma once

#include <cstdint>
#include <string_view>

namespace ruvia::detail {

// Validated RFC 3986 hosts, including brackets around IP literals. The hash
// selects candidates only; equality decides whether they share an origin.
[[nodiscard]] bool http_uri_host_equals(std::string_view left, std::string_view right) noexcept;
[[nodiscard]] std::uint64_t http_uri_host_hash(std::string_view host) noexcept;

}  // namespace ruvia::detail
