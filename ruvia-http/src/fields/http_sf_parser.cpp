#include "fields/http_sf_parser.h"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <system_error>

#include "fields/http_field_text.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_field_syntax.h"

namespace ruvia::detail {

http_sf_parser::http_sf_parser(const http_header_range_view& headers, std::string_view field_name) noexcept :
    next_(headers.begin()),
    last_(headers.end()),
    field_name_(field_name) {
    absent_ = !select_next(remaining_);
    if (!absent_ && empty()) {
        normalize();
    }
}

void http_sf_parser::advance(std::size_t count) noexcept {
    remaining_.remove_prefix(count);
    if (empty()) {
        normalize();
    }
}

bool http_sf_parser::select_next(std::string_view& value) noexcept {
    while (next_ != last_) {
        const auto header_value = *next_;
        ++next_;
        if (http_ascii_equals_ignore_case(header_value.name(), field_name_)) {
            value = header_value.value();
            return true;
        }
    }
    return false;
}

void http_sf_parser::normalize() noexcept {
    if (!pending_.empty()) {
        remaining_.swap(pending_);
    } else if (select_next(pending_)) {
        remaining_ = ", ";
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
    // The comma joining field lines terminates both keys and tokens.
    std::size_t length = 1;
    while (length < remaining_.size()) {
        const auto ch = remaining_[length];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.' || ch == '*')) {
            break;
        }
        ++length;
    }
    const auto key = remaining_.substr(0, length);
    advance(length);
    return key;
}

std::string_view http_sf_parser::key() noexcept {
    if (dictionary_members_ == max_dictionary_members) {
        return {};
    }
    ++dictionary_members_;
    return read_key();
}

bool http_sf_parser::dictionary_value(http_sf_value& value) noexcept {
    // RFC 9651 §§3.2, 4.2.2: true is implicit. Only recipients accept
    // an explicitly serialized true for a member or parameter.
    if (consume('=')) {
        if (!member(value) || (mode_ != mode::recipient && value.boolean() == true)) {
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

bool http_sf_parser::parameters() noexcept {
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
        } else if (!keys.add(key) || (mode_ == mode::generate_text_list && key == "q")) {
            // Accept-Query maps media parameters only, never Accept weights (RFC 10008 §3, RFC 9110 §12.5.1).
            return false;
        }
        if (consume('=')) {
            http_sf_value parameter;
            if (!item(parameter) || (mode_ != mode::recipient && parameter.boolean() == true)) {
                return false;
            }
        } else if (mode_ == mode::generate_text_list) {
            return false;  // A bare parameter denotes Boolean true.
        }
    } while (consume(';'));
    return mode_ == mode::recipient || keys.unique();
}

bool http_sf_parser::member(http_sf_value& value) noexcept {
    if (!consume('(')) {
        return item(value) && parameters();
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

bool http_sf_parser::item(http_sf_value& value) noexcept {
    if (empty()) {
        return false;
    }
    if (consume('"')) {
        return parse_string(value, [](std::string_view) noexcept {});
    }
    if (mode_ == mode::generate_text_list) {
        return parse_token(value);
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
    if (consume(':')) {
        value = {};
        value.kind_ = http_sf_value::kind_type::byte_sequence;
        return parse_byte_sequence(value.borrowed_);
    }
    if (consume('@')) {
        return mode_ != mode::generate_rfc8941 && parse_number_or_date(value, true);
    }
    if (peek() == '-' || (peek() >= '0' && peek() <= '9')) {
        return parse_number_or_date(value, false);
    }
    return parse_token(value);
}

http_sf_parser::string_status http_sf_parser::string_chunk(http_sf_value& value) noexcept {
    const auto chunk = remaining_;
    for (std::size_t i = 0; i < chunk.size(); ++i) {
        const auto ch = static_cast<unsigned char>(chunk[i]);
        if (ch == '"') {
            value.borrowed_ = chunk.substr(0, i);
            advance(i + 1);
            return string_status::complete;
        }
        if (ch == '\\') {
            // A field-line boundary inserts a comma, never a valid escape.
            if (++i == chunk.size() || (chunk[i] != '\\' && chunk[i] != '"')) {
                return string_status::invalid;
            }
            value.has_escapes_ = true;
        } else if (ch < 0x20 || ch > 0x7e) {
            return string_status::invalid;
        }
    }
    value.borrowed_ = chunk;
    advance(chunk.size());
    return empty() ? string_status::invalid : string_status::more;
}

bool http_sf_parser::parse_byte_sequence(std::string_view& unpadded) noexcept {
    // A field-line boundary inserts a comma, never a Base64 digit.
    std::size_t digits = 0;
    int last = 0;
    while (digits < remaining_.size()) {
        const auto digit = base64_decode_char(remaining_[digits]);
        if (digit < 0) {
            break;
        }
        last = digit;
        ++digits;
    }
    const auto remainder = digits % 4;
    const auto required = (4 - remainder) % 4;
    auto end = digits;
    while (end - digits < required && end < remaining_.size() && remaining_[end] == '=') {
        ++end;
    }
    if (remainder == 1 || end == remaining_.size() || remaining_[end] != ':') {
        return false;
    }
    // RFC 9651 §§4.1.8, 4.2.7: only recipients tolerate missing padding
    // and nonzero pad bits (two unused bits per padding character).
    if (mode_ != mode::recipient && (end % 4 != 0 || (last & ((1 << (2 * required)) - 1)) != 0)) {
        return false;
    }
    unpadded = remaining_.substr(0, digits);
    advance(end + 1);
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
    advance(digits);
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
        advance(fraction.size());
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

bool http_sf_parser::parse_token(http_sf_value& value) noexcept {
    const auto first = peek();
    if (!((first >= 'a' && first <= 'z') || (first >= 'A' && first <= 'Z') || first == '*')) {
        return false;
    }
    std::size_t length = 1;
    while (length < remaining_.size()) {
        const auto ch = remaining_[length];
        if (!is_http_token_char(static_cast<unsigned char>(ch)) && ch != ':' && ch != '/') {
            break;
        }
        ++length;
    }
    value = {};
    value.kind_ = http_sf_value::kind_type::token;
    value.borrowed_ = remaining_.substr(0, length);
    advance(length);
    return true;
}

bool http_sf_parser::parse_display_string() noexcept {
    if (!consume('"')) {
        return false;
    }
    const auto hex = [](char ch) {
        return ch >= 'A' && ch <= 'F' ? -1 : decode_hex_nibble(ch);
    };
    http_field_utf8 text;
    while (!empty()) {
        const auto chunk = remaining_;
        for (std::size_t i = 0; i < chunk.size(); ++i) {
            auto byte = static_cast<unsigned char>(chunk[i]);
            if (byte == '"') {
                advance(i + 1);
                return text.complete();
            }
            if (byte < 0x20 || byte > 0x7e) {
                return false;
            }
            if (byte == '%') {
                // A field-line join inserts a comma, never part of a hex pair.
                if (chunk.size() - i < 3) {
                    return false;
                }
                const auto high = hex(chunk[i + 1]);
                const auto low = hex(chunk[i + 2]);
                if ((high | low) < 0) {
                    return false;
                }
                byte = static_cast<unsigned char>((high << 4) | low);
                i += 2;
            }
            if (!text.accept(byte)) {
                return false;
            }
        }
        advance(chunk.size());
    }
    return false;
}

}  // namespace ruvia::detail
