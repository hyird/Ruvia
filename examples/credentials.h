#pragma once

#include <array>
#include <cstdlib>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

#include "ruvia/borrowed_text.h"
#include "ruvia/crypto.h"
#include "ruvia/http_header.h"

namespace example {

class header_token final {
public:
    explicit header_token(const char* setting) {
        if (const char* text = std::getenv(setting)) {
            if (*text == '\0') {
                throw std::invalid_argument("empty token: " + std::string(setting));
            }
            token_.assign(text);
        }
    }

    [[nodiscard]] bool matches(const ruvia::http_unique_field_lookup& field) const noexcept {
        return !token_.empty() && field.status_ == ruvia::unique_lookup_status::found && ruvia::constant_time_bytes_equal(token_, field.value_);
    }

private:
    std::string token_;
};

// Process-owned, never transmitted; restarting the demo invalidates its signatures.
[[nodiscard]] inline std::string_view signing_key() {
    static const auto key = [] {
        std::array<char, 32> bytes;
        if (!ruvia::fill_random_bytes(std::as_writable_bytes(std::span(bytes)))) {
            throw std::runtime_error("cannot generate example signing key");
        }
        return bytes;
    }();
    return {key.data(), key.size()};
}

}  // namespace example
