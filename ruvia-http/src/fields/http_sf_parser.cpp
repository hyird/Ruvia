#include "fields/http_sf_parser.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "ruvia/binary_text_encoding.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/utf8.h"

namespace ruvia::detail {

http_sf_parser::http_sf_parser(const http_header_range_view& headers, std::string_view field_name) noexcept :
    next_(headers.begin()),
    last_(headers.end()),
    field_name_(field_name) {
    (void)select_next(remaining_);
    normalize();
}

void http_sf_parser::advance() noexcept {
    remaining_.remove_prefix(1);
    normalize();
}

void http_sf_parser::advance_contiguous(std::size_t count) noexcept {
    remaining_.remove_prefix(count);
    normalize();
}

bool http_sf_parser::select_next(std::string_view& value) noexcept {
    while (next_ != last_) {
        const auto header_value = *next_++;
        if (http_ascii_equals_ignore_case(header_value.name(), field_name_)) {
            value = header_value.value();
            return true;
        }
    }
    return false;
}

void http_sf_parser::normalize() noexcept {
    while (remaining_.empty()) {
        if (separator_) {
            separator_ = false;
            remaining_ = pending_;
        } else if (select_next(pending_)) {
            remaining_ = ", ";
            separator_ = true;
        } else {
            return;
        }
    }
}

bool http_sf_parser::consume(char ch) noexcept {
    if (!empty() && peek() == ch) {
        advance();
        return true;
    }
    return false;
}

void http_sf_parser::spaces() noexcept {
    while (consume(' ')) {
    }
}

void http_sf_parser::ows() noexcept {
    while (!empty() && is_http_ows_char(peek())) {
        advance();
    }
}

bool http_sf_parser::consume_member() noexcept {
    if (member_count_ >= max_members_) {
        return false;
    }
    ++member_count_;
    return true;
}

std::string_view http_sf_parser::read_key() noexcept {
    if (empty() || !((peek() >= 'a' && peek() <= 'z') || peek() == '*')) {
        return {};
    }
    const char* const start = remaining_.data();
    std::size_t length = 1;
    advance();
    while (!empty()) {
        const auto ch = peek();
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.' || ch == '*')) {
            break;
        }
        ++length;
        advance();
    }
    return {start, length};
}

std::string_view http_sf_parser::key() noexcept {
    pending_dict_member_ = false;
    if (member_count_ >= max_members_) {
        return {};
    }
    const auto parsed = read_key();
    if (!parsed.empty()) {
        ++member_count_;
        pending_dict_member_ = true;
    }
    return parsed;
}

bool http_sf_parser::item(http_sf_value& value, bool retain_text) {
    const bool count_member = !std::exchange(pending_dict_member_, false);
    return parse_item(value, retain_text, count_member);
}

bool http_sf_parser::parameters() {
    pending_dict_member_ = false;
    while (consume(';')) {
        if (parameter_count_ >= max_parameters_) {
            return false;
        }
        ++parameter_count_;
        spaces();
        if (read_key().empty()) {
            return false;
        }
        if (consume('=')) {
            http_sf_value ignored;
            if (!parse_item(ignored, false, false)) {
                return false;
            }
        }
    }
    return true;
}

bool http_sf_parser::member(http_sf_value& value, bool retain_text) {
    if (empty() || peek() != '(') {
        return item(value, retain_text) && parameters();
    }
    const bool count_list_member = !std::exchange(pending_dict_member_, false);
    advance();
    if (count_list_member && !consume_member()) {
        return false;
    }
    spaces();
    while (!consume(')')) {
        http_sf_value element;
        if (!parse_item(element, false, true) || !parameters()) {
            return false;
        }
        if (empty() || (peek() != ' ' && peek() != ')')) {
            return false;
        }
        spaces();
    }
    if (!parameters()) {
        return false;
    }
    value = {};
    return true;
}

bool http_sf_parser::parse_item(http_sf_value& value, bool retain_text, bool count_member) {
    if (empty() || (count_member && !consume_member())) {
        return false;
    }
    if (consume('%')) {
        value = {};
        return parse_display_string();
    }
    if (consume('?')) {
        if (consume('1')) {
            value = http_sf_value::make_boolean(true);
            return true;
        }
        if (consume('0')) {
            value = http_sf_value::make_boolean(false);
            return true;
        }
        return false;
    }
    if (consume('"')) {
        return parse_string(value, retain_text);
    }
    if (consume(':')) {
        value = {};
        return parse_byte_sequence();
    }
    const bool is_date = consume('@');
    if (is_date || peek() == '-' || (peek() >= '0' && peek() <= '9')) {
        return parse_number_or_date(value, is_date);
    }
    return parse_token(value, retain_text);
}

bool http_sf_parser::parse_string(http_sf_value& value, bool retain_text) {
    if (empty()) {
        return false;
    }
    if (!retain_text) {
        while (!empty()) {
            const auto ch = static_cast<unsigned char>(peek());
            advance();
            if (ch == '"') {
                value = {};
                return true;
            }
            if (ch == '\\') {
                if (empty() || (peek() != '\\' && peek() != '"')) {
                    return false;
                }
                advance();
            } else if (ch < 0x20 || ch > 0x7e) {
                return false;
            }
        }
        return false;
    }
    const char* chunk = remaining_.data();
    std::size_t length = 0;
    std::optional<std::string> fragmented;
    bool has_escapes = false;
    const auto advance_text = [&] {
        const bool boundary = remaining_.size() == 1;
        ++length;
        advance();
        if (boundary && !empty()) {
            if (!fragmented) {
                fragmented.emplace();
            }
            fragmented->append(chunk, length);
            chunk = remaining_.data();
            length = 0;
        }
    };
    while (!empty()) {
        const auto ch = static_cast<unsigned char>(peek());
        if (ch == '"') {
            http_sf_value candidate;
            candidate.kind_ = http_sf_value::kind_type::string;
            candidate.has_escapes_ = has_escapes;
            if (fragmented) {
                fragmented->append(chunk, length);
                candidate.owned_ = std::move(*fragmented);
            } else {
                candidate.borrowed_ = {chunk, length};
            }
            advance();
            value = std::move(candidate);
            return true;
        }
        if (ch == '\\') {
            advance_text();
            if (empty() || (peek() != '\\' && peek() != '"')) {
                return false;
            }
            has_escapes = true;
            advance_text();
        } else if (ch < 0x20 || ch > 0x7e) {
            return false;
        } else {
            advance_text();
        }
    }
    return false;
}

bool http_sf_parser::parse_byte_sequence() noexcept {
    if (empty()) {
        return false;
    }
    const auto closing = remaining_.find(':');
    if (closing == std::string_view::npos) {
        return false;
    }
    const auto encoded = remaining_.substr(0, closing);
    std::size_t padding = 0;
    while (padding < encoded.size() && padding < 2 && encoded[encoded.size() - 1 - padding] == '=') {
        ++padding;
    }
    const auto data_count = encoded.size() - padding;
    const auto data_remainder = data_count % 4;
    if (data_remainder == 1 || padding > (4 - data_remainder) % 4) {
        return false;
    }
    for (std::size_t i = 0; i < data_count; ++i) {
        if (base64_decode_char(encoded[i]) < 0) {
            return false;
        }
    }
    advance_contiguous(closing + 1);
    return true;
}

bool http_sf_parser::parse_number_or_date(http_sf_value& value, bool is_date) noexcept {
    const bool negative = consume('-');
    std::size_t digits = 0;
    std::int64_t number = 0;
    while (!empty() && peek() >= '0' && peek() <= '9') {
        if (++digits > 15) {
            return false;
        }
        number = number * 10 + (peek() - '0');
        advance();
    }
    if (digits == 0) {
        return false;
    }
    if (consume('.')) {
        if (is_date || digits > 12) {
            return false;
        }
        std::size_t fraction_digits = 0;
        while (!empty() && peek() >= '0' && peek() <= '9') {
            if (++fraction_digits > 3) {
                return false;
            }
            advance();
        }
        if (fraction_digits == 0) {
            return false;
        }
        value = {};
        return true;
    }
    value = {};
    if (!is_date) {
        value.kind_ = http_sf_value::kind_type::integer;
        value.int_ = negative ? -number : number;
    }
    return true;
}

bool http_sf_parser::parse_token(http_sf_value& value, bool retain_text) noexcept {
    const char* const start = remaining_.data();
    const auto first = peek();
    advance();
    if (!((first >= 'a' && first <= 'z') || (first >= 'A' && first <= 'Z') || first == '*')) {
        return false;
    }
    std::size_t length = 1;
    while (!empty()) {
        const auto ch = peek();
        if (!is_http_token_char(static_cast<unsigned char>(ch)) && ch != ':' && ch != '/') {
            break;
        }
        ++length;
        advance();
    }
    value = {};
    value.kind_ = http_sf_value::kind_type::token;
    if (retain_text) {
        value.borrowed_ = {start, length};
    }
    return true;
}

bool http_sf_parser::parse_display_string() noexcept {
    if (!consume('"') || empty()) {
        return false;
    }
    std::array<char, 4> codepoint{};
    std::size_t codepoint_size = 0;
    const auto complete_codepoint = [&] {
        if (codepoint_size == 0) {
            return true;
        }
        const auto sequence = scan_utf8_sequence({codepoint.data(), codepoint_size}, 0);
        return sequence.well_formed_ && sequence.length_ == codepoint_size;
    };
    const auto read_hex = [&] {
        if (empty()) {
            return -1;
        }
        const auto ch = peek();
        advance();
        return (ch >= 'A' && ch <= 'F') ? -1 : decode_hex_nibble(ch);
    };
    while (!empty()) {
        auto byte = static_cast<unsigned char>(peek());
        advance();
        if (byte == '"') {
            return complete_codepoint();
        }
        if (byte < 0x20 || byte > 0x7e) {
            return false;
        }
        if (byte == '%') {
            const auto high = read_hex();
            const auto low = read_hex();
            if ((high | low) < 0) {
                return false;
            }
            byte = static_cast<unsigned char>((high << 4) | low);
        }
        if ((byte & 0xc0U) != 0x80U) {
            if (!complete_codepoint()) {
                return false;
            }
            codepoint_size = 0;
        }
        if (byte >= 0x80) {
            if (codepoint_size == codepoint.size()) {
                return false;
            }
            codepoint[codepoint_size++] = static_cast<char>(byte);
        }
    }
    return false;
}

}  // namespace ruvia::detail
