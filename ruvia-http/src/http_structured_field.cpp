#include "ruvia/http_structured_field.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/binary_text_encoding.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/utf8.h"

namespace ruvia {

std::string_view http_structured_item::text() const& noexcept {
    if (const auto* value = std::get_if<token_value>(&value_)) {
        return value->value_;
    }
    if (const auto* value = std::get_if<borrowed_string_value>(&value_)) {
        return value->value_;
    }
    if (const auto* value = std::get_if<owned_string_value>(&value_)) {
        return value->value_;
    }
    if (const auto* value = std::get_if<borrowed_display_value>(&value_)) {
        return value->value_;
    }
    if (const auto* value = std::get_if<owned_display_value>(&value_)) {
        return value->value_;
    }
    return {};
}

std::string http_structured_item::take_text() && {
    if (auto* value = std::get_if<owned_string_value>(&value_)) {
        auto result = std::move(value->value_);
        value_.emplace<borrowed_string_value>();
        return result;
    }
    if (auto* value = std::get_if<owned_display_value>(&value_)) {
        auto result = std::move(value->value_);
        value_.emplace<borrowed_display_value>();
        return result;
    }
    if (auto* value = std::get_if<token_value>(&value_)) {
        std::string copied(value->value_);
        value->value_ = {};
        return copied;
    }
    if (auto* value = std::get_if<borrowed_string_value>(&value_)) {
        std::string copied(value->value_);
        value->value_ = {};
        value->has_escapes_ = false;
        return copied;
    }
    if (auto* value = std::get_if<borrowed_display_value>(&value_)) {
        std::string copied(value->value_);
        value->value_ = {};
        return copied;
    }
    return {};
}

std::string_view http_structured_item::unescape(std::string& storage) const& {
    const auto raw = text();
    if (!has_escapes()) {
        return raw;
    }
    const auto unescape_into = [](std::string_view source, std::string& target) {
        target.clear();
        target.reserve(source.size());
        std::size_t cursor = 0;
        while (cursor < source.size()) {
            const auto slash = source.find('\\', cursor);
            if (slash == std::string_view::npos) {
                target.append(source.substr(cursor));
                break;
            }
            target.append(source.substr(cursor, slash - cursor));
            if (slash + 1 < source.size()) {
                target.push_back(source[slash + 1]);
                cursor = slash + 2;
            } else {
                target.push_back('\\');
                cursor = slash + 1;
            }
        }
    };
    const char* const storage_begin = storage.data();
    const char* const storage_end = storage_begin + storage.size();
    const bool aliased = !raw.empty() && !std::less<const char*>{}(raw.data(), storage_begin) && std::less<const char*>{}(raw.data(), storage_end);
    if (aliased) {
        std::string unescaped;
        unescape_into(raw, unescaped);
        storage = std::move(unescaped);
    } else {
        unescape_into(raw, storage);
    }
    return storage;
}

std::string http_structured_item::unescaped_string() const {
    if (!has_escapes()) {
        return std::string(text());
    }
    std::string storage;
    (void)unescape(storage);
    return storage;
}

byte_view http_structured_item::bytes() const& noexcept {
    if (const auto* value = std::get_if<std::vector<std::byte>>(&value_)) {
        return byte_view(*value);
    }
    return {};
}

std::vector<std::byte> http_structured_item::take_bytes() && noexcept {
    if (auto* value = std::get_if<std::vector<std::byte>>(&value_)) {
        return std::exchange(*value, {});
    }
    return {};
}

bool operator==(const http_structured_item& lhs, const http_structured_item& rhs) noexcept {
    const auto k = lhs.kind();
    if (k != rhs.kind()) {
        return false;
    }
    switch (k) {
        case http_structured_item::kind_type::other:
        case http_structured_item::kind_type::inner_list:
            return true;
        case http_structured_item::kind_type::integer:
            return lhs.integer() == rhs.integer();
        case http_structured_item::kind_type::decimal:
            return lhs.decimal() == rhs.decimal();
        case http_structured_item::kind_type::boolean:
            return lhs.boolean() == rhs.boolean();
        case http_structured_item::kind_type::date:
            return lhs.date() == rhs.date();
        case http_structured_item::kind_type::token:
        case http_structured_item::kind_type::display_string:
            return lhs.text() == rhs.text();
        case http_structured_item::kind_type::string:
            return lhs.text() == rhs.text() && lhs.has_escapes() == rhs.has_escapes();
        case http_structured_item::kind_type::byte_sequence:
            return std::ranges::equal(lhs.bytes(), rhs.bytes());
    }
    return false;
}

http_structured_header_input::http_structured_header_input(http_header_range_view::iterator first, http_header_range_view::iterator last, std::string_view field_name) noexcept :
    next_(first),
    last_(last),
    field_name_(field_name) {
    (void)select_next(remaining_);
    normalize();
}

http_structured_header_input::http_structured_header_input(const http_header_range_view& headers, std::string_view field_name) noexcept :
    http_structured_header_input(headers.begin(), headers.end(), field_name) {}

void http_structured_header_input::advance() noexcept {
    remaining_.remove_prefix(1);
    normalize();
}

void http_structured_header_input::advance_contiguous(std::size_t count) noexcept {
    remaining_.remove_prefix(count);
    normalize();
}

bool http_structured_header_input::select_next(std::string_view& value) noexcept {
    while (next_ != last_) {
        const auto header_value = *next_++;
        if (http_ascii_equals_ignore_case(header_value.name(), field_name_)) {
            value = header_value.value();
            return true;
        }
    }
    return false;
}

void http_structured_header_input::normalize() noexcept {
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

http_structured_parser::http_structured_parser(input_type input, http_structured_parser_options options) :
    input_(std::move(input)),
    options_(options) {
    if (options_.max_members_ == 0 || options_.max_parameters_ == 0) {
        throw std::invalid_argument("HTTP structured parser budgets must be positive");
    }
}

http_structured_parser::http_structured_parser(http_structured_text_input input, http_structured_parser_options options) :
    http_structured_parser(input_type(std::in_place_type<http_structured_text_input>, input), options) {}

http_structured_parser::http_structured_parser(http_structured_header_input input, http_structured_parser_options options) :
    http_structured_parser(input_type(std::in_place_type<http_structured_header_input>, input), options) {}

bool http_structured_parser::empty() const noexcept {
    return std::visit([](const auto& cursor) noexcept {
        return cursor.empty();
    }, input_);
}

char http_structured_parser::peek() const noexcept {
    return std::visit([](const auto& cursor) noexcept {
        return cursor.peek();
    }, input_);
}

const char* http_structured_parser::input_data() const noexcept {
    return std::visit([](const auto& cursor) noexcept {
        return cursor.data();
    }, input_);
}

std::size_t http_structured_parser::input_contiguous_size() const noexcept {
    return std::visit([](const auto& cursor) noexcept {
        return cursor.contiguous_size();
    }, input_);
}

void http_structured_parser::input_advance() noexcept {
    std::visit([](auto& cursor) noexcept {
        cursor.advance();
    }, input_);
}

void http_structured_parser::input_advance_contiguous(std::size_t count) noexcept {
    if (auto* text = std::get_if<http_structured_text_input>(&input_)) {
        text->remaining_.remove_prefix(count);
    } else {
        std::get<http_structured_header_input>(input_).advance_contiguous(count);
    }
}

bool http_structured_parser::consume(char ch) noexcept {
    if (!empty() && peek() == ch) {
        input_advance();
        return true;
    }
    return false;
}

void http_structured_parser::spaces() noexcept {
    while (consume(' ')) {
    }
}

void http_structured_parser::ows() noexcept {
    while (!empty() && is_http_ows_char(peek())) {
        input_advance();
    }
}

std::string_view http_structured_parser::key() noexcept {
    pending_dictionary_member_ = false;
    if (!can_consume_member()) {
        return {};
    }
    const auto parsed = read_key();
    if (!parsed.empty()) {
        ++member_count_;
        pending_dictionary_member_ = true;
    }
    return parsed;
}

bool http_structured_parser::item(http_structured_item& value, bool retain_text) {
    const bool count_member = !std::exchange(pending_dictionary_member_, false);
    return parse_item(value, retain_text, count_member);
}

bool http_structured_parser::parameters() {
    pending_dictionary_member_ = false;
    while (consume(';')) {
        parameter_type ignored;
        if (!read_parameter(ignored, false)) {
            return false;
        }
    }
    return true;
}

bool http_structured_parser::member(http_structured_item& value, bool retain_text) {
    if (empty() || peek() != '(') {
        return item(value, retain_text) && parameters();
    }
    if (!inner_list([](const http_structured_item&) noexcept {}, false)) {
        return false;
    }
    value = http_structured_item::make_inner_list();
    return true;
}

bool http_structured_parser::can_consume_member() noexcept {
    if (member_count_ >= options_.max_members_) {
        budget_exceeded_ = true;
        return false;
    }
    return true;
}

bool http_structured_parser::consume_member() noexcept {
    if (!can_consume_member()) {
        return false;
    }
    ++member_count_;
    return true;
}

bool http_structured_parser::read_parameter(parameter_type& param, bool retain_text) {
    if (parameter_count_ >= options_.max_parameters_) {
        budget_exceeded_ = true;
        return false;
    }
    ++parameter_count_;
    spaces();
    param.first = read_key();
    if (param.first.empty()) {
        return false;
    }
    if (consume('=')) {
        return parse_item(param.second, retain_text, false);
    }
    param.second = http_structured_item::make_boolean(true);
    return true;
}

std::string_view http_structured_parser::read_key() noexcept {
    if (empty() || !((peek() >= 'a' && peek() <= 'z') || peek() == '*')) {
        return {};
    }
    const auto* const start = input_data();
    std::size_t length = 1;
    input_advance();
    while (!empty()) {
        const auto ch = peek();
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.' || ch == '*')) {
            break;
        }
        ++length;
        input_advance();
    }
    // Field-line boundaries inject commas, so a key always stays contiguous.
    return {start, length};
}

bool http_structured_parser::parse_item(http_structured_item& value, bool retain_text, bool count_member) {
    if (empty()) {
        return false;
    }
    if (count_member && !consume_member()) {
        return false;
    }
    if (consume('%')) {
        return parse_display_string(value, retain_text);
    }
    if (consume('?')) {
        return parse_boolean(value);
    }
    if (consume('"')) {
        return parse_string(value, retain_text);
    }
    if (consume(':')) {
        return parse_byte_sequence(value, retain_text);
    }
    const bool is_date = consume('@');
    if (is_date || peek() == '-' || (peek() >= '0' && peek() <= '9')) {
        return parse_number_or_date(value, is_date);
    }
    return parse_token(value, retain_text);
}

bool http_structured_parser::parse_boolean(http_structured_item& value) noexcept {
    if (consume('1')) {
        value = http_structured_item::make_boolean(true);
        return true;
    }
    if (!consume('0')) {
        return false;
    }
    value = http_structured_item::make_boolean(false);
    return true;
}

bool http_structured_parser::parse_string(http_structured_item& value, bool retain_text) {
    if (empty()) {
        return false;
    }
    const char* chunk = input_data();
    std::size_t length = 0;
    std::optional<std::string> fragmented;
    bool has_escapes = false;
    const auto advance_text = [&] {
        if (!retain_text) {
            input_advance();
            return;
        }
        const bool boundary = input_contiguous_size() == 1;
        ++length;
        input_advance();
        if (boundary && !empty()) {
            if (!fragmented) {
                fragmented.emplace();
            }
            fragmented->append(chunk, length);
            chunk = input_data();
            length = 0;
        }
    };
    while (!empty()) {
        const auto ch = static_cast<unsigned char>(peek());
        if (ch == '"') {
            http_structured_item candidate;
            if (fragmented) {
                fragmented->append(chunk, length);
                candidate = http_structured_item(http_structured_item::owned_string_value{std::move(*fragmented), has_escapes});
            } else if (retain_text) {
                candidate = http_structured_item(http_structured_item::borrowed_string_value{std::string_view(chunk, length), has_escapes});
            } else {
                candidate = http_structured_item(http_structured_item::borrowed_string_value{{}, has_escapes});
            }
            input_advance();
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

bool http_structured_parser::parse_byte_sequence(http_structured_item& value, bool retain_text) {
    if (empty()) {
        return false;
    }
    // Field-line combining injects ", ", neither of which is valid base64, so
    // any valid RFC 9651 byte sequence ends inside the current contiguous slice.
    const std::string_view current(input_data(), input_contiguous_size());
    const auto closing = current.find(':');
    if (closing == std::string_view::npos) {
        return false;
    }
    const auto encoded = current.substr(0, closing);
    std::size_t padding = 0;
    while (padding < encoded.size() && padding < 2 && encoded[encoded.size() - 1 - padding] == '=') {
        ++padding;
    }
    const auto data_count = encoded.size() - padding;
    const auto data_remainder = data_count % 4;
    // RFC 9651 §4.2.7 permits missing/partial '=' padding and ignores
    // non-zero unused bits in the final quantum.
    if (data_remainder == 1 || padding > (4 - data_remainder) % 4) {
        return false;
    }
    std::vector<std::byte> decoded;
    if (retain_text && data_count != 0) {
        decoded.reserve(base64_decoded_size_bound(data_count));
    }
    std::array<int, 4> quartet{};
    for (std::size_t i = 0; i < data_count; ++i) {
        const int sextet = base64_decode_char(encoded[i]);
        if (sextet < 0) {
            return false;
        }
        if (retain_text) {
            const auto slot = i % 4;
            quartet[slot] = sextet;
            if (slot == 3) {
                decoded.push_back(static_cast<std::byte>((quartet[0] << 2) | (quartet[1] >> 4)));
                decoded.push_back(static_cast<std::byte>((quartet[1] << 4) | (quartet[2] >> 2)));
                decoded.push_back(static_cast<std::byte>((quartet[2] << 6) | quartet[3]));
            }
        }
    }
    if (retain_text) {
        if (data_remainder >= 2) {
            decoded.push_back(static_cast<std::byte>((quartet[0] << 2) | (quartet[1] >> 4)));
        }
        if (data_remainder == 3) {
            decoded.push_back(static_cast<std::byte>((quartet[1] << 4) | (quartet[2] >> 2)));
        }
    }
    input_advance_contiguous(closing + 1);
    value = http_structured_item(std::move(decoded));
    return true;
}

bool http_structured_parser::parse_number_or_date(http_structured_item& value, bool is_date) noexcept {
    const bool negative = consume('-');
    std::size_t digits = 0;
    std::int64_t number = 0;
    while (!empty() && peek() >= '0' && peek() <= '9') {
        if (++digits > 15) {
            return false;
        }
        number = number * 10 + (peek() - '0');
        input_advance();
    }
    if (digits == 0) {
        return false;
    }
    if (consume('.')) {
        if (is_date || digits > 12) {
            return false;
        }
        std::size_t fraction_digits = 0;
        std::int64_t fraction = 0;
        while (!empty() && peek() >= '0' && peek() <= '9') {
            if (++fraction_digits > 3) {
                return false;
            }
            fraction = fraction * 10 + (peek() - '0');
            input_advance();
        }
        if (fraction_digits == 0) {
            return false;
        }
        while (fraction_digits++ < 3) {
            fraction *= 10;
        }
        const auto scaled = number * 1000 + fraction;
        value = http_structured_item(http_structured_decimal{negative ? -scaled : scaled});
        return true;
    }
    const auto signed_number = negative ? -number : number;
    if (is_date) {
        value = http_structured_item(http_structured_item::date_value{signed_number});
    } else {
        value = http_structured_item(http_structured_item::integer_value{signed_number});
    }
    return true;
}

bool http_structured_parser::parse_token(http_structured_item& value, bool retain_text) noexcept {
    const auto* const start = input_data();
    const auto first = peek();
    input_advance();
    if (!((first >= 'a' && first <= 'z') || (first >= 'A' && first <= 'Z') || first == '*')) {
        return false;
    }
    std::size_t length = 1;
    // sf-token = ( ALPHA / "*" ) *( tchar / ":" / "/" )
    while (!empty()) {
        const auto ch = peek();
        if (!is_http_token_char(static_cast<unsigned char>(ch)) && ch != ':' && ch != '/') {
            break;
        }
        ++length;
        input_advance();
    }
    value = http_structured_item(http_structured_item::token_value{retain_text ? std::string_view(start, length) : std::string_view{}});
    return true;
}

bool http_structured_parser::parse_display_string(http_structured_item& value, bool retain_text) {
    if (!consume('"') || empty()) {
        return false;
    }
    const auto* const start = input_data();
    std::size_t length = 0;
    std::optional<std::string> decoded;
    const auto start_copy = [&] {
        if (retain_text && !decoded) {
            decoded.emplace(start, length);
        }
    };
    // Check one UTF-8 scalar at a time, even when no text is retained.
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
        input_advance();
        return (ch >= 'A' && ch <= 'F') ? -1 : decode_hex_nibble(ch);
    };
    while (!empty()) {
        auto byte = static_cast<unsigned char>(peek());
        const bool boundary = retain_text && !decoded && input_contiguous_size() == 1;
        input_advance();
        if (byte == '"') {
            if (!complete_codepoint()) {
                return false;
            }
            if (decoded) {
                value = http_structured_item(http_structured_item::owned_display_value{std::move(*decoded)});
            } else if (retain_text) {
                value = http_structured_item(http_structured_item::borrowed_display_value{std::string_view(start, length)});
            } else {
                value = http_structured_item(http_structured_item::borrowed_display_value{});
            }
            return true;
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
            start_copy();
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
        if (decoded) {
            decoded->push_back(static_cast<char>(byte));
        } else if (retain_text) {
            ++length;
            if (boundary && !empty()) {
                start_copy();
            }
        }
    }
    return false;
}

bool http_structured_parser::parse_parameters(void* context, parameter_visitor_fn visitor, bool retain_text) {
    pending_dictionary_member_ = false;
    if (!consume(';')) {
        return true;
    }
    parameter_type first;
    if (!read_parameter(first, retain_text)) {
        return false;
    }
    // §4.2.3.2: the last value wins without moving the key's first position.
    // Keep the one-parameter case on the stack.
    std::vector<parameter_type> rest;
    while (consume(';')) {
        parameter_type next;
        if (!read_parameter(next, retain_text)) {
            return false;
        }
        if (next.first == first.first) {
            first.second = std::move(next.second);
        } else if (const auto found = std::ranges::find(rest, next.first, &parameter_type::first); found != rest.end()) {
            found->second = std::move(next.second);
        } else {
            rest.push_back(std::move(next));
        }
    }
    if (!visitor(context, first.first, first.second)) {
        return false;
    }
    for (const auto& param : rest) {
        if (!visitor(context, param.first, param.second)) {
            return false;
        }
    }
    return true;
}

bool http_structured_parser::parse_inner_list_elements(void* context, element_visitor_fn visitor, bool retain_text) {
    const bool count_list_member = !std::exchange(pending_dictionary_member_, false);
    if (!consume('(')) {
        return false;
    }
    if (count_list_member && !consume_member()) {
        return false;
    }
    spaces();
    while (!consume(')')) {
        http_structured_item element;
        if (!parse_item(element, retain_text, true)) {
            return false;
        }
        if (!visitor(context, std::as_const(element), *this)) {
            return false;
        }
        if (empty() || (peek() != ' ' && peek() != ')')) {
            return false;
        }
        spaces();
    }
    return true;
}

}  // namespace ruvia
