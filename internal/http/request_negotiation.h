#pragma once

#include <optional>
#include <span>
#include <string_view>

#include "ruvia/http_content_negotiation.h"

namespace ruvia::detail {

// Offers are nonempty. Results borrow the chosen offer's text, never the
// request or the span itself.
[[nodiscard]] std::optional<std::string_view> negotiate_request_media_type(const http_request& request, std::span<const std::string_view> offers) noexcept;
[[nodiscard]] std::optional<std::string_view> negotiate_request_encoding(const http_request& request, std::span<const std::string_view> offers) noexcept;
[[nodiscard]] std::optional<std::string_view> negotiate_request_token(const http_request& request, std::span<const std::string_view> offers, http_accept_token_match_mode mode) noexcept;

}  // namespace ruvia::detail
