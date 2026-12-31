#pragma once

#include <cstdint>
#include <string_view>

#include "ruvia/borrowed_text.h"

namespace ruvia::detail {

// RFC 9530 §§2–3: a range changes the content, not the selected representation.
// Keep the corresponding legacy fields on the same side of that distinction.
enum class http_digest_scope : std::uint8_t { none,
    content,
    representation };

[[nodiscard]] constexpr http_digest_scope http_digest_field(std::string_view name) noexcept {
    if (http_ascii_equals_ignore_case(name, "Content-Digest") || http_ascii_equals_ignore_case(name, "Content-MD5")) {
        return http_digest_scope::content;
    }
    if (http_ascii_equals_ignore_case(name, "Repr-Digest") || http_ascii_equals_ignore_case(name, "Digest")) {
        return http_digest_scope::representation;
    }
    return http_digest_scope::none;
}

}  // namespace ruvia::detail
