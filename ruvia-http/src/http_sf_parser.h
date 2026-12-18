#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "ruvia/http_header_views.h"

namespace ruvia::detail {

struct http_sf_value final {
    enum class kind_type : std::uint8_t { other,
        boolean,
        integer,
        token,
        string };

    kind_type kind_{kind_type::other};
    bool bool_{false};
    bool has_escapes_{false};
    std::int64_t int_{0};
    std::string_view borrowed_{};
    std::string owned_{};

    [[nodiscard]] static http_sf_value make_boolean(bool value) noexcept {
        http_sf_value out;
        out.kind_ = kind_type::boolean;
        out.bool_ = value;
        return out;
    }

    [[nodiscard]] std::string_view text() const noexcept {
        return owned_.empty() ? borrowed_ : std::string_view(owned_);
    }

    [[nodiscard]] std::optional<bool> boolean() const noexcept {
        return kind_ == kind_type::boolean ? std::optional<bool>(bool_) : std::nullopt;
    }

    [[nodiscard]] std::optional<std::int64_t> integer() const noexcept {
        return kind_ == kind_type::integer ? std::optional<std::int64_t>(int_) : std::nullopt;
    }
};

// Internal RFC 9651 structured field scanner for Capsule-Protocol, Priority,
// and Targeted Cache-Control.
class http_sf_parser final {
public:
    explicit http_sf_parser(std::string_view text) noexcept :
        remaining_(text) {}
    http_sf_parser(const http_header_range_view& headers, std::string_view field_name) noexcept;

    [[nodiscard]] bool empty() const noexcept {
        return remaining_.empty();
    }
    [[nodiscard]] char peek() const noexcept {
        return remaining_.front();
    }
    [[nodiscard]] bool consume(char ch) noexcept;
    void spaces() noexcept;
    void ows() noexcept;
    [[nodiscard]] std::string_view key() noexcept;
    [[nodiscard]] bool item(http_sf_value& value, bool retain_text = false);
    [[nodiscard]] bool parameters();
    [[nodiscard]] bool member(http_sf_value& value, bool retain_text = false);

private:
    static constexpr std::size_t max_members_ = 256;
    static constexpr std::size_t max_parameters_ = 64;

    void advance() noexcept;
    void advance_contiguous(std::size_t count) noexcept;
    [[nodiscard]] bool select_next(std::string_view& value) noexcept;
    void normalize() noexcept;
    [[nodiscard]] bool consume_member() noexcept;
    [[nodiscard]] std::string_view read_key() noexcept;
    [[nodiscard]] bool parse_item(http_sf_value& value, bool retain_text, bool count_member);
    [[nodiscard]] bool parse_string(http_sf_value& value, bool retain_text);
    [[nodiscard]] bool parse_byte_sequence() noexcept;
    [[nodiscard]] bool parse_number_or_date(http_sf_value& value, bool is_date) noexcept;
    [[nodiscard]] bool parse_token(http_sf_value& value, bool retain_text) noexcept;
    [[nodiscard]] bool parse_display_string() noexcept;

    http_header_range_view::iterator next_{};
    http_header_range_view::iterator last_{};
    std::string_view field_name_{};
    std::string_view remaining_{};
    std::string_view pending_{};
    std::size_t member_count_{0};
    std::size_t parameter_count_{0};
    bool separator_{false};
    bool pending_dict_member_{false};
};

}  // namespace ruvia::detail
