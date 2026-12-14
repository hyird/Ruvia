#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

#include "http_field_text.h"
#include "http_message_framing_fields.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_header.h"
#include "ruvia/http_protocol.h"

// HTTP/1 head and trailer scanning. Binary paths never include this header.
namespace ruvia::detail {

// A head includes its final CRLF. Every slice, even an empty value just
// before a line's CRLF, starts and ends strictly below the byte cap.
// Unfolding only shortens the input. Keep cursors and sums at full width.
static_assert(max_http_header_bytes - 1 <= (std::numeric_limits<std::uint16_t>::max)());

struct http1_field_slice final {
    std::uint16_t offset_;
    std::uint16_t length_;

    // Compact only retained views. Even an empty piece points into source.
    [[nodiscard]] static constexpr http1_field_slice from(std::string_view source, std::string_view piece) noexcept {
        return {static_cast<std::uint16_t>(piece.data() - source.data()), static_cast<std::uint16_t>(piece.size())};
    }

    [[nodiscard]] std::string_view bind(borrowed_text source RUVIA_LIFETIMEBOUND) const noexcept {
        return {source.view().data() + offset_, length_};
    }
};

// Two slices and a per-recipient tag keep 64 inline slots within 640 bytes.
// Unused slots require no initialization.
inline constexpr std::size_t http1_inline_field_count = 64;

// Scan one physical value through CRLF, starting after ':' or at the
// whitespace introducing a continuation. Views borrow buffer and only a
// successful scan advances the cursor.
[[nodiscard]] inline std::optional<std::string_view> scan_http1_field_value(std::string_view buffer, std::size_t& cursor_value) noexcept {
    auto position = cursor_value;
    while (position < buffer.size() && is_http_ows_char(buffer[position])) {
        ++position;
    }
    const auto value_start = position;
    position += http_field_value_prefix_size(buffer.substr(position));
    if (position + 1 >= buffer.size() || buffer[position] != '\r' || buffer[position + 1] != '\n') {
        return std::nullopt;
    }
    // Leading OWS has already been skipped; trim only the trailing OWS.
    auto value_end = position;
    while (value_end > value_start && is_http_ows_char(buffer[value_end - 1])) {
        --value_end;
    }
    cursor_value = position + 2;
    return std::string_view(buffer.data() + value_start, value_end - value_start);
}

// RFC 9112 §5. The caller excludes the final empty line and consumes
// continuations only where its recipient policy allows obs-fold.
[[nodiscard]] inline std::optional<http_header_view> scan_http1_field_line(std::string_view buffer, std::size_t& cursor_value) noexcept {
    const auto name_size = http_token_prefix_size(buffer.substr(cursor_value));
    const auto colon = cursor_value + name_size;
    if (name_size == 0 || colon == buffer.size() || buffer[colon] != ':') {
        return std::nullopt;
    }
    auto position = colon + 1;
    const auto value = scan_http1_field_value(buffer, position);
    if (!value) {
        return std::nullopt;
    }
    const std::string_view name(buffer.data() + cursor_value, name_size);
    cursor_value = position;
    return http_header_view{name, *value};
}

// RFC 9112 §5.2. The next line starts with OWS. Count a space per fold
// between nonempty pieces, never for outer OWS. Discarded trailers still
// need syntax validation and a budget charge but no storage.
[[nodiscard]] inline std::optional<std::size_t> unfold_http1_field_value(std::string_view section, std::size_t& cursor, std::string_view first, std::string* storage) {
    auto length = first.size();
    if (storage != nullptr) {
        storage->append(first);
    }
    std::size_t separators = 0;
    do {
        const auto piece = scan_http1_field_value(section, cursor);
        if (!piece) {
            return std::nullopt;
        }
        if (length != 0) {
            ++separators;
        }
        if (!piece->empty()) {
            if (storage != nullptr) {
                storage->append(separators, ' ');
                storage->append(*piece);
            }
            length += separators + piece->size();
            separators = 0;
        }
    } while (cursor < section.size() && is_http_ows_char(section[cursor]));
    return length;
}

[[nodiscard]] inline std::size_t find_http_header_end(std::string_view buffer, std::size_t search_offset) noexcept {
    buffer = buffer.substr(0, max_http_header_bytes);
    if (buffer.size() < 4) {
        return std::string_view::npos;
    }

    auto cursor_value = (std::max<std::size_t>)(3, search_offset);
    while (cursor_value < buffer.size()) {
        const auto i = buffer[cursor_value] == '\n' ? cursor_value : buffer.find('\n', cursor_value + 1);
        if (i == std::string_view::npos) {
            return std::string_view::npos;
        }
        if (buffer[i - 1] == '\r') {
            if (buffer[i - 2] == '\n' && buffer[i - 3] == '\r') {
                return i + 1;
            }
            if (i + 2 < buffer.size() && buffer[i + 1] == '\r' && buffer[i + 2] == '\n') {
                return i + 3;
            }
            cursor_value = i + 3;
            continue;
        }
        cursor_value = i + 1;
    }

    return std::string_view::npos;
}

// True if an LF at or after search_offset (and within max_http_header_bytes)
// is not preceded by CR. Within a field section such a line can never end the
// CRLF-delimited head; the caller passes the end of the accepted request-line
// or status-line, or a later offset whose earlier bytes were already scanned.
[[nodiscard]] inline bool has_http_bare_line_feed(std::string_view buffer, std::size_t search_offset) noexcept {
    buffer = buffer.substr(0, max_http_header_bytes);
    for (auto line_feed = buffer.find('\n', (std::max<std::size_t>)(search_offset, 1)); line_feed != std::string_view::npos; line_feed = buffer.find('\n', line_feed + 1)) {
        if (buffer[line_feed - 1] != '\r') {
            return true;
        }
    }
    return false;
}

enum class http1_version_parse_result : std::uint8_t { invalid,
    unsupported,
    http10,
    http11 };

// HTTP-version = "HTTP/" DIGIT "." DIGIT (RFC 9112 section 2.3). A higher
// HTTP/1 minor version is processed as HTTP/1.1 (RFC 9110 section 6.2).
[[nodiscard]] inline http1_version_parse_result parse_http1_version(std::string_view version) noexcept {
    if (version.size() != 8 || !version.starts_with("HTTP/") || version[5] < '0' || version[5] > '9' || version[6] != '.' || version[7] < '0' || version[7] > '9') {
        return http1_version_parse_result::invalid;
    }
    if (version[5] != '1') {
        return http1_version_parse_result::unsupported;
    }
    return version[7] == '0' ? http1_version_parse_result::http10 : http1_version_parse_result::http11;
}

// Callers decide whether a framing field applies before accumulating it and
// retain their own error enum. Unsupported transfer codings are recorded by
// the accumulator for the caller's whole-section policy, not rejected here.
template <typename error_type>
[[nodiscard]] std::optional<error_type> parse_http1_content_length_field(std::string_view value, http_content_length_state& state) noexcept {
    switch (state.parse_field(value)) {
        case http_content_length_parse_status::ok:
            return std::nullopt;
        case http_content_length_parse_status::invalid:
            return error_type::invalid_content_length;
        case http_content_length_parse_status::conflicting:
            return error_type::conflicting_content_length;
    }
    return std::nullopt;
}

template <typename error_type>
[[nodiscard]] std::optional<error_type> parse_http1_transfer_encoding_field(std::string_view value, http_transfer_encoding_state& state) {
    if (state.parse_field(value) == http_transfer_encoding_parse_status::malformed) {
        return error_type::invalid_transfer_encoding;
    }
    return std::nullopt;
}

}  // namespace ruvia::detail
