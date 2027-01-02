#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

#include <tl/expected.hpp>

#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"

namespace ruvia {
enum class cookie_prefix : std::uint8_t {
    secure,  // serializes the name as "__Secure-<name>"; requires secure
    host,    // serializes the name as "__Host-<name>"; requires secure, Path=/, no Domain
};

enum class cookie_same_site : std::uint8_t {
    strict,
    lax,
    none,  // the literal SameSite=None attribute; requires Secure
};

enum class cookie_priority : std::uint8_t {
    low,
    medium,
    high,
};

enum class cookie_attribute_policy : std::uint8_t {
    omit,
    emit,
};

// RFC 10025 §4.1.1: Max-Age starts with a non-zero digit. Delete using
// a past Expires date (Thu, 01 Jan 1970 00:00:00 GMT) instead of Max-Age=0.
inline constexpr std::chrono::system_clock::time_point cookie_deletion_expires{};

// RFC 10025 §5.5: the outbound jar caps received lifetimes at 400 days.
// This is not a limit on the Set-Cookie writer.
inline constexpr std::int64_t max_cookie_age_seconds = 34560000;

// RFC 10025 §5.8.3: omit both the name and '=' for a nameless cookie.
[[nodiscard]] constexpr std::size_t cookie_request_pair_size(std::string_view name, std::string_view value) noexcept {
    return name.size() + static_cast<std::size_t>(!name.empty()) + value.size();
}

// Writes cookie_request_pair_size(name, value) bytes at the start of out and
// returns that written slice. Throws std::invalid_argument if out is smaller
// than cookie_request_pair_size(name, value). Inputs may overlap the output. A
// snapshot is needed only when both writes would overwrite the other's unread
// input. If allocation for that snapshot fails, the output is untouched.
[[nodiscard]] std::string_view write_cookie_request_pair(std::span<char> out RUVIA_LIFETIMEBOUND, std::string_view name, std::string_view value);

// Append a serialized cookie, separating nonempty members with "; ".
// Inputs may borrow header_value, including its terminating NUL.
// Failure preserves the original contents; capacity may grow.
template <typename string>
void append_cookie_request_pair(string& header_value, std::string_view name, std::string_view value) {
    if (name.empty() && value.empty()) {
        return;
    }
    const auto start = header_value.size();
    const std::size_t separator_bytes = start == 0 ? 0 : 2;
    const auto overhead = separator_bytes + static_cast<std::size_t>(!name.empty());
    const auto remaining = header_value.max_size() - start;
    if (remaining < overhead || name.size() > remaining - overhead || value.size() > remaining - overhead - name.size()) {
        throw std::length_error("cookie request header length is not representable");
    }
    const auto borrowed_offset = [&](std::string_view input) noexcept -> std::optional<std::size_t> {
        if (input.empty() || !detail::address_within_closed_range(input.data(), header_value.data(), start)) {
            return std::nullopt;
        }
        return static_cast<std::size_t>(input.data() - header_value.data());
    };
    const auto name_offset = borrowed_offset(name);
    const auto value_offset = borrowed_offset(value);
    // Growing may reallocate; the value-initialized bytes keep a borrowed
    // terminator readable as NUL until the writer consumes it.
    header_value.resize(start + separator_bytes + cookie_request_pair_size(name, value));
    auto* const bytes = header_value.data();
    if (name_offset) {
        name = std::string_view(bytes + *name_offset, name.size());
    }
    if (value_offset) {
        value = std::string_view(bytes + *value_offset, value.size());
    }
    // The pair is written before the separator, which would otherwise
    // overwrite a borrowed terminator first.
    try {
        (void)write_cookie_request_pair(std::span<char>(bytes + start + separator_bytes, header_value.size() - start - separator_bytes), name, value);
    } catch (...) {
        header_value.resize(start);
        throw;
    }
    if (separator_bytes != 0) {
        bytes[start] = ';';
        bytes[start + 1] = ' ';
    }
}

// Cookie octet validation and name-prefix rules are protocol rules shared by
// the Set-Cookie writer and outbound cookie jar. is_valid_cookie_value accepts
// the RFC 10025 cookie-value grammar, including one DQUOTE pair around the octets.
[[nodiscard]] bool is_valid_cookie_value(std::string_view value) noexcept;
// The prefix a wire cookie name starts with, matched ASCII case-insensitively
// as user agents do (RFC 10025 §5.4); nullopt when it carries none.
[[nodiscard]] std::optional<cookie_prefix> cookie_name_prefix(std::string_view name) noexcept;
// RFC 10025 §4.1.3: __Secure- requires Secure; __Host- also requires Path=/
// and no Domain. `path` is the Path attribute value, empty when absent.
[[nodiscard]] bool cookie_prefix_requirements_met(cookie_prefix prefix, bool secure, std::string_view path, std::string_view domain) noexcept;
[[nodiscard]] std::string_view http_cookie_prefix_text(cookie_prefix prefix) noexcept;

struct cookie_options final {
    // Cookie attributes are retained by set_cookie_plan until serialization.
    // Keep their zero-copy representation, but reject owning-string rvalues so
    // a stored options value cannot silently contain an already-dangling view.
    ::ruvia::borrowed_text path_{"/"};
    ::ruvia::borrowed_text domain_{};
    std::optional<cookie_same_site> same_site_{};
    std::optional<cookie_priority> priority_{};
    // UTC, rounded down to whole seconds; IMF-fixdate requires year >= 1900.
    std::optional<std::chrono::system_clock::time_point> expires_{};
    // Zero means expire now: written as Expires=cookie_deletion_expires (replacing
    // expires_), since max-age-av requires a non-zero first digit (RFC 10025 §4.1.1).
    std::optional<std::chrono::seconds> max_age_{};
    std::optional<cookie_prefix> prefix_{};
    cookie_attribute_policy http_only_{cookie_attribute_policy::omit};
    cookie_attribute_policy secure_{cookie_attribute_policy::omit};
    cookie_attribute_policy partitioned_{cookie_attribute_policy::omit};
};

namespace detail {

// Consume up to the next pair, skipping bare segments without rescanning them.
[[nodiscard]] inline std::optional<http_header_view> next_cookie_pair(std::string_view& field) noexcept {
    while (!field.empty()) {
        const auto separator = field.find_first_of("=;");
        if (separator == std::string_view::npos) {
            field = {};
            break;
        }
        if (field[separator] == ';') {
            std::size_t next = separator + 1;
            while (next < field.size() && field[next] == ';') {
                ++next;
            }
            field.remove_prefix(next);
            continue;
        }
        const auto name = http_trim_ows(field.substr(0, separator));
        field.remove_prefix(separator + 1);
        const auto end = field.find(';');
        const auto value = http_trim_ows(field.substr(0, end));
        field.remove_prefix(end == std::string_view::npos ? field.size() : end + 1);
        return http_header_view{name, value};
    }
    return std::nullopt;
}

}  // namespace detail

// Visits literal semicolon-separated Cookie name/value pairs. A quote has no
// special meaning in a Cookie field. Segments without '=' are skipped, names
// and values are OWS-trimmed, and returning false stops traversal. Views borrow
// the input field.
template <typename visitor_type>
inline void http_visit_cookie_pairs(std::string_view value, visitor_type&& visitor) {
    while (const auto pair = detail::next_cookie_pair(value)) {
        const auto name = pair->name();
        const auto cookie_value = pair->value();
        if (!visitor(name, cookie_value)) {
            return;
        }
    }
}

class http_response_headers;

// Validates and fixes the exact Set-Cookie field-value shape before a runtime
// allocates its output buffer. The plan borrows name, value, path and domain
// unchanged until write() completes, so owning-string temporaries are rejected
// at construction. Construction throws std::length_error if the wire length
// cannot be represented by std::size_t.
class set_cookie_plan final {
public:
    set_cookie_plan(borrowed_text name RUVIA_LIFETIMEBOUND, borrowed_text value RUVIA_LIFETIMEBOUND, const cookie_options& options = {});

    [[nodiscard]] std::size_t size() const noexcept {
        return size_;
    }

    [[nodiscard]] std::string_view name() const noexcept {
        return name_;
    }

    [[nodiscard]] std::string_view wire_prefix() const noexcept {
        return prefix_text_;
    }

    [[nodiscard]] std::string_view path() const noexcept {
        return path_;
    }

    [[nodiscard]] std::string_view domain() const noexcept {
        return domain_;
    }

    // output must cover size() bytes and not overlap the borrowed inputs.
    [[nodiscard]] std::string_view write(std::span<char> output RUVIA_LIFETIMEBOUND) const;

private:
    friend class http_response_headers;
    friend class http_set_cookie_view;
    set_cookie_plan(borrowed_text name, borrowed_text value, const cookie_options& options, std::optional<std::chrono::sys_seconds> expires);
    void write_fields(char* output) const noexcept;
    void emit_fields(auto& sink) const;
    std::array<char, 32> expires_buffer_{};
    std::string_view name_;
    std::string_view value_;
    std::string_view path_;
    std::string_view domain_;
    std::string_view prefix_text_;
    std::string_view priority_text_;
    std::string_view same_site_text_;
    std::uint64_t max_age_value_{0};
    std::size_t expires_size_{0};
    std::size_t size_{0};
    bool http_only_{false};
    bool secure_{false};
    bool partitioned_{false};
};

enum class http_set_cookie_attribute : std::uint8_t {
    secure = 1U << 0,
    partitioned = 1U << 1,
    http_only = 1U << 2,
    path = 1U << 3,
};

// A disengaged member keeps the received semantics. For nullable attributes,
// an engaged member containing an empty optional removes the attribute.
struct set_cookie_patch final {
    std::optional<borrowed_text> name_{};
    std::optional<borrowed_text> value_{};
    std::optional<borrowed_text> path_{};
    std::optional<borrowed_text> domain_{};
    std::optional<std::optional<cookie_same_site>> same_site_{};
    std::optional<std::optional<std::chrono::system_clock::time_point>> expires_{};
    std::optional<std::optional<std::chrono::seconds>> max_age_{};
    std::optional<cookie_attribute_policy> http_only_{};
    std::optional<cookie_attribute_policy> secure_{};
    std::optional<cookie_attribute_policy> partitioned_{};
};

enum class set_cookie_rewrite_error : std::uint8_t {
    unrepresentable_lifetime,
    invalid_extension,
    invalid_cookie,
    too_large,
};

// Borrowed, allocation-free user-agent parsing (RFC 10025 §§5.6–5.7).
// No '=' means a nameless value. Reject an empty name AND value, more than
// 4096 name+value bytes, or any CTL except HTAB. Ignore attributes whose
// trimmed values exceed 1024 bytes. Empty path() selects the default-path;
// has(path) distinguishes an explicit fallback from an absent attribute.
// The last Domain wins even when empty; one leading dot is removed. Domain
// matching, prefix requirements and other origin policy belong to the jar.
// Expires uses cookie-date (§5.1.1), not the sender's IMF-fixdate grammar.
class http_set_cookie_view final {
public:
    [[nodiscard]] constexpr std::string_view name() const noexcept {
        return name_;
    }

    [[nodiscard]] constexpr std::string_view value() const noexcept {
        return value_;
    }

    [[nodiscard]] constexpr std::string_view path() const noexcept {
        return path_;
    }

    [[nodiscard]] constexpr std::string_view domain() const noexcept {
        return domain_;
    }

    [[nodiscard]] constexpr std::optional<std::chrono::system_clock::time_point> expires() const noexcept {
        if (!expires_) {
            return std::nullopt;
        }
        // Clamp only for storage (§5.6.1), before scaling to finer ticks.
        using clock_type = std::chrono::system_clock;
        if (*expires_ < std::chrono::ceil<std::chrono::seconds>((clock_type::time_point::min)())) {
            return (clock_type::time_point::min)();
        }
        if (*expires_ > std::chrono::floor<std::chrono::seconds>((clock_type::time_point::max)())) {
            return (clock_type::time_point::max)();
        }
        return std::chrono::time_point_cast<clock_type::duration>(*expires_);
    }

    [[nodiscard]] constexpr std::optional<std::int64_t> max_age_seconds() const noexcept {
        return max_age_seconds_ > max_cookie_age_seconds ? std::optional(max_cookie_age_seconds) : max_age_seconds_;
    }

    [[nodiscard]] constexpr bool has(http_set_cookie_attribute attribute) const noexcept {
        const auto mask = static_cast<std::uint8_t>(attribute);
        return mask != 0U && (mask & (mask - 1U)) == 0U && (attributes_ & mask) != 0U;
    }

    [[nodiscard]] constexpr bool secure() const noexcept {
        return has(http_set_cookie_attribute::secure);
    }

    [[nodiscard]] constexpr bool partitioned() const noexcept {
        return has(http_set_cookie_attribute::partitioned);
    }

    [[nodiscard]] constexpr bool http_only() const noexcept {
        return has(http_set_cookie_attribute::http_only);
    }

    [[nodiscard]] constexpr bool same_site_none() const noexcept {
        return same_site_ == cookie_same_site::none;
    }

    [[nodiscard]] constexpr std::optional<cookie_same_site> same_site() const noexcept {
        return same_site_;
    }

    // Produces an owned, sender-valid field value, not a forwarded field.
    // The input and patch must remain unchanged until the call returns.
    [[nodiscard]] tl::expected<std::string, set_cookie_rewrite_error> rewrite(const set_cookie_patch& patch = {}) const;

private:
    friend std::optional<http_set_cookie_view> parse_set_cookie(std::string_view value RUVIA_LIFETIMEBOUND) noexcept;

    constexpr http_set_cookie_view(std::string_view name, std::string_view value) noexcept :
        name_(name),
        value_(value) {}

    constexpr void set(http_set_cookie_attribute attribute) noexcept {
        attributes_ |= static_cast<std::uint8_t>(attribute);
    }

    std::string_view name_;
    std::string_view value_;
    std::string_view path_;
    std::string_view domain_;
    std::string_view extension_tail_;
    std::size_t extension_bytes_{0};
    std::optional<std::chrono::sys_seconds> expires_;
    std::optional<std::int64_t> max_age_seconds_;
    std::optional<cookie_same_site> same_site_{};
    std::uint8_t attributes_{0};
    bool max_age_overflow_{false};
};

[[nodiscard]] std::optional<http_set_cookie_view> parse_set_cookie(std::string_view value RUVIA_LIFETIMEBOUND) noexcept;

template <detail::http_temporary_owning_char_string value_type>
std::optional<http_set_cookie_view> parse_set_cookie(value_type&&) = delete;
}  // namespace ruvia
