#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "ruvia/borrowed_text.h"
#include "ruvia/crypto.h"
#include "ruvia/lifetimebound.h"

namespace ruvia {

// Unpadded Base64URL(HMAC-SHA256) character width of a signed cookie signature.
inline constexpr std::size_t cookie_signature_size = 43;

// Writes the 43-character unpadded Base64URL(HMAC-SHA256) signature of
// length-framed `(name, value)` under `secret` into `output`.
void write_cookie_signature(std::span<char, cookie_signature_size> output, std::string_view secret, std::string_view name, std::string_view value);

// Formats `"<value>.<signature>"` bound to cookie `name` under `secret`.
[[nodiscard]] std::string sign_cookie_value(std::string_view secret, std::string_view name, std::string_view value);

// Verifies `"<value>.<signature>"` in constant time under `secret` (or, when
// non-empty, `previous_secret` for zero-downtime key rotation) and returns
// `<value>` borrowing `signed_value`, or `std::nullopt` on mismatch, malformed,
// or oversized input.
[[nodiscard]] std::optional<std::string_view> verify_signed_cookie_value(
    std::string_view secret,
    std::string_view name,
    borrowed_text signed_value RUVIA_LIFETIMEBOUND,
    std::string_view previous_secret = {});

}  // namespace ruvia
