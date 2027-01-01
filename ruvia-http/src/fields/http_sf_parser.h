#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "ruvia/http_header_views.h"

namespace ruvia::detail {

struct http_sf_value final {
    enum class kind_type : std::uint8_t { other,
        boolean,
        integer,
        decimal,
        byte_sequence,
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

    [[nodiscard]] bool is_text() const noexcept {
        return kind_ == kind_type::string || kind_ == kind_type::token;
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

// RFC 9651 §§3.1.2, 3.2: keys are unique in each generated map.
// Borrow only the occupied prefix; never initialize an entire maximum-size
// dictionary for the common single-member case.
template <std::size_t capacity>
class http_sf_keys final {
public:
    [[nodiscard]] bool add(std::string_view key) noexcept {
        if (key.empty() || count_ == capacity) {
            return false;
        }
        keys_[count_++] = {key.data(), key.size()};
        return true;
    }

    [[nodiscard]] bool unique() noexcept {
        if (count_ < 2) {
            return true;
        }
        const auto active = std::span(keys_).first(count_);
        std::ranges::sort(active, {}, &key_ref::text);
        return std::ranges::adjacent_find(active, {}, &key_ref::text) == active.end();
    }

private:
    struct key_ref final {
        const char* data_;
        std::size_t size_;

        [[nodiscard]] std::string_view text() const noexcept {
            return {data_, size_};
        }
    };

    std::array<key_ref, capacity> keys_;
    std::size_t count_{0};
};

// Internal RFC 9651 structured field scanner.
class http_sf_parser final {
public:
    enum class parameter_types { any,
        text };
    enum class mode : std::uint8_t { recipient,
        generate_rfc8941,
        generate_rfc9651 };
    explicit http_sf_parser(std::string_view text, mode input_mode = mode::recipient) noexcept :
        remaining_(text),
        mode_(input_mode) {}
    http_sf_parser(const http_header_range_view& headers, std::string_view field_name) noexcept;

    [[nodiscard]] bool empty() const noexcept {
        return remaining_.empty();
    }
    [[nodiscard]] char peek() const noexcept {
        return remaining_.front();
    }
    void spaces() noexcept;
    [[nodiscard]] bool finish_member() noexcept;
    [[nodiscard]] std::optional<bool> boolean_item() noexcept;
    [[nodiscard]] bool item(http_sf_value& value, bool retain_text = false);
    [[nodiscard]] bool parameters(parameter_types types = parameter_types::any);
    // Read the key first so callers can retain text only for selected members.
    [[nodiscard]] std::string_view key() noexcept;
    [[nodiscard]] bool dictionary_value(http_sf_value& value, bool retain_text = false);

    // RFC 9651 §§3.1.1, 3.1.2, 3.2: each container has its own limit.
    static constexpr std::size_t max_dictionary_members = 1024;

private:
    static constexpr std::size_t max_inner_list_members_ = 256;
    static constexpr std::size_t max_parameters_ = 256;

    [[nodiscard]] bool consume(char ch) noexcept;
    void ows() noexcept;
    void advance() noexcept;
    void advance_contiguous(std::size_t count) noexcept;
    [[nodiscard]] bool select_next(std::string_view& value) noexcept;
    void normalize() noexcept;
    [[nodiscard]] std::string_view read_key() noexcept;
    [[nodiscard]] bool member(http_sf_value& value, bool retain_text);
    [[nodiscard]] bool parse_string(http_sf_value& value, bool retain_text);
    [[nodiscard]] bool parse_byte_sequence(std::string_view& unpadded) noexcept;
    [[nodiscard]] bool parse_number_or_date(http_sf_value& value, bool is_date) noexcept;
    [[nodiscard]] bool parse_token(http_sf_value& value, bool retain_text) noexcept;
    [[nodiscard]] bool parse_display_string() noexcept;

    http_header_range_view::iterator next_{};
    http_header_range_view::iterator last_{};
    std::string_view field_name_{};
    std::string_view remaining_{};
    std::string_view pending_{};
    std::size_t dictionary_members_{0};
    mode mode_{mode::recipient};
    bool separator_{false};
};

}  // namespace ruvia::detail
