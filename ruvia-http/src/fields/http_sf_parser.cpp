#include "fields/http_sf_parser.h"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "fields/http_field_text.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_field_syntax.h"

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
    while (mode_ == mode::recipient && consume(' ')) {
    }
}

void http_sf_parser::ows() noexcept {
    while (!empty() && is_http_ows_char(peek())) {
        advance();
    }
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
    if (dictionary_members_ == max_dictionary_members) {
        return {};
    }
    ++dictionary_members_;
    return read_key();
}

bool http_sf_parser::dictionary_value(http_sf_value& value, bool retain_text) {
    // RFC 9651 §§3.2, 4.2.2: true is implicit. Only recipients accept
    // an explicitly serialized true for a member or parameter.
    if (consume('=')) {
        if (!member(value, retain_text) || (mode_ != mode::recipient && value.boolean() == true)) {
            return false;
        }
    } else {
        value = http_sf_value::make_boolean(true);
        if (!parameters()) {
            return false;
        }
    }
    return finish_member();
}

bool http_sf_parser::finish_member() noexcept {
    if (mode_ != mode::recipient) {
        return empty() || (consume(',') && consume(' ') && !empty());
    }
    ows();
    if (!consume(',')) {
        return empty();
    }
    ows();
    return !empty();
}

bool http_sf_parser::parameters(parameter_types types) {
    if (!consume(';')) {
        return true;
    }
    http_sf_keys<max_parameters_> keys;
    std::size_t count = 0;
    do {
        spaces();
        const auto key = read_key();
        if (mode_ == mode::recipient) {
            if (key.empty() || ++count > max_parameters_) {
                return false;
            }
        } else if (!keys.add(key)) {
            return false;
        }
        if (consume('=')) {
            http_sf_value parameter;
            if (!item(parameter) || (types == parameter_types::text && !parameter.is_text()) || (mode_ != mode::recipient && parameter.boolean() == true)) {
                return false;
            }
        } else if (types == parameter_types::text) {
            return false;  // A bare parameter denotes Boolean true.
        }
    } while (consume(';'));
    return mode_ == mode::recipient || keys.unique();
}

bool http_sf_parser::member(http_sf_value& value, bool retain_text) {
    if (!consume('(')) {
        return item(value, retain_text) && parameters();
    }
    std::size_t count = 0;
    spaces();
    while (!consume(')')) {
        if (count != 0 && mode_ != mode::recipient && !consume(' ')) {
            return false;
        }
        http_sf_value element;
        if (++count > max_inner_list_members_ || !item(element) || !parameters()) {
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

std::optional<bool> http_sf_parser::boolean_item() noexcept {
    // RFC 9651 §4.2: only SP surrounds a top-level Item. Discard the
    // parameters without retaining (or allocating) any text.
    spaces();
    http_sf_value value;
    if (!item(value) || !parameters()) {
        return std::nullopt;
    }
    spaces();
    return empty() ? value.boolean() : std::nullopt;
}

bool http_sf_parser::item(http_sf_value& value, bool retain_text) {
    if (empty()) {
        return false;
    }
    // RFC 9651 §2.4: extensions and parameters are bound to the same
    // Structured Fields version as the field that contains them.
    if (consume('%')) {
        value = {};
        return mode_ != mode::generate_rfc8941 && parse_display_string();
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
        value.kind_ = http_sf_value::kind_type::byte_sequence;
        return parse_byte_sequence();
    }
    if (consume('@')) {
        return mode_ != mode::generate_rfc8941 && parse_number_or_date(value, true);
    }
    if (peek() == '-' || (peek() >= '0' && peek() <= '9')) {
        return parse_number_or_date(value, false);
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
                value.kind_ = http_sf_value::kind_type::string;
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
    // RFC 9651 §§4.1.8, 4.2.7: tolerate missing padding and nonzero
    // pad bits on input, never generate them (RFC 4648 §§3.2, 3.5).
    if (mode_ != mode::recipient) {
        if (encoded.size() % 4 != 0 || (padding != 0 && (base64_decode_char(encoded[data_count - 1]) & (padding == 2 ? 0x0f : 0x03)) != 0)) {
            return false;
        }
    }
    advance_contiguous(closing + 1);
    return true;
}

bool http_sf_parser::parse_number_or_date(http_sf_value& value, bool is_date) noexcept {
    const bool negative = consume('-');
    // A field-line boundary inserts a comma. Inspect at most one extra digit.
    const auto text = remaining_.substr(0, 16);
    std::uint64_t magnitude{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), magnitude);
    const auto digits = static_cast<std::size_t>(end - text.data());
    const bool generating = mode_ != mode::recipient;
    if (error != std::errc{} || digits > 15 || (generating && digits > 1 && text.front() == '0')) {
        return false;
    }
    advance_contiguous(digits);
    value = {};
    if (consume('.')) {
        const auto tail = remaining_.substr(0, 4);
        const auto fraction = tail.substr(0, tail.find_first_not_of("0123456789"));
        if (is_date || digits > 12 || fraction.empty() || fraction.size() > 3) {
            return false;
        }
        if (generating && fraction.ends_with('0') && (fraction.size() > 1 || (negative && magnitude == 0))) {
            return false;
        }
        advance_contiguous(fraction.size());
        value.kind_ = http_sf_value::kind_type::decimal;
        return true;
    }
    if (generating && negative && magnitude == 0) {
        return false;
    }
    if (!is_date) {
        const auto number = static_cast<std::int64_t>(magnitude);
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
    http_field_utf8 text;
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
            return text.complete();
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
        if (!text.accept(byte)) {
            return false;
        }
    }
    return false;
}

}  // namespace ruvia::detail
