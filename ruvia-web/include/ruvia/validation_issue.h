#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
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

struct model_parse_options final {
    std::size_t max_array_elements_{64 * 1024};
    std::size_t max_representation_bytes_{16 * 1024 * 1024};
    std::size_t max_scanned_tokens_{512 * 1024};
    bool reject_unknown_fields_{false};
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
    std::string take_message() & = delete;
    [[nodiscard]] std::vector<validation_issue> take_issues() && noexcept;
    std::vector<validation_issue> take_issues() & = delete;

private:
    code_type code_;
    std::string message_;
    std::vector<validation_issue> issues_;
};

template <typename t_type>
struct json_model_codec;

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

}  // namespace ruvia
