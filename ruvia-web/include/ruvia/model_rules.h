#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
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
    if constexpr (is_chrono_timestamp<l_t> && is_chrono_timestamp<r_t>) {
        // chrono compares in the finer precision. A coarser value outside
        // that range already orders strictly before or after every finer one.
        if (!timestamp_fits<r_t>(left)) {
            return left.time_since_epoch().count() < 0;
        }
        if (!timestamp_fits<l_t>(right)) {
            return right.time_since_epoch().count() > 0;
        }
        return left < right;
    } else if constexpr (is_ruvia_decimal<l_t> && is_ruvia_decimal<r_t>) {
        return left < right;
    } else if constexpr (is_ruvia_decimal<l_t> && detail::is_model_integer<r_t>) {
        return left < decimal(right);
    } else if constexpr (detail::is_model_integer<l_t> && is_ruvia_decimal<r_t>) {
        return decimal(left) < right;
    } else if constexpr (is_ruvia_decimal<l_t> && std::convertible_to<const r_t&, std::string_view>) {
        return left < decimal(std::string_view(right));
    } else if constexpr (is_ruvia_decimal<r_t> && std::convertible_to<const l_t&, std::string_view>) {
        return decimal(std::string_view(left)) < right;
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
    if constexpr ((is_chrono_timestamp<l_t> && is_chrono_timestamp<r_t>) ||
        (is_validation_number<l_t> && is_validation_number<r_t>) || is_ruvia_decimal<l_t> || is_ruvia_decimal<r_t>) {
        return validation_less(right, left);
    } else {
        return left > right;
    }
}

struct model_validation_access;

}  // namespace ruvia::detail

namespace ruvia::detail {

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
        "matches_pattern supports only anchored patterns using literals, '.', character classes, \\d, \\w, \\s, and '*', '+', '?'. "
        "Escaped letters and digits other than \\d, \\w, \\s (such as \\n or \\D) are unsupported. "
        "Ranges require ordered single-character endpoints. Use custom() for other matching logic.");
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
[[nodiscard]] std::string_view model_text_view(const t_type& value) noexcept {
    if constexpr (requires { value.view(); }) {
        return value.view();
    } else {
        return std::string_view(value);
    }
}

// Text accepted by the standalone text rules: std::string / ruvia::model_string_view fields or any value viewable as std::string_view.
template <typename t_type>
inline constexpr bool is_rule_text = detail::is_model_text<t_type> || std::is_convertible_v<const std::remove_cvref_t<t_type>&, std::string_view>;

template <typename t_type>
[[nodiscard]] constexpr bool model_has_container_size_rule() noexcept {
    using value_type = std::remove_cvref_t<t_type>;
    return detail::is_ruvia_bytes<value_type> || detail::is_model_sequence<value_type> || detail::is_ruvia_map<value_type> ||
        (model_output_traits<value_type>::value && requires(const value_type& value) { value.size(); value.empty(); });
}

template <typename value_type, typename bound_type>
concept validation_bound =
    (model_has_container_size_rule<value_type>() && std::integral<bound_type> && !std::same_as<bound_type, bool>) ||
    (is_ruvia_decimal<value_type> && (is_ruvia_decimal<bound_type> || is_model_integer<bound_type> || std::convertible_to<const bound_type&, std::string_view>)) ||
    (is_validation_number<value_type> && !is_ruvia_decimal<value_type> && is_validation_number<bound_type> &&
        (!is_ruvia_decimal<bound_type> || is_model_integer<value_type>)) ||
    (!is_validation_number<value_type> && !is_rule_text<value_type> && !model_has_container_size_rule<value_type>() &&
        !std::same_as<value_type, bool> && requires(const value_type& value, const bound_type& bound) {
            { value < bound } -> std::convertible_to<bool>;
            { value > bound } -> std::convertible_to<bool>;
        });

template <typename value_type>
class validation_field;

}  // namespace ruvia::detail

namespace ruvia {

// Syntactic e-mail shape check: one '@', nonempty local part, dotted domain without empty labels at
// either end or "..", and no ASCII control or space bytes. It is not an RFC 5322 address parser.
[[nodiscard]] bool is_email_like(std::string_view value) noexcept;

// Whole-string match against a pattern compiled and validated at compile time. Backtracking is
// bounded by detail::max_pattern_match_steps; exhausting the budget reports no match.
template <fixed_string pattern>
[[nodiscard]] bool matches_pattern(std::string_view value) noexcept {
    constexpr const auto& plan = detail::compiled_pattern_plan<pattern>::value;
    return detail::match_pattern_atoms(std::span<const detail::pattern_atom>(plan.atoms_.data(), plan.count_), value);
}

class validator final {
public:
    using issue_list_type = std::vector<validation_issue>;

    validator() noexcept = default;
    validator(const validator& other) :
        issues_(other.issues_) {}
    validator& operator=(const validator& other);
    validator(validator&& other) noexcept;
    validator& operator=(validator&& other) noexcept;
    ~validator() = default;

    validator& add(std::string_view field, std::string_view code, std::string_view message) & RUVIA_LIFETIMEBOUND;

    template <fixed_string name, ruvia_model model_type>
    [[nodiscard]] auto field(const model_type& model RUVIA_LIFETIMEBOUND) & RUVIA_LIFETIMEBOUND;

    template <typename value_type>
    [[nodiscard]] auto value(const value_type& input RUVIA_LIFETIMEBOUND, std::string_view field RUVIA_LIFETIMEBOUND) & RUVIA_LIFETIMEBOUND;

    [[nodiscard]] bool ok() const noexcept {
        return issues_.empty() && !failed_;
    }

    [[nodiscard]] const issue_list_type& issues() const& noexcept RUVIA_LIFETIMEBOUND {
        return issues_;
    }
    [[nodiscard]] const issue_list_type& issues() const&& = delete;

    [[nodiscard]] issue_list_type take_issues() && noexcept;

private:
    friend struct detail::model_validation_access;
    template <typename>
    friend class detail::validation_field;

    void add_at_path(const detail::model_path& path, std::string_view code, std::string_view message);

    static constexpr detail::model_path root_{};
    issue_list_type issues_;
    const detail::model_path* prefix_ = &root_;
    bool discard_ = false;
    bool failed_ = false;
};

namespace detail {

template <typename value_type>
class validation_field final {
    static constexpr bool text = is_rule_text<value_type>;
    static constexpr bool sized = model_has_container_size_rule<value_type>();

public:
    validation_field(const validation_field&) = delete;
    validation_field& operator=(const validation_field&) = delete;

    validation_field& error(std::string_view code, std::string_view message) {
        out_.add_at_path(path_, code, message);
        return *this;
    }

    validation_field& required(std::string_view message = "is required") {
        return check(input_ != nullptr, "required", message);
    }

    validation_field& not_empty(std::string_view message = "must not be empty")
        requires(text || sized)
    {
        return check(!input_ || size() != 0, "empty", message);
    }

    validation_field& min_bytes(std::size_t bound, std::string_view message = "too few bytes")
        requires(text || is_ruvia_bytes<value_type>)
    {
        return check(!input_ || size() >= bound, "too_small", message);
    }

    validation_field& max_bytes(std::size_t bound, std::string_view message = "too many bytes")
        requires(text || is_ruvia_bytes<value_type>)
    {
        return check(!input_ || size() <= bound, "too_big", message);
    }

    validation_field& min_chars(std::size_t bound, std::string_view message = "too few characters")
        requires text
    {
        return check(!input_ || chars() >= bound, "too_small", message);
    }

    validation_field& max_chars(std::size_t bound, std::string_view message = "too many characters")
        requires text
    {
        return check(!input_ || chars() <= bound, "too_big", message);
    }

    template <typename bound_type>
        requires validation_bound<value_type, bound_type>
    validation_field& min(const bound_type& bound, std::string_view message = "is too small") {
        return check(!input_ || !validation_less(comparable(), bound), "too_small", message);
    }

    template <typename bound_type>
        requires validation_bound<value_type, bound_type>
    validation_field& max(const bound_type& bound, std::string_view message = "is too big") {
        return check(!input_ || !validation_greater(comparable(), bound), "too_big", message);
    }

    template <typename low_type, typename high_type>
        requires(validation_bound<value_type, low_type> && validation_bound<value_type, high_type>)
    validation_field& between(const low_type& low, const high_type& high, std::string_view message = "is out of range") {
        return min(low, message).max(high, message);
    }

    template <typename bound_type>
        requires(!sized && validation_bound<value_type, bound_type>)
    validation_field& gt(const bound_type& bound, std::string_view message = "is too small") {
        return check(!input_ || validation_greater(*input_, bound), "too_small", message);
    }

    template <typename bound_type>
        requires(!sized && validation_bound<value_type, bound_type>)
    validation_field& lt(const bound_type& bound, std::string_view message = "is too big") {
        return check(!input_ || validation_less(*input_, bound), "too_big", message);
    }

    validation_field& email(std::string_view message = "is not an email address")
        requires text
    {
        return check(!input_ || is_email_like(model_text_view(*input_)), "email", message);
    }

    validation_field& uuid(std::string_view message = "is not a UUID")
        requires text
    {
        return check(!input_ || ruvia::uuid::try_parse(model_text_view(*input_)).has_value(), "uuid", message);
    }

    validation_field& one_of(std::initializer_list<std::string_view> allowed, std::string_view message = "is not allowed")
        requires text
    {
        return check(!input_ || std::find(allowed.begin(), allowed.end(), model_text_view(*input_)) != allowed.end(), "one_of", message);
    }

    template <fixed_string expression>
    validation_field& pattern(std::string_view message = "does not match")
        requires text
    {
        return check(!input_ || matches_pattern<expression>(model_text_view(*input_)), "pattern", message);
    }

    template <std::predicate<const value_type&> predicate_type>
    validation_field& custom(predicate_type&& predicate, std::string_view message = "is invalid") {
        return check(!input_ || std::invoke(predicate, *input_), "custom", message);
    }

    template <typename visitor_type>
    validation_field& each(visitor_type&& visit)
        requires(is_model_sequence<value_type> || is_ruvia_map<value_type>)
    {
        if (input_) {
            if constexpr (is_ruvia_map<value_type>) {
                for (const auto& entry : *input_) {
                    visit_item(entry.value_, entry.key_.view(), visit);
                }
            } else {
                std::size_t index = 0;
                for (const auto& item : *input_) {
                    visit_item(item, index++, visit);
                }
            }
        }
        return *this;
    }

private:
    friend class ::ruvia::validator;
    template <typename>
    friend class validation_field;

    template <typename segment_type>
    validation_field(validator& out, const value_type* input, const model_path& parent, segment_type segment) noexcept :
        out_(out),
        input_(input),
        path_(parent, segment) {}

    template <typename item_type, typename segment_type, typename visitor_type>
    void visit_item(const item_type& item, segment_type segment, visitor_type& visit) {
        if constexpr (is_optional_v<item_type>) {
            if (item) {
                visit_item(*item, segment, visit);
            }
        } else {
            validation_field<item_type> child(out_, std::addressof(item), path_, segment);
            visit(child);
        }
    }

    validation_field& check(bool accepted, std::string_view code, std::string_view message) {
        return accepted ? *this : error(code, message);
    }

    [[nodiscard]] std::size_t size() const noexcept {
        if constexpr (text) {
            return model_text_view(*input_).size();
        } else {
            return model_size(*input_);
        }
    }

    [[nodiscard]] std::size_t chars() {
        if (characters_ == std::string_view::npos) {
            characters_ = utf8_codepoint_count(model_text_view(*input_));
        }
        return characters_;
    }

    [[nodiscard]] decltype(auto) comparable() const {
        if constexpr (sized) {
            return size();
        } else {
            return *input_;
        }
    }

    validator& out_;
    const value_type* input_;
    model_path path_;
    std::size_t characters_ = std::string_view::npos;
};

}  // namespace detail

template <typename value_type>
auto validator::value(const value_type& input, std::string_view field) & {
    if constexpr (detail::is_optional_v<value_type>) {
        return detail::validation_field<typename value_type::value_type>(*this, input ? std::addressof(*input) : nullptr, *prefix_, field);
    } else if constexpr (std::is_pointer_v<value_type>) {
        return detail::validation_field<std::remove_cv_t<std::remove_pointer_t<value_type>>>(*this, input, *prefix_, field);
    } else {
        return detail::validation_field<value_type>(*this, std::addressof(input), *prefix_, field);
    }
}

}  // namespace ruvia
