#pragma once

#include <array>
#include <cmath>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "ruvia/fixed_string.h"
#include "ruvia/model_scalars.h"
#include "ruvia/utf8.h"
#include "ruvia/validation_issue.h"

namespace ruvia::detail {

template <typename t_type>
inline constexpr bool is_validation_number = (std::is_arithmetic_v<std::remove_cvref_t<t_type>> && !std::is_same_v<std::remove_cvref_t<t_type>, bool>) || is_ruvia_decimal<t_type>;

template <typename integer_type, typename floating_type>
[[nodiscard]] std::partial_ordering compare_validation_integer_floating(integer_type integer, floating_type floating) noexcept {
    if (std::isnan(floating)) {
        return std::partial_ordering::unordered;
    }
    const auto upper = std::ldexp(floating_type{1}, std::numeric_limits<integer_type>::digits);
    if (floating >= upper) {
        return std::partial_ordering::less;
    }
    const auto lower = std::is_signed_v<integer_type> ? -upper : floating_type{0};
    if (floating < lower) {
        return std::partial_ordering::greater;
    }
    const auto truncated = static_cast<integer_type>(floating);
    if (std::cmp_less(integer, truncated)) {
        return std::partial_ordering::less;
    }
    if (std::cmp_greater(integer, truncated)) {
        return std::partial_ordering::greater;
    }
    const auto whole = std::trunc(floating);
    if (whole < floating) {
        return std::partial_ordering::less;
    }
    if (whole > floating) {
        return std::partial_ordering::greater;
    }
    return std::partial_ordering::equivalent;
}

template <typename left_type, typename right_type>
[[nodiscard]] bool validation_less(const left_type& left, const right_type& right) {
    using l_t = std::remove_cvref_t<left_type>;
    using r_t = std::remove_cvref_t<right_type>;
    if constexpr (is_ruvia_decimal<l_t> && is_ruvia_decimal<r_t>) {
        return left < right;
    } else if constexpr (is_ruvia_decimal<l_t> && detail::is_model_integer<r_t>) {
        return left < decimal(right);
    } else if constexpr (detail::is_model_integer<l_t> && is_ruvia_decimal<r_t>) {
        return decimal(left) < right;
    } else if constexpr (is_ruvia_decimal<l_t> && (std::same_as<r_t, std::string_view> || std::convertible_to<const r_t&, std::string_view>)) {
        return left < decimal(std::string_view(right));
    } else if constexpr (!is_validation_number<l_t> || !is_validation_number<r_t>) {
        return left < right;
    } else if constexpr (std::is_integral_v<l_t> && std::is_integral_v<r_t>) {
        return std::cmp_less(+left, +right);
    } else if constexpr (std::is_integral_v<l_t> && std::is_floating_point_v<r_t>) {
        return compare_validation_integer_floating(+left, right) == std::partial_ordering::less;
    } else if constexpr (std::is_floating_point_v<l_t> && std::is_integral_v<r_t>) {
        return compare_validation_integer_floating(+right, left) == std::partial_ordering::greater;
    } else {
        return left < right;
    }
}

template <typename left_type, typename right_type>
[[nodiscard]] bool validation_greater(const left_type& left, const right_type& right) {
    using l_t = std::remove_cvref_t<left_type>;
    using r_t = std::remove_cvref_t<right_type>;
    if constexpr (!is_ruvia_decimal<l_t> && !is_ruvia_decimal<r_t> && (!is_validation_number<l_t> || !is_validation_number<r_t>)) {
        if constexpr (requires { left > right; }) {
            return left > right;
        } else {
            return right < left;
        }
    } else {
        return validation_less(right, left);
    }
}

template <typename left_type, typename right_type>
[[nodiscard]] bool validation_less_equal(const left_type& left, const right_type& right) {
    return !validation_greater(left, right);
}

template <typename left_type, typename right_type>
[[nodiscard]] bool validation_greater_equal(const left_type& left, const right_type& right) {
    return !validation_less(left, right);
}

struct model_validation_access;

}  // namespace ruvia::detail

namespace ruvia::detail::model {

enum class pattern_atom_kind : unsigned char {
    literal,
    digit,
    word,
    space,
};

enum class pattern_quantifier : unsigned char {
    one,
    zero_or_one,
    zero_or_more,
    one_or_more,
};

class pattern_byte_set final {
public:
    constexpr void insert(unsigned char byte) noexcept {
        words_[byte >> 6] |= std::uint64_t{1} << (byte & 63U);
    }

    constexpr void invert() noexcept {
        for (auto& word : words_) {
            word = ~word;
        }
    }

    [[nodiscard]] constexpr bool contains(char value) const noexcept {
        const auto byte = static_cast<unsigned char>(value);
        return ((words_[byte >> 6] >> (byte & 63U)) & 1U) != 0;
    }

private:
    std::array<std::uint64_t, 4> words_{};
};

struct pattern_atom final {
    pattern_byte_set bytes_{};
    pattern_quantifier quantifier_{pattern_quantifier::one};
};

template <std::size_t capacity>
struct pattern_plan final {
    bool valid_{false};
    std::size_t count_{0};
    std::array<pattern_atom, capacity> atoms_{};
};

[[nodiscard]] constexpr bool is_pattern_meta(char c) noexcept {
    switch (c) {
        case '^':
        case '$':
        case '[':
        case ']':
        case '(':
        case ')':
        case '{':
        case '}':
        case '|':
        case '+':
        case '*':
        case '?':
        case '.':
        case '\\':
            return true;
        default:
            return false;
    }
}

[[nodiscard]] constexpr bool is_pattern_digit(char c) noexcept {
    return c >= '0' && c <= '9';
}

[[nodiscard]] constexpr bool is_pattern_word(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

[[nodiscard]] constexpr bool is_pattern_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

struct pattern_class_member final {
    pattern_atom_kind kind_{pattern_atom_kind::literal};
    unsigned char first_{0};
    unsigned char last_{0};
};

[[nodiscard]] constexpr bool decode_pattern_escape(char escape, pattern_atom_kind& kind) noexcept {
    switch (escape) {
        case 'd':
            kind = pattern_atom_kind::digit;
            return true;
        case 'w':
            kind = pattern_atom_kind::word;
            return true;
        case 's':
            kind = pattern_atom_kind::space;
            return true;
        default:
            kind = pattern_atom_kind::literal;
            return escape == '_' || !is_pattern_word(escape);
    }
}

[[nodiscard]] constexpr bool consume_pattern_class_atom(std::string_view pattern, std::size_t end, std::size_t& cursor, pattern_class_member& member) noexcept {
    if (cursor >= end) {
        return false;
    }
    char value = pattern[cursor++];
    member.kind_ = pattern_atom_kind::literal;
    if (value == '\\') {
        if (cursor >= end) {
            return false;
        }
        value = pattern[cursor++];
        if (!decode_pattern_escape(value, member.kind_)) {
            return false;
        }
    }
    member.first_ = static_cast<unsigned char>(value);
    member.last_ = member.first_;
    return true;
}

[[nodiscard]] constexpr bool consume_pattern_class_member(std::string_view pattern, std::size_t end, std::size_t& cursor, pattern_class_member& member) noexcept {
    if (!consume_pattern_class_atom(pattern, end, cursor, member)) {
        return false;
    }
    if (cursor + 1 < end && pattern[cursor] == '-') {
        ++cursor;
        pattern_class_member last;
        if (!consume_pattern_class_atom(pattern, end, cursor, last) || member.kind_ != pattern_atom_kind::literal || last.kind_ != pattern_atom_kind::literal || member.first_ > last.first_) {
            return false;
        }
        member.last_ = last.first_;
    }
    return true;
}

constexpr void insert_pattern_member(pattern_byte_set& bytes_set, const pattern_class_member& member) noexcept {
    for (unsigned byte = 0; byte < 256; ++byte) {
        const auto value = static_cast<char>(byte);
        bool matches = false;
        switch (member.kind_) {
            case pattern_atom_kind::literal:
                matches = byte >= member.first_ && byte <= member.last_;
                break;
            case pattern_atom_kind::digit:
                matches = is_pattern_digit(value);
                break;
            case pattern_atom_kind::word:
                matches = is_pattern_word(value);
                break;
            case pattern_atom_kind::space:
                matches = is_pattern_space(value);
                break;
        }
        if (matches) {
            bytes_set.insert(static_cast<unsigned char>(byte));
        }
    }
}

[[nodiscard]] constexpr bool compile_pattern_class(std::string_view pattern, std::size_t begin, std::size_t end, pattern_byte_set& bytes_set) noexcept {
    if (begin >= end) {
        return false;
    }
    for (std::size_t cursor = begin; cursor < end;) {
        pattern_class_member member;
        if (!consume_pattern_class_member(pattern, end, cursor, member)) {
            return false;
        }
        insert_pattern_member(bytes_set, member);
    }
    return true;
}

inline constexpr std::size_t max_pattern_bytes = 256;

template <std::size_t capacity>
[[nodiscard]] constexpr bool append_pattern_atom(std::string_view pattern, std::size_t end, std::size_t& cursor_value, pattern_plan<capacity>& plan) noexcept {
    if (cursor_value >= end || plan.count_ >= capacity) {
        return false;
    }

    pattern_atom atom{};
    const char c = pattern[cursor_value];
    if (c == '[') {
        ++cursor_value;
        bool negate = false;
        if (cursor_value < end && pattern[cursor_value] == '^') {
            negate = true;
            ++cursor_value;
        }
        const auto class_begin = cursor_value;
        for (; cursor_value < end; ++cursor_value) {
            if (pattern[cursor_value] == '\\') {
                ++cursor_value;
                continue;
            }
            if (pattern[cursor_value] == ']') {
                const auto class_end = cursor_value++;
                if (!compile_pattern_class(pattern, class_begin, class_end, atom.bytes_)) {
                    return false;
                }
                if (negate) {
                    atom.bytes_.invert();
                }
                plan.atoms_[plan.count_++] = atom;
                return true;
            }
        }
        return false;
    }

    pattern_class_member member;
    if (c == '\\') {
        if (cursor_value + 1 >= end) {
            return false;
        }
        const char escaped = pattern[++cursor_value];
        if (!decode_pattern_escape(escaped, member.kind_)) {
            return false;
        }
        member.first_ = static_cast<unsigned char>(escaped);
        member.last_ = member.first_;
        insert_pattern_member(atom.bytes_, member);
    } else if (c == '.') {
        atom.bytes_.insert(static_cast<unsigned char>('\n'));
        atom.bytes_.invert();
    } else if (is_pattern_meta(c)) {
        return false;
    } else {
        atom.bytes_.insert(static_cast<unsigned char>(c));
    }
    ++cursor_value;
    plan.atoms_[plan.count_++] = atom;
    return true;
}

template <std::size_t capacity>
[[nodiscard]] constexpr pattern_plan<capacity> compile_pattern_plan(std::string_view pattern) noexcept {
    pattern_plan<capacity> plan{};
    if (pattern.size() > max_pattern_bytes || pattern.size() < 2 || pattern.front() != '^' || pattern.back() != '$') {
        return plan;
    }

    const std::size_t pattern_end = pattern.size() - 1;
    std::size_t cursor_value = 1;
    while (cursor_value < pattern_end) {
        const std::size_t index = plan.count_;
        if (!append_pattern_atom(pattern, pattern_end, cursor_value, plan)) {
            return {};
        }

        if (cursor_value < pattern_end && (pattern[cursor_value] == '*' || pattern[cursor_value] == '+' || pattern[cursor_value] == '?')) {
            switch (pattern[cursor_value++]) {
                case '*':
                    plan.atoms_[index].quantifier_ = pattern_quantifier::zero_or_more;
                    break;
                case '+':
                    plan.atoms_[index].quantifier_ = pattern_quantifier::one_or_more;
                    break;
                case '?':
                    plan.atoms_[index].quantifier_ = pattern_quantifier::zero_or_one;
                    break;
                default:
                    return {};
            }
        }
    }

    plan.valid_ = true;
    return plan;
}

template <fixed_string pattern>
struct compiled_pattern_plan final {
    static constexpr std::size_t capacity = pattern.view().size() < max_pattern_bytes ? pattern.view().size() : max_pattern_bytes;
    static constexpr auto value = compile_pattern_plan<capacity>(pattern.view());
    static_assert(value.valid_,
        "matches_pattern / pattern_rule (RUVIA_PATTERN) support only anchored patterns using literals, '.', character classes, \\d, \\w, \\s, and '*', '+', '?'. "
        "Escaped letters and digits other than \\d, \\w, \\s (such as \\n or \\D) are unsupported. "
        "Ranges require ordered single-character endpoints. Use custom_rule (RUVIA_CUSTOM) for other matching logic.");
};

inline constexpr std::size_t max_pattern_match_steps = 1'000'000;

[[nodiscard]] bool match_pattern_atoms(std::span<const pattern_atom> atoms, std::string_view value) noexcept;

template <typename t_type>
[[nodiscard]] std::size_t model_size(const t_type& value) noexcept {
    if constexpr (requires { value.view(); }) {
        return value.view().size();
    } else {
        return value.size();
    }
}

template <typename t_type>
[[nodiscard]] std::string_view model_string(const t_type& value) noexcept {
    if constexpr (requires { value.view(); }) {
        return value.view();
    } else {
        return std::string_view(value);
    }
}

// Text accepted by the standalone text rules: ruvia::model_string fields or any value viewable as std::string_view.
template <typename t_type>
inline constexpr bool is_rule_text = detail::is_ruvia_string<t_type> || std::is_convertible_v<const std::remove_cvref_t<t_type>&, std::string_view>;

// D4: min_rule / max_rule apply to numbers, bytes, arrays, and maps.
// Strings use explicit min_bytes_rule / max_bytes_rule or min_chars_rule / max_chars_rule.
template <typename t_type>
[[nodiscard]] constexpr bool model_has_container_size_rule() noexcept {
    using value_type = std::remove_cvref_t<t_type>;
    return detail::is_ruvia_bytes<value_type> || detail::is_ruvia_array<value_type> || detail::is_ruvia_boxed_array<value_type> || detail::is_ruvia_map<value_type>;
}

template <typename t_type>
[[nodiscard]] constexpr bool model_has_number_rule() noexcept {
    using value_type = std::remove_cvref_t<t_type>;
    return (detail::is_model_scalar<value_type> && !std::is_same_v<value_type, bool>) || detail::is_ruvia_decimal<value_type>;
}

template <auto bound_type>
[[nodiscard]] consteval bool valid_model_size_bound() {
    if constexpr (std::is_integral_v<decltype(bound_type)> && !std::is_same_v<decltype(bound_type), bool>) {
        return std::in_range<std::size_t>(+bound_type);
    } else {
        return false;
    }
}

template <auto bound_type, typename value_type, typename compare_type>
[[nodiscard]] bool beyond_model_bound(const value_type& value, compare_type beyond) {
    static_assert(!detail::is_ruvia_string<value_type>, "min_rule/max_rule (RUVIA_MIN/RUVIA_MAX) do not accept ruvia::model_string; use min_bytes_rule/max_bytes_rule or min_chars_rule/max_chars_rule");
    if constexpr (model_has_container_size_rule<value_type>()) {
        static_assert(valid_model_size_bound<bound_type>(), "container size rules require a nonnegative integral bound representable as size_t");
        return beyond(model_size(value), bound_type);
    } else if constexpr (model_has_number_rule<value_type>()) {
        if constexpr (std::is_integral_v<std::remove_cvref_t<value_type>>) {
            static_assert(std::is_integral_v<decltype(bound_type)> && !std::is_same_v<decltype(bound_type), bool>, "integer values require an integral bound");
        }
        if constexpr (detail::is_ruvia_decimal<value_type> && requires { bound_type.view(); }) {
            return beyond(value, decimal(bound_type.view()));
        } else {
            return beyond(value, bound_type);
        }
    } else {
        static_assert(detail::always_false<value_type>, "min_rule/max_rule (RUVIA_MIN/RUVIA_MAX) require a numeric, bytes, array, or map value");
    }
}

template <auto bound_type, typename value_type, typename compare_type>
[[nodiscard]] bool beyond_strict_number_bound(const value_type& value, compare_type beyond) {
    static_assert(model_has_number_rule<value_type>(), "gt_rule/lt_rule (RUVIA_GT/RUVIA_LT) require a numeric value");
    if constexpr (std::is_integral_v<std::remove_cvref_t<value_type>>) {
        static_assert(std::is_integral_v<decltype(bound_type)> && !std::is_same_v<decltype(bound_type), bool>, "integer values require an integral bound");
    }
    if constexpr (detail::is_ruvia_decimal<value_type> && requires { bound_type.view(); }) {
        return beyond(value, decimal(bound_type.view()));
    } else {
        return beyond(value, bound_type);
    }
}

// Calls `visitor(element, segment)` for each array index or map key until it returns false.
template <typename value_type, typename visitor_type>
[[nodiscard]] bool visit_rule_elements(const value_type& value, visitor_type& visitor) {
    if constexpr (detail::is_ruvia_array<value_type> || detail::is_ruvia_boxed_array<value_type>) {
        std::size_t index = 0;
        for (const typename value_type::value_type& element : value) {
            if (!visitor(element, index++)) {
                return false;
            }
        }
        return true;
    } else if constexpr (detail::is_ruvia_map<value_type>) {
        for (const auto& entry : value) {
            if (!visitor(entry.value_, entry.key_.view())) {
                return false;
            }
        }
        return true;
    } else {
        static_assert(detail::always_false<value_type>, "each_rule (RUVIA_EACH) requires an array, model_boxed_array, or map value");
    }
}

template <typename t_type>
concept optional_like_validation_input = requires(const t_type& value) {
    static_cast<bool>(value);
    *value;
};

}  // namespace ruvia::detail::model

namespace ruvia {

// Syntactic e-mail shape check: one '@', nonempty local part, dotted domain without empty labels at
// either end or "..", and no ASCII control or space bytes. It is not an RFC 5322 address parser.
[[nodiscard]] bool is_email_like(std::string_view value) noexcept;

// Whole-string match against a pattern compiled and validated at compile time. Backtracking is
// bounded by detail::model::max_pattern_match_steps; exhausting the budget reports no match.
template <fixed_string pattern>
[[nodiscard]] bool matches_pattern(std::string_view value) noexcept {
    constexpr const auto& plan = detail::model::compiled_pattern_plan<pattern>::value;
    return detail::model::match_pattern_atoms(std::span<const detail::model::pattern_atom>(plan.atoms_.data(), plan.count_), value);
}

template <typename... inner_rule_types>
struct each_rule;

namespace detail::model {

template <typename rule_type>
inline constexpr bool is_each_rule = false;

template <typename... inner_rule_types>
inline constexpr bool is_each_rule<each_rule<inner_rule_types...>> = true;

}  // namespace detail::model

// A leaf rule is a stateless type with static `code`, `message`, and `accepts(value)`;
// `each_rule` applies leaf or nested rules to every container element.
template <typename rule_type>
concept validation_rule = std::is_empty_v<rule_type> && (requires { typename rule_type::ruvia_each_rule_marker_type; } || requires {
    { rule_type::code } -> std::convertible_to<std::string_view>;
    { rule_type::message } -> std::convertible_to<std::string_view>;
});

template <auto bound, fixed_string error_message>
struct min_rule final {
    static constexpr std::string_view code = "too_small";
    static constexpr std::string_view message = error_message.view();

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        return !detail::model::beyond_model_bound<bound>(value, [](const auto& left, const auto& right) {
            return detail::validation_less(left, right);
        });
    }
};

template <auto bound, fixed_string error_message>
struct max_rule final {
    static constexpr std::string_view code = "too_big";
    static constexpr std::string_view message = error_message.view();

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        return !detail::model::beyond_model_bound<bound>(value, [](const auto& left, const auto& right) {
            return detail::validation_greater(left, right);
        });
    }
};

template <auto bound, fixed_string error_message>
struct gt_rule final {
    static constexpr std::string_view code = "too_small";
    static constexpr std::string_view message = error_message.view();

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        return !detail::model::beyond_strict_number_bound<bound>(value, [](const auto& left, const auto& right) {
            return detail::validation_less_equal(left, right);
        });
    }
};

template <auto bound, fixed_string error_message>
struct lt_rule final {
    static constexpr std::string_view code = "too_big";
    static constexpr std::string_view message = error_message.view();

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        return !detail::model::beyond_strict_number_bound<bound>(value, [](const auto& left, const auto& right) {
            return detail::validation_greater_equal(left, right);
        });
    }
};

template <std::size_t bound, fixed_string error_message>
struct min_bytes_rule final {
    static constexpr std::string_view code = "too_small";
    static constexpr std::string_view message = error_message.view();

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        static_assert(detail::model::is_rule_text<value_type> || detail::is_ruvia_bytes<value_type>, "min_bytes_rule (RUVIA_MIN_BYTES) requires text or ruvia::model_bytes");
        if constexpr (detail::is_ruvia_bytes<value_type>) {
            return value.size() >= bound;
        } else {
            return detail::model::model_string(value).size() >= bound;
        }
    }
};

template <std::size_t bound, fixed_string error_message>
struct max_bytes_rule final {
    static constexpr std::string_view code = "too_big";
    static constexpr std::string_view message = error_message.view();

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        static_assert(detail::model::is_rule_text<value_type> || detail::is_ruvia_bytes<value_type>, "max_bytes_rule (RUVIA_MAX_BYTES) requires text or ruvia::model_bytes");
        if constexpr (detail::is_ruvia_bytes<value_type>) {
            return value.size() <= bound;
        } else {
            return detail::model::model_string(value).size() <= bound;
        }
    }
};

template <std::size_t bound, fixed_string error_message>
struct min_chars_rule final {
    static constexpr std::string_view code = "too_small";
    static constexpr std::string_view message = error_message.view();

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        static_assert(detail::model::is_rule_text<value_type>, "min_chars_rule (RUVIA_MIN_CHARS) requires text");
        return utf8_codepoint_count(detail::model::model_string(value)) >= bound;
    }
};

template <std::size_t bound, fixed_string error_message>
struct max_chars_rule final {
    static constexpr std::string_view code = "too_big";
    static constexpr std::string_view message = error_message.view();

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        static_assert(detail::model::is_rule_text<value_type>, "max_chars_rule (RUVIA_MAX_CHARS) requires text");
        return utf8_codepoint_count(detail::model::model_string(value)) <= bound;
    }
};

template <fixed_string error_message>
struct not_empty_rule final {
    static constexpr std::string_view code = "empty";
    static constexpr std::string_view message = error_message.view();

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        if constexpr (detail::model::is_rule_text<value_type>) {
            return !detail::model::model_string(value).empty();
        } else {
            static_assert(detail::is_ruvia_bytes<value_type> || detail::is_ruvia_array<value_type> || detail::is_ruvia_boxed_array<value_type> || detail::is_ruvia_map<value_type>, "not_empty_rule (RUVIA_NOT_EMPTY) requires text, bytes, array, or map");
            return !value.empty();
        }
    }
};

template <fixed_string error_message>
struct uuid_rule final {
    static constexpr std::string_view code = "uuid";
    static constexpr std::string_view message = error_message.view();

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        static_assert(detail::model::is_rule_text<value_type>, "uuid_rule (RUVIA_UUID) requires text (or use ruvia::uuid as the field type)");
        return uuid::try_parse(detail::model::model_string(value)).has_value();
    }
};

template <fixed_string error_message, fixed_string... values>
struct one_of_rule final {
    static constexpr std::string_view code = "one_of";
    static constexpr std::string_view message = error_message.view();

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        const auto actual = detail::model::model_string(value);
        return ((actual == values.view()) || ...);
    }
};

template <fixed_string error_message>
struct email_rule final {
    static constexpr std::string_view code = "email";
    static constexpr std::string_view message = error_message.view();

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        return is_email_like(detail::model::model_string(value));
    }
};

template <fixed_string pattern, fixed_string error_message>
struct pattern_rule final {
private:
    static_assert(detail::model::compiled_pattern_plan<pattern>::value.valid_, "pattern_rule (RUVIA_PATTERN) requires a valid pattern");

public:
    static constexpr std::string_view code = "pattern";
    static constexpr std::string_view message = error_message.view();

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        return matches_pattern<pattern>(detail::model::model_string(value));
    }
};

template <auto predicate, fixed_string error_message>
struct custom_rule final {
    static constexpr std::string_view code = "custom";
    static constexpr std::string_view message = error_message.view();

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        return predicate(value);
    }
};

template <typename... inner_rule_types>
struct each_rule final {
    using ruvia_each_rule_marker_type = void;
    static_assert((validation_rule<inner_rule_types> && ... && true), "each_rule (RUVIA_EACH) arguments must be validation rules");

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        auto element_accepted = [](const auto& element, const auto&) {
            return (inner_rule_types::accepts(element) && ... && true);
        };
        return detail::model::visit_rule_elements(value, element_accepted);
    }
};

namespace detail::model {

// Single application path shared by field descriptors and validator::check.
#if defined(_MSC_VER)
#pragma warning(push)
// A rule that holds for every value of a field's type leaves the report
// unreachable once inlined; MSVC then warns on otherwise valid models.
#pragma warning(disable : 4702)
#endif
template <typename value_type, typename sink_type, validation_rule rule_type>
    requires(!is_each_rule<rule_type>)
void apply_validation_rule(const value_type& value, const model_path& path, sink_type& sink, rule_type) {
    if (!rule_type::accepts(value)) {
        sink.add_at_path(path, rule_type::code, rule_type::message);
    }
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

template <typename value_type, typename sink_type, typename... inner_rule_types>
void apply_validation_rule(const value_type& value, const model_path& path, sink_type& sink, each_rule<inner_rule_types...>) {
    auto apply_to_element = [&path, &sink](const auto& element, const auto& segment) {
        const model_path element_path(path, segment);
        (apply_validation_rule(element, element_path, sink, inner_rule_types{}), ...);
        return true;
    };
    (void)visit_rule_elements(value, apply_to_element);
}

template <typename... rule_types>
class rules final {
public:
    constexpr rules() noexcept {
        static_assert((validation_rule<rule_types> && ... && true), "invalid field validation rule");
    }

    template <typename value_or_view, typename sink_type>
    void validate(bool active, const value_or_view& value, [[maybe_unused]] const model_path& path, [[maybe_unused]] sink_type& sink) const {
        if (!active || !value) {
            return;
        }
        (apply_validation_rule(*value, path, sink, rule_types{}), ...);
    }
};

struct model_issue_sink_access;

}  // namespace detail::model

class validator;

class model_issue_sink final {
public:
    explicit model_issue_sink(validator& out RUVIA_LIFETIMEBOUND) noexcept :
        validator_(std::addressof(out)),
        prefix_(root_path_) {}

    model_issue_sink(const model_issue_sink&) = delete;
    model_issue_sink& operator=(const model_issue_sink&) = delete;
    model_issue_sink(model_issue_sink&&) = delete;
    model_issue_sink& operator=(model_issue_sink&&) = delete;
    ~model_issue_sink() = default;

    model_issue_sink& add(std::string_view field, std::string_view code, std::string_view message) & RUVIA_LIFETIMEBOUND;
    model_issue_sink& add(std::string_view, std::string_view, std::string_view) && = delete;

    template <typename optional_type>
    model_issue_sink& required(const optional_type& value, std::string_view field, std::string_view message = "is required") & RUVIA_LIFETIMEBOUND {
        if (!value) {
            add(field, "required", message);
        }
        return *this;
    }
    template <typename optional_type>
    model_issue_sink& required(const optional_type&, std::string_view, std::string_view = "is required") && = delete;

    template <typename value_or_optional_type, typename min_type, typename max_type>
    model_issue_sink& range(const value_or_optional_type& value, std::string_view field, min_type min_value, max_type max_value, std::string_view message = "is out of range") & RUVIA_LIFETIMEBOUND {
        if constexpr (detail::model::optional_like_validation_input<value_or_optional_type>) {
            if (value) {
                check_range_value(*value, field, min_value, max_value, message);
            }
        } else {
            check_range_value(value, field, min_value, max_value, message);
        }
        return *this;
    }
    template <typename value_or_optional_type, typename min_type, typename max_type>
    model_issue_sink& range(const value_or_optional_type&, std::string_view, min_type, max_type, std::string_view = "is out of range") && = delete;

    template <typename value_or_optional_type>
    model_issue_sink& one_of(const value_or_optional_type& value, std::string_view field, std::initializer_list<std::string_view> allowed, std::string_view message = "is not allowed") & RUVIA_LIFETIMEBOUND {
        if constexpr (detail::model::optional_like_validation_input<value_or_optional_type>) {
            if (value) {
                check_one_of_value(*value, field, allowed, message);
            }
        } else {
            check_one_of_value(value, field, allowed, message);
        }
        return *this;
    }
    template <typename value_or_optional_type>
    model_issue_sink& one_of(const value_or_optional_type&, std::string_view, std::initializer_list<std::string_view>, std::string_view = "is not allowed") && = delete;

    template <typename value_or_optional_type, validation_rule... rule_types>
    model_issue_sink& check(const value_or_optional_type& value, std::string_view field, rule_types...) & RUVIA_LIFETIMEBOUND {
        if constexpr (detail::model::optional_like_validation_input<value_or_optional_type>) {
            if (value) {
                const detail::model::model_path path(prefix_, field);
                (detail::model::apply_validation_rule(*value, path, *this, rule_types{}), ...);
            }
        } else {
            const detail::model::model_path path(prefix_, field);
            (detail::model::apply_validation_rule(value, path, *this, rule_types{}), ...);
        }
        return *this;
    }
    template <typename value_or_optional_type, validation_rule... rule_types>
    model_issue_sink& check(const value_or_optional_type&, std::string_view, rule_types...) && = delete;

private:
    friend class validator;
    friend struct detail::model_validation_access;
    friend struct detail::model::model_issue_sink_access;
    template <typename v_type, typename s_type, validation_rule r_type>
        requires(!detail::model::is_each_rule<r_type>)
    friend void detail::model::apply_validation_rule(const v_type&, const detail::model::model_path&, s_type&, r_type);
    template <typename v_type, typename s_type, typename... inner_types>
    friend void detail::model::apply_validation_rule(const v_type&, const detail::model::model_path&, s_type&, each_rule<inner_types...>);

    static constexpr detail::model::model_path root_path_{};

    model_issue_sink(validator* out, bool* valid_flag, const detail::model::model_path& prefix) noexcept :
        validator_(out),
        valid_flag_(valid_flag),
        prefix_(prefix) {}

    template <typename actual_type, typename min_type, typename max_type>
    void check_range_value(const actual_type& actual, std::string_view field, const min_type& min_value, const max_type& max_value, std::string_view message) {
        if (detail::validation_less(actual, min_value)) {
            add(field, "too_small", message);
        } else if (detail::validation_greater(actual, max_value)) {
            add(field, "too_big", message);
        }
    }

    template <typename actual_type>
    void check_one_of_value(const actual_type& actual_value, std::string_view field, std::initializer_list<std::string_view> allowed, std::string_view message) {
        const auto actual = detail::model::model_string(actual_value);
        for (const auto option : allowed) {
            if (actual == option) {
                return;
            }
        }
        add(field, "one_of", message);
    }

    void add_at_path(const detail::model::model_path& path, std::string_view code, std::string_view message);

    validator* validator_{nullptr};
    bool* valid_flag_{nullptr};
    const detail::model::model_path& prefix_;
    std::optional<std::string> path_{};
};

class validator final {
public:
    using issue_list_type = std::vector<validation_issue>;

    validator() noexcept = default;
    validator(const validator&) = default;
    validator& operator=(const validator& other);
    validator(validator&& other) noexcept;
    validator& operator=(validator&& other) noexcept;
    ~validator() = default;

    validator& add(std::string_view field, std::string_view code, std::string_view message) & RUVIA_LIFETIMEBOUND;
    validator& add(std::string_view, std::string_view, std::string_view) && = delete;

    template <typename optional_type>
    validator& required(const optional_type& value, std::string_view field, std::string_view message = "is required") & RUVIA_LIFETIMEBOUND {
        if (!value) {
            add(field, "required", message);
        }
        return *this;
    }
    template <typename optional_type>
    validator& required(const optional_type&, std::string_view, std::string_view = "is required") && = delete;

    template <typename value_or_optional_type, typename min_type, typename max_type>
    validator& range(const value_or_optional_type& value, std::string_view field, min_type min_value, max_type max_value, std::string_view message = "is out of range") & RUVIA_LIFETIMEBOUND {
        model_issue_sink sink(*this);
        sink.range(value, field, min_value, max_value, message);
        return *this;
    }
    template <typename value_or_optional_type, typename min_type, typename max_type>
    validator& range(const value_or_optional_type&, std::string_view, min_type, max_type, std::string_view = "is out of range") && = delete;

    template <typename value_or_optional_type>
    validator& one_of(const value_or_optional_type& value, std::string_view field, std::initializer_list<std::string_view> allowed, std::string_view message = "is not allowed") & RUVIA_LIFETIMEBOUND {
        model_issue_sink sink(*this);
        sink.one_of(value, field, allowed, message);
        return *this;
    }
    template <typename value_or_optional_type>
    validator& one_of(const value_or_optional_type&, std::string_view, std::initializer_list<std::string_view>, std::string_view = "is not allowed") && = delete;

    // Applies the same rule types as model field descriptors; each_rule issues use `field[i]` / `field.key` paths.
    template <typename value_or_optional_type, validation_rule... rule_types>
    validator& check(const value_or_optional_type& value, std::string_view field, rule_types... rules_value) & RUVIA_LIFETIMEBOUND {
        model_issue_sink sink(*this);
        sink.check(value, field, rules_value...);
        return *this;
    }
    template <typename value_or_optional_type, validation_rule... rule_types>
    validator& check(const value_or_optional_type&, std::string_view, rule_types...) && = delete;

    [[nodiscard]] bool ok() const noexcept {
        return issues_.empty();
    }

    [[nodiscard]] const issue_list_type& issues() const& noexcept RUVIA_LIFETIMEBOUND {
        return issues_;
    }
    [[nodiscard]] const issue_list_type& issues() const&& = delete;

    [[nodiscard]] issue_list_type take_issues() && noexcept;

private:
    friend struct detail::model_validation_access;

    void prepend_issues(std::vector<validation_issue>&& earlier);

    issue_list_type issues_;
};

namespace detail::model {

struct model_issue_sink_access final {
    [[nodiscard]] static ::ruvia::model_issue_sink boolean_sink(bool& valid_flag, const model_path& prefix) noexcept {
        return ::ruvia::model_issue_sink(nullptr, &valid_flag, prefix);
    }

    [[nodiscard]] static ::ruvia::model_issue_sink scoped(const ::ruvia::model_issue_sink& parent, const model_path& prefix) noexcept {
        return ::ruvia::model_issue_sink(parent.validator_, parent.valid_flag_, prefix);
    }
};

}  // namespace detail::model

}  // namespace ruvia

// Validation rule macros.
#define RUVIA_MIN(value, message) ::ruvia::min_rule<value, ::ruvia::fixed_string{message}>
#define RUVIA_MAX(value, message) ::ruvia::max_rule<value, ::ruvia::fixed_string{message}>
#define RUVIA_GT(value, message) ::ruvia::gt_rule<value, ::ruvia::fixed_string{message}>
#define RUVIA_LT(value, message) ::ruvia::lt_rule<value, ::ruvia::fixed_string{message}>
#define RUVIA_MIN_BYTES(value, message) ::ruvia::min_bytes_rule<value, ::ruvia::fixed_string{message}>
#define RUVIA_MAX_BYTES(value, message) ::ruvia::max_bytes_rule<value, ::ruvia::fixed_string{message}>
#define RUVIA_MIN_CHARS(value, message) ::ruvia::min_chars_rule<value, ::ruvia::fixed_string{message}>
#define RUVIA_MAX_CHARS(value, message) ::ruvia::max_chars_rule<value, ::ruvia::fixed_string{message}>
#define RUVIA_NOT_EMPTY(message) ::ruvia::not_empty_rule<::ruvia::fixed_string{message}>
#define RUVIA_UUID(message) ::ruvia::uuid_rule<::ruvia::fixed_string{message}>
#define RUVIA_ONE_OF(message, ...) ::ruvia::one_of_rule<::ruvia::fixed_string{message} __VA_OPT__(, ) __VA_ARGS__>
#define RUVIA_EMAIL(message) ::ruvia::email_rule<::ruvia::fixed_string{message}>
#define RUVIA_PATTERN(pattern, message) ::ruvia::pattern_rule<pattern, ::ruvia::fixed_string{message}>
#define RUVIA_CUSTOM(predicate, message) ::ruvia::custom_rule<predicate, ::ruvia::fixed_string{message}>
#define RUVIA_EACH(...) ::ruvia::each_rule<__VA_ARGS__>
