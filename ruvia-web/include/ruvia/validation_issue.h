#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <tl/expected.hpp>

#include "ruvia/borrowed_text.h"
#include "ruvia/utf8.h"

namespace ruvia {

inline constexpr std::size_t max_validation_text_bytes = 1024;

struct validation_issue_options final {
    borrowed_text field_{};
    borrowed_text code_{};
    borrowed_text message_{};
};

class validation_issue final {
public:
    explicit validation_issue(validation_issue_options options) :
        field_(utf8_prefix(options.field_, max_validation_text_bytes)),
        code_(utf8_prefix(options.code_, max_validation_text_bytes)),
        message_(utf8_prefix(options.message_, max_validation_text_bytes)) {}

    validation_issue(const validation_issue&) = default;
    validation_issue(validation_issue&&) noexcept = default;

    validation_issue& operator=(const validation_issue& other) {
        if (this != &other) {
            validation_issue candidate(other);
            swap(candidate);
        }
        return *this;
    }

    validation_issue& operator=(validation_issue&& other) noexcept {
        if (this != &other) {
            swap(other);
            other.field_.clear();
            other.code_.clear();
            other.message_.clear();
        }
        return *this;
    }

    [[nodiscard]] std::string_view field() const& noexcept RUVIA_LIFETIMEBOUND {
        return field_;
    }
    std::string_view field() const&& = delete;

    [[nodiscard]] std::string_view code() const& noexcept RUVIA_LIFETIMEBOUND {
        return code_;
    }
    std::string_view code() const&& = delete;

    [[nodiscard]] std::string_view message() const& noexcept RUVIA_LIFETIMEBOUND {
        return message_;
    }
    std::string_view message() const&& = delete;

    [[nodiscard]] friend bool operator==(const validation_issue&, const validation_issue&) noexcept = default;

private:
    void swap(validation_issue& other) noexcept {
        field_.swap(other.field_);
        code_.swap(other.code_);
        message_.swap(other.message_);
    }

    std::string field_;
    std::string code_;
    std::string message_;
};

using borrowed_validation_issues = borrowed_span<validation_issue>;

struct model_parse_limits final {
    std::size_t max_array_elements_{64 * 1024};
    std::size_t max_representation_bytes_{16 * 1024 * 1024};
    std::size_t max_scanned_tokens_{512 * 1024};
    bool reject_unknown_fields_{false};

    [[nodiscard]] friend constexpr bool operator==(const model_parse_limits&, const model_parse_limits&) noexcept = default;
};

struct json_parse_options final {
    model_parse_limits limits_{};
    // Reject duplicate decoded member names at any depth in dynamic JSON,
    // including json_value/json_object fields extracted from a looser token.
    bool reject_duplicate_keys_{false};
    // Opt-in safe scalar coercion between string, bool, and numbers during JSON
    // model parsing (invalid conversions still fail with invalid_type).
    bool coerce_scalars_{false};

    [[nodiscard]] friend constexpr bool operator==(const json_parse_options&, const json_parse_options&) noexcept = default;
};

struct form_parse_options final {
    model_parse_limits limits_{};
    // Opt-in qs/PHP/Express bracket-notation decoding for URL-encoded forms and
    // query fields (e.g. `filter[0][key]=email`, `ids[]=1`, `tls[sni]=a.com`).
    bool bracket_notation_{false};

    [[nodiscard]] friend constexpr bool operator==(const form_parse_options&, const form_parse_options&) noexcept = default;
};

struct body_parse_options final {
    model_parse_limits limits_{};
    bool reject_duplicate_keys_{false};
    bool coerce_scalars_{false};
    bool bracket_notation_{false};

    [[nodiscard]] constexpr json_parse_options json_options() const noexcept {
        return {.limits_ = limits_, .reject_duplicate_keys_ = reject_duplicate_keys_, .coerce_scalars_ = coerce_scalars_};
    }

    [[nodiscard]] constexpr form_parse_options form_options() const noexcept {
        return {.limits_ = limits_, .bracket_notation_ = bracket_notation_};
    }

    [[nodiscard]] friend constexpr bool operator==(const body_parse_options&, const body_parse_options&) noexcept = default;
};

class model_parse_error final {
public:
    enum class code_type : std::uint8_t {
        invalid_format,
        validation_failed,
    };

    explicit model_parse_error(code_type code, std::string_view message, std::vector<validation_issue> issues = {});
    model_parse_error(const model_parse_error&) = default;
    model_parse_error& operator=(const model_parse_error&) = default;
    model_parse_error(model_parse_error&&) noexcept = default;
    model_parse_error& operator=(model_parse_error&&) noexcept = default;

    [[nodiscard]] code_type code() const noexcept {
        return code_;
    }
    [[nodiscard]] std::string_view message() const& noexcept RUVIA_LIFETIMEBOUND {
        return message_;
    }
    std::string_view message() const&& = delete;
    [[nodiscard]] const std::vector<validation_issue>& issues() const& noexcept RUVIA_LIFETIMEBOUND {
        return issues_;
    }
    const std::vector<validation_issue>& issues() const&& = delete;
    [[nodiscard]] std::string take_message() && noexcept;
    [[nodiscard]] std::vector<validation_issue> take_issues() && noexcept;

private:
    code_type code_;
    std::string message_;
    std::vector<validation_issue> issues_;
};

template <typename t_type>
struct json_model_codec;

template <typename t_type>
struct form_model_codec;

template <typename t_type>
concept json_serializable =
    requires(const std::remove_cvref_t<t_type>& value) {
        { json_model_codec<std::remove_cvref_t<t_type>>::serialize(value) } -> std::same_as<std::string>;
    } ||
    requires(const std::remove_cvref_t<t_type>& value) {
        { to_json(value) } -> std::same_as<std::string>;
    };

template <typename t_type>
concept json_parsable = std::same_as<t_type, std::remove_cvref_t<t_type>> && requires(std::string_view text) {
    { json_model_codec<t_type>::parse(text) } -> std::same_as<tl::expected<t_type, model_parse_error>>;
};

template <typename t_type>
concept form_serializable =
    requires(const std::remove_cvref_t<t_type>& value) {
        { form_model_codec<std::remove_cvref_t<t_type>>::serialize(value) } -> std::same_as<std::string>;
    } ||
    requires(const std::remove_cvref_t<t_type>& value) {
        { to_form(value) } -> std::same_as<std::string>;
    };

namespace detail {

template <json_serializable value_type>
[[nodiscard]] std::string serialize_json_value(const value_type& value) {
    using raw_type = std::remove_cvref_t<value_type>;
    if constexpr (requires(const raw_type& v) {
                      { json_model_codec<raw_type>::serialize(v) } -> std::same_as<std::string>;
                  }) {
        return json_model_codec<raw_type>::serialize(value);
    } else {
        return to_json(value);
    }
}

template <form_serializable value_type>
[[nodiscard]] std::string serialize_form_value(const value_type& value) {
    using raw_type = std::remove_cvref_t<value_type>;
    if constexpr (requires(const raw_type& v) {
                      { form_model_codec<raw_type>::serialize(v) } -> std::same_as<std::string>;
                  }) {
        return form_model_codec<raw_type>::serialize(value);
    } else {
        return to_form(value);
    }
}

void validate_model_parse_limits(const model_parse_limits& limits);

[[nodiscard]] constexpr const model_parse_limits& extract_parse_limits(const model_parse_limits& limits) noexcept {
    return limits;
}
[[nodiscard]] constexpr const model_parse_limits& extract_parse_limits(const json_parse_options& options) noexcept {
    return options.limits_;
}
[[nodiscard]] constexpr const model_parse_limits& extract_parse_limits(const form_parse_options& options) noexcept {
    return options.limits_;
}
[[nodiscard]] constexpr const model_parse_limits& extract_parse_limits(const body_parse_options& options) noexcept {
    return options.limits_;
}

template <json_parsable value_type>
[[nodiscard]] tl::expected<value_type, model_parse_error> parse_json_value_with_options(std::string_view text, json_parse_options options = {}) {
    if constexpr (requires {
                      { json_model_codec<value_type>::parse(text, options) } -> std::same_as<tl::expected<value_type, model_parse_error>>;
                  }) {
        return json_model_codec<value_type>::parse(text, options);
    } else {
        validate_model_parse_limits(options.limits_);
        return json_model_codec<value_type>::parse(text);
    }
}

class model_path final {
public:
    constexpr model_path() noexcept = default;

    constexpr model_path(const model_path& parent, std::string_view field) noexcept :
        parent_(&parent),
        field_(field) {}

    constexpr model_path(const model_path& parent, std::size_t index) noexcept :
        parent_(&parent),
        index_(index),
        indexed_(true) {}

    model_path(const model_path&) = delete;
    model_path& operator=(const model_path&) = delete;

    [[nodiscard]] constexpr std::optional<std::string_view> single_field() const noexcept {
        if (parent_ != nullptr && parent_->parent_ == nullptr && !indexed_) {
            return field_;
        }
        return std::nullopt;
    }

    [[nodiscard]] constexpr std::size_t size_hint() const noexcept {
        if (parent_ == nullptr) {
            return 0;
        }
        const auto parent_size = parent_->size_hint();
        if (indexed_) {
            return parent_size + 2U + index_decimal_size(index_);
        }
        if (field_.empty()) {
            return parent_size;
        }
        return parent_size + (parent_size == 0 ? 0U : 1U) + field_.size();
    }

    // Renders at most buffer.size() bytes; the last code point may be partial.
    [[nodiscard]] std::string_view render_to(std::span<char> buffer RUVIA_LIFETIMEBOUND) const noexcept;
    void render(std::string& output) const;
    [[nodiscard]] validation_issue make_issue(std::string_view code, std::string_view message) const;

private:
    [[nodiscard]] static constexpr std::size_t index_decimal_size(std::size_t value) noexcept {
        std::size_t digits = 1;
        while (value >= 10) {
            value /= 10;
            ++digits;
        }
        return digits;
    }

    void append_to_buffer(std::span<char> buffer, std::size_t& length) const noexcept;

    const model_path* parent_{nullptr};
    std::string_view field_{};
    std::size_t index_{0};
    bool indexed_{false};
};

}  // namespace detail

}  // namespace ruvia
