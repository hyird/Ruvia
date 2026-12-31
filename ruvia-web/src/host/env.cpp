#include "ruvia/env.h"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <istream>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <cwchar>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#if defined(__APPLE__)
#include <crt_externs.h>
#endif
#endif

#include "ruvia/borrowed_text.h"
#include "ruvia/function_ref.h"
#include "ruvia/utf8.h"

#if !defined(_WIN32) && !defined(__APPLE__)
extern "C" char** environ;
#endif

namespace ruvia::detail {

struct env_variable final {
    std::string name_;
    std::string value_;
};

struct env_string_hash final {
    using is_transparent = void;

    [[nodiscard]] std::size_t operator()(std::string_view text) const noexcept {
        return std::hash<std::string_view>{}(text);
    }
};

// Immutable once published through shared_ptr<const env_map_type>.
using env_map_type = std::unordered_map<std::string, std::string, env_string_hash, std::equal_to<>>;
using env_snapshot = std::shared_ptr<const env_map_type>;

struct env_state final {
    // A null snapshot represents no entries, even after a successful empty load.
    env_snapshot variables_;
    bool loaded_{false};
};

namespace {
struct dotenv_entries final {
    std::vector<env_variable> values_;
};

[[nodiscard]] dotenv_entries read_dotenv_entries(std::istream& input, const std::filesystem::path& path);
[[nodiscard]] std::filesystem::path dotenv_executable_directory();
// prefix followed by path in UTF-8. path::string() narrows a Windows wide path
// through the ANSI code page, which throws or yields non-UTF-8 error text.
[[nodiscard]] std::string dotenv_path_message(std::string_view prefix, const std::filesystem::path& path);

#ifdef _WIN32
struct free_environment_strings_deleter final {
    void operator()(wchar_t* block) const noexcept {
        if (block != nullptr) {
            ::FreeEnvironmentStringsW(block);
        }
    }
};

[[nodiscard]] std::optional<std::string> wide_to_utf8(std::wstring_view input) {
    if (input.empty()) {
        return std::string{};
    }
    if (!std::in_range<int>(input.size())) {
        return std::nullopt;
    }
    const int required = ::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, input.data(), static_cast<int>(input.size()), nullptr, 0, nullptr, nullptr);
    if (required <= 0) {
        return std::nullopt;
    }
    std::string output(static_cast<std::size_t>(required), '\0');
    const int written = ::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, input.data(), static_cast<int>(input.size()), output.data(), required, nullptr, nullptr);
    if (written != required) {
        return std::nullopt;
    }
    return output;
}
#endif

[[nodiscard]] std::vector<env_variable> capture_process_variables() {
    std::vector<env_variable> captured;
#ifdef _WIN32
    const std::unique_ptr<wchar_t, free_environment_strings_deleter> block(::GetEnvironmentStringsW());
    if (!block) {
        throw std::runtime_error("failed to capture Windows process environment block");
    }
    for (const wchar_t* cursor = block.get(); *cursor != L'\0';) {
        const std::size_t length = std::wcslen(cursor);
        const std::wstring_view entry(cursor, length);
        cursor += length + 1;
        const auto separator = entry.find(L'=');
        if (separator == std::wstring_view::npos || separator == 0) {
            continue;
        }
        auto name = wide_to_utf8(entry.substr(0, separator));
        auto value = wide_to_utf8(entry.substr(separator + 1));
        if (!name || !value || !::ruvia::is_valid_utf8(*name) || !::ruvia::is_valid_utf8(*value)) {
            continue;
        }
        captured.push_back(env_variable{std::move(*name), std::move(*value)});
    }
#else
#if defined(__APPLE__)
    char* const* const envp = *_NSGetEnviron();
#else
    char* const* const envp = ::environ;
#endif
    for (char* const* cursor = envp; cursor != nullptr && *cursor != nullptr; ++cursor) {
        const std::string_view entry(*cursor);
        const auto separator = entry.find('=');
        if (separator == std::string_view::npos || separator == 0) {
            continue;
        }
        const auto name = entry.substr(0, separator);
        const auto value = entry.substr(separator + 1);
        if (!::ruvia::is_valid_utf8(name) || !::ruvia::is_valid_utf8(value)) {
            continue;
        }
        captured.push_back(env_variable{std::string(name), std::string(value)});
    }
#endif
    return captured;
}

void validate_existing_policy(dotenv_existing_variable_policy policy) {
    if (policy != dotenv_existing_variable_policy::preserve && policy != dotenv_existing_variable_policy::override) {
        throw std::invalid_argument("dotenv existing variable policy is invalid");
    }
}

}  // namespace

struct env_access final {
    [[nodiscard]] static std::optional<dotenv_entries> parse_dotenv(dotenv_options options) {
        return parse_dotenv(dotenv_executable_directory() / ".env", options);
    }

    [[nodiscard]] static std::optional<dotenv_entries> parse_dotenv(const std::filesystem::path& path, dotenv_options options) {
        validate_existing_policy(options.existing_variables_);
        if (options.missing_file_ != dotenv_missing_file_policy::ignore && options.missing_file_ != dotenv_missing_file_policy::require) {
            throw std::invalid_argument("dotenv missing file policy is invalid");
        }
        std::ifstream input(path);
        if (!input) {
            std::error_code error;
            if (std::filesystem::exists(path, error) || error) {
                throw std::runtime_error(dotenv_path_message("failed to read dotenv file: ", path).c_str());
            }
            if (options.missing_file_ == dotenv_missing_file_policy::require) {
                throw std::runtime_error(dotenv_path_message("dotenv file not found: ", path).c_str());
            }
            return std::nullopt;
        }
        return read_dotenv_entries(input, path);
    }

    [[nodiscard]] static env_snapshot build_merged_snapshot(const env_snapshot& current, std::span<const env_variable> incoming, dotenv_existing_variable_policy policy) {
        validate_existing_policy(policy);
        if (incoming.empty()) {
            return current;
        }
        auto replacement = current ? std::make_shared<env_map_type>(*current) : std::make_shared<env_map_type>();
        replacement->reserve(replacement->size() + incoming.size());
        const bool override_existing = policy == dotenv_existing_variable_policy::override;
        for (const auto& entry : incoming) {
            if (override_existing) {
                replacement->insert_or_assign(entry.name_, entry.value_);
            } else {
                replacement->try_emplace(entry.name_, entry.value_);
            }
        }
        return replacement;
    }

    [[nodiscard]] static env_snapshot build_dotenv_snapshot(const env_snapshot& current, const dotenv_entries& entries, dotenv_options options) {
        return build_merged_snapshot(current, entries.values_, options.existing_variables_);
    }

    [[nodiscard]] static env_snapshot snapshot(const env& target) noexcept {
        return target.state_->variables_;
    }

    [[nodiscard]] static bool try_commit_snapshot(env& target, const env_snapshot& expected, env_snapshot&& replacement, env_snapshot& retired) noexcept {
        if (target.state_->variables_ != expected) {
            return false;
        }
        retired = std::exchange(target.state_->variables_, std::move(replacement));
        target.state_->loaded_ = true;
        return true;
    }
};

}  // namespace ruvia::detail

namespace ruvia {

env::env() :
    state_(std::make_unique<detail::env_state>()) {}

env::env(env&&) noexcept = default;
env& env::operator=(env&&) noexcept = default;
env::~env() = default;

env env::from_process() {
    env result;
    result.load_process(dotenv_existing_variable_policy::override);
    return result;
}

env env::load(dotenv_options options) {
    auto result = from_process();
    result.load_dotenv(options);
    return result;
}

env env::load(const std::filesystem::path& path, dotenv_options options) {
    auto result = from_process();
    result.load_dotenv(path, options);
    return result;
}

env& env::load_process(dotenv_existing_variable_policy policy) & {
    if (!state_) {
        throw std::logic_error("cannot mutate moved-from env");
    }
    detail::validate_existing_policy(policy);
    auto captured = detail::capture_process_variables();
    state_->variables_ = detail::env_access::build_merged_snapshot(state_->variables_, captured, policy);
    state_->loaded_ = true;
    return *this;
}

env& env::set(std::string_view name, std::string_view value, dotenv_existing_variable_policy policy) & {
    if (!state_) {
        throw std::logic_error("cannot mutate moved-from env");
    }
    detail::validate_existing_policy(policy);
    if (name.empty() || name.find('=') != std::string_view::npos || name.find('\0') != std::string_view::npos || !::ruvia::is_valid_utf8(name)) {
        throw std::invalid_argument("env variable name is invalid");
    }
    if (value.find('\0') != std::string_view::npos || !::ruvia::is_valid_utf8(value)) {
        throw std::invalid_argument("env variable value is invalid");
    }
    const detail::env_variable single{std::string(name), std::string(value)};
    state_->variables_ = detail::env_access::build_merged_snapshot(state_->variables_, std::span(&single, 1), policy);
    state_->loaded_ = true;
    return *this;
}

std::optional<std::string_view> env::get(std::string_view name) const& noexcept {
    if (!state_) {
        return std::nullopt;
    }
    const auto* variables = state_->variables_.get();
    if (variables == nullptr) {
        return std::nullopt;
    }
    const auto it = variables->find(name);
    if (it == variables->end()) {
        return std::nullopt;
    }

    return std::string_view(it->second);
}

std::optional<bool> env::parse_bool_value(std::string_view value) noexcept {
    if (value == "1") {
        return true;
    }
    if (value == "0") {
        return false;
    }

    // ASCII-only case fold via the shared owner: the boolean tokens are ASCII, and
    // std::tolower is locale-dependent (a non-"C" LC_CTYPE set by the host app could
    // fold bytes unexpectedly).
    if (http_ascii_equals_ignore_case(value, "true") || http_ascii_equals_ignore_case(value, "yes") || http_ascii_equals_ignore_case(value, "on")) {
        return true;
    }
    if (http_ascii_equals_ignore_case(value, "false") || http_ascii_equals_ignore_case(value, "no") || http_ascii_equals_ignore_case(value, "off")) {
        return false;
    }

    return std::nullopt;
}

bool env::loaded() const noexcept {
    return state_ && state_->loaded_;
}

std::size_t env::size() const noexcept {
    return (state_ && state_->variables_) ? state_->variables_->size() : 0;
}

namespace detail {
namespace {

std::filesystem::path dotenv_executable_directory() {
#ifdef _WIN32
    std::wstring buffer(260, L'\0');
    for (;;) {
        const auto length = ::GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length == 0) {
            throw std::runtime_error("failed to resolve executable path");
        }
        if (length < buffer.size()) {
            buffer.resize(length);
            return std::filesystem::path(buffer).parent_path();
        }
        buffer.resize(buffer.size() * 2);
    }
#else
    std::vector<char> buffer(1024);
    for (;;) {
        const auto length = ::readlink("/proc/self/exe", buffer.data(), buffer.size());
        if (length < 0) {
            throw std::runtime_error("failed to resolve executable path");
        }
        if (static_cast<std::size_t>(length) < buffer.size()) {
            return std::filesystem::path(std::string_view(buffer.data(), static_cast<std::size_t>(length))).parent_path();
        }
        buffer.resize(buffer.size() * 2);
    }
#endif
}

std::string dotenv_path_message(std::string_view prefix, const std::filesystem::path& path) {
    const auto name = path.u8string();
    std::string result_value(prefix);
    result_value.append(reinterpret_cast<const char*>(name.data()), name.size());
    return result_value;
}

}  // namespace
}  // namespace detail

env& env::load_dotenv(dotenv_options options) & {
    return load_dotenv(detail::dotenv_executable_directory() / ".env", options);
}

env& env::load_dotenv(const std::filesystem::path& path, dotenv_options options) & {
    if (!state_) {
        throw std::logic_error("cannot mutate moved-from env");
    }
    auto entries = detail::env_access::parse_dotenv(path, options);
    if (!entries.has_value()) {
        return *this;
    }
    state_->variables_ = detail::env_access::build_dotenv_snapshot(state_->variables_, *entries, options);
    state_->loaded_ = true;
    return *this;
}

namespace detail {

void load_dotenv_unlocked(std::mutex& mutex, env& target, const std::filesystem::path* path, dotenv_options options, function_ref<void()> ensure_stopped) {
    {
        std::lock_guard lock(mutex);
        ensure_stopped();
    }
    auto entries = path != nullptr ? env_access::parse_dotenv(*path, options) : env_access::parse_dotenv(options);
    if (!entries.has_value()) {
        std::lock_guard lock(mutex);
        ensure_stopped();
        return;
    }
    for (;;) {
        env_snapshot base;
        {
            std::lock_guard lock(mutex);
            ensure_stopped();
            base = env_access::snapshot(target);
        }
        auto replacement = env_access::build_dotenv_snapshot(base, *entries, options);
        env_snapshot retired;
        {
            std::lock_guard lock(mutex);
            ensure_stopped();
            if (env_access::try_commit_snapshot(target, base, std::move(replacement), retired)) {
                return;
            }
        }
    }
}

}  // namespace detail

}  // namespace ruvia

namespace ruvia::detail {
namespace {

[[nodiscard]] bool is_space(char value) noexcept {
    return value == ' ' || value == '\t' || value == '\r';
}

[[nodiscard]] std::string_view trim_left(std::string_view value) noexcept {
    while (!value.empty() && is_space(value.front())) {
        value.remove_prefix(1);
    }
    return value;
}

[[nodiscard]] std::string_view trim_right(std::string_view value) noexcept {
    while (!value.empty() && is_space(value.back())) {
        value.remove_suffix(1);
    }
    return value;
}

[[nodiscard]] std::string_view trim(std::string_view value) noexcept {
    return trim_right(trim_left(value));
}

[[nodiscard]] bool is_valid_key(std::string_view key) noexcept {
    if (key.empty()) {
        return false;
    }

    // Explicit ASCII checks rather than std::isalpha/isalnum: an environment
    // variable name is ASCII by definition, whereas the <cctype> predicates are
    // locale-dependent (a non-"C" LC_CTYPE set by the host app could admit high
    // bytes into a key). This also matches how the rest of the codebase validates
    // identifiers (is_valid_session_id, ...).
    const auto is_ascii_alpha = [](char value) noexcept {
        return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z');
    };
    if (!(is_ascii_alpha(key.front()) || key.front() == '_')) {
        return false;
    }

    return std::ranges::all_of(key.substr(1), [&is_ascii_alpha](char value) {
        return is_ascii_alpha(value) || (value >= '0' && value <= '9') || value == '_';
    });
}

[[nodiscard]] std::string location_message(const std::filesystem::path& path, std::size_t line_number, std::string_view message) {
    auto result_value = dotenv_path_message("invalid dotenv entry in ", path);
    result_value += ':';
    result_value += std::to_string(line_number);
    result_value += ": ";
    result_value += message;
    return result_value;
}

[[nodiscard]] std::size_t dotenv_value_character_width(std::string_view value, std::size_t index, const std::filesystem::path& path, std::size_t line_number) {
    const auto first = static_cast<unsigned char>(value[index]);
    if (first == 0) {
        throw std::invalid_argument(location_message(path, line_number, "value contains an embedded NUL").c_str());
    }
    if (first < 0x80) {
        return 1;
    }
    const auto sequence = ::ruvia::scan_utf8_sequence(value, index);
    if (!sequence.well_formed_) {
        throw std::invalid_argument(location_message(path, line_number, "value is not valid UTF-8").c_str());
    }
    return sequence.length_;
}

// The complete set of escapes inside double quotes. As in POSIX sh double
// quotes, a backslash before any other character is not an escape: the
// backslash and that character are both kept literally.
[[nodiscard]] std::optional<char> decode_double_quoted_escape(char escaped) noexcept {
    switch (escaped) {
        case 'n':
            return '\n';
        case 'r':
            return '\r';
        case 't':
            return '\t';
        case '"':
            return '"';
        case '\\':
            return '\\';
        default:
            return std::nullopt;
    }
}

[[nodiscard]] std::string parse_double_quoted_value(std::string_view value, const std::filesystem::path& path, std::size_t line_number, std::size_t& consumed) {
    std::string result;
    std::size_t literal_start = 1;
    bool has_escape = false;
    for (std::size_t index = 1; index < value.size(); ++index) {
        const char current = value[index];
        const auto length = dotenv_value_character_width(value, index, path, line_number);
        if (length != 1) {
            index += length - 1;
            continue;
        }
        if (current == '"') {
            consumed = index + 1;
            if (!has_escape) {
                return std::string(value.substr(1, index - 1));
            }
            result.append(value.substr(literal_start, index - literal_start));
            return result;
        }
        if (current == '\\') {
            if (index + 1 == value.size()) {
                throw std::invalid_argument(location_message(path, line_number, "unfinished escape sequence").c_str());
            }
            has_escape = true;
            result.append(value.substr(literal_start, index - literal_start));
            const char escaped = value[++index];
            if (const auto decoded = decode_double_quoted_escape(escaped); decoded.has_value()) {
                result.push_back(*decoded);
            } else {
                result.push_back('\\');
                const auto escaped_length = dotenv_value_character_width(value, index, path, line_number);
                result.append(value.substr(index, escaped_length));
                index += escaped_length - 1;
            }
            literal_start = index + 1;
        }
    }
    throw std::invalid_argument(location_message(path, line_number, "unterminated double-quoted value").c_str());
}

[[nodiscard]] std::string parse_single_quoted_value(std::string_view value, const std::filesystem::path& path, std::size_t line_number, std::size_t& consumed) {
    for (std::size_t index = 1; index < value.size(); ++index) {
        if (value[index] == '\'') {
            consumed = index + 1;
            return std::string(value.substr(1, index - 1));
        }
        index += dotenv_value_character_width(value, index, path, line_number) - 1;
    }
    throw std::invalid_argument(location_message(path, line_number, "unterminated single-quoted value").c_str());
}

void validate_quoted_remainder(std::string_view value, const std::filesystem::path& path, std::size_t line_number) {
    value = trim_left(value);
    if (!value.empty() && value.front() != '#') {
        throw std::invalid_argument(location_message(path, line_number, "unexpected characters after quoted value").c_str());
    }
}

[[nodiscard]] std::string parse_unquoted_value(std::string_view value, const std::filesystem::path& path, std::size_t line_number) {
    std::size_t end = value.size();
    for (std::size_t index = 0; index < value.size(); ++index) {
        if (value[index] == '#' && (index == 0 || is_space(value[index - 1]))) {
            end = index;
            break;
        }
        index += dotenv_value_character_width(value, index, path, line_number) - 1;
    }

    return std::string(trim(value.substr(0, end)));
}

[[nodiscard]] std::string parse_value(std::string_view value, const std::filesystem::path& path, std::size_t line_number) {
    value = trim_left(value);
    if (value.empty()) {
        return {};
    }

    if (value.front() == '"') {
        std::size_t consumed = 0;
        auto parsed_value = parse_double_quoted_value(value, path, line_number, consumed);
        validate_quoted_remainder(value.substr(consumed), path, line_number);
        return parsed_value;
    }

    if (value.front() == '\'') {
        std::size_t consumed = 0;
        auto parsed_value = parse_single_quoted_value(value, path, line_number, consumed);
        validate_quoted_remainder(value.substr(consumed), path, line_number);
        return parsed_value;
    }

    return parse_unquoted_value(value, path, line_number);
}

void strip_utf8_bom(std::string_view& line) noexcept {
    constexpr unsigned char bom[] = {0xEF, 0xBB, 0xBF};
    if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == bom[0] && static_cast<unsigned char>(line[1]) == bom[1] && static_cast<unsigned char>(line[2]) == bom[2]) {
        line.remove_prefix(3);
    }
}

[[nodiscard]] env_variable parse_entry(std::string_view line, const std::filesystem::path& path, std::size_t line_number) {
    line = trim(line);
    if (line.starts_with("export") && line.size() > 6 && is_space(line[6])) {
        line = trim(line.substr(6));
    }

    const auto separator = line.find('=');
    if (separator == std::string_view::npos) {
        throw std::invalid_argument(location_message(path, line_number, "missing '='").c_str());
    }

    const auto key = trim(line.substr(0, separator));
    if (!is_valid_key(key)) {
        throw std::invalid_argument(location_message(path, line_number, "invalid variable name").c_str());
    }

    auto parsed_value = parse_value(line.substr(separator + 1), path, line_number);
    env_variable entry;
    entry.name_.assign(key.data(), key.size());
    entry.value_ = std::move(parsed_value);
    return entry;
}

dotenv_entries read_dotenv_entries(std::istream& input, const std::filesystem::path& path) {
    dotenv_entries entries;
    env_map_type seen_names;
    std::string line;
    std::size_t line_number = 0;

    while (std::getline(input, line)) {
        ++line_number;

        std::string_view view(line);
        if (line_number == 1) {
            strip_utf8_bom(view);
        }

        view = trim(view);
        if (view.empty() || view.front() == '#') {
            continue;
        }

        auto entry = parse_entry(view, path, line_number);
        // One file assigning a name twice is ambiguous configuration; the
        // existing-variable policy only arbitrates against other sources.
        if (!seen_names.emplace(entry.name_, std::string{}).second) {
            throw std::invalid_argument(location_message(path, line_number, "duplicate variable name").c_str());
        }
        entries.values_.push_back(std::move(entry));
    }

    if (input.bad()) {
        throw std::runtime_error(dotenv_path_message("failed to read dotenv file: ", path).c_str());
    }

    return entries;
}

}  // namespace

}  // namespace ruvia::detail

namespace ruvia {

std::optional<std::chrono::milliseconds> env::parse_duration_ms(std::string_view value) noexcept {
    if (value.empty()) {
        return std::nullopt;
    }
    std::int64_t multiplier = 0;
    std::string_view digits;
    if (value.ends_with("ms")) {
        multiplier = 1;
        digits = value.substr(0, value.size() - 2);
    } else if (value.ends_with('s')) {
        multiplier = 1000;
        digits = value.substr(0, value.size() - 1);
    } else if (value.ends_with('m')) {
        multiplier = 60LL * 1000;
        digits = value.substr(0, value.size() - 1);
    } else if (value.ends_with('h')) {
        multiplier = 60LL * 60 * 1000;
        digits = value.substr(0, value.size() - 1);
    } else if (value.ends_with('d')) {
        multiplier = 24LL * 60 * 60 * 1000;
        digits = value.substr(0, value.size() - 1);
    } else {
        return std::nullopt;
    }
    if (digits.empty() || digits.front() == '+' || digits.front() == '-') {
        return std::nullopt;
    }
    const auto parsed = parse_integer<std::int64_t>(digits);
    if (!parsed.has_value() || *parsed < 0) {
        return std::nullopt;
    }
    constexpr auto max_ms = (std::numeric_limits<std::int64_t>::max)();
    if (*parsed > max_ms / multiplier) {
        return std::nullopt;
    }
    return std::chrono::milliseconds(*parsed * multiplier);
}

}  // namespace ruvia
