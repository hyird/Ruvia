#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "ruvia/fixed_string.h"
#include "ruvia/http_header.h"
#include "ruvia/json_codec.h"
#include "ruvia/json_value.h"
#include "ruvia/model_value.h"
#include "ruvia/utf8.h"
#include "ruvia/validation_issue.h"

namespace ruvia::detail {

template <typename t_type>
inline constexpr bool is_form_scalar_or_text = is_ruvia_string<t_type> || is_model_scalar<t_type> || is_ruvia_enum<t_type> || is_ruvia_uuid<t_type> || is_ruvia_decimal<t_type> || is_chrono_timestamp<t_type> || is_civil_date<t_type>;

template <typename t_type>
inline constexpr bool is_form_field = is_form_scalar_or_text<t_type> || (is_ruvia_array<t_type> && [] {
    if constexpr (is_ruvia_array<t_type>) {
        return is_form_scalar_or_text<typename std::remove_cvref_t<t_type>::value_type>;
    }
    return false;
}());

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
        "RUVIA_PATTERN supports only anchored patterns using literals, '.', character classes, \\d, \\w, \\s, and '*', '+', '?'. "
        "Escaped letters and digits other than \\d, \\w, \\s (such as \\n or \\D) are unsupported. "
        "Ranges require ordered single-character endpoints. Use RUVIA_CUSTOM for other matching logic.");
};

inline constexpr std::size_t max_pattern_match_steps = 1'000'000;

[[nodiscard]] bool match_pattern_atoms(std::span<const pattern_atom> atoms, std::string_view value) noexcept;

template <fixed_string pattern>
[[nodiscard]] bool match_pattern_plan(std::string_view value) noexcept {
    constexpr const auto& plan = compiled_pattern_plan<pattern>::value;
    return match_pattern_atoms(std::span<const pattern_atom>(plan.atoms_.data(), plan.count_), value);
}

// Validation rule descriptors.
template <auto bound, fixed_string error_message>
struct min final {
    using ruvia_validation_rule_marker_type = void;
};

template <auto bound, fixed_string error_message>
struct max final {
    using ruvia_validation_rule_marker_type = void;
};

template <auto bound, fixed_string error_message>
struct gt final {
    using ruvia_validation_rule_marker_type = void;
};

template <auto bound, fixed_string error_message>
struct lt final {
    using ruvia_validation_rule_marker_type = void;
};

template <std::size_t bound, fixed_string error_message>
struct min_bytes final {
    using ruvia_validation_rule_marker_type = void;
};

template <std::size_t bound, fixed_string error_message>
struct max_bytes final {
    using ruvia_validation_rule_marker_type = void;
};

template <std::size_t bound, fixed_string error_message>
struct min_chars final {
    using ruvia_validation_rule_marker_type = void;
};

template <std::size_t bound, fixed_string error_message>
struct max_chars final {
    using ruvia_validation_rule_marker_type = void;
};

template <fixed_string error_message>
struct not_empty final {
    using ruvia_validation_rule_marker_type = void;
};

template <fixed_string error_message>
struct uuid_rule final {
    using ruvia_validation_rule_marker_type = void;
};

template <fixed_string error_message, fixed_string... values>
struct one_of final {
    using ruvia_validation_rule_marker_type = void;
};

template <fixed_string error_message>
struct email final {
    using ruvia_validation_rule_marker_type = void;
};

template <auto validation_predicate, fixed_string error_message>
struct custom final {
    using ruvia_validation_rule_marker_type = void;
};

template <fixed_string pattern, fixed_string error_message>
struct pattern_rule final {
    using ruvia_validation_rule_marker_type = void;
    static_assert(compiled_pattern_plan<pattern>::value.valid_, "RUVIA_PATTERN requires a valid pattern");
};

template <typename... inner_rule_types>
struct each_rule final {
    using ruvia_validation_rule_marker_type = void;
};

// Field options.
template <auto provider>
struct default_value final {
    using ruvia_default_rule_marker_type = void;
    using ruvia_model_option_marker_type = void;

    [[nodiscard]] static constexpr decltype(auto) value() {
        return provider();
    }
};

template <auto provider>
struct initial final {
    using ruvia_initial_rule_marker_type = void;
    using ruvia_model_option_marker_type = void;

    [[nodiscard]] static constexpr decltype(auto) value() {
        return provider();
    }
};

struct nullable final {
    using ruvia_model_option_marker_type = void;
};

struct omit_empty final {
    using ruvia_model_option_marker_type = void;
};

struct emit_null final {
    using ruvia_model_option_marker_type = void;
};

struct stringify_int64 final {
    using ruvia_model_option_marker_type = void;
};

struct decimal_as_number final {
    using ruvia_model_option_marker_type = void;
};

template <bytes_encoding encoding_value>
struct bytes_codec_option final {
    using ruvia_bytes_codec_marker_type = void;
    using ruvia_model_option_marker_type = void;
    static constexpr bytes_encoding encoding = encoding_value;
};

template <fixed_string... alias_names>
struct field_aliases final {
    static_assert(sizeof...(alias_names) > 0, "RUVIA_ALIAS requires at least one wire alias");
    using ruvia_alias_option_marker_type = void;
    using ruvia_model_option_marker_type = void;
    static constexpr std::array<std::string_view, sizeof...(alias_names)> names{alias_names.view()...};
};

// Model-level options inside RUVIA_MODEL(...).
template <naming_convention convention_value>
struct model_naming_option final {
    using ruvia_model_level_naming_marker_type = void;
    using ruvia_model_level_option_marker_type = void;
    static constexpr naming_convention convention = convention_value;
};

template <auto check_fn>
struct model_validate_option final {
    using ruvia_model_level_validate_marker_type = void;
    using ruvia_model_level_option_marker_type = void;

    template <typename model_type, typename sink_type>
    static void invoke(const model_type& model_value, sink_type& sink) {
        check_fn(model_value, sink);
    }
};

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

[[nodiscard]] bool is_email_like(std::string_view value) noexcept;

template <typename t_type>
[[nodiscard]] bool is_empty_value(const t_type& value) noexcept {
    if constexpr (detail::is_ruvia_string<t_type> || detail::is_ruvia_bytes<t_type> || detail::is_ruvia_array<t_type> || detail::is_ruvia_boxed_array<t_type> || detail::is_ruvia_map<t_type>) {
        return value.empty();
    } else {
        return false;
    }
}

template <typename t_type, bytes_encoding bin_encoding = bytes_encoding::base64>
[[nodiscard]] constexpr std::string_view expected_type_name() noexcept {
    using value_type = std::remove_cvref_t<t_type>;
    if constexpr (detail::is_ruvia_bytes<value_type>) {
        if constexpr (bin_encoding == bytes_encoding::base64url) {
            return "must be a base64url string";
        } else if constexpr (bin_encoding == bytes_encoding::hex) {
            return "must be a hex string";
        } else {
            return "must be a padded base64 string";
        }
    } else if constexpr (detail::is_ruvia_string<value_type>) {
        return "must be a string";
    } else if constexpr (detail::is_ruvia_uuid<value_type>) {
        return "must be a UUID string";
    } else if constexpr (detail::is_ruvia_decimal<value_type>) {
        return "must be a decimal";
    } else if constexpr (detail::is_chrono_timestamp<value_type>) {
        return "must be an RFC 3339 timestamp";
    } else if constexpr (detail::is_civil_date<value_type>) {
        return "must be an ISO 8601 date";
    } else if constexpr (detail::is_ruvia_enum<value_type>) {
        return "must be a valid enum value";
    } else if constexpr (detail::is_ruvia_array<value_type> || detail::is_ruvia_boxed_array<value_type>) {
        return "must be an array";
    } else if constexpr (detail::is_ruvia_map<value_type> || detail::is_ruvia_json_object<value_type> || detail::is_model<value_type> || detail::is_tagged_variant<value_type>) {
        return "must be an object";
    } else if constexpr (detail::is_ruvia_json_value<value_type>) {
        return "must be a JSON value";
    } else if constexpr (std::is_same_v<value_type, bool>) {
        return "must be a boolean";
    } else if constexpr (detail::is_model_scalar<value_type>) {
        return "must be a number";
    } else {
        return "has invalid type";
    }
}

// D4: RUVIA_MIN / RUVIA_MAX apply to numbers, bytes, arrays, and maps.
// Strings use explicit RUVIA_MIN_BYTES / RUVIA_MAX_BYTES or RUVIA_MIN_CHARS / RUVIA_MAX_CHARS.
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

template <typename validator_type>
class model_issue_sink final {
public:
    explicit model_issue_sink(validator_type& validator_value) noexcept :
        validator_(validator_value) {}

    void add(const model_path& path, std::string_view code, std::string_view message) {
        if (const auto single = path.single_field()) {
            validator_.add(*single, code, message);
            return;
        }
        static constexpr std::size_t inline_capacity = 128;
        if (path.size_hint() <= inline_capacity) {
            std::array<char, inline_capacity> buffer;
            validator_.add(path.render_to(buffer), code, message);
            return;
        }
        if (!path_) {
            path_.emplace();
        }
        path.render(*path_);
        validator_.add(*path_, code, message);
    }

private:
    validator_type& validator_;
    std::optional<std::string> path_;
};

// Scoped sink passed to RUVIA_MODEL_VALIDATE lambdas: `sink.add("end", "range", "...")`
// automatically prefixes the enclosing model's path.
template <typename sink_type>
class scoped_model_issue_sink final {
public:
    scoped_model_issue_sink(const model_path& prefix, sink_type& sink) noexcept :
        prefix_(prefix),
        sink_(sink) {}

    void add(std::string_view relative_field, std::string_view code, std::string_view message) {
        const model_path target(prefix_, relative_field);
        sink_.add(target, code, message);
    }

private:
    const model_path& prefix_;
    sink_type& sink_;
};

template <typename rule_type>
[[nodiscard]] constexpr bool is_default_rule() noexcept {
    using unwrapped_rule_type = std::remove_cvref_t<rule_type>;
    return requires { typename unwrapped_rule_type::ruvia_default_rule_marker_type; };
}

template <typename rule_type>
[[nodiscard]] constexpr bool is_initial_rule() noexcept {
    using unwrapped_rule_type = std::remove_cvref_t<rule_type>;
    return requires { typename unwrapped_rule_type::ruvia_initial_rule_marker_type; };
}

template <typename rule_type>
[[nodiscard]] constexpr bool is_bytes_codec_option() noexcept {
    using unwrapped_rule_type = std::remove_cvref_t<rule_type>;
    return requires { typename unwrapped_rule_type::ruvia_bytes_codec_marker_type; };
}

template <typename rule_type>
[[nodiscard]] constexpr bool is_alias_option() noexcept {
    using unwrapped_rule_type = std::remove_cvref_t<rule_type>;
    return requires { typename unwrapped_rule_type::ruvia_alias_option_marker_type; };
}

template <typename rule_type>
[[nodiscard]] constexpr bool is_model_option() noexcept {
    using unwrapped_rule_type = std::remove_cvref_t<rule_type>;
    return requires { typename unwrapped_rule_type::ruvia_model_option_marker_type; };
}

template <typename rule_type>
[[nodiscard]] constexpr bool is_validation_rule() noexcept {
    using unwrapped_rule_type = std::remove_cvref_t<rule_type>;
    return requires { typename unwrapped_rule_type::ruvia_validation_rule_marker_type; };
}

template <typename item_type>
[[nodiscard]] constexpr bool is_model_level_option() noexcept {
    using unwrapped_type = std::remove_cvref_t<item_type>;
    return requires { typename unwrapped_type::ruvia_model_level_option_marker_type; };
}

template <typename item_type>
[[nodiscard]] constexpr bool is_model_level_naming() noexcept {
    using unwrapped_type = std::remove_cvref_t<item_type>;
    return requires { typename unwrapped_type::ruvia_model_level_naming_marker_type; };
}

template <typename item_type>
[[nodiscard]] constexpr bool is_model_level_validate() noexcept {
    using unwrapped_type = std::remove_cvref_t<item_type>;
    return requires { typename unwrapped_type::ruvia_model_level_validate_marker_type; };
}

template <auto bound_type>
[[nodiscard]] consteval bool valid_model_size_bound() {
    if constexpr (std::is_integral_v<decltype(bound_type)> && !std::is_same_v<decltype(bound_type), bool>) {
        return std::in_range<std::size_t>(bound_type);
    } else {
        return false;
    }
}

template <auto bound_type, typename value_type, typename compare_type>
[[nodiscard]] bool beyond_model_bound(const value_type& value, compare_type beyond) {
    static_assert(!detail::is_ruvia_string<value_type>, "RUVIA_MIN/RUVIA_MAX do not accept ruvia::string; use RUVIA_MIN_BYTES/RUVIA_MAX_BYTES or RUVIA_MIN_CHARS/RUVIA_MAX_CHARS");
    if constexpr (model_has_container_size_rule<value_type>()) {
        static_assert(valid_model_size_bound<bound_type>(), "container size rules require a nonnegative integral bound representable as size_t");
        return beyond(model_size(value), bound_type);
    } else if constexpr (model_has_number_rule<value_type>()) {
        if constexpr (std::is_integral_v<std::remove_cvref_t<value_type>>) {
            static_assert(std::is_integral_v<decltype(bound_type)> && !std::is_same_v<decltype(bound_type), bool>, "integer fields require an integral bound");
        }
        if constexpr (detail::is_ruvia_decimal<value_type> && requires { bound_type.view(); }) {
            return beyond(value, decimal(bound_type.view()));
        } else {
            return beyond(value, bound_type);
        }
    } else {
        static_assert(detail::always_false<value_type>, "RUVIA_MIN/RUVIA_MAX require a numeric, bytes, array, or map field");
    }
}

template <auto bound_type, typename value_type, typename compare_type>
[[nodiscard]] bool beyond_strict_number_bound(const value_type& value, compare_type beyond) {
    static_assert(model_has_number_rule<value_type>(), "RUVIA_GT/RUVIA_LT require a numeric field");
    if constexpr (std::is_integral_v<std::remove_cvref_t<value_type>>) {
        static_assert(std::is_integral_v<decltype(bound_type)> && !std::is_same_v<decltype(bound_type), bool>, "integer fields require an integral bound");
    }
    if constexpr (detail::is_ruvia_decimal<value_type> && requires { bound_type.view(); }) {
        return beyond(value, decimal(bound_type.view()));
    } else {
        return beyond(value, bound_type);
    }
}

template <typename value_type, typename validator_type, auto bound_type, fixed_string message>
void validate_rule(const value_type& value, const model_path& path, validator_type& validator_value, const min<bound_type, message>&) {
    if (beyond_model_bound<bound_type>(value, [](const auto& left, const auto& right) {
        return detail::validation_less(left, right);
    })) {
        validator_value.add(path, "too_small", message.view());
    }
}

template <typename value_type, typename validator_type, auto bound_type, fixed_string message>
void validate_rule(const value_type& value, const model_path& path, validator_type& validator_value, const max<bound_type, message>&) {
    if (beyond_model_bound<bound_type>(value, [](const auto& left, const auto& right) {
        return detail::validation_greater(left, right);
    })) {
        validator_value.add(path, "too_big", message.view());
    }
}

template <typename value_type, typename validator_type, auto bound_type, fixed_string message>
void validate_rule(const value_type& value, const model_path& path, validator_type& validator_value, const gt<bound_type, message>&) {
    if (beyond_strict_number_bound<bound_type>(value, [](const auto& left, const auto& right) {
        return detail::validation_less_equal(left, right);
    })) {
        validator_value.add(path, "too_small", message.view());
    }
}

template <typename value_type, typename validator_type, auto bound_type, fixed_string message>
void validate_rule(const value_type& value, const model_path& path, validator_type& validator_value, const lt<bound_type, message>&) {
    if (beyond_strict_number_bound<bound_type>(value, [](const auto& left, const auto& right) {
        return detail::validation_greater_equal(left, right);
    })) {
        validator_value.add(path, "too_big", message.view());
    }
}

template <typename value_type, typename validator_type, std::size_t bound_value, fixed_string message>
void validate_rule(const value_type& value, const model_path& path, validator_type& validator_value, const min_bytes<bound_value, message>&) {
    static_assert(detail::is_ruvia_string<value_type> || detail::is_ruvia_bytes<value_type>, "RUVIA_MIN_BYTES requires a ruvia::string or ruvia::bytes field");
    if (value.size() < bound_value) {
        validator_value.add(path, "too_small", message.view());
    }
}

template <typename value_type, typename validator_type, std::size_t bound_value, fixed_string message>
void validate_rule(const value_type& value, const model_path& path, validator_type& validator_value, const max_bytes<bound_value, message>&) {
    static_assert(detail::is_ruvia_string<value_type> || detail::is_ruvia_bytes<value_type>, "RUVIA_MAX_BYTES requires a ruvia::string or ruvia::bytes field");
    if (value.size() > bound_value) {
        validator_value.add(path, "too_big", message.view());
    }
}

template <typename value_type, typename validator_type, std::size_t bound_value, fixed_string message>
void validate_rule(const value_type& value, const model_path& path, validator_type& validator_value, const min_chars<bound_value, message>&) {
    static_assert(detail::is_ruvia_string<value_type>, "RUVIA_MIN_CHARS requires a ruvia::string field");
    if (utf8_codepoint_count(value.view()) < bound_value) {
        validator_value.add(path, "too_small", message.view());
    }
}

template <typename value_type, typename validator_type, std::size_t bound_value, fixed_string message>
void validate_rule(const value_type& value, const model_path& path, validator_type& validator_value, const max_chars<bound_value, message>&) {
    static_assert(detail::is_ruvia_string<value_type>, "RUVIA_MAX_CHARS requires a ruvia::string field");
    if (utf8_codepoint_count(value.view()) > bound_value) {
        validator_value.add(path, "too_big", message.view());
    }
}

template <typename value_type, typename validator_type, fixed_string message>
void validate_rule(const value_type& value, const model_path& path, validator_type& validator_value, const not_empty<message>&) {
    static_assert(detail::is_ruvia_string<value_type> || detail::is_ruvia_bytes<value_type> || detail::is_ruvia_array<value_type> || detail::is_ruvia_boxed_array<value_type> || detail::is_ruvia_map<value_type>, "RUVIA_NOT_EMPTY requires a string, bytes, array, or map field");
    if (value.empty()) {
        validator_value.add(path, "empty", message.view());
    }
}

template <typename value_type, typename validator_type, fixed_string message>
void validate_rule(const value_type& value, const model_path& path, validator_type& validator_value, const uuid_rule<message>&) {
    static_assert(detail::is_ruvia_string<value_type>, "RUVIA_UUID requires a ruvia::string field (or use ruvia::uuid as the field type)");
    if (!uuid::try_parse(value.view()).has_value()) {
        validator_value.add(path, "uuid", message.view());
    }
}

template <typename value_type, typename validator_type, fixed_string message, fixed_string... values>
void validate_rule(const value_type& value, const model_path& path, validator_type& validator_value, const one_of<message, values...>&) {
    const auto actual = model_string(value);
    if (!((actual == values.view()) || ...)) {
        validator_value.add(path, "one_of", message.view());
    }
}

template <typename value_type, typename validator_type, fixed_string message>
void validate_rule(const value_type& value, const model_path& path, validator_type& validator_value, const email<message>&) {
    if (!is_email_like(model_string(value))) {
        validator_value.add(path, "email", message.view());
    }
}

template <typename value_type, typename validator_type, fixed_string pattern, fixed_string message>
void validate_rule(const value_type& value, const model_path& path, validator_type& validator_value, const pattern_rule<pattern, message>&) {
    const auto actual = model_string(value);
    if (!match_pattern_plan<pattern>(actual)) {
        validator_value.add(path, "pattern", message.view());
    }
}

template <typename value_type, typename validator_type, auto predicate, fixed_string message>
void validate_rule(const value_type& value, const model_path& path, validator_type& validator_value, const custom<predicate, message>&) {
    if (!predicate(value)) {
        validator_value.add(path, "custom", message.view());
    }
}

template <typename value_type, typename validator_type, typename... inner_rule_types>
void validate_rule(const value_type& value, const model_path& path, validator_type& validator_value, const each_rule<inner_rule_types...>&) {
    static_assert((is_validation_rule<inner_rule_types>() && ... && true), "RUVIA_EACH arguments must be validation rules");
    if constexpr (detail::is_ruvia_array<value_type> || detail::is_ruvia_boxed_array<value_type>) {
        std::size_t index = 0;
        for (const auto& element : value) {
            const model_path item_path(path, index++);
            (validate_rule(element, item_path, validator_value, inner_rule_types{}), ...);
        }
    } else if constexpr (detail::is_ruvia_map<value_type>) {
        for (const auto& entry : value) {
            const model_path entry_path(path, entry.key_.view());
            (validate_rule(entry.value_, entry_path, validator_value, inner_rule_types{}), ...);
        }
    } else {
        static_assert(detail::always_false<value_type>, "RUVIA_EACH requires an array, boxed_array, or map field");
    }
}

template <typename... rule_types>
class rules final {
public:
    constexpr rules() noexcept {
        static_assert((is_validation_rule<rule_types>() && ... && true), "invalid field validation rule");
    }

    template <typename value_type, typename validator_type>
    void validate(model_field_state state_value, const std::optional<value_type>& value, [[maybe_unused]] const model_path& path, [[maybe_unused]] validator_type& validator_value) const {
        if (state_value != model_field_state::parsed || !value) {
            return;
        }
        (validate_rule(*value, path, validator_value, rule_types{}), ...);
    }
};

template <typename... descriptor_types>
struct model_schema final {};

struct empty_model_tag final {};

struct model_access final {
    template <typename model_type>
    [[nodiscard]] static constexpr auto schema() noexcept {
        return typename std::remove_cvref_t<model_type>::ruvia_model_schema_type{};
    }

    template <typename model_type>
    [[nodiscard]] static constexpr auto model_validators() noexcept {
        return typename std::remove_cvref_t<model_type>::ruvia_model_validators_type{};
    }

    template <std::size_t index, typename model_type>
    [[nodiscard]] static decltype(auto) slot(model_type& value) noexcept {
        return value.fields_.template slot<index>();
    }

    template <typename... descriptor_types>
    [[nodiscard]] static constexpr bool schema_has_default(model_schema<descriptor_types...>) noexcept {
        return (descriptor_types::options_type::has_default || ... || false);
    }

    template <typename model_type>
    [[nodiscard]] static constexpr bool has_default() noexcept {
        return schema_has_default(schema<model_type>());
    }

    template <typename model_type>
    [[nodiscard]] static model_type empty() {
        return model_type(empty_model_tag{});
    }
};

template <typename model_type, typename... descriptor_types, typename visitor_type, std::size_t... indices>
constexpr void visit_model_fields_impl(model_type& model, model_schema<descriptor_types...>, visitor_type&& visitor, std::index_sequence<indices...>) {
    auto& visitor_ref = visitor;
    (visitor_ref(descriptor_types{}, model_access::slot<indices>(model)), ...);
}

template <typename model_type, typename... descriptor_types, typename visitor_type>
constexpr void visit_model_fields(model_type& model, model_schema<descriptor_types...> schema, visitor_type&& visitor) {
    visit_model_fields_impl(model, schema, std::forward<visitor_type>(visitor), std::index_sequence_for<descriptor_types...>{});
}

template <typename model_type, typename sink_type, typename... validator_option_types>
void run_model_level_validators(const model_type& model_value, const model_path& prefix, sink_type& sink, std::tuple<validator_option_types...>) {
    if constexpr (sizeof...(validator_option_types) > 0) {
        scoped_model_issue_sink<sink_type> scoped(prefix, sink);
        (validator_option_types::invoke(model_value, scoped), ...);
    }
}

}  // namespace ruvia::detail::model

namespace ruvia::detail {

struct model_validation_access final {
    template <typename model_type>
    [[nodiscard]] static bool structure_valid(const model_type& model) {
        bool valid = true;
        model::visit_model_fields(model, model::model_access::schema<model_type>(), [&](const auto&, const auto& slot) {
            using slot_type = std::remove_cvref_t<decltype(slot)>;
            const auto state_value = slot.state();
            if (state_value == model_field_state::duplicate || state_value == model_field_state::invalid_type || state_value == model_field_state::element_invalid || (slot_type::required && state_value == model_field_state::missing)) {
                valid = false;
                return;
            }
            if constexpr (contains_model<typename slot_type::value_type>()) {
                if (const auto& value = slot.value(); value && !value_structure_valid(*value)) {
                    valid = false;
                }
            }
        });
        return valid;
    }

    template <typename model_type, typename validator_type>
    static void validate_model(const model_type& model_value, validator_type& validator_value) {
        model::model_issue_sink sink(validator_value);
        const model::model_path root;
        (void)validate_structure(model_value, root, sink);
        validate_field_rules(model_value, root, sink);
    }

    template <typename value_type>
    [[nodiscard]] static consteval bool contains_model() noexcept {
        using t_type = std::remove_cvref_t<value_type>;
        if constexpr (is_model<t_type> || is_tagged_variant<t_type>) {
            return true;
        } else if constexpr (is_ruvia_array<t_type> || is_ruvia_boxed_array<t_type> || is_ruvia_map<t_type>) {
            return contains_model<typename ruvia_container_element_type<t_type>::type>();
        } else {
            return false;
        }
    }

    template <typename t_type>
    struct ruvia_container_element_type {
        using type = typename t_type::value_type;
    };
    template <typename v_type>
    struct ruvia_container_element_type<map<v_type>> {
        using type = v_type;
    };

    template <typename... descriptor_types>
    [[nodiscard]] static consteval bool schema_has_non_recursive_rules(model::model_schema<descriptor_types...>) noexcept {
        return ((descriptor_types::has_field_rules || has_non_recursive_rules<typename descriptor_types::value_type>()) || ... || false);
    }

    template <fixed_string tag_field, typename... tagged_types>
    [[nodiscard]] static consteval bool variant_has_non_recursive_rules(const tagged_variant<tag_field, tagged_types...>*) noexcept {
        return (has_non_recursive_rules<typename tagged_types::type>() || ... || false);
    }

    template <typename value_type>
    [[nodiscard]] static consteval bool has_non_recursive_rules() noexcept {
        using t_type = std::remove_cvref_t<value_type>;
        if constexpr (is_ruvia_boxed_array<t_type>) {
            return true;
        } else if constexpr (is_model<t_type>) {
            return std::tuple_size_v<typename t_type::ruvia_model_validators_type> > 0 || schema_has_non_recursive_rules(typename t_type::ruvia_model_schema_type{});
        } else if constexpr (is_tagged_variant<t_type>) {
            return variant_has_non_recursive_rules(static_cast<const t_type*>(nullptr));
        } else if constexpr (is_ruvia_array<t_type> || is_ruvia_map<t_type>) {
            return has_non_recursive_rules<typename ruvia_container_element_type<t_type>::type>();
        } else {
            return false;
        }
    }

    template <typename value_type, typename validator_type>
    [[nodiscard]] static bool validate_value(const value_type& value, validator_type& validator_value) {
        model::model_issue_sink sink(validator_value);
        const model::model_path root;
        const bool struct_ok = validate_value_structure(value, root, sink);
        if constexpr (has_non_recursive_rules<value_type>()) {
            validate_nested_field_rules(value, root, sink);
        }
        return struct_ok;
    }

    template <typename value_type>
    [[nodiscard]] static bool value_rules_valid(const value_type& value) {
        if constexpr (!has_non_recursive_rules<value_type>()) {
            return true;
        } else {
            struct boolean_rule_sink final {
                bool valid_{true};
                void add(const model::model_path&, std::string_view, std::string_view) noexcept {
                    valid_ = false;
                }
            } sink;
            const model::model_path root;
            validate_nested_field_rules(value, root, sink);
            return sink.valid_;
        }
    }

    template <typename value_type>
    [[nodiscard]] static bool value_structure_valid(const value_type& value) {
        using t_type = std::remove_cvref_t<value_type>;
        if constexpr (is_model<t_type>) {
            return structure_valid(value);
        } else if constexpr (is_tagged_variant<t_type>) {
            return value.visit([](const auto& alt) {
                return structure_valid(alt);
            });
        } else if constexpr (is_ruvia_array<t_type> || is_ruvia_boxed_array<t_type>) {
            using element_type = typename t_type::value_type;
            if constexpr (contains_model<element_type>()) {
                for (const auto& element : value) {
                    if (!value_structure_valid(element)) {
                        return false;
                    }
                }
            }
            return true;
        } else if constexpr (is_ruvia_map<t_type>) {
            using element_type = typename t_type::mapped_type;
            if constexpr (contains_model<element_type>()) {
                for (const auto& entry : value) {
                    if (!value_structure_valid(entry.value_)) {
                        return false;
                    }
                }
            }
            return true;
        } else {
            return true;
        }
    }

private:
    template <typename model_type, typename sink_type>
    [[nodiscard]] static bool validate_structure(const model_type& model_value, const model::model_path& prefix, sink_type& sink) {
        bool valid = true;
        model::visit_model_fields(model_value, model::model_access::schema<model_type>(), [&](const auto&, const auto& slot) {
            using slot_type = std::remove_cvref_t<decltype(slot)>;

            switch (slot.state()) {
                case model_field_state::duplicate: {
                    const model::model_path path(prefix, slot.wire_name());
                    sink.add(path, "duplicate", "is duplicated");
                    valid = false;
                    return;
                }
                case model_field_state::invalid_type: {
                    const model::model_path path(prefix, slot.wire_name());
                    sink.add(path, "invalid_type", model::expected_type_name<typename slot_type::value_type, slot_type::binary_encoding>());
                    valid = false;
                    return;
                }
                case model_field_state::element_invalid:
                    // Element-level issues were already recorded with exact [index] / .key paths.
                    valid = false;
                    return;
                case model_field_state::missing:
                    if constexpr (slot_type::required) {
                        const model::model_path path(prefix, slot.wire_name());
                        sink.add(path, "required", "is required");
                        valid = false;
                    }
                    return;
                case model_field_state::null:
                    return;
                case model_field_state::parsed:
                    break;
            }

            if constexpr (contains_model<typename slot_type::value_type>()) {
                const model::model_path path(prefix, slot.wire_name());
                if (!validate_value_structure(*slot.value(), path, sink)) {
                    valid = false;
                }
            }
        });
        return valid;
    }

    template <typename model_type, typename sink_type>
    static void validate_field_rules(const model_type& model_value, const model::model_path& prefix, sink_type& sink) {
        model::visit_model_fields(model_value, model::model_access::schema<model_type>(), [&](const auto& descriptor, const auto& slot) {
            using descriptor_type = std::remove_cvref_t<decltype(descriptor)>;
            using value_type = typename descriptor_type::value_type;
            if constexpr (descriptor_type::has_field_rules || has_non_recursive_rules<value_type>()) {
                const model::model_path path(prefix, slot.wire_name());
                if constexpr (descriptor_type::has_field_rules) {
                    typename descriptor_type::rules_type{}.validate(slot.state(), slot.value(), path, sink);
                }
                if constexpr (has_non_recursive_rules<value_type>()) {
                    if (slot.state() == model_field_state::parsed && slot.value()) {
                        validate_nested_field_rules(*slot.value(), path, sink);
                    }
                }
            }
        });
        if constexpr (std::tuple_size_v<typename std::remove_cvref_t<model_type>::ruvia_model_validators_type> > 0) {
            if (structure_valid(model_value)) {
                model::run_model_level_validators(model_value, prefix, sink, model::model_access::model_validators<model_type>());
            }
        }
    }

    template <typename value_type, typename sink_type>
    [[nodiscard]] static bool validate_value_structure(const value_type& value, const model::model_path& path, sink_type& sink) {
        using t_type = std::remove_cvref_t<value_type>;
        if constexpr (is_model<t_type>) {
            return validate_structure(value, path, sink);
        } else if constexpr (is_tagged_variant<t_type>) {
            return value.visit([&](const auto& alt) {
                return validate_structure(alt, path, sink);
            });
        } else if constexpr (is_ruvia_array<t_type> || is_ruvia_boxed_array<t_type>) {
            using element_type = typename t_type::value_type;
            bool valid = true;
            if constexpr (contains_model<element_type>()) {
                std::size_t index = 0;
                for (const auto& element : value) {
                    const model::model_path item_path(path, index++);
                    if (!validate_value_structure(element, item_path, sink)) {
                        valid = false;
                    }
                }
            }
            return valid;
        } else if constexpr (is_ruvia_map<t_type>) {
            using element_type = typename t_type::mapped_type;
            bool valid = true;
            if constexpr (contains_model<element_type>()) {
                for (const auto& entry : value) {
                    const model::model_path entry_path(path, entry.key_.view());
                    if (!validate_value_structure(entry.value_, entry_path, sink)) {
                        valid = false;
                    }
                }
            }
            return valid;
        } else {
            return true;
        }
    }

    template <typename value_type, typename sink_type>
    static void validate_nested_field_rules(const value_type& value, const model::model_path& path, sink_type& sink) {
        if constexpr (!has_non_recursive_rules<value_type>()) {
            return;
        } else {
            using t_type = std::remove_cvref_t<value_type>;
            if constexpr (is_model<t_type>) {
                validate_field_rules(value, path, sink);
            } else if constexpr (is_tagged_variant<t_type>) {
                value.visit([&](const auto& alt) {
                    validate_field_rules(alt, path, sink);
                });
            } else if constexpr (is_ruvia_array<t_type> || is_ruvia_boxed_array<t_type>) {
                using element_type = typename t_type::value_type;
                if constexpr (has_non_recursive_rules<element_type>()) {
                    std::size_t index = 0;
                    for (const auto& element : value) {
                        const model::model_path item_path(path, index++);
                        validate_nested_field_rules(element, item_path, sink);
                    }
                }
            } else if constexpr (is_ruvia_map<t_type>) {
                using element_type = typename t_type::mapped_type;
                if constexpr (has_non_recursive_rules<element_type>()) {
                    for (const auto& entry : value) {
                        const model::model_path entry_path(path, entry.key_.view());
                        validate_nested_field_rules(entry.value_, entry_path, sink);
                    }
                }
            }
        }
    }
};

}  // namespace ruvia::detail

namespace ruvia::detail::model {

template <typename... option_types>
class model_options final {
    static_assert((is_model_option<option_types>() && ... && true), "invalid model field option");
    static_assert(((is_default_rule<option_types>() ? 1 : 0) + ... + 0) <= 1, "a model field may have at most one RUVIA_DEFAULT");
    static_assert(((is_initial_rule<option_types>() ? 1 : 0) + ... + 0) <= 1, "a model field may have at most one RUVIA_INITIAL");
    static_assert(((is_bytes_codec_option<option_types>() ? 1 : 0) + ... + 0) <= 1, "a model field may have at most one RUVIA_BYTES_* codec");
    static_assert(((is_alias_option<option_types>() ? 1 : 0) + ... + 0) <= 1, "a model field may have at most one RUVIA_ALIAS");

    template <typename option_type>
    [[nodiscard]] static consteval bytes_encoding extract_bytes_encoding() noexcept {
        if constexpr (is_bytes_codec_option<option_type>()) {
            return option_type::encoding;
        }
        return bytes_encoding::base64;
    }

    [[nodiscard]] static consteval bytes_encoding resolve_bytes_encoding() noexcept {
        bytes_encoding resolved = bytes_encoding::base64;
        ((is_bytes_codec_option<option_types>() ? (resolved = extract_bytes_encoding<option_types>(), 0) : 0), ...);
        return resolved;
    }

public:
    static constexpr bool nullable = (std::is_same_v<option_types, ::ruvia::detail::model::nullable> || ... || false);
    static constexpr bool has_initial = (is_initial_rule<option_types>() || ... || false);
    static constexpr bool has_default = (is_default_rule<option_types>() || ... || false);
    static constexpr bool has_bytes_codec = (is_bytes_codec_option<option_types>() || ... || false);
    static constexpr bytes_encoding binary_encoding = resolve_bytes_encoding();
    static constexpr bool stringify_int64 = (std::is_same_v<option_types, ::ruvia::detail::model::stringify_int64> || ... || false);
    static constexpr bool decimal_number = (std::is_same_v<option_types, ::ruvia::detail::model::decimal_as_number> || ... || false);

    [[nodiscard]] static constexpr bool emit_null() noexcept {
        return contains_option<::ruvia::detail::model::emit_null>();
    }

    [[nodiscard]] static constexpr bool omit_empty() noexcept {
        return contains_option<::ruvia::detail::model::omit_empty>();
    }

    [[nodiscard]] static constexpr bool matches_alias(std::string_view key, bool case_insensitive = false) noexcept {
        return (match_one_alias<option_types>(key, case_insensitive) || ... || false);
    }

    template <typename visitor_type>
    static constexpr void for_each_alias(visitor_type&& visitor) {
        (visit_one_alias<option_types>(visitor), ...);
    }

    template <typename consumer_type>
    static void apply_default(consumer_type&& consume) {
        if constexpr (sizeof...(option_types) != 0) {
            (apply_default_option<option_types>(consume), ...);
        } else {
            (void)consume;
        }
    }

    template <typename consumer_type>
    static void apply_initial(consumer_type&& consume) {
        if constexpr (sizeof...(option_types) != 0) {
            (apply_initial_option<option_types>(consume), ...);
        } else {
            (void)consume;
        }
    }

private:
    template <typename option_type>
    [[nodiscard]] static constexpr bool contains_option() noexcept {
        return (std::is_same_v<std::remove_cvref_t<option_types>, option_type> || ... || false);
    }

    template <typename option_type>
    [[nodiscard]] static constexpr bool match_one_alias(std::string_view key, bool case_insensitive) noexcept {
        if constexpr (is_alias_option<option_type>()) {
            for (const auto alias : option_type::names) {
                if (case_insensitive ? http_ascii_equals_ignore_case(key, alias) : (key == alias)) {
                    return true;
                }
            }
        }
        return false;
    }

    template <typename option_type, typename visitor_type>
    static constexpr void visit_one_alias(visitor_type& visitor) {
        if constexpr (is_alias_option<option_type>()) {
            for (const auto alias : option_type::names) {
                visitor(alias);
            }
        }
    }

    template <typename option_type, typename consumer_type>
    static void apply_initial_option(consumer_type& consume) {
        if constexpr (is_initial_rule<option_type>()) {
            consume(option_type::value());
        } else {
            (void)consume;
        }
    }

    template <typename option_type, typename consumer_type>
    static void apply_default_option(consumer_type& consume) {
        if constexpr (is_default_rule<option_type>()) {
            consume(option_type::value());
        } else {
            (void)consume;
        }
    }
};

template <typename field_type, typename value_type>
void assign_field_value(std::optional<field_type>& target, value_type&& value) {
    using raw_input_type = std::remove_cvref_t<value_type>;
    if constexpr (std::is_same_v<field_type, bool>) {
        static_assert(std::is_same_v<raw_input_type, bool>, "bool model fields require an exact bool value");
        target.emplace(value);
    } else if constexpr (detail::is_model_integer<field_type>) {
        static_assert(detail::is_model_integer<raw_input_type>, "integer model fields require an integer value");
        const auto checked = detail::checked_model_integer<field_type>(value);
        target.emplace(checked);
    } else if constexpr (detail::is_model_floating<field_type>) {
        if constexpr (std::is_floating_point_v<raw_input_type>) {
            const auto checked = detail::checked_model_float<field_type>(value);
            target.emplace(checked);
        } else if constexpr (detail::is_model_integer<raw_input_type>) {
            target.emplace(static_cast<field_type>(value));
        } else {
            static_assert(detail::always_false<raw_input_type>, "floating-point model fields require an arithmetic value");
        }
    } else if constexpr (detail::is_ruvia_string<field_type> && std::is_same_v<raw_input_type, std::string> && std::is_rvalue_reference_v<value_type&&>) {
        field_type field;
        field.assign(std::forward<value_type>(value));
        target.emplace(std::move(field));
    } else if constexpr (detail::is_ruvia_string<field_type> && std::is_convertible_v<value_type&&, std::string_view> && !std::is_same_v<raw_input_type, field_type>) {
        field_type field;
        field.assign(std::string_view(std::forward<value_type>(value)));
        target.emplace(std::move(field));
    } else if constexpr (detail::is_ruvia_bytes<field_type> && !std::is_same_v<raw_input_type, field_type>) {
        field_type field;
        if constexpr (std::is_same_v<raw_input_type, std::vector<std::byte>> && std::is_rvalue_reference_v<value_type&&>) {
            field.assign(std::forward<value_type>(value));
        } else {
            field.assign(byte_view(std::forward<value_type>(value)));
        }
        target.emplace(std::move(field));
    } else if constexpr (detail::is_ruvia_uuid<field_type> && std::is_convertible_v<value_type&&, std::string_view>) {
        target.emplace(uuid(std::string_view(std::forward<value_type>(value))));
    } else if constexpr (detail::is_ruvia_decimal<field_type> && std::is_convertible_v<value_type&&, std::string_view>) {
        target.emplace(decimal(std::string_view(std::forward<value_type>(value))));
    } else if constexpr (detail::is_ruvia_decimal<field_type> && detail::is_model_integer<raw_input_type>) {
        target.emplace(decimal(value));
    } else {
        if constexpr (!std::is_lvalue_reference_v<value_type&&> && !std::is_const_v<std::remove_reference_t<value_type>>) {
            if (model_value_rebind_access::owns(value, std::addressof(target))) {
                throw_model_move_source_owns_destination();
            }
        }
        target.emplace(detail::rebind_model_value(std::forward<value_type>(value)));
    }
}

template <naming_convention model_naming, typename... descriptor_types>
class model_storage;

struct json_member_key_size_sink final {
    std::size_t size_{0};

    constexpr void push_back(char) noexcept {
        ++size_;
    }
    constexpr void append(std::string_view text) noexcept {
        size_ += text.size();
    }
};

template <std::size_t capacity>
struct json_member_key_buffer final {
    std::array<char, capacity> bytes_{};
    std::size_t size_{0};

    constexpr void push_back(char value) noexcept {
        bytes_[size_++] = value;
    }
    constexpr void append(std::string_view text) noexcept {
        for (const char value : text) {
            push_back(value);
        }
    }
};

template <fixed_string wire_name>
[[nodiscard]] consteval std::size_t json_member_key_size() {
    json_member_key_size_sink sink;
    return append_json_member_key(sink, wire_name.view()) ? sink.size_ : 0;
}

template <fixed_string wire_name>
[[nodiscard]] consteval std::array<char, json_member_key_size<wire_name>()> make_json_member_key() {
    json_member_key_buffer<json_member_key_size<wire_name>()> key;
    (void)append_json_member_key(key, wire_name.view());
    return key.bytes_;
}

template <typename field_value_type, bool is_required, typename options_type, fixed_string field_wire_name>
class model_field final {
    static_assert(std::is_empty_v<options_type>, "model field options must be stateless metadata");
    static_assert(json_member_key_size<field_wire_name>() != 0, "Ruvia model wire names must be well-formed UTF-8");
    static_assert(!(is_required && options_type::has_default), "RUVIA_DEFAULT applies only to a missing optional field; declare it with RUVIA_OPTIONAL_FIELD");
    static_assert(!options_type::stringify_int64 || std::is_same_v<field_value_type, std::int64_t> || std::is_same_v<field_value_type, std::uint64_t>, "RUVIA_STRINGIFY_INT64 requires std::int64_t or std::uint64_t");
    static_assert(!options_type::decimal_number || detail::is_ruvia_decimal<field_value_type>, "RUVIA_DECIMAL_NUMBER requires ruvia::decimal");
    static_assert(!options_type::has_bytes_codec || detail::is_ruvia_bytes<field_value_type> || (detail::is_ruvia_array<field_value_type> && [] {
        if constexpr (detail::is_ruvia_array<field_value_type>) {
            return detail::is_ruvia_bytes<typename field_value_type::value_type>;
        }
        return false;
    }()),
        "RUVIA_BYTES_* requires ruvia::bytes or ruvia::array<ruvia::bytes>");

public:
    using value_type = field_value_type;
    using field_options_type = options_type;
    static constexpr bool required = is_required;
    static constexpr bool nullable = options_type::nullable;
    static constexpr bool guaranteed_value = (is_required || options_type::has_default) && !options_type::nullable;
    static constexpr bytes_encoding binary_encoding = options_type::binary_encoding;
    static constexpr bool stringify_int64 = options_type::stringify_int64;
    static constexpr bool decimal_number = options_type::decimal_number;

    constexpr model_field() noexcept = default;

    [[nodiscard]] static constexpr std::string_view static_wire_name() noexcept {
        return field_wire_name.view();
    }

    [[nodiscard]] constexpr std::string_view wire_name() const noexcept {
        return field_wire_name.view();
    }

    [[nodiscard]] static constexpr bool matches_wire_or_alias(std::string_view key, bool case_insensitive = false) noexcept {
        if (case_insensitive ? http_ascii_equals_ignore_case(key, field_wire_name.view()) : (key == field_wire_name.view())) {
            return true;
        }
        return options_type::matches_alias(key, case_insensitive);
    }

    [[nodiscard]] static constexpr std::string_view json_member_key(bool leading_comma) noexcept {
        const std::string_view key(json_member_key_.data(), json_member_key_.size());
        return leading_comma ? key : key.substr(1);
    }

    [[nodiscard]] detail::model_field_state state() const noexcept {
        return state_;
    }

    [[nodiscard]] bool is_present() const noexcept {
        return present_;
    }

    [[nodiscard]] bool is_null() const noexcept {
        return state_ == detail::model_field_state::null;
    }

    [[nodiscard]] bool has_value() const noexcept {
        return value_.has_value();
    }

    [[nodiscard]] const std::optional<field_value_type>& value() const& noexcept RUVIA_LIFETIMEBOUND {
        return value_;
    }
    [[nodiscard]] const std::optional<field_value_type>& value() const&& = delete;

    [[nodiscard]] const field_value_type& direct_value() const& RUVIA_LIFETIMEBOUND
        requires guaranteed_value
    {
        if (!value_) {
            throw std::logic_error("model field has no value");
        }
        return *value_;
    }
    [[nodiscard]] const field_value_type& direct_value() const&&
        requires guaranteed_value
    = delete;

    [[nodiscard]] field_value_type& ensure() & RUVIA_LIFETIMEBOUND
        requires(!detail::is_ruvia_json_value<field_value_type>)
    {
        if (!value_) {
            value_.emplace();
        }
        state_ = detail::model_field_state::parsed;
        return *value_;
    }
    field_value_type& ensure() &&
        requires(!detail::is_ruvia_json_value<field_value_type>)
    = delete;

    [[nodiscard]] field_value_type take_direct_value() &&
        requires guaranteed_value
    {
        if (!value_) {
            throw std::logic_error("model field has no value");
        }
        auto taken = detail::model_value_rebind_access::own(std::move(*value_));
        reset();
        return taken;
    }

    [[nodiscard]] std::optional<field_value_type> take_value() && {
        if (!value_) {
            reset();
            return std::nullopt;
        }
        std::optional<field_value_type> taken(detail::model_value_rebind_access::own(std::move(*value_)));
        reset();
        return taken;
    }

    template <typename input_type>
    void assign(input_type&& input) {
        if constexpr (std::is_null_pointer_v<std::remove_cvref_t<input_type>>) {
            static_assert(nullable, "setting null requires RUVIA_NULLABLE");
            assign_null();
        } else {
            if constexpr (detail::is_ruvia_json_value<input_type>) {
                if (input.is_null()) {
                    if constexpr (nullable) {
                        assign_null();
                        return;
                    } else {
                        throw std::invalid_argument("setting JSON null requires RUVIA_NULLABLE");
                    }
                }
            }
            assign_field_value(value_, std::forward<input_type>(input));
            state_ = detail::model_field_state::parsed;
        }
    }

    void set_null() noexcept
        requires nullable
    {
        assign_null();
    }

    void reset() noexcept {
        state_ = detail::model_field_state::missing;
        value_.reset();
    }

    void apply_initial() {
        options_type::apply_initial([this]<typename input_type>(input_type&& value) {
            this->assign(std::forward<input_type>(value));
        });
    }

    void apply_default() {
        if constexpr (options_type::has_default) {
            if (state_ != detail::model_field_state::missing) {
                return;
            }
            options_type::apply_default([this]<typename input_type>(input_type&& value) {
                this->assign(std::forward<input_type>(value));
            });
        }
    }

    [[nodiscard]] constexpr bool emit_null() const noexcept {
        return options_type::emit_null();
    }

    [[nodiscard]] constexpr bool omit_empty() const noexcept {
        return options_type::omit_empty();
    }

    friend bool operator==(const model_field& left, const model_field& right) {
        if (left.state_ != right.state_) {
            return false;
        }
        if (left.state_ == detail::model_field_state::parsed) {
            return left.value_ == right.value_;
        }
        return true;
    }

    void mark_duplicate() noexcept {
        present_ = true;
        state_ = detail::model_field_state::duplicate;
    }

    void mark_invalid_type() noexcept {
        present_ = true;
        state_ = detail::model_field_state::invalid_type;
    }

    void mark_element_invalid() noexcept {
        present_ = true;
        state_ = detail::model_field_state::element_invalid;
    }

    void mark_present_parsed() noexcept {
        present_ = true;
        state_ = detail::model_field_state::parsed;
    }

    void mark_null() noexcept {
        present_ = true;
        assign_null();
    }

private:
    template <naming_convention, typename...>
    friend class model_storage;
    friend struct ::ruvia::detail::model_value_factory;

    void assign_null() noexcept {
        value_.reset();
        state_ = detail::model_field_state::null;
    }

    void emplace_parsed(field_value_type&& value) {
        value_.emplace(std::move(value));
        present_ = true;
        state_ = detail::model_field_state::parsed;
    }

    void own_in_place() {
        if (value_) {
            model_value_rebind_access::own_in_place(*value_);
        }
    }

    [[nodiscard]] model_field rebind() const& {
        model_field rebound;
        rebound.state_ = state_;
        rebound.present_ = present_;
        if (value_) {
            rebound.value_.emplace(detail::rebind_model_value(*value_));
        }
        return rebound;
    }

    [[nodiscard]] model_field rebind() && {
        own_in_place();
        model_field rebound;
        rebound.state_ = state_;
        rebound.present_ = present_;
        rebound.value_ = std::move(value_);
        reset_after_move();
        return rebound;
    }

    [[nodiscard]] bool owns(const void* address) const noexcept {
        return value_ && model_value_rebind_access::owns(*value_, address);
    }

    void reset_after_move() noexcept {
        present_ = false;
        value_.reset();
        state_ = detail::model_field_state::missing;
    }

    static constexpr auto json_member_key_ = make_json_member_key<field_wire_name>();
    detail::model_field_state state_{detail::model_field_state::missing};
    bool present_{false};
    std::optional<field_value_type> value_;
};

template <typename t_type>
using field_option_tuple_type = std::conditional_t<is_model_option<t_type>(), std::tuple<t_type>, std::tuple<>>;

template <typename t_type>
using field_rule_tuple_type = std::conditional_t<is_validation_rule<t_type>(), std::tuple<t_type>, std::tuple<>>;

template <typename tuple_type>
struct tuple_model_options;

template <typename... ts_type>
struct tuple_model_options<std::tuple<ts_type...>> {
    using type = model_options<ts_type...>;
};

template <typename tuple_type>
struct tuple_rules;

template <typename... ts_type>
struct tuple_rules<std::tuple<ts_type...>> {
    using type = rules<ts_type...>;
};

template <fixed_string field_source_name, fixed_string field_wire_name, bool is_explicit_wire, typename field_value_type, bool is_required, typename... arg_types>
struct model_field_descriptor final {
    static_assert(((is_model_option<arg_types>() || is_validation_rule<arg_types>()) && ... && true),
        "RUVIA_REQUIRED_FIELD/RUVIA_OPTIONAL_FIELD accept model options and validation rules");

    using value_type = field_value_type;
    using options_type = typename tuple_model_options<decltype(std::tuple_cat(std::tuple<>{}, std::declval<field_option_tuple_type<arg_types>>()...))>::type;
    using rules_type = typename tuple_rules<decltype(std::tuple_cat(std::tuple<>{}, std::declval<field_rule_tuple_type<arg_types>>()...))>::type;

    template <naming_convention model_naming>
    static constexpr auto effective_wire_name_value = [] {
        if constexpr (is_explicit_wire) {
            return field_wire_name;
        } else {
            return ::ruvia::detail::apply_naming_convention<field_source_name, model_naming>();
        }
    }();

    template <naming_convention model_naming>
    static constexpr auto effective_wire_name() noexcept {
        return effective_wire_name_value<model_naming>;
    }

    template <naming_convention model_naming>
    using field_for_naming = model_field<field_value_type, is_required, options_type, effective_wire_name_value<model_naming>>;

    static constexpr auto source_name = field_source_name;
    static constexpr auto wire_name = field_wire_name;
    static constexpr bool explicit_wire = is_explicit_wire;
    static constexpr bool required = is_required;
    static constexpr bool nullable = options_type::nullable;
    static constexpr bool guaranteed_value = (is_required || options_type::has_default) && !options_type::nullable;
    static constexpr bool has_field_rules = !std::is_same_v<rules_type, rules<>>;

    static_assert(!has_field_rules || !(detail::is_ruvia_json_value<field_value_type> || detail::is_ruvia_json_object<field_value_type>), "json_value/json_object are dynamic content, not typed field validation schemas");
};

template <typename item_type>
[[nodiscard]] constexpr bool is_field_descriptor() noexcept {
    return !is_model_level_option<item_type>() && requires { typename std::remove_cvref_t<item_type>::options_type; };
}

template <typename item_type>
using model_descriptor_tuple_type = std::conditional_t<is_field_descriptor<item_type>(), std::tuple<item_type>, std::tuple<>>;

template <typename item_type>
using model_validator_tuple_type = std::conditional_t<is_model_level_validate<item_type>(), std::tuple<item_type>, std::tuple<>>;

template <typename... item_types>
struct extract_model_schema;

template <typename... descriptor_types>
struct tuple_to_model_schema;
template <typename... descriptor_types>
struct tuple_to_model_schema<std::tuple<descriptor_types...>> {
    using type = model_schema<descriptor_types...>;
};

template <typename... item_types>
struct extract_model_schema {
    static_assert(((is_field_descriptor<item_types>() || is_model_level_option<item_types>()) && ... && true),
        "RUVIA_MODEL arguments must be field descriptors, RUVIA_MODEL_NAMING, or RUVIA_MODEL_VALIDATE");
    static_assert(((is_model_level_naming<item_types>() ? 1 : 0) + ... + 0) <= 1, "RUVIA_MODEL accepts at most one RUVIA_MODEL_NAMING");

    template <typename t_type>
    [[nodiscard]] static consteval naming_convention one_naming() noexcept {
        if constexpr (is_model_level_naming<t_type>()) {
            return t_type::convention;
        }
        return naming_convention::identity;
    }

    [[nodiscard]] static consteval naming_convention resolve_naming() noexcept {
        naming_convention resolved = naming_convention::identity;
        ((is_model_level_naming<item_types>() ? (resolved = one_naming<item_types>(), 0) : 0), ...);
        return resolved;
    }

    static constexpr naming_convention naming = resolve_naming();
    using descriptors_tuple = decltype(std::tuple_cat(std::tuple<>{}, std::declval<model_descriptor_tuple_type<item_types>>()...));
    using schema_type = typename tuple_to_model_schema<descriptors_tuple>::type;
    using validators_tuple = decltype(std::tuple_cat(std::tuple<>{}, std::declval<model_validator_tuple_type<item_types>>()...));
};

template <typename tuple_type, naming_convention naming>
struct make_model_storage_from_tuple;
template <naming_convention naming, typename... descriptor_types>
struct make_model_storage_from_tuple<std::tuple<descriptor_types...>, naming> {
    using type = model_storage<naming, descriptor_types...>;
};

template <typename... descriptor_types>
consteval void validate_model_schema(model_schema<descriptor_types...>) {
    static_assert((detail::is_model_field<typename descriptor_types::value_type> && ...), "model fields must use Ruvia values or nested models");
}

template <fixed_string field, typename... descriptor_types>
[[nodiscard]] consteval std::size_t model_field_index() {
    static_assert((std::size_t{field == descriptor_types::source_name} + ... + 0) == 1, "unknown or duplicate Ruvia model field");
    const std::array<std::string_view, sizeof...(descriptor_types)> names{descriptor_types::source_name.view()...};
    return fixed_name_index(names, field.view());
}

template <typename... descriptor_types>
[[nodiscard]] consteval bool unique_model_field_names() {
    const std::array<std::string_view, sizeof...(descriptor_types)> names{descriptor_types::source_name.view()...};
    return fixed_names_distinct(names);
}

template <naming_convention model_naming, typename... descriptor_types>
[[nodiscard]] consteval bool unique_model_wire_and_alias_names() {
    std::size_t total = 0;
    ((total += 1, descriptor_types::options_type::for_each_alias([&total](std::string_view) {
        ++total;
    })),
        ...);
    std::vector<std::string_view> all;
    all.reserve(total);
    bool valid_utf8 = true;
    ((all.push_back(descriptor_types::template effective_wire_name_value<model_naming>.view()),
         descriptor_types::options_type::for_each_alias([&](std::string_view alias) {
        if (alias.empty() || !is_valid_utf8(alias)) {
            valid_utf8 = false;
        }
        all.push_back(alias);
    })),
        ...);
    if (!valid_utf8) {
        return false;
    }
    for (std::size_t left = 0; left < all.size(); ++left) {
        for (std::size_t right = left + 1; right < all.size(); ++right) {
            if (all[left] == all[right]) {
                return false;
            }
        }
    }
    return true;
}

template <naming_convention model_naming, typename... descriptor_types>
[[nodiscard]] consteval bool unique_model_wire_names_ignore_ascii_case_for(model_schema<descriptor_types...>) {
    std::vector<std::string_view> all;
    ((all.push_back(descriptor_types::template effective_wire_name_value<model_naming>.view()),
         descriptor_types::options_type::for_each_alias([&](std::string_view alias) {
        all.push_back(alias);
    })),
        ...);
    for (std::size_t left = 0; left < all.size(); ++left) {
        for (std::size_t right = left + 1; right < all.size(); ++right) {
            if (http_ascii_equals_ignore_case(all[left], all[right])) {
                return false;
            }
        }
    }
    return true;
}

template <typename model_type>
[[nodiscard]] consteval bool unique_model_wire_names_ignore_ascii_case() {
    using clean_type = std::remove_cvref_t<model_type>;
    return unique_model_wire_names_ignore_ascii_case_for<clean_type::ruvia_model_naming>(typename clean_type::ruvia_model_schema_type{});
}

[[nodiscard]] constexpr std::uint64_t hash_model_wire_key(std::string_view key) noexcept {
    const std::size_t n = key.size();
    if (n == 0) {
        return 0;
    }
    const auto b0 = static_cast<std::uint64_t>(static_cast<unsigned char>(key[0]));
    const auto b1 = static_cast<std::uint64_t>(static_cast<unsigned char>(key[n >> 1]));
    const auto b2 = static_cast<std::uint64_t>(static_cast<unsigned char>(key[(n - 1) >> 1]));
    const auto b3 = static_cast<std::uint64_t>(static_cast<unsigned char>(key[n > 1 ? n - 2 : 0]));
    const auto b4 = static_cast<std::uint64_t>(static_cast<unsigned char>(key[n - 1]));
    std::uint64_t x = (static_cast<std::uint64_t>(n) << 40) | (b0 << 32) | (b1 << 24) | (b2 << 16) | (b3 << 8) | b4;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    return x;
}

struct model_wire_key_bucket final {
    std::string_view key_{};
    std::uint32_t tag_{0};
    std::uint16_t slot_index_{0xFFFFU};
};

template <naming_convention model_naming, typename... descriptor_types>
[[nodiscard]] consteval std::size_t count_model_wire_keys() {
    std::size_t total = 0;
    ((total += 1, descriptor_types::options_type::for_each_alias([&total](std::string_view) {
        ++total;
    })),
        ...);
    return total;
}

template <naming_convention model_naming, typename... descriptor_types>
[[nodiscard]] consteval auto make_model_wire_key_table() {
    constexpr std::size_t total = count_model_wire_keys<model_naming, descriptor_types...>();
    constexpr std::size_t capacity = std::bit_ceil(total * 2 < 4 ? std::size_t{4} : total * 2);
    std::array<model_wire_key_bucket, capacity> table{};
    constexpr std::size_t mask = capacity - 1;
    const auto insert = [&](std::string_view key, std::uint16_t slot_index) {
        const std::uint64_t h = hash_model_wire_key(key);
        const auto tag = static_cast<std::uint32_t>(h >> 32);
        for (std::size_t idx = static_cast<std::size_t>(h) & mask;; idx = (idx + 1) & mask) {
            if (table[idx].slot_index_ == 0xFFFFU) {
                table[idx] = model_wire_key_bucket{key, tag, slot_index};
                return;
            }
        }
    };
    std::uint16_t current_slot = 0;
    (([&] {
        insert(descriptor_types::template effective_wire_name_value<model_naming>.view(), current_slot);
        descriptor_types::options_type::for_each_alias([&](std::string_view alias) {
            insert(alias, current_slot);
        });
        ++current_slot;
    }()),
        ...);
    return table;
}

template <naming_convention model_naming, typename... descriptor_types>
inline constexpr auto model_wire_key_table = make_model_wire_key_table<model_naming, descriptor_types...>();

template <std::size_t lo, std::size_t hi, typename model_type, typename visitor_type>
[[nodiscard]] bool dispatch_model_slot_index(std::size_t target, model_type& model, visitor_type& visitor) {
    if constexpr (hi - lo == 1) {
        return visitor(model_access::slot<lo>(model));
    } else if constexpr (hi - lo == 2) {
        return target == lo ? visitor(model_access::slot<lo>(model)) : visitor(model_access::slot<lo + 1>(model));
    } else if constexpr (hi - lo <= 8) {
        switch (target - lo) {
            case 0:
                return visitor(model_access::slot<lo>(model));
            case 1:
                return visitor(model_access::slot<lo + 1>(model));
            case 2:
                return visitor(model_access::slot<lo + 2>(model));
            case 3:
                if constexpr (hi - lo > 3) {
                    return visitor(model_access::slot<lo + 3>(model));
                }
                break;
            case 4:
                if constexpr (hi - lo > 4) {
                    return visitor(model_access::slot<lo + 4>(model));
                }
                break;
            case 5:
                if constexpr (hi - lo > 5) {
                    return visitor(model_access::slot<lo + 5>(model));
                }
                break;
            case 6:
                if constexpr (hi - lo > 6) {
                    return visitor(model_access::slot<lo + 6>(model));
                }
                break;
            default:
                if constexpr (hi - lo > 7) {
                    return visitor(model_access::slot<lo + 7>(model));
                } else {
                    return false;
                }
        }
        if constexpr (hi - lo < 8) {
            return false;
        }
    } else {
        constexpr std::size_t mid = lo + (hi - lo) / 2;
        return target < mid ? dispatch_model_slot_index<lo, mid>(target, model, visitor) : dispatch_model_slot_index<mid, hi>(target, model, visitor);
    }
}

template <typename model_type, typename... descriptor_types, typename visitor_type>
[[nodiscard]] bool visit_model_field_by_wire_name(model_type& model, model_schema<descriptor_types...>, std::string_view wire_name, bool& visit_result, visitor_type&& visitor) {
    if constexpr (sizeof...(descriptor_types) == 0) {
        return false;
    } else {
        constexpr auto naming = std::remove_cvref_t<model_type>::ruvia_model_naming;
        const auto& table = model_wire_key_table<naming, descriptor_types...>;
        constexpr std::size_t mask = std::tuple_size_v<std::remove_cvref_t<decltype(table)>> - 1;
        const std::uint64_t h = hash_model_wire_key(wire_name);
        const auto tag = static_cast<std::uint32_t>(h >> 32);
        for (std::size_t idx = static_cast<std::size_t>(h) & mask;; idx = (idx + 1) & mask) {
            const auto& bucket = table[idx];
            if (bucket.slot_index_ == 0xFFFFU) {
                return false;
            }
            if (bucket.tag_ == tag && bucket.key_ == wire_name) {
                auto& visitor_ref = visitor;
                visit_result = dispatch_model_slot_index<0, sizeof...(descriptor_types)>(bucket.slot_index_, model, visitor_ref);
                return true;
            }
        }
    }
}

template <typename model_type>
void initialize_model(model_type& value) {
    visit_model_fields(value, model_access::schema<model_type>(), [](const auto&, auto& slot) {
        slot.apply_initial();
    });
}

template <naming_convention model_naming, typename... descriptor_types>
class model_storage final {
    using field_tuple = std::tuple<typename descriptor_types::template field_for_naming<model_naming>...>;

public:
    static constexpr bool has_initial = (descriptor_types::options_type::has_initial || ... || false);
    static constexpr bool has_default = (descriptor_types::options_type::has_default || ... || false);

    model_storage() noexcept {
        static_assert(unique_model_field_names<descriptor_types...>(), "Ruvia model source field names must be unique");
        static_assert(unique_model_wire_and_alias_names<model_naming, descriptor_types...>(), "Ruvia model wire and alias names must be unique and well-formed UTF-8");
    }

    model_storage(const model_storage&) = delete;
    model_storage& operator=(const model_storage&) = delete;

    model_storage(model_storage&& other) noexcept :
        fields_(std::move(other.fields_)) {
        reset_moved_fields(other.fields_);
    }

    friend bool operator==(const model_storage& left, const model_storage& right) {
        return left.fields_ == right.fields_;
    }

    model_storage& operator=(model_storage&& other) {
        if (this == &other) {
            return *this;
        }
        if (::ruvia::detail::address_within_range(this, std::addressof(other), sizeof(model_storage)) || other.owns(this)) {
            ::ruvia::detail::throw_model_move_source_owns_destination();
        }
        auto rebound = std::move(other).rebind();
        replace_fields(fields_, std::move(rebound.fields_));
        return *this;
    }

    template <fixed_string field>
    [[nodiscard]] decltype(auto) get() const& RUVIA_LIFETIMEBOUND {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        using slot_type = std::tuple_element_t<index, field_tuple>;
        const auto& slot = std::get<index>(fields_);
        if constexpr (slot_type::guaranteed_value) {
            return slot.direct_value();
        } else {
            return slot.value();
        }
    }

    template <fixed_string field>
    [[nodiscard]] decltype(auto) get() const&& = delete;

    template <fixed_string field>
    [[nodiscard]] const auto& optional() const& noexcept RUVIA_LIFETIMEBOUND {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        return std::get<index>(fields_).value();
    }

    template <fixed_string field>
    const auto& optional() const&& = delete;

    template <fixed_string field>
    [[nodiscard]] decltype(auto) take() && {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        using slot_type = std::tuple_element_t<index, field_tuple>;
        auto& slot = std::get<index>(fields_);
        if constexpr (slot_type::guaranteed_value) {
            return std::move(slot).take_direct_value();
        } else {
            return std::move(slot).take_value();
        }
    }

    template <fixed_string field>
    [[nodiscard]] bool is_present() const noexcept {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        return std::get<index>(fields_).is_present();
    }

    template <fixed_string field>
    [[nodiscard]] bool is_null() const noexcept {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        return std::get<index>(fields_).is_null();
    }

    template <fixed_string field>
    [[nodiscard]] bool has_value() const noexcept {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        return std::get<index>(fields_).has_value();
    }

    template <fixed_string field, typename value_type>
    void set(value_type&& value) & {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        std::get<index>(fields_).assign(std::forward<value_type>(value));
    }

    template <fixed_string field>
        requires(std::tuple_element_t<model_field_index<field, descriptor_types...>(), std::tuple<descriptor_types...>>::nullable)
    void set_null() & noexcept {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        std::get<index>(fields_).set_null();
    }

    template <fixed_string field>
        requires requires(std::tuple_element_t<model_field_index<field, descriptor_types...>(), field_tuple>& slot) { slot.ensure(); }
    [[nodiscard]] decltype(auto) ensure() & RUVIA_LIFETIMEBOUND {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        return std::get<index>(fields_).ensure();
    }

    template <fixed_string field>
        requires(!std::tuple_element_t<model_field_index<field, descriptor_types...>(), std::tuple<descriptor_types...>>::required)
    void reset() & noexcept {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        std::get<index>(fields_).reset();
    }

    template <std::size_t index>
    [[nodiscard]] decltype(auto) slot() & noexcept {
        return std::get<index>(fields_);
    }

    template <std::size_t index>
    [[nodiscard]] decltype(auto) slot() const& noexcept {
        return std::get<index>(fields_);
    }

    [[nodiscard]] model_storage rebind() const& {
        model_storage rebound;
        auto fields_value = rebind_fields(fields_);
        replace_fields(rebound.fields_, std::move(fields_value));
        return rebound;
    }

    void own_in_place() {
        std::apply([](auto&... field) {
            (field.own_in_place(), ...);
        }, fields_);
    }

    [[nodiscard]] model_storage rebind() && {
        own_in_place();
        return model_storage(std::move(*this));
    }

    [[nodiscard]] bool owns(const void* address) const noexcept {
        return std::apply([address](const auto&... field) {
            return (field.owns(address) || ... || false);
        }, fields_);
    }

private:
    template <std::size_t... indices>
    [[nodiscard]] static field_tuple rebind_fields(const field_tuple& source_value, std::index_sequence<indices...>) {
        return field_tuple{std::get<indices>(source_value).rebind()...};
    }

    [[nodiscard]] static field_tuple rebind_fields(const field_tuple& source_value) {
        return rebind_fields(source_value, std::index_sequence_for<descriptor_types...>{});
    }

    static void replace_fields(field_tuple& destination, field_tuple&& source_value) noexcept {
        static_assert(std::is_nothrow_move_constructible_v<field_tuple>);
        std::destroy_at(std::addressof(destination));
        std::construct_at(std::addressof(destination), std::move(source_value));
    }

    template <std::size_t... indices>
    static void reset_moved_fields(field_tuple& fields_value, std::index_sequence<indices...>) noexcept {
        (std::get<indices>(fields_value).reset_after_move(), ...);
    }

    static void reset_moved_fields(field_tuple& fields_value) noexcept {
        reset_moved_fields(fields_value, std::index_sequence_for<descriptor_types...>{});
    }

    field_tuple fields_;
};

}  // namespace ruvia::detail::model

namespace ruvia {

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

    template <typename optional_type>
    validator& min_length(const optional_type& value, std::string_view field, std::size_t min_value, std::string_view message = "is too short") & RUVIA_LIFETIMEBOUND {
        if (value && detail::model::model_string(*value).size() < min_value) {
            add(field, "too_small", message);
        }
        return *this;
    }
    template <typename optional_type>
    validator& min_length(const optional_type&, std::string_view, std::size_t, std::string_view = "is too short") && = delete;

    template <typename optional_type>
    validator& max_length(const optional_type& value, std::string_view field, std::size_t max_value, std::string_view message = "is too long") & RUVIA_LIFETIMEBOUND {
        if (value && detail::model::model_string(*value).size() > max_value) {
            add(field, "too_big", message);
        }
        return *this;
    }
    template <typename optional_type>
    validator& max_length(const optional_type&, std::string_view, std::size_t, std::string_view = "is too long") && = delete;

    template <typename optional_type, typename min_type, typename max_type>
    validator& range(const optional_type& value, std::string_view field, min_type min_value, max_type max_value, std::string_view message = "is out of range") & RUVIA_LIFETIMEBOUND {
        if (value) {
            if (detail::validation_less(*value, min_value)) {
                add(field, "too_small", message);
            } else if (detail::validation_greater(*value, max_value)) {
                add(field, "too_big", message);
            }
        }
        return *this;
    }
    template <typename optional_type, typename min_type, typename max_type>
    validator& range(const optional_type&, std::string_view, min_type, max_type, std::string_view = "is out of range") && = delete;

    template <typename optional_type>
    validator& one_of(const optional_type& value, std::string_view field, std::initializer_list<std::string_view> allowed, std::string_view message = "is not allowed") & RUVIA_LIFETIMEBOUND {
        if (!value) {
            return *this;
        }
        const auto actual = detail::model::model_string(*value);
        for (const auto option : allowed) {
            if (actual == option) {
                return *this;
            }
        }
        add(field, "one_of", message);
        return *this;
    }
    template <typename optional_type>
    validator& one_of(const optional_type&, std::string_view, std::initializer_list<std::string_view>, std::string_view = "is not allowed") && = delete;

    [[nodiscard]] bool ok() const noexcept {
        return issues_.empty();
    }

    [[nodiscard]] const issue_list_type& issues() const& noexcept RUVIA_LIFETIMEBOUND {
        return issues_;
    }
    [[nodiscard]] const issue_list_type& issues() const&& = delete;

    [[nodiscard]] issue_list_type take_issues() && noexcept;

    void prepend_issues(std::vector<validation_issue>&& earlier);

private:
    issue_list_type issues_;
};

template <typename model_type>
    requires detail::is_model<model_type>
void validate_model(const model_type& model, validator& out) {
    detail::model_validation_access::validate_model(model, out);
}

}  // namespace ruvia

// Field options & codecs.
#define RUVIA_DEFAULT(value)                     \
    ::ruvia::detail::model::default_value<[]() { \
        return value;                            \
    }>
#define RUVIA_INITIAL(value)               \
    ::ruvia::detail::model::initial<[]() { \
        return value;                      \
    }>
#define RUVIA_NULLABLE ::ruvia::detail::model::nullable
#define RUVIA_OMIT_EMPTY ::ruvia::detail::model::omit_empty
#define RUVIA_EMIT_NULL ::ruvia::detail::model::emit_null
#define RUVIA_STRINGIFY_INT64 ::ruvia::detail::model::stringify_int64
#define RUVIA_DECIMAL_NUMBER ::ruvia::detail::model::decimal_as_number
#define RUVIA_BYTES_BASE64 ::ruvia::detail::model::bytes_codec_option<::ruvia::bytes_encoding::base64>
#define RUVIA_BYTES_BASE64URL ::ruvia::detail::model::bytes_codec_option<::ruvia::bytes_encoding::base64url>
#define RUVIA_BYTES_HEX ::ruvia::detail::model::bytes_codec_option<::ruvia::bytes_encoding::hex>
#define RUVIA_ALIAS(...) ::ruvia::detail::model::field_aliases<__VA_ARGS__>

// Model-level options inside RUVIA_MODEL(...).
#define RUVIA_MODEL_NAMING(convention) ::ruvia::detail::model::model_naming_option<convention>
#define RUVIA_MODEL_VALIDATE(fn)                                        \
    ::ruvia::detail::model::model_validate_option<                      \
        [](const auto& ruvia_model_self, auto& ruvia_model_validator) { \
        (fn)(ruvia_model_self, ruvia_model_validator);                  \
    }>

// Field declarations.
#define RUVIA_REQUIRED_FIELD(field, type, ...) ::ruvia::detail::model::model_field_descriptor<::ruvia::fixed_string{#field}, ::ruvia::fixed_string{#field}, false, type, true __VA_OPT__(, ) __VA_ARGS__>
#define RUVIA_REQUIRED_FIELD_NAME(wire_name, field, type, ...) ::ruvia::detail::model::model_field_descriptor<::ruvia::fixed_string{#field}, ::ruvia::fixed_string{wire_name}, true, type, true __VA_OPT__(, ) __VA_ARGS__>
#define RUVIA_OPTIONAL_FIELD(field, type, ...) ::ruvia::detail::model::model_field_descriptor<::ruvia::fixed_string{#field}, ::ruvia::fixed_string{#field}, false, type, false __VA_OPT__(, ) __VA_ARGS__>
#define RUVIA_OPTIONAL_FIELD_NAME(wire_name, field, type, ...) ::ruvia::detail::model::model_field_descriptor<::ruvia::fixed_string{#field}, ::ruvia::fixed_string{wire_name}, true, type, false __VA_OPT__(, ) __VA_ARGS__>

#define RUVIA_MODEL(t_type, ...)                                                                                                                                       \
    struct t_type final {                                                                                                                                              \
    private:                                                                                                                                                           \
        using extracted_type = ::ruvia::detail::model::extract_model_schema<__VA_ARGS__>;                                                                              \
        using storage_type = typename ::ruvia::detail::model::make_model_storage_from_tuple<typename extracted_type::descriptors_tuple, extracted_type::naming>::type; \
                                                                                                                                                                       \
    public:                                                                                                                                                            \
        [[maybe_unused]] static constexpr ::ruvia::naming_convention ruvia_model_naming = extracted_type::naming;                                                      \
        using ruvia_model_schema_type = typename extracted_type::schema_type;                                                                                          \
        using ruvia_model_validators_type = typename extracted_type::validators_tuple;                                                                                 \
        template <typename model_type = t_type>                                                                                                                        \
        t_type() noexcept(!storage_type::has_initial) {                                                                                                                \
            ::ruvia::detail::model::validate_model_schema(typename model_type::ruvia_model_schema_type{});                                                             \
            if constexpr (storage_type::has_initial) {                                                                                                                 \
                ::ruvia::detail::model::initialize_model(*this);                                                                                                       \
            }                                                                                                                                                          \
        }                                                                                                                                                              \
        t_type(const t_type&) = delete;                                                                                                                                \
        t_type& operator=(const t_type&) = delete;                                                                                                                     \
        t_type(t_type&&) noexcept = default;                                                                                                                           \
        t_type& operator=(t_type&&) = default;                                                                                                                         \
        [[nodiscard]] t_type clone() const {                                                                                                                           \
            return t_type(fields_.rebind());                                                                                                                           \
        }                                                                                                                                                              \
        [[maybe_unused]] friend bool operator==(const t_type&, const t_type&) = default;                                                                               \
        template <::ruvia::fixed_string field>                                                                                                                         \
        [[nodiscard]] decltype(auto) get() const& RUVIA_LIFETIMEBOUND {                                                                                                \
            return fields_.template get<field>();                                                                                                                      \
        }                                                                                                                                                              \
        template <::ruvia::fixed_string field>                                                                                                                         \
        [[nodiscard]] decltype(auto) get() const&& = delete;                                                                                                           \
        template <::ruvia::fixed_string field>                                                                                                                         \
        [[nodiscard]] const auto& optional() const& noexcept RUVIA_LIFETIMEBOUND {                                                                                     \
            return fields_.template optional<field>();                                                                                                                 \
        }                                                                                                                                                              \
        template <::ruvia::fixed_string field>                                                                                                                         \
        const auto& optional() const&& = delete;                                                                                                                       \
        template <::ruvia::fixed_string field>                                                                                                                         \
        [[nodiscard]] decltype(auto) take() && {                                                                                                                       \
            return std::move(fields_).template take<field>();                                                                                                          \
        }                                                                                                                                                              \
        template <::ruvia::fixed_string field>                                                                                                                         \
        [[nodiscard]] bool is_present() const noexcept {                                                                                                               \
            return fields_.template is_present<field>();                                                                                                               \
        }                                                                                                                                                              \
        template <::ruvia::fixed_string field>                                                                                                                         \
        [[nodiscard]] bool is_null() const noexcept {                                                                                                                  \
            return fields_.template is_null<field>();                                                                                                                  \
        }                                                                                                                                                              \
        template <::ruvia::fixed_string field>                                                                                                                         \
        [[nodiscard]] bool has_value() const noexcept {                                                                                                                \
            return fields_.template has_value<field>();                                                                                                                \
        }                                                                                                                                                              \
        template <::ruvia::fixed_string field, typename value_type>                                                                                                    \
        t_type& set(value_type&& value) & RUVIA_LIFETIMEBOUND {                                                                                                        \
            fields_.template set<field>(std::forward<value_type>(value));                                                                                              \
            return *this;                                                                                                                                              \
        }                                                                                                                                                              \
        template <::ruvia::fixed_string field, typename value_type>                                                                                                    \
        t_type& set(value_type&&) && = delete;                                                                                                                         \
        template <::ruvia::fixed_string field>                                                                                                                         \
            requires requires(storage_type& storage) { storage.template set_null<field>(); }                                                                           \
        t_type& set_null() & noexcept RUVIA_LIFETIMEBOUND {                                                                                                            \
            fields_.template set_null<field>();                                                                                                                        \
            return *this;                                                                                                                                              \
        }                                                                                                                                                              \
        template <::ruvia::fixed_string field>                                                                                                                         \
            requires requires(storage_type& storage) { storage.template set_null<field>(); }                                                                           \
        t_type& set_null() && = delete;                                                                                                                                \
        template <::ruvia::fixed_string field>                                                                                                                         \
            requires requires(storage_type& storage) { storage.template ensure<field>(); }                                                                             \
        [[nodiscard]] decltype(auto) ensure() & RUVIA_LIFETIMEBOUND {                                                                                                  \
            return fields_.template ensure<field>();                                                                                                                   \
        }                                                                                                                                                              \
        template <::ruvia::fixed_string field>                                                                                                                         \
            requires requires(storage_type& storage) { storage.template ensure<field>(); }                                                                             \
        [[nodiscard]] decltype(auto) ensure() && = delete;                                                                                                             \
        template <::ruvia::fixed_string field>                                                                                                                         \
            requires requires(storage_type& storage) { storage.template reset<field>(); }                                                                              \
        t_type& reset() & noexcept RUVIA_LIFETIMEBOUND {                                                                                                               \
            fields_.template reset<field>();                                                                                                                           \
            return *this;                                                                                                                                              \
        }                                                                                                                                                              \
        template <::ruvia::fixed_string field>                                                                                                                         \
            requires requires(storage_type& storage) { storage.template reset<field>(); }                                                                              \
        t_type& reset() && = delete;                                                                                                                                   \
                                                                                                                                                                       \
    private:                                                                                                                                                           \
        friend struct ::ruvia::detail::model::model_access;                                                                                                            \
        friend struct ::ruvia::detail::model_value_rebind_access;                                                                                                      \
        template <typename model_type = t_type>                                                                                                                        \
        explicit t_type(::ruvia::detail::model::empty_model_tag) noexcept {                                                                                            \
            ::ruvia::detail::model::validate_model_schema(typename model_type::ruvia_model_schema_type{});                                                             \
        }                                                                                                                                                              \
        explicit t_type(storage_type&& fields) noexcept :                                                                                                              \
            fields_(std::move(fields)) {}                                                                                                                              \
        storage_type fields_;                                                                                                                                          \
    }

// Validation rule macros.
#define RUVIA_MIN(value, message) ::ruvia::detail::model::min<value, ::ruvia::fixed_string{message}>
#define RUVIA_MAX(value, message) ::ruvia::detail::model::max<value, ::ruvia::fixed_string{message}>
#define RUVIA_GT(value, message) ::ruvia::detail::model::gt<value, ::ruvia::fixed_string{message}>
#define RUVIA_LT(value, message) ::ruvia::detail::model::lt<value, ::ruvia::fixed_string{message}>
#define RUVIA_MIN_BYTES(value, message) ::ruvia::detail::model::min_bytes<value, ::ruvia::fixed_string{message}>
#define RUVIA_MAX_BYTES(value, message) ::ruvia::detail::model::max_bytes<value, ::ruvia::fixed_string{message}>
#define RUVIA_MIN_CHARS(value, message) ::ruvia::detail::model::min_chars<value, ::ruvia::fixed_string{message}>
#define RUVIA_MAX_CHARS(value, message) ::ruvia::detail::model::max_chars<value, ::ruvia::fixed_string{message}>
#define RUVIA_NOT_EMPTY(message) ::ruvia::detail::model::not_empty<::ruvia::fixed_string{message}>
#define RUVIA_UUID(message) ::ruvia::detail::model::uuid_rule<::ruvia::fixed_string{message}>
#define RUVIA_ONE_OF(message, ...) ::ruvia::detail::model::one_of<::ruvia::fixed_string{message}, __VA_ARGS__>
#define RUVIA_EMAIL(message) ::ruvia::detail::model::email<::ruvia::fixed_string{message}>
#define RUVIA_PATTERN(pattern, message) ::ruvia::detail::model::pattern_rule<pattern, ::ruvia::fixed_string{message}>
#define RUVIA_CUSTOM(predicate, message) ::ruvia::detail::model::custom<predicate, ::ruvia::fixed_string{message}>
#define RUVIA_EACH(...) ::ruvia::detail::model::each_rule<__VA_ARGS__>
