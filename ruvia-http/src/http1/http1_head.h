#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

#include "fields/http_field_text.h"
#include "message/http_message_framing_fields.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_transfer_coding.h"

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

// Message heads and nonempty trailers end with CRLF CRLF (RFC 9112
// §§2.1, 7.1). Only ask for more bytes if that suffix can still fit.
[[nodiscard]] inline bool http1_section_can_finish(std::string_view prefix) noexcept {
    if (prefix.size() <= max_http_header_bytes - 4) {
        return true;
    }
    if (prefix.size() >= max_http_header_bytes) {
        return false;
    }
    const auto remaining = max_http_header_bytes - prefix.size();
    return prefix.ends_with("\r\n\r") || (remaining >= 2 && prefix.ends_with("\r\n")) || (remaining == 3 && prefix.ends_with('\r'));
}

// RFC 9112 §2.2: a trailing CR can still become CRLF. On the next
// read reconsider that byte, but never rescan the rest of the old prefix.
[[nodiscard]] inline bool http1_has_bare_cr(std::string_view prefix, std::size_t offset) noexcept {
    for (auto cr = prefix.find('\r', offset == 0 ? 0 : offset - 1); cr != std::string_view::npos && cr + 1 < prefix.size(); cr = prefix.find('\r', cr + 2)) {
        if (prefix[cr + 1] != '\n') {
            return true;
        }
    }
    return false;
}

struct http1_field_section_scan final {
    std::size_t head_bytes_{std::string_view::npos};
    std::size_t lines_{0};
    bool invalid_line_ending_{false};
};

// Scans newly observed field lines until the empty CRLF line, even when the
// input splits a CRLF or the empty line. Works for both message heads (after
// the start-line CRLF) and standalone trailer sections (from offset 0).
[[nodiscard]] inline http1_field_section_scan scan_http1_field_section(std::string_view buffer, std::size_t offset) noexcept {
    buffer = buffer.substr(0, max_http_header_bytes);
    http1_field_section_scan scan;
    for (auto lf = buffer.find('\n', offset); lf != std::string_view::npos; lf = buffer.find('\n', lf + 1)) {
        if (lf == 0 || buffer[lf - 1] != '\r') {
            scan.invalid_line_ending_ = true;
        } else if (lf >= 3 && buffer[lf - 2] == '\n' && buffer[lf - 3] == '\r') {
            scan.head_bytes_ = lf + 1;
            break;
        } else {
            ++scan.lines_;
        }
    }
    // Complete sections already validate every field while parsing it.
    if (scan.head_bytes_ == std::string_view::npos && !scan.invalid_line_ending_) {
        scan.invalid_line_ending_ = http1_has_bare_cr(buffer, offset);
    }
    return scan;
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

// RFC 9110 §§5.2, 5.5, 10.1.4: the comma joining two Transfer-Encoding
// lines can be part of a quoted transfer-parameter. Only a member spanning
// lines needs storage; ordinary coding lists go straight to the accumulator.
struct http1_transfer_encoding_fields final {
    http_transfer_encoding_state parsed_;
    http_field_list_text pending_;

    [[nodiscard]] bool parse_field(std::string_view value) {
        const auto parse = [this](std::string_view text) {
            return parsed_.parse_field(text) != http_transfer_encoding_parse_status::malformed;
        };
        bool quoted = !pending_.empty();
        if (!quoted && value.find('"') == std::string_view::npos) {
            return parse(value);
        }
        bool valid = true;
        visit_http_list_line(value, quoted, [&](std::string_view part, bool continued) {
            if (continued || quoted) {
                pending_.append_member(part);
                if (quoted) {
                    return true;
                }
                valid = parse(pending_.view());
                pending_.clear();
            } else {
                valid = parse(part);
            }
            return valid;
        });
        return valid;
    }
};

}  // namespace ruvia::detail
