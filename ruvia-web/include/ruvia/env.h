#pragma once

#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>

#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/timeout_duration.h"

namespace ruvia {
namespace detail {

struct env_state;
struct env_access;

}  // namespace detail

enum class dotenv_existing_variable_policy : std::uint8_t {
    preserve,
    override,
};

enum class dotenv_missing_file_policy : std::uint8_t {
    ignore,
    require,
};

// A dotenv file is parsed completely before any variable is applied, so a
// rejected file changes nothing. Malformed entries throw std::invalid_argument
// naming "<path>:<line>". Within double quotes only \n, \r, \t, \" and \\ are
// escapes; as in POSIX sh, a backslash before any other character is kept
// together with that character ("\q" yields \q). Assigning one name twice in
// the same file is rejected as a duplicate variable name: the existing-variable
// policy only arbitrates against variables from earlier loads. Values must be
// well-formed UTF-8; an encoding error rejects the complete file before commit.
struct dotenv_options final {
    dotenv_existing_variable_policy existing_variables_{dotenv_existing_variable_policy::preserve};
    dotenv_missing_file_policy missing_file_{dotenv_missing_file_policy::ignore};
};

class env final {
public:
    env();
    ~env();

    // Captures an immutable hash snapshot of the current process environment.
    // Call once during single-threaded startup; reads afterward never touch
    // process-global environment APIs such as std::getenv().
    [[nodiscard]] static env from_process();

    // Builds an immutable snapshot merging real process environment variables
    // with the .env file so process env > .env > caller defaults (unless
    // options.existing_variables_ explicitly chooses override).
    [[nodiscard]] static env load(dotenv_options options = {});
    [[nodiscard]] static env load(const std::filesystem::path& path, dotenv_options options = {});

    // Captures real process environment variables into this snapshot.
    env& load_process(dotenv_existing_variable_policy policy = dotenv_existing_variable_policy::override) & RUVIA_LIFETIMEBOUND;

    // Sets one explicit entry in the snapshot (replaces the immutable map).
    env& set(std::string_view name, std::string_view value, dotenv_existing_variable_policy policy = dotenv_existing_variable_policy::override) & RUVIA_LIFETIMEBOUND;

    // Loads into this instance only, never into the process environment.
    // The default file is beside the executable. Successful loads may
    // invalidate get() views; malformed files leave the prior state intact.
    env& load_dotenv(dotenv_options options = {}) & RUVIA_LIFETIMEBOUND;
    env& load_dotenv(const std::filesystem::path& path, dotenv_options options = {}) & RUVIA_LIFETIMEBOUND;

    env(const env&) = delete;
    env& operator=(const env&) = delete;
    env(env&&) noexcept;
    env& operator=(env&&) noexcept;

    [[nodiscard]] std::optional<std::string_view> get(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::optional<std::string_view> get(std::string_view) const&& = delete;

    // Typed lookup distinguishes an absent variable from a malformed one:
    // absence returns nullopt, while a present value that cannot be parsed as
    // T throws std::invalid_argument. Falling back with value_or() is
    // therefore safe for optional deployment settings, but cannot hide a
    // misspelled port, limit, or boolean in the environment -- which is the
    // point: a typo in a deployment variable should stop startup, not silently
    // select the default.
    template <typename t_type>
        requires std::same_as<std::remove_cvref_t<t_type>, std::string_view>
    [[nodiscard]] std::optional<std::remove_cvref_t<t_type>> get(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND;
    template <typename t_type>
        requires(!std::same_as<std::remove_cvref_t<t_type>, std::string_view>)
    [[nodiscard]] std::optional<std::remove_cvref_t<t_type>> get(std::string_view name) const&;
    template <typename t_type>
    [[nodiscard]] std::optional<std::remove_cvref_t<t_type>> get(std::string_view) const&& = delete;

    [[nodiscard]] bool loaded() const noexcept;
    [[nodiscard]] std::size_t size() const noexcept;
    [[nodiscard]] bool empty() const noexcept {
        return size() == 0;
    }

    // Parses a human-readable duration literal ("500ms", "30s", "5m", "2h",
    // "7d") into milliseconds. Rejects empty, negative, fractional, unknown
    // unit, or overflowing inputs with std::nullopt.
    [[nodiscard]] static std::optional<std::chrono::milliseconds> parse_duration_ms(std::string_view value) noexcept;

private:
    [[nodiscard]] static std::optional<bool> parse_bool_value(std::string_view value) noexcept;

    template <typename t_type>
    [[nodiscard]] std::optional<std::remove_cvref_t<t_type>> get_parsed(std::string_view name) const&;

    template <typename t_type>
    [[nodiscard]] static std::optional<std::remove_cvref_t<t_type>> parse_typed_value(std::string_view value) noexcept;

    template <typename>
    static constexpr bool unsupported_typed_env_value = false;

    friend struct detail::env_access;
    friend class const_worker_services;

    // The immutable fallback for hosts without an environment needs no state.
    explicit env(std::nullopt_t) noexcept;

    std::unique_ptr<detail::env_state> state_;
};

template <typename t_type>
    requires std::same_as<std::remove_cvref_t<t_type>, std::string_view>
std::optional<std::remove_cvref_t<t_type>> env::get(std::string_view name) const& noexcept {
    return get(name);
}

template <typename t_type>
    requires(!std::same_as<std::remove_cvref_t<t_type>, std::string_view>)
std::optional<std::remove_cvref_t<t_type>> env::get(std::string_view name) const& {
    return get_parsed<t_type>(name);
}

template <typename t_type>
std::optional<std::remove_cvref_t<t_type>> env::get_parsed(std::string_view name) const& {
    const auto value = get(name);
    if (!value.has_value()) {
        return std::nullopt;
    }
    auto parsed_value = parse_typed_value<t_type>(*value);
    if (!parsed_value.has_value()) {
        throw std::invalid_argument("invalid value for environment variable '" + std::string(name) + "'");
    }
    return parsed_value;
}

template <typename t_type>
std::optional<std::remove_cvref_t<t_type>> env::parse_typed_value(std::string_view value) noexcept {
    using value_type = std::remove_cvref_t<t_type>;

    if constexpr (std::is_same_v<value_type, std::string_view>) {
        return value;
    } else if constexpr (std::is_same_v<value_type, bool>) {
        return parse_bool_value(value);
    } else if constexpr (detail::parsed_integer<value_type>) {
        return parse_integer<value_type>(value);
    } else if constexpr (std::is_floating_point_v<value_type>) {
        return parse_finite_float<value_type>(value);
    } else if constexpr (std::is_same_v<value_type, std::chrono::milliseconds>) {
        return parse_duration_ms(value);
    } else if constexpr (std::is_same_v<value_type, std::chrono::seconds>) {
        const auto ms = parse_duration_ms(value);
        if (!ms.has_value() || ms->count() % 1000 != 0) {
            return std::nullopt;
        }
        return std::chrono::duration_cast<std::chrono::seconds>(*ms);
    } else if constexpr (std::is_same_v<value_type, timeout_duration>) {
        const auto ms = parse_duration_ms(value);
        if (!ms.has_value() || ms->count() <= 0) {
            return std::nullopt;
        }
        return timeout_duration(*ms);
    } else {
        static_assert(unsupported_typed_env_value<value_type>, "env::get<T>() supports string_view, bool, integral, floating-point, std::chrono::milliseconds, std::chrono::seconds, and timeout_duration values");
    }
}

}  // namespace ruvia
