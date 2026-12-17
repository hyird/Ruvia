#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/http_header_views.h"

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

    [[nodiscard]] std::string_view text() const& noexcept RUVIA_LIFETIMEBOUND;
    std::string_view text() const&& = delete;

    [[nodiscard]] std::string take_text() &&;

    // Copy-on-unescape for sf-string: borrows text() directly when no backslash
    // escapes are present, otherwise unescapes into caller-supplied `storage`.
    [[nodiscard]] std::string_view unescape(std::string& storage RUVIA_LIFETIMEBOUND) const& RUVIA_LIFETIMEBOUND;
    std::string_view unescape(std::string&) const&& = delete;

    [[nodiscard]] std::string unescaped_string() const;

    [[nodiscard]] byte_view bytes() const& noexcept RUVIA_LIFETIMEBOUND;
    byte_view bytes() const&& = delete;

    [[nodiscard]] std::vector<std::byte> take_bytes() && noexcept;

    friend bool operator==(const http_structured_item& lhs, const http_structured_item& rhs) noexcept;

private:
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

[[nodiscard]] bool operator==(const http_structured_item& lhs, const http_structured_item& rhs) noexcept;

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

class http_structured_header_input final {
public:
    http_structured_header_input(http_header_range_view::iterator first, http_header_range_view::iterator last, std::string_view field_name) noexcept;
    http_structured_header_input(const http_header_range_view& headers, std::string_view field_name) noexcept;

    template <std::contiguous_iterator iterator_type>
        requires http_header_field<std::iter_reference_t<iterator_type>>
    http_structured_header_input(iterator_type first, iterator_type last, std::string_view field_name) noexcept :
        http_structured_header_input(http_header_range_view(std::span(first, last)), field_name) {}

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
    void advance() noexcept;

private:
    friend class http_structured_parser;

    [[nodiscard]] bool select_next(std::string_view& value) noexcept;
    void normalize() noexcept;
    void advance_contiguous(std::size_t count) noexcept;

    http_header_range_view::iterator next_;
    http_header_range_view::iterator last_;
    std::string_view field_name_;
    std::string_view remaining_;
    std::string_view pending_;
    bool separator_{false};
};

class http_structured_parser final {
public:
    explicit http_structured_parser(http_structured_text_input input, http_structured_parser_options options = {});
    explicit http_structured_parser(http_structured_header_input input, http_structured_parser_options options = {});

    [[nodiscard]] bool empty() const noexcept;
    [[nodiscard]] char peek() const noexcept;
    [[nodiscard]] std::size_t member_count() const noexcept {
        return member_count_;
    }
    [[nodiscard]] std::size_t parameter_count() const noexcept {
        return parameter_count_;
    }
    [[nodiscard]] bool budget_exceeded() const noexcept {
        return budget_exceeded_;
    }
    [[nodiscard]] bool consume(char ch) noexcept;
    void spaces() noexcept;
    void ows() noexcept;
    [[nodiscard]] std::string_view key() noexcept RUVIA_LIFETIMEBOUND;

    // Strings retain their backslash escapes; Display Strings retain decoded UTF-8.
    // Passing false validates and classifies without retaining text or bytes.
    [[nodiscard]] bool item(http_structured_item& value, bool retain_text = true);

    [[nodiscard]] bool parameters();

    // Visitors are borrowed synchronously. Each distinct key is delivered by
    // value with its final read-only item; a false result stops delivery.
    template <typename visitor_type>
        requires std::invocable<visitor_type&, std::string_view, const http_structured_item&>
    [[nodiscard]] bool parameters(visitor_type&& visitor, bool retain_text = true) {
        using ref_type = std::remove_reference_t<visitor_type>;
        return parse_parameters(
            const_cast<void*>(static_cast<const void*>(std::addressof(visitor))),
            [](void* context, std::string_view key_value, const http_structured_item& item_value) -> bool {
            return invoke_visitor(*static_cast<ref_type*>(context), std::string_view{key_value}, item_value);
        },
            retain_text);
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

    [[nodiscard]] bool member(http_structured_item& value, bool retain_text = true);

private:
    using input_type = std::variant<http_structured_text_input, http_structured_header_input>;
    using parameter_type = std::pair<std::string_view, http_structured_item>;
    using parameter_visitor_fn = bool (*)(void*, std::string_view, const http_structured_item&);
    using element_visitor_fn = bool (*)(void*, const http_structured_item&, http_structured_parser&);

    explicit http_structured_parser(input_type input, http_structured_parser_options options);

    template <typename visitor_type, typename... argument_types>
    [[nodiscard]] static bool invoke_visitor(visitor_type& visitor, argument_types&&... args) {
        if constexpr (std::convertible_to<std::invoke_result_t<visitor_type&, argument_types...>, bool>) {
            return static_cast<bool>(visitor(std::forward<argument_types>(args)...));
        } else {
            visitor(std::forward<argument_types>(args)...);
            return true;
        }
    }

    template <typename element_visitor_type>
    [[nodiscard]] bool inner_list_elements(element_visitor_type&& on_element, bool retain_text) {
        using ref_type = std::remove_reference_t<element_visitor_type>;
        return parse_inner_list_elements(
            const_cast<void*>(static_cast<const void*>(std::addressof(on_element))),
            [](void* context, const http_structured_item& element, http_structured_parser& self) -> bool {
            auto& visitor = *static_cast<ref_type*>(context);
            if constexpr (std::invocable<ref_type&, const http_structured_item&, http_structured_parser&>) {
                return invoke_visitor(visitor, element, self);
            } else {
                return self.parameters() && invoke_visitor(visitor, element);
            }
        },
            retain_text);
    }

    [[nodiscard]] const char* input_data() const noexcept;
    [[nodiscard]] std::size_t input_contiguous_size() const noexcept;
    void input_advance() noexcept;
    void input_advance_contiguous(std::size_t count) noexcept;
    [[nodiscard]] bool can_consume_member() noexcept;
    [[nodiscard]] bool consume_member() noexcept;
    [[nodiscard]] bool read_parameter(parameter_type& param, bool retain_text);
    [[nodiscard]] std::string_view read_key() noexcept;
    [[nodiscard]] bool parse_item(http_structured_item& value, bool retain_text, bool count_member);
    [[nodiscard]] bool parse_boolean(http_structured_item& value) noexcept;
    [[nodiscard]] bool parse_string(http_structured_item& value, bool retain_text);
    [[nodiscard]] bool parse_byte_sequence(http_structured_item& value, bool retain_text);
    [[nodiscard]] bool parse_number_or_date(http_structured_item& value, bool is_date) noexcept;
    [[nodiscard]] bool parse_token(http_structured_item& value, bool retain_text) noexcept;
    [[nodiscard]] bool parse_display_string(http_structured_item& value, bool retain_text);
    [[nodiscard]] bool parse_parameters(void* context, parameter_visitor_fn visitor, bool retain_text);
    [[nodiscard]] bool parse_inner_list_elements(void* context, element_visitor_fn visitor, bool retain_text);

    input_type input_;
    http_structured_parser_options options_{};
    std::size_t member_count_{0};
    std::size_t parameter_count_{0};
    bool pending_dictionary_member_{false};
    bool budget_exceeded_{false};
};

}  // namespace ruvia
