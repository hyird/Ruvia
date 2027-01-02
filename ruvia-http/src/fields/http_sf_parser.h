#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>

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

    [[nodiscard]] static http_sf_value make_boolean(bool value) noexcept {
        http_sf_value out;
        out.kind_ = kind_type::boolean;
        out.bool_ = value;
        return out;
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
        if (count_ == 2) {
            return keys_[0].text() != keys_[1].text();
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
    enum class mode : std::uint8_t { recipient,
        generate_rfc8941,
        generate_text_list };  // RFC 10008 §3: String or Token, including parameter values.
    explicit http_sf_parser(std::string_view text, mode input_mode = mode::recipient) noexcept :
        remaining_(text),
        mode_(input_mode) {}
    http_sf_parser(const http_header_range_view& headers, std::string_view field_name) noexcept;

    [[nodiscard]] bool absent() const noexcept {
        return absent_;
    }
    [[nodiscard]] bool empty() const noexcept {
        return remaining_.empty();
    }
    [[nodiscard]] char peek() const noexcept {
        return remaining_.front();
    }
    void spaces() noexcept;
    [[nodiscard]] bool finish_member() noexcept;
    [[nodiscard]] std::optional<bool> boolean_item() noexcept;
    [[nodiscard]] bool item(http_sf_value& value) noexcept;
    // Generated values occupy one contiguous line. Pass their wire spelling
    // (including String quotes) to the field-specific parameter grammar.
    template <typename validator = std::nullptr_t>
    [[nodiscard]] bool parameters(validator validate = nullptr) noexcept {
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
                const auto start = remaining_;
                http_sf_value parameter;
                if (!item(parameter) || (mode_ != mode::recipient && parameter.boolean() == true)) {
                    return false;
                }
                if constexpr (!std::is_same_v<validator, std::nullptr_t>) {
                    if (!validate(key, start.substr(0, start.size() - remaining_.size()))) {
                        return false;
                    }
                }
            } else if (mode_ == mode::generate_text_list) {
                return false;  // A bare parameter denotes Boolean true.
            }
        } while (consume(';'));
        return mode_ == mode::recipient || keys.unique();
    }
    [[nodiscard]] std::string_view key() noexcept;
    [[nodiscard]] bool dictionary_value(http_sf_value& value) noexcept;

    // Only a direct String member contributes chunks, never its parameters
    // or an Inner List. Field-line joins are part of the String.
    [[nodiscard]] bool dictionary_value(http_sf_value& value, auto visit_string_chunk) noexcept {
        if (!remaining_.starts_with("=\"")) {
            return dictionary_value(value);
        }
        advance(2);
        return parse_string(value, visit_string_chunk) && parameters() && finish_member();
    }

    // RFC 9651 §§3.1.1, 3.1.2, 3.2: each container has its own limit.
    static constexpr std::size_t max_dictionary_members = 1024;

private:
    static constexpr std::size_t max_inner_list_members_ = 256;
    static constexpr std::size_t max_parameters_ = 256;

    [[nodiscard]] bool consume(char ch) noexcept;
    void ows() noexcept;
    void advance(std::size_t count = 1) noexcept;
    [[nodiscard]] bool select_next(std::string_view& value) noexcept;
    void normalize() noexcept;
    [[nodiscard]] std::string_view read_key() noexcept;
    [[nodiscard]] bool member(http_sf_value& value) noexcept;
    enum class string_status { invalid,
        more,
        complete };
    [[nodiscard]] string_status string_chunk(http_sf_value& value) noexcept;
    [[nodiscard]] bool parse_string(http_sf_value& value, auto visit) noexcept {
        value = {};
        value.kind_ = http_sf_value::kind_type::string;
        for (;;) {
            const auto status = string_chunk(value);
            if (status == string_status::invalid) {
                return false;
            }
            visit(value.borrowed_);
            if (status == string_status::complete) {
                return true;
            }
        }
    }
    [[nodiscard]] bool parse_byte_sequence(std::string_view& unpadded) noexcept;
    [[nodiscard]] bool parse_number_or_date(http_sf_value& value, bool is_date) noexcept;
    [[nodiscard]] bool parse_token(http_sf_value& value) noexcept;
    [[nodiscard]] bool parse_display_string() noexcept;

    http_header_range_view::iterator next_{};
    http_header_range_view::iterator last_{};
    std::string_view field_name_{};
    std::string_view remaining_{};
    std::string_view pending_{};
    std::size_t dictionary_members_{0};
    mode mode_{mode::recipient};
    bool absent_{false};
};

}  // namespace ruvia::detail
