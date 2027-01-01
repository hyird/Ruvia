#include "ruvia/http_cookie.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <tl/expected.hpp>

#include "fields/http_date_parts.h"
#include "fields/http_field_text.h"
#include "fields/http_field_validation.h"
#include "message/http_wire_writer.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_date.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_request.h"
#include "uri/http_uri_syntax.h"

namespace ruvia::detail {

namespace {

// RFC 10025 §5.6: limits are measured after trimming WSP.
inline constexpr std::size_t max_cookie_name_value_bytes = 4096;
inline constexpr std::size_t max_cookie_attribute_value_bytes = 1024;

[[nodiscard]] inline bool is_valid_cookie_attribute(std::string_view value) noexcept {
    // RFC 10025 §4.1.1: path-value is *av-octet: ASCII %x20-3A / %x3C-7E.
    // HTTP field values can carry HTAB and obs-text, but emitting either inside
    // Path produces a Set-Cookie value outside the server grammar.
    for (const auto c : value) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte < 0x20 || byte > 0x7e || c == ';') {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline bool is_valid_cookie_domain(std::string_view value) noexcept {
    // RFC 10025 domain-value is an RFC 1034 subdomain as relaxed by RFC 1123:
    // ASCII LDH labels, each at most 63 octets, with a letter or digit at both
    // ends. The root separators consume the remaining two octets of DNS's
    // 255-octet wire limit, so an unqualified textual name is at most 253.
    return value.empty() || is_valid_dns_domain_name(value);
}

[[nodiscard]] inline std::string_view cookie_priority_token(cookie_priority priority) noexcept {
    switch (priority) {
        case cookie_priority::low:
            return "Low";
        case cookie_priority::medium:
            return "Medium";
        case cookie_priority::high:
            return "High";
    }
    return {};
}

[[nodiscard]] inline std::string_view cookie_same_site_token(cookie_same_site same_site) noexcept {
    switch (same_site) {
        case cookie_same_site::strict:
            return "Strict";
        case cookie_same_site::lax:
            return "Lax";
        case cookie_same_site::none:
            return "None";
    }
    return {};
}

[[nodiscard]] inline bool cookie_attribute_emitted(cookie_attribute_policy policy) {
    switch (policy) {
        case cookie_attribute_policy::omit:
            return false;
        case cookie_attribute_policy::emit:
            return true;
    }
    throw std::invalid_argument("invalid cookie attribute policy");
}

}  // namespace
}  // namespace ruvia::detail

namespace ruvia {

set_cookie_plan::set_cookie_plan(borrowed_text name, borrowed_text value, const cookie_options& options) :
    name_(name.view()),
    value_(value.view()),
    path_(options.path_),
    domain_(options.domain_),
    prefix_text_(options.prefix_ ? http_cookie_prefix_text(*options.prefix_) : std::string_view{}),
    priority_text_(options.priority_ ? detail::cookie_priority_token(*options.priority_) : std::string_view{}),
    same_site_text_(options.same_site_ ? detail::cookie_same_site_token(*options.same_site_) : std::string_view{}),
    http_only_(detail::cookie_attribute_emitted(options.http_only_)),
    secure_(detail::cookie_attribute_emitted(options.secure_)),
    partitioned_(detail::cookie_attribute_emitted(options.partitioned_)) {
    // max-age-av starts with a non-zero digit (RFC 10025 §4.1.1);
    // an immediate expiry is written as the past deletion Expires instead.
    const bool expire_now = options.max_age_.has_value() && options.max_age_->count() == 0;
    if (expire_now || options.expires_.has_value()) {
        const auto expires = expire_now ? cookie_deletion_expires : *options.expires_;
        const auto seconds = std::chrono::floor<std::chrono::seconds>(expires.time_since_epoch()).count();
        if (!std::in_range<std::time_t>(seconds)) {
            throw std::invalid_argument("cookie Expires is not representable");
        }
        const auto date = format_http_date(static_cast<std::time_t>(seconds));
        if (!date) {
            throw std::invalid_argument("cookie Expires is not representable");
        }
        expires_size_ = date->size();
        std::memcpy(expires_buffer_.data(), date->data(), expires_size_);
    }
    if (options.max_age_.has_value() && options.max_age_->count() != 0) {
        if (options.max_age_->count() < 0) {
            throw std::invalid_argument("cookie Max-Age must not be negative");
        }
        max_age_value_ = static_cast<std::uint64_t>(options.max_age_->count());
    }

    const auto add_size = [this](std::size_t amount) {
        if (amount > (std::numeric_limits<std::size_t>::max)() - size_) {
            throw std::length_error("Set-Cookie value is too large");
        }
        size_ += amount;
    };

    // Compute the complete wire length before validating the borrowed views.
    // This keeps a hostile oversized view from reaching a grammar scan and
    // prevents the later uninitialized response-header write from receiving a
    // wrapped length.
    add_size(prefix_text_.size());
    add_size(name_.size());
    add_size(1);
    add_size(value_.size());
    if (!path_.empty()) {
        add_size(std::string_view("; Path=").size());
        add_size(path_.size());
    }
    if (!domain_.empty()) {
        add_size(std::string_view("; Domain=").size());
        add_size(domain_.size());
    }
    if (max_age_value_ != 0) {
        add_size(std::string_view("; Max-Age=").size());
        add_size(decimal_size(max_age_value_));
    }
    if (expires_size_ != 0) {
        add_size(std::string_view("; Expires=").size());
        add_size(expires_size_);
    }
    if (http_only_) {
        add_size(std::string_view("; HttpOnly").size());
    }
    if (secure_) {
        add_size(std::string_view("; Secure").size());
    }
    if (!same_site_text_.empty()) {
        add_size(std::string_view("; SameSite=").size());
        add_size(same_site_text_.size());
    }
    if (!priority_text_.empty()) {
        add_size(std::string_view("; Priority=").size());
        add_size(priority_text_.size());
    }
    if (partitioned_) {
        add_size(std::string_view("; Partitioned").size());
    }

    if (!is_valid_http_header_name(name_)) {
        throw std::invalid_argument("invalid cookie name");
    }
    if (!is_valid_cookie_value(value_)) {
        throw std::invalid_argument("invalid cookie value");
    }
    const auto name_value_limit = detail::max_cookie_name_value_bytes - prefix_text_.size();
    if (name_.size() > name_value_limit || value_.size() > name_value_limit - name_.size()) {
        throw std::invalid_argument("cookie name and value exceed 4096 bytes");
    }
    // Receivers trim OWS around Path, so edge spaces would not round-trip and
    // trailing SP would end the Set-Cookie field value in whitespace.
    if (!detail::is_valid_cookie_attribute(path_) || path_.size() > detail::max_cookie_attribute_value_bytes || http_trim_ows(path_).size() != path_.size()) {
        throw std::invalid_argument("invalid cookie attribute");
    }
    if (!detail::is_valid_cookie_domain(domain_)) {
        throw std::invalid_argument("invalid cookie domain");
    }
    if (options.priority_ && priority_text_.empty()) {
        throw std::invalid_argument("invalid cookie Priority");
    }
    if (options.same_site_ && same_site_text_.empty()) {
        throw std::invalid_argument("invalid cookie SameSite");
    }
    if (options.same_site_ == cookie_same_site::none && !secure_) {
        throw std::invalid_argument("SameSite=None cookie requires Secure");
    }
    if (options.prefix_ && prefix_text_.empty()) {
        throw std::invalid_argument("invalid cookie prefix");
    }
    if (partitioned_ && !secure_) {
        throw std::invalid_argument("partitioned cookie requires Secure");
    }
    // User agents apply __Host-/__Secure- constraints case-insensitively. Mirror
    // that receive-side rule for literal wire names so every cookie emitted by
    // this sender can actually be stored. A typed prefix is canonical and is the
    // outermost wire prefix, so it takes precedence over bytes in `name_`.
    const auto prefix = options.prefix_ ? options.prefix_ : cookie_name_prefix(name_);
    if (prefix && !cookie_prefix_requirements_met(*prefix, secure_, path_, domain_)) {
        throw std::invalid_argument(*prefix == cookie_prefix::host ? "__Host- cookie requires Secure, Path=/, and no Domain" : "__Secure- cookie requires Secure");
    }
}

std::string_view write_cookie_request_pair(std::span<char> out, std::string_view name, std::string_view value) {
    const auto separator_bytes = static_cast<std::size_t>(!name.empty());
    if (out.size() < separator_bytes || name.size() > out.size() - separator_bytes || value.size() > out.size() - separator_bytes - name.size()) {
        throw std::invalid_argument("cookie request pair buffer is too small");
    }
    char* const begin = out.data();
    const auto copy = [](char* destination, std::string_view source) noexcept {
        if (!source.empty() && source.data() != destination) {
            std::memmove(destination, source.data(), source.size());
        }
    };
    if (name.empty()) {
        copy(begin, value);
        return {begin, value.size()};
    }
    const std::size_t pair_size = cookie_request_pair_size(name, value);
    char* const separator = begin + name.size();
    char* const value_out = separator + 1;
    const auto write_pair = [&](bool value_first) noexcept {
        if (value_first) {
            copy(value_out, value);
            copy(begin, name);
        } else {
            copy(begin, name);
            copy(value_out, value);
        }
        *separator = '=';
        return std::string_view(begin, pair_size);
    };

    const bool value_first = detail::http_text_overlaps(value, {begin, name.size()});
    if (!value_first || !detail::http_text_overlaps(name, {value_out, value.size()})) {
        return write_pair(value_first);
    }

    // Each write would clobber the other's source. Save the shorter input
    // before writing anything, then consume the unsaved input first.
    const bool save_name = name.size() <= value.size();
    auto& saved = save_name ? name : value;
    std::array<char, 256> snapshot;
    if (saved.size() <= snapshot.size()) {
        std::memcpy(snapshot.data(), saved.data(), saved.size());
        saved = {snapshot.data(), saved.size()};
        return write_pair(save_name);
    }
    const std::string owned(saved);
    saved = owned;
    return write_pair(save_name);
}

std::string_view set_cookie_plan::write(std::span<char> output) const {
    if (output.size() < size_) {
        throw std::invalid_argument("Set-Cookie output buffer is too small");
    }
    const std::string_view target(output.data(), size_);
    if (detail::http_text_overlaps(target, name_) || detail::http_text_overlaps(target, value_) || detail::http_text_overlaps(target, path_) || detail::http_text_overlaps(target, domain_)) {
        throw std::invalid_argument("Set-Cookie output buffer overlaps borrowed input");
    }
    write_fields(output.data());
    return target;
}

void set_cookie_plan::write_fields(char* cursor_value) const noexcept {
    detail::http_raw_wire_sink sink(cursor_value);
    sink.append(prefix_text_);
    sink.append(name_);
    sink.append('=');
    sink.append(value_);
    if (!path_.empty()) {
        sink.append("; Path=");
        sink.append(path_);
    }
    if (!domain_.empty()) {
        sink.append("; Domain=");
        sink.append(domain_);
    }
    if (max_age_value_ != 0) {
        // The constructor sized this slice with decimal_size().
        sink.append("; Max-Age=");
        sink.append_unsigned(max_age_value_);
    }
    if (expires_size_ != 0) {
        sink.append("; Expires=");
        sink.append(std::string_view(expires_buffer_.data(), expires_size_));
    }
    if (http_only_) {
        sink.append("; HttpOnly");
    }
    if (secure_) {
        sink.append("; Secure");
    }
    if (!same_site_text_.empty()) {
        sink.append("; SameSite=");
        sink.append(same_site_text_);
    }
    if (!priority_text_.empty()) {
        sink.append("; Priority=");
        sink.append(priority_text_);
    }
    if (partitioned_) {
        sink.append("; Partitioned");
    }
}

namespace {

[[nodiscard]] consteval std::array<std::uint8_t, 256> make_cookie_octet_table() noexcept {
    std::array<std::uint8_t, 256> table{};
    for (unsigned byte = 0; byte < 256; ++byte) {
        std::uint8_t flags = 0;
        if (byte > 0x20U && byte < 0x7fU && byte != '"' && byte != ',' && byte != ';' && byte != '\\') {
            flags |= 1U;
        }
        if (byte == 0x09U || (byte >= 0x20U && byte <= 0x2fU) || (byte >= 0x3bU && byte <= 0x40U) || (byte >= 0x5bU && byte <= 0x60U) || (byte >= 0x7bU && byte <= 0x7eU)) {
            flags |= 2U;
        }
        table[byte] = flags;
    }
    return table;
}

inline constexpr auto cookie_octet_table = make_cookie_octet_table();

}  // namespace

bool is_valid_cookie_value(std::string_view value) noexcept {
    // cookie-value = *cookie-octet / ( DQUOTE *cookie-octet DQUOTE ); the quotes
    // are part of the value (RFC 10025 §4.1.1).
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
        value = value.substr(1, value.size() - 2);
    }
    for (const auto c : value) {
        if ((cookie_octet_table[static_cast<unsigned char>(c)] & 1U) == 0) {
            return false;
        }
    }
    return true;
}

std::optional<cookie_prefix> cookie_name_prefix(std::string_view name) noexcept {
    if (http_ascii_starts_with_ignore_case(name, "__Host-")) {
        return cookie_prefix::host;
    }
    if (http_ascii_starts_with_ignore_case(name, "__Secure-")) {
        return cookie_prefix::secure;
    }
    return std::nullopt;
}

bool cookie_prefix_requirements_met(cookie_prefix prefix, bool secure, std::string_view path, std::string_view domain) noexcept {
    switch (prefix) {
        case cookie_prefix::secure:
            return secure;
        case cookie_prefix::host:
            return secure && path == "/" && domain.empty();
    }
    return false;
}

std::string_view http_cookie_prefix_text(cookie_prefix prefix) noexcept {
    switch (prefix) {
        case cookie_prefix::secure:
            return "__Secure-";
        case cookie_prefix::host:
            return "__Host-";
    }
    return {};
}

namespace {

[[nodiscard]] std::optional<cookie_same_site> parse_cookie_same_site(std::string_view argument) noexcept {
    if (http_ascii_equals_ignore_case(argument, "Strict")) {
        return cookie_same_site::strict;
    }
    if (http_ascii_equals_ignore_case(argument, "Lax")) {
        return cookie_same_site::lax;
    }
    if (http_ascii_equals_ignore_case(argument, "None")) {
        return cookie_same_site::none;
    }
    return std::nullopt;
}

// Each unconsumed attribute starts with ';'. Only the OWS immediately
// after that delimiter is allowed on generation (RFC 9110 §5.6.3).
[[nodiscard]] std::string_view take_cookie_attribute(std::string_view& remaining) noexcept {
    remaining.remove_prefix(1);
    while (!remaining.empty() && is_http_ows_char(remaining.front())) {
        remaining.remove_prefix(1);
    }
    const auto member = remaining.substr(0, remaining.find(';'));
    remaining.remove_prefix(member.size());
    return member;
}

[[nodiscard]] std::string_view cookie_attribute_name(std::string_view member) noexcept {
    return http_trim_ows(member.substr(0, member.find('=')));
}

enum class cookie_attribute_kind : std::uint8_t { path,
    domain,
    secure,
    expires,
    max_age,
    http_only,
    same_site,
    partitioned,
    extension };

cookie_attribute_kind classify_cookie_attribute(std::string_view name) noexcept {
    using enum cookie_attribute_kind;
    switch (name.size()) {
        case 4U:
            if (http_ascii_equals_ignore_case(name, "Path")) {
                return path;
            }
            break;
        case 6U:
            if (http_ascii_equals_ignore_case(name, "Domain")) {
                return domain;
            }
            if (http_ascii_equals_ignore_case(name, "Secure")) {
                return secure;
            }
            break;
        case 7U:
            if (http_ascii_equals_ignore_case(name, "Expires")) {
                return expires;
            }
            if (http_ascii_equals_ignore_case(name, "Max-Age")) {
                return max_age;
            }
            break;
        case 8U:
            if (http_ascii_equals_ignore_case(name, "HttpOnly")) {
                return http_only;
            }
            if (http_ascii_equals_ignore_case(name, "SameSite")) {
                return same_site;
            }
            break;
        case 11U:
            if (http_ascii_equals_ignore_case(name, "Partitioned")) {
                return partitioned;
            }
            break;
    }
    return extension;
}

struct generated_cookie_attributes final {
    std::string_view path_;
    std::string_view domain_;
    bool secure_{false};
    bool requires_secure_{false};
};

[[nodiscard]] bool valid_generated_attribute(std::string_view name, std::string_view member, generated_cookie_attributes& attributes) noexcept {
    if (member.empty() || member.back() == ' ' || !detail::is_valid_cookie_attribute(member)) {
        return false;
    }
    // BWS around '=' is forbidden for the standard attributes. In an
    // extension-av the same spaces are ordinary interior av-octets.
    if (member.size() > detail::max_cookie_attribute_value_bytes) {
        const auto equals = member.find('=');
        if (equals != std::string_view::npos && http_trim_ows(member.substr(equals + 1)).size() > detail::max_cookie_attribute_value_bytes) {
            return false;
        }
    }
    const bool assigned = name.size() < member.size() && member[name.size()] == '=';
    const auto argument = assigned ? member.substr(name.size() + 1) : std::string_view{};
    switch (classify_cookie_attribute(name)) {
        case cookie_attribute_kind::path:
            attributes.path_ = argument;
            return assigned && !argument.starts_with(' ');
        case cookie_attribute_kind::domain:
            attributes.domain_ = argument;
            return !argument.empty() && detail::is_valid_cookie_domain(argument);
        case cookie_attribute_kind::expires:
            return detail::valid_generated_http_date(argument);
        case cookie_attribute_kind::max_age:
            return !argument.starts_with('0') && parse_saturating_decimal(argument).has_value();
        case cookie_attribute_kind::same_site: {
            const auto same_site = parse_cookie_same_site(argument);
            attributes.requires_secure_ |= same_site == cookie_same_site::none;
            return same_site.has_value();
        }
        case cookie_attribute_kind::secure:
            attributes.secure_ = true;
            return name.size() == member.size();
        case cookie_attribute_kind::partitioned:
            attributes.requires_secure_ = true;
            return name.size() == member.size();
        case cookie_attribute_kind::http_only:
            return name.size() == member.size();
        case cookie_attribute_kind::extension:
            return true;
    }
    return false;
}

struct set_cookie_member final {
    std::string_view name_;
    std::optional<std::string_view> value_;
};

std::optional<set_cookie_member> scan_set_cookie_member(std::string_view& remaining) noexcept {
    auto equals = std::string_view::npos;
    std::size_t end = 0;
    for (; end < remaining.size(); ++end) {
        const auto byte = static_cast<unsigned char>(remaining[end]);
        if (byte == ';') {
            break;
        }
        if (byte <= 0x08 || (byte >= 0x0a && byte <= 0x1f) || byte == 0x7f) {
            return std::nullopt;
        }
        if (byte == '=' && equals == std::string_view::npos) {
            equals = end;
        }
    }
    const auto member = remaining.substr(0, end);
    remaining.remove_prefix(end + (end != remaining.size()));
    return set_cookie_member{
        .name_ = http_trim_ows(member.substr(0, equals)),
        .value_ = equals == std::string_view::npos ? std::nullopt : std::optional(http_trim_ows(member.substr(equals + 1))),
    };
}

std::optional<std::int64_t> parse_max_age_seconds(std::string_view value, bool& overflow) noexcept {
    const bool negative = value.starts_with('-');
    if (negative) {
        value.remove_prefix(1);
    }
    constexpr auto minimum = (std::numeric_limits<std::int64_t>::min)();
    constexpr auto negative_limit = static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)()) + 1;
    const auto magnitude = parse_saturating_decimal(value, negative_limit);
    if (!magnitude) {
        return std::nullopt;
    }
    // The storage cap is not a sender limit. Retain the original lifetime
    // for rewriting and distinguish overflow from an exact INT64_MAX.
    overflow = !negative && *magnitude == negative_limit;
    if (*magnitude == negative_limit) {
        return negative ? minimum : (std::numeric_limits<std::int64_t>::max)();
    }
    const auto seconds = static_cast<std::int64_t>(*magnitude);
    return negative ? -seconds : seconds;
}

bool is_cookie_date_delimiter(unsigned char byte) noexcept {
    return (cookie_octet_table[byte] & 2U) != 0;
}

// Consume only on success. Any remaining suffix starts with a non-digit,
// as required by RFC 10025 §5.1.1.
std::optional<int> consume_cookie_date_digits(std::string_view& value, std::size_t minimum_digits, std::size_t maximum_digits) noexcept {
    std::size_t digits = 0;
    int result_value = 0;
    while (digits < value.size() && value[digits] >= '0' && value[digits] <= '9') {
        if (digits == maximum_digits) {
            return std::nullopt;
        }
        result_value = result_value * 10 + (value[digits] - '0');
        ++digits;
    }
    if (digits < minimum_digits) {
        return std::nullopt;
    }
    value.remove_prefix(digits);
    return result_value;
}

struct cookie_date_time final {
    int hour_;
    int minute_;
    int second_;
};

std::optional<cookie_date_time> parse_cookie_date_time(std::string_view value) noexcept {
    const auto hour = consume_cookie_date_digits(value, 1, 2);
    if (!hour || value.empty() || value.front() != ':') {
        return std::nullopt;
    }
    value.remove_prefix(1);
    const auto minute = consume_cookie_date_digits(value, 1, 2);
    if (!minute || value.empty() || value.front() != ':') {
        return std::nullopt;
    }
    value.remove_prefix(1);
    const auto second = consume_cookie_date_digits(value, 1, 2);
    if (!second) {
        return std::nullopt;
    }
    return cookie_date_time{*hour, *minute, *second};
}

std::optional<int> parse_cookie_date_month(std::string_view value) noexcept {
    if (value.size() < 3) {
        return std::nullopt;
    }
    value = value.substr(0, 3);
    for (std::size_t index = 0; index < detail::http_month_names.size(); ++index) {
        if (http_ascii_equals_ignore_case(value, detail::http_month_names[index])) {
            return static_cast<int>(index + 1);
        }
    }
    return std::nullopt;
}

std::optional<std::chrono::sys_seconds> parse_cookie_date(std::string_view value) noexcept {
    std::optional<cookie_date_time> time;
    std::optional<int> day;
    std::optional<int> month;
    std::optional<int> year;

    std::size_t cursor_value = 0;
    while (cursor_value < value.size()) {
        while (cursor_value < value.size() && is_cookie_date_delimiter(static_cast<unsigned char>(value[cursor_value]))) {
            ++cursor_value;
        }
        const auto begin = cursor_value;
        while (cursor_value < value.size() && !is_cookie_date_delimiter(static_cast<unsigned char>(value[cursor_value]))) {
            ++cursor_value;
        }
        if (begin == cursor_value) {
            continue;
        }
        auto token = value.substr(begin, cursor_value - begin);
        if (!time) {
            time = parse_cookie_date_time(token);
            if (time) {
                continue;
            }
        }
        if (!day) {
            day = consume_cookie_date_digits(token, 1, 2);
            if (day) {
                continue;
            }
        }
        if (!month) {
            month = parse_cookie_date_month(token);
            if (month) {
                continue;
            }
        }
        if (!year) {
            year = consume_cookie_date_digits(token, 2, 4);
        }
    }

    if (!time || !day || !month || !year) {
        return std::nullopt;
    }
    if (*year >= 70 && *year <= 99) {
        *year += 1900;
    } else if (*year <= 69) {
        *year += 2000;
    }
    if (*year < 1601 || *day < 1 || *day > 31 || time->hour_ > 23 || time->minute_ > 59 || time->second_ > 59) {
        return std::nullopt;
    }
    const auto parsed_time = detail::http_civil_to_time_t(*year, *month, *day, time->hour_, time->minute_, time->second_);
    if (!parsed_time.has_value()) {
        return std::nullopt;
    }
    return std::chrono::sys_seconds{std::chrono::seconds{*parsed_time}};
}

bool valid_generated_attributes(std::string_view attributes, generated_cookie_attributes& parsed) noexcept {
    // Reject duplicate attribute names, including extensions. Rescan earlier
    // names only on a hash hit, keeping single-field validation allocation-free.
    auto remaining = attributes;
    std::uint64_t seen = 0;
    while (!remaining.empty()) {
        const auto offset = attributes.size() - remaining.size();
        const auto member = take_cookie_attribute(remaining);
        const auto name = cookie_attribute_name(member);
        if (!valid_generated_attribute(name, member, parsed)) {
            return false;
        }
        const auto bit = std::uint64_t{1} << (detail::http_ascii_case_insensitive_hash(name) & 63U);
        if ((seen & bit) != 0) {
            auto earlier = attributes.substr(0, offset);
            while (!earlier.empty()) {
                if (http_ascii_equals_ignore_case(name, cookie_attribute_name(take_cookie_attribute(earlier)))) {
                    return false;
                }
            }
        }
        seen |= bit;
    }
    return true;
}

}  // namespace

bool detail::valid_generated_set_cookie(std::string_view value) noexcept {
    const auto pair = value.substr(0, value.find(';'));
    const auto equals = pair.find('=');
    if (equals == std::string_view::npos || pair.size() - 1 > max_cookie_name_value_bytes || !is_valid_http_header_name(pair.substr(0, equals)) || !is_valid_cookie_value(pair.substr(equals + 1))) {
        return false;
    }

    generated_cookie_attributes parsed;
    if (!valid_generated_attributes(value.substr(pair.size()), parsed)) {
        return false;
    }
    // RFC 10025 §§4.1.3, 5.7: attribute order does not affect storage.
    const auto prefix = cookie_name_prefix(pair.substr(0, equals));
    return (!parsed.requires_secure_ || parsed.secure_) && (!prefix || cookie_prefix_requirements_met(*prefix, parsed.secure_, parsed.path_, parsed.domain_));
}

std::optional<http_set_cookie_view> parse_set_cookie(std::string_view value) noexcept {
    const auto pair = scan_set_cookie_member(value);
    if (!pair) {
        return std::nullopt;
    }
    // RFC 10025 §5.6: without '=', the whole first segment is the value.
    const auto name = pair->value_ ? pair->name_ : std::string_view{};
    const auto content = pair->value_.value_or(pair->name_);
    if ((name.empty() && content.empty()) || name.size() > detail::max_cookie_name_value_bytes || content.size() > detail::max_cookie_name_value_bytes - name.size()) {
        return std::nullopt;
    }

    http_set_cookie_view result(name, content);
    while (!value.empty()) {
        const auto tail = value;
        const auto member = scan_set_cookie_member(value);
        if (!member) {
            return std::nullopt;
        }
        const auto attribute = member->name_;
        const auto argument = member->value_.value_or(std::string_view{});
        const auto kind = classify_cookie_attribute(attribute);
        if (kind != cookie_attribute_kind::extension && argument.size() > detail::max_cookie_attribute_value_bytes) {
            continue;
        }
        switch (kind) {
            case cookie_attribute_kind::path:
                // A missing leading slash selects the default-path; last Path wins.
                result.set(http_set_cookie_attribute::path);
                result.path_ = argument.starts_with('/') ? argument : std::string_view{};
                break;
            case cookie_attribute_kind::domain:
                // Fold the borrowed spelling at comparison time. An empty
                // final Domain selects host-only, overriding any earlier one.
                result.domain_ = argument.starts_with('.') ? argument.substr(1) : argument;
                break;
            case cookie_attribute_kind::secure:
                result.set(http_set_cookie_attribute::secure);
                break;
            case cookie_attribute_kind::expires:
                if (const auto expires = parse_cookie_date(argument)) {
                    result.expires_ = expires;
                }
                break;
            case cookie_attribute_kind::max_age:
                if (const auto seconds = parse_max_age_seconds(argument, result.max_age_overflow_)) {
                    result.max_age_seconds_ = seconds;
                }
                break;
            case cookie_attribute_kind::http_only:
                result.set(http_set_cookie_attribute::http_only);
                break;
            case cookie_attribute_kind::same_site:
                result.same_site_ = parse_cookie_same_site(argument);
                break;
            case cookie_attribute_kind::partitioned:
                result.set(http_set_cookie_attribute::partitioned);
                break;
            case cookie_attribute_kind::extension: {
                auto text = tail.substr(0, tail.size() - value.size());
                if (text.ends_with(';')) {
                    text.remove_suffix(1);
                }
                text = http_trim_ows(text);
                if (!text.empty()) {
                    if (result.extension_tail_.empty()) {
                        result.extension_tail_ = tail;
                    }
                    result.extension_bytes_ = saturating_add(result.extension_bytes_, saturating_add(std::size_t{2}, text.size()));
                }
                break;
            }
        }
    }
    return result;
}

tl::expected<std::string, set_cookie_rewrite_error> http_set_cookie_view::rewrite(const set_cookie_patch& patch) const {
    using error = set_cookie_rewrite_error;
    const auto policy = [](bool present) {
        return present ? cookie_attribute_policy::emit : cookie_attribute_policy::omit;
    };
    cookie_options options{
        .path_ = patch.path_.value_or(path_),
        .domain_ = patch.domain_.value_or(domain_),
        .same_site_ = patch.same_site_.value_or(same_site_),
        .expires_ = patch.expires_.value_or(expires()),
        .http_only_ = patch.http_only_.value_or(policy(http_only())),
        .secure_ = patch.secure_.value_or(policy(secure())),
        .partitioned_ = patch.partitioned_.value_or(policy(partitioned())),
    };
    if (patch.max_age_) {
        options.max_age_ = *patch.max_age_;
    } else if (max_age_overflow_) {
        return tl::unexpected(error::unrepresentable_lifetime);
    } else if (max_age_seconds_) {
        // §5.6.2: zero and negative values both override Expires and delete.
        options.max_age_ = std::chrono::seconds{(std::max)(std::int64_t{0}, *max_age_seconds_)};
    }
    if (options.max_age_ != std::chrono::seconds::zero() && !patch.expires_ && expires_ && std::chrono::floor<std::chrono::seconds>(*options.expires_) != *expires_) {
        return tl::unexpected(error::unrepresentable_lifetime);
    }

    try {
        const set_cookie_plan plan(patch.name_.value_or(name_), patch.value_.value_or(value_), options);
        std::string wire;
        wire.reserve(saturating_add(plan.size(), extension_bytes_));
        wire.resize(plan.size());
        (void)plan.write(wire);

        // Unknown attributes (including Priority) are opaque. Copy them in
        // order, without re-emitting any recognized attribute from the input.
        auto tail = extension_tail_;
        while (!tail.empty()) {
            const auto member = tail.substr(0, tail.find(';'));
            tail.remove_prefix(member.size() + (member.size() != tail.size()));
            const auto text = http_trim_ows(member);
            if (!text.empty() && classify_cookie_attribute(cookie_attribute_name(text)) == cookie_attribute_kind::extension) {
                wire.append("; ").append(text);
            }
        }
        generated_cookie_attributes parsed;
        if (!valid_generated_attributes(std::string_view(wire).substr(plan.size()), parsed)) {
            return tl::unexpected(error::invalid_extension);
        }
        return wire;
    } catch (const std::invalid_argument&) {
        return tl::unexpected(error::invalid_cookie);
    } catch (const std::length_error&) {
        return tl::unexpected(error::too_large);
    }
}

}  // namespace ruvia
