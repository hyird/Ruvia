#pragma once

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/binary_text_encoding.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/http_header.h"
#include "ruvia/utf8.h"

// RFC 9651 Structured Field Values: item / parameter / inner-list scanner.
// Contiguous tokens and unescaped strings borrow input; strings spanning field
// lines own their text; copy-on-unescape allocates only when escapes exist.
// Callers own the top-level list or dictionary walk, bounded by member and
// parameter budgets.
namespace ruvia {

inline constexpr std::size_t max_http_structured_members = 256;
inline constexpr std::size_t max_http_structured_parameters = 64;

struct http_structured_parser_options final {
    // Maximum total structured members (items, dictionary entries, inner lists,
    // and inner-list elements) accepted by one parser.
    std::size_t max_members_{max_http_structured_members};
    // Maximum total parameters accepted across one parser.
    std::size_t max_parameters_{max_http_structured_parameters};
};

// Exact RFC 9651 §3.3.2 decimal: signed fixed-point scaled by 1000 (up to 12
// integer digits and 3 fractional digits).
struct http_structured_decimal final {
    std::int64_t milli_value_{0};

    [[nodiscard]] constexpr double to_double() const noexcept {
        return static_cast<double>(milli_value_) / 1000.0;
    }

    [[nodiscard]] friend constexpr bool operator==(const http_structured_decimal&, const http_structured_decimal&) noexcept = default;
};

template <typename input_type>
class http_structured_parser;

class http_structured_item final {
public:
    enum class kind_type : std::uint8_t {
        other,
        integer,
        decimal,
        boolean,
        token,
        string,
        byte_sequence,
        inner_list,
        date,
        display_string,
    };

    constexpr http_structured_item() noexcept = default;

    [[nodiscard]] static constexpr http_structured_item make_boolean(bool value) noexcept {
        return http_structured_item(boolean_value{value});
    }

    [[nodiscard]] static constexpr http_structured_item make_inner_list() noexcept {
        return http_structured_item(inner_list_value{});
    }

    [[nodiscard]] constexpr kind_type kind() const noexcept {
        return kind_for_index_[value_.index()];
    }

    [[nodiscard]] constexpr std::optional<std::int64_t> integer() const noexcept {
        if (const auto* value = std::get_if<integer_value>(&value_)) {
            return value->value_;
        }
        return std::nullopt;
    }

    [[nodiscard]] constexpr std::optional<http_structured_decimal> decimal() const noexcept {
        if (const auto* value = std::get_if<http_structured_decimal>(&value_)) {
            return *value;
        }
        return std::nullopt;
    }

    [[nodiscard]] constexpr std::optional<bool> boolean() const noexcept {
        if (const auto* value = std::get_if<boolean_value>(&value_)) {
            return value->value_;
        }
        return std::nullopt;
    }

    // Seconds relative to the Unix epoch for an RFC 9651 Date item.
    [[nodiscard]] constexpr std::optional<std::int64_t> date() const noexcept {
        if (const auto* value = std::get_if<date_value>(&value_)) {
            return value->seconds_;
        }
        return std::nullopt;
    }

    [[nodiscard]] constexpr bool has_escapes() const noexcept {
        if (const auto* value = std::get_if<borrowed_string_value>(&value_)) {
            return value->has_escapes_;
        }
        if (const auto* value = std::get_if<owned_string_value>(&value_)) {
            return value->has_escapes_;
        }
        return false;
    }

    [[nodiscard]] std::string_view text() const& noexcept RUVIA_LIFETIMEBOUND {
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
    std::string_view text() const&& = delete;

    [[nodiscard]] std::string take_text() && {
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

    // Copy-on-unescape for sf-string: borrows text() directly when no backslash
    // escapes are present, otherwise unescapes into caller-supplied `storage`.
    [[nodiscard]] std::string_view unescape(std::string& storage RUVIA_LIFETIMEBOUND) const& RUVIA_LIFETIMEBOUND {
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
    std::string_view unescape(std::string&) const&& = delete;

    [[nodiscard]] std::string unescaped_string() const {
        if (!has_escapes()) {
            return std::string(text());
        }
        std::string storage;
        (void)unescape(storage);
        return storage;
    }

    [[nodiscard]] byte_view bytes() const& noexcept RUVIA_LIFETIMEBOUND {
        if (const auto* value = std::get_if<std::vector<std::byte>>(&value_)) {
            return byte_view(*value);
        }
        return {};
    }
    byte_view bytes() const&& = delete;

    [[nodiscard]] std::vector<std::byte> take_bytes() && noexcept {
        if (auto* value = std::get_if<std::vector<std::byte>>(&value_)) {
            return std::exchange(*value, {});
        }
        return {};
    }

    [[nodiscard]] friend bool operator==(const http_structured_item& lhs, const http_structured_item& rhs) noexcept {
        const auto k = lhs.kind();
        if (k != rhs.kind()) {
            return false;
        }
        switch (k) {
            case kind_type::other:
            case kind_type::inner_list:
                return true;
            case kind_type::integer:
                return lhs.integer() == rhs.integer();
            case kind_type::decimal:
                return lhs.decimal() == rhs.decimal();
            case kind_type::boolean:
                return lhs.boolean() == rhs.boolean();
            case kind_type::date:
                return lhs.date() == rhs.date();
            case kind_type::token:
            case kind_type::display_string:
                return lhs.text() == rhs.text();
            case kind_type::string:
                return lhs.text() == rhs.text() && lhs.has_escapes() == rhs.has_escapes();
            case kind_type::byte_sequence:
                return std::ranges::equal(lhs.bytes(), rhs.bytes());
        }
        return false;
    }

private:
    template <typename input_type>
    friend class http_structured_parser;

    struct integer_value final {
        std::int64_t value_{0};
    };
    struct boolean_value final {
        bool value_{false};
    };
    struct token_value final {
        std::string_view value_{};
    };
    struct borrowed_string_value final {
        std::string_view value_{};
        bool has_escapes_{false};
    };
    struct owned_string_value final {
        std::string value_{};
        bool has_escapes_{false};
    };
    struct inner_list_value final {};
    struct date_value final {
        std::int64_t seconds_{0};
    };
    struct borrowed_display_value final {
        std::string_view value_{};
    };
    struct owned_display_value final {
        std::string value_{};
    };

    using storage_type = std::variant<
        std::monostate,
        integer_value,
        http_structured_decimal,
        boolean_value,
        token_value,
        borrowed_string_value,
        owned_string_value,
        std::vector<std::byte>,
        inner_list_value,
        date_value,
        borrowed_display_value,
        owned_display_value>;

    static constexpr std::array<kind_type, std::variant_size_v<storage_type>> kind_for_index_{
        kind_type::other,
        kind_type::integer,
        kind_type::decimal,
        kind_type::boolean,
        kind_type::token,
        kind_type::string,
        kind_type::string,
        kind_type::byte_sequence,
        kind_type::inner_list,
        kind_type::date,
        kind_type::display_string,
        kind_type::display_string,
    };

    template <typename alternative_type>
        requires(!std::same_as<std::remove_cvref_t<alternative_type>, http_structured_item>)
    explicit constexpr http_structured_item(alternative_type&& value) noexcept(std::is_nothrow_constructible_v<storage_type, alternative_type&&>) :
        value_(std::forward<alternative_type>(value)) {}

    storage_type value_{};
};

struct http_structured_text_input final {
    std::string_view remaining_{};

    constexpr http_structured_text_input() noexcept = default;
    explicit constexpr http_structured_text_input(borrowed_text remaining RUVIA_LIFETIMEBOUND) noexcept :
        remaining_(remaining.view()) {}

    [[nodiscard]] constexpr bool empty() const noexcept {
        return remaining_.empty();
    }
    [[nodiscard]] constexpr char peek() const noexcept {
        return remaining_.front();
    }
    [[nodiscard]] constexpr const char* data() const noexcept {
        return remaining_.data();
    }
    [[nodiscard]] constexpr std::size_t contiguous_size() const noexcept {
        return remaining_.size();
    }
    constexpr void advance() noexcept {
        remaining_.remove_prefix(1);
    }
};

template <typename iterator_type>
class http_structured_header_input final {
public:
    http_structured_header_input(iterator_type first, iterator_type last, std::string_view field_name) noexcept :
        next_(first),
        last_(last),
        field_name_(field_name) {
        (void)select_next(remaining_);
        normalize();
    }
    [[nodiscard]] bool empty() const noexcept {
        return remaining_.empty();
    }
    [[nodiscard]] char peek() const noexcept {
        return remaining_.front();
    }
    [[nodiscard]] const char* data() const noexcept {
        return remaining_.data();
    }
    [[nodiscard]] std::size_t contiguous_size() const noexcept {
        return remaining_.size();
    }
    void advance() noexcept {
        remaining_.remove_prefix(1);
        normalize();
    }

private:
    [[nodiscard]] bool select_next(std::string_view& value) noexcept {
        while (next_ != last_) {
            const auto& header_value = *next_++;
            if (http_ascii_equals_ignore_case(header_value.name(), field_name_)) {
                value = header_value.value();
                return true;
            }
        }
        return false;
    }
    void normalize() noexcept {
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

    iterator_type next_;
    iterator_type last_;
    std::string_view field_name_;
    std::string_view remaining_;
    std::string_view pending_;
    bool separator_{false};
};

template <typename input_type>
class http_structured_parser final {
public:
    constexpr explicit http_structured_parser(input_type input, http_structured_parser_options options = {}) :
        input_(std::move(input)),
        options_(options) {
        if (options_.max_members_ == 0 || options_.max_parameters_ == 0) {
            throw std::invalid_argument("HTTP structured parser budgets must be positive");
        }
    }

    [[nodiscard]] bool empty() const noexcept {
        return input_.empty();
    }
    [[nodiscard]] char peek() const noexcept {
        return input_.peek();
    }
    [[nodiscard]] std::size_t member_count() const noexcept {
        return member_count_;
    }
    [[nodiscard]] std::size_t parameter_count() const noexcept {
        return parameter_count_;
    }
    [[nodiscard]] bool budget_exceeded() const noexcept {
        return budget_exceeded_;
    }
    [[nodiscard]] bool consume(char ch) {
        if (!input_.empty() && input_.peek() == ch) {
            input_.advance();
            return true;
        }
        return false;
    }
    void spaces() {
        while (consume(' ')) {
        }
    }
    void ows() {
        while (!input_.empty() && is_http_ows_char(input_.peek())) {
            input_.advance();
        }
    }
    [[nodiscard]] std::string_view key() RUVIA_LIFETIMEBOUND {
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

    // Strings retain their backslash escapes; Display Strings retain decoded UTF-8.
    // Passing false validates and classifies without retaining text or bytes.
    [[nodiscard]] bool item(http_structured_item& value, bool retain_text = true) {
        const bool count_member = !std::exchange(pending_dictionary_member_, false);
        return parse_item(value, retain_text, count_member);
    }

    [[nodiscard]] bool parameters() {
        pending_dictionary_member_ = false;
        while (consume(';')) {
            parameter_type ignored;
            if (!read_parameter(ignored, false)) {
                return false;
            }
        }
        return true;
    }

    // Visitors are borrowed synchronously. Each distinct key is delivered by
    // value with its final read-only item; a false result stops delivery.
    template <typename visitor_type>
        requires std::invocable<visitor_type&, std::string_view, const http_structured_item&>
    [[nodiscard]] bool parameters(visitor_type&& visitor, bool retain_text = true) {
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
        const auto visit = [&visitor](const parameter_type& param) {
            return visit_field(visitor, std::string_view{param.first}, param.second);
        };
        if (!visit(first)) {
            return false;
        }
        for (const auto& param : rest) {
            if (!visit(param)) {
                return false;
            }
        }
        return true;
    }

    template <typename element_visitor_type, typename param_visitor_type>
        requires(std::invocable<element_visitor_type&, const http_structured_item&> || std::invocable<element_visitor_type&, const http_structured_item&, http_structured_parser&>) && std::invocable<param_visitor_type&, std::string_view, const http_structured_item&>
    [[nodiscard]] bool inner_list(element_visitor_type&& on_element, param_visitor_type&& on_list_param, bool retain_text = true) {
        return inner_list_elements(std::forward<element_visitor_type>(on_element), retain_text) &&
            parameters(std::forward<param_visitor_type>(on_list_param), retain_text);
    }

    template <typename element_visitor_type>
        requires(std::invocable<element_visitor_type&, const http_structured_item&> || std::invocable<element_visitor_type&, const http_structured_item&, http_structured_parser&>)
    [[nodiscard]] bool inner_list(element_visitor_type&& on_element, bool retain_text = true) {
        return inner_list_elements(std::forward<element_visitor_type>(on_element), retain_text) && parameters();
    }

    [[nodiscard]] bool member(http_structured_item& value, bool retain_text = true) {
        if (input_.empty() || input_.peek() != '(') {
            return item(value, retain_text) && parameters();
        }
        if (!inner_list([](const http_structured_item&) noexcept {}, false)) {
            return false;
        }
        value = http_structured_item::make_inner_list();
        return true;
    }

private:
    [[nodiscard]] bool can_consume_member() noexcept {
        if (member_count_ >= options_.max_members_) {
            budget_exceeded_ = true;
            return false;
        }
        return true;
    }

    [[nodiscard]] bool consume_member() noexcept {
        if (!can_consume_member()) {
            return false;
        }
        ++member_count_;
        return true;
    }

    using parameter_type = std::pair<std::string_view, http_structured_item>;

    [[nodiscard]] bool read_parameter(parameter_type& param, bool retain_text) {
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

    template <typename visitor_type, typename... argument_types>
    [[nodiscard]] static bool visit_field(visitor_type& visitor, argument_types&&... args) {
        if constexpr (std::convertible_to<std::invoke_result_t<visitor_type&, argument_types...>, bool>) {
            return static_cast<bool>(std::invoke(visitor, std::forward<argument_types>(args)...));
        } else {
            std::invoke(visitor, std::forward<argument_types>(args)...);
            return true;
        }
    }

    [[nodiscard]] std::string_view read_key() noexcept {
        if (input_.empty() || !((input_.peek() >= 'a' && input_.peek() <= 'z') || input_.peek() == '*')) {
            return {};
        }
        const auto* const start = input_.data();
        std::size_t length = 1;
        input_.advance();
        while (!input_.empty()) {
            const auto ch = input_.peek();
            if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.' || ch == '*')) {
                break;
            }
            ++length;
            input_.advance();
        }
        // Field-line boundaries inject commas, so a key always stays contiguous.
        return {start, length};
    }

    [[nodiscard]] bool parse_item(http_structured_item& value, bool retain_text, bool count_member) {
        if (input_.empty()) {
            return false;
        }
        if (count_member && !consume_member()) {
            return false;
        }
        http_structured_item candidate;
        if (consume('%')) {
            if (!display_string(candidate, retain_text)) {
                return false;
            }
            value = std::move(candidate);
            return true;
        }
        if (consume('?')) {
            if (consume('1')) {
                candidate = http_structured_item::make_boolean(true);
                value = std::move(candidate);
                return true;
            }
            if (!consume('0')) {
                return false;
            }
            candidate = http_structured_item::make_boolean(false);
            value = std::move(candidate);
            return true;
        }
        if (consume('"')) {
            const char* chunk = input_.data();
            std::size_t length = 0;
            std::optional<std::string> fragmented;
            bool has_escapes = false;
            const auto advance_text = [&] {
                if (!retain_text) {
                    input_.advance();
                    return;
                }
                const bool boundary = input_.contiguous_size() == 1;
                ++length;
                input_.advance();
                if (boundary && !input_.empty()) {
                    if (!fragmented) {
                        fragmented.emplace();
                    }
                    fragmented->append(chunk, length);
                    chunk = input_.data();
                    length = 0;
                }
            };
            while (!input_.empty()) {
                const auto ch = static_cast<unsigned char>(input_.peek());
                if (ch == '"') {
                    if (fragmented) {
                        fragmented->append(chunk, length);
                        candidate = http_structured_item(http_structured_item::owned_string_value{std::move(*fragmented), has_escapes});
                    } else if (retain_text) {
                        candidate = http_structured_item(http_structured_item::borrowed_string_value{std::string_view(chunk, length), has_escapes});
                    } else {
                        candidate = http_structured_item(http_structured_item::borrowed_string_value{{}, has_escapes});
                    }
                    input_.advance();
                    value = std::move(candidate);
                    return true;
                }
                if (ch == '\\') {
                    advance_text();
                    if (input_.empty() || (input_.peek() != '\\' && input_.peek() != '"')) {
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
        if (consume(':')) {
            std::size_t data_count = 0;
            std::size_t padding = 0;
            std::array<int, 4> quartet{};
            std::vector<std::byte> decoded;
            while (!input_.empty() && input_.peek() != ':') {
                const auto ch = input_.peek();
                input_.advance();
                if (ch == '=') {
                    if (++padding > 2) {
                        return false;
                    }
                } else {
                    const int sextet = base64_decode_char(ch);
                    if (padding != 0 || sextet < 0) {
                        return false;
                    }
                    if (retain_text) {
                        const auto slot = data_count % 4;
                        quartet[slot] = sextet;
                        if (slot == 3) {
                            decoded.push_back(static_cast<std::byte>((quartet[0] << 2) | (quartet[1] >> 4)));
                            decoded.push_back(static_cast<std::byte>((quartet[1] << 4) | (quartet[2] >> 2)));
                            decoded.push_back(static_cast<std::byte>((quartet[2] << 6) | quartet[3]));
                        }
                    }
                    ++data_count;
                }
            }
            // RFC 9651 §4.2.7 permits missing/partial '=' padding and ignores
            // non-zero unused bits in the final quantum.
            const auto data_remainder = data_count % 4;
            if (!consume(':') || data_remainder == 1 || padding > (4 - data_remainder) % 4) {
                return false;
            }
            if (retain_text) {
                if (data_remainder >= 2) {
                    decoded.push_back(static_cast<std::byte>((quartet[0] << 2) | (quartet[1] >> 4)));
                }
                if (data_remainder == 3) {
                    decoded.push_back(static_cast<std::byte>((quartet[1] << 4) | (quartet[2] >> 2)));
                }
            }
            candidate = http_structured_item(std::move(decoded));
            value = std::move(candidate);
            return true;
        }
        const bool is_date = consume('@');
        if (is_date || input_.peek() == '-' || (input_.peek() >= '0' && input_.peek() <= '9')) {
            const bool negative = consume('-');
            std::size_t digits = 0;
            std::int64_t number = 0;
            while (!input_.empty() && input_.peek() >= '0' && input_.peek() <= '9') {
                if (++digits > 15) {
                    return false;
                }
                number = number * 10 + (input_.peek() - '0');
                input_.advance();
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
                while (!input_.empty() && input_.peek() >= '0' && input_.peek() <= '9') {
                    if (++fraction_digits > 3) {
                        return false;
                    }
                    fraction = fraction * 10 + (input_.peek() - '0');
                    input_.advance();
                }
                if (fraction_digits == 0) {
                    return false;
                }
                while (fraction_digits++ < 3) {
                    fraction *= 10;
                }
                const auto scaled = number * 1000 + fraction;
                candidate = http_structured_item(http_structured_decimal{negative ? -scaled : scaled});
                value = std::move(candidate);
                return true;
            }
            const auto signed_number = negative ? -number : number;
            if (is_date) {
                candidate = http_structured_item(http_structured_item::date_value{signed_number});
            } else {
                candidate = http_structured_item(http_structured_item::integer_value{signed_number});
            }
            value = std::move(candidate);
            return true;
        }
        const auto* const start = input_.data();
        const auto first = input_.peek();
        input_.advance();
        if (!((first >= 'a' && first <= 'z') || (first >= 'A' && first <= 'Z') || first == '*')) {
            return false;
        }
        std::size_t length = 1;
        // sf-token = ( ALPHA / "*" ) *( tchar / ":" / "/" )
        while (!input_.empty()) {
            const auto ch = input_.peek();
            if (!is_http_token_char(static_cast<unsigned char>(ch)) && ch != ':' && ch != '/') {
                break;
            }
            ++length;
            input_.advance();
        }
        candidate = http_structured_item(http_structured_item::token_value{retain_text ? std::string_view(start, length) : std::string_view{}});
        value = std::move(candidate);
        return true;
    }

    bool display_string(http_structured_item& value, bool retain_text) {
        if (!consume('"')) {
            return false;
        }
        const auto* const start = input_.data();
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
            if (input_.empty()) {
                return -1;
            }
            const auto ch = input_.peek();
            input_.advance();
            return (ch >= 'A' && ch <= 'F') ? -1 : decode_hex_nibble(ch);
        };
        while (!input_.empty()) {
            auto byte = static_cast<unsigned char>(input_.peek());
            const bool boundary = retain_text && !decoded && input_.contiguous_size() == 1;
            input_.advance();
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
                if (boundary && !input_.empty()) {
                    start_copy();
                }
            }
        }
        return false;
    }

    template <typename element_visitor_type>
    bool inner_list_elements(element_visitor_type&& on_element, bool retain_text) {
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
            if constexpr (std::invocable<element_visitor_type&, const http_structured_item&, http_structured_parser&>) {
                if (!visit_field(on_element, std::as_const(element), *this)) {
                    return false;
                }
            } else if (!parameters() || !visit_field(on_element, std::as_const(element))) {
                return false;
            }
            if (input_.empty() || (input_.peek() != ' ' && input_.peek() != ')')) {
                return false;
            }
            spaces();
        }
        return true;
    }

    input_type input_;
    http_structured_parser_options options_{};
    std::size_t member_count_{0};
    std::size_t parameter_count_{0};
    bool pending_dictionary_member_{false};
    bool budget_exceeded_{false};
};

}  // namespace ruvia
