#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

#include "ruvia/borrowed_text.h"

namespace ruvia {

// The single owner of HTTP field-line syntax (RFC 9110 section 5): token and
// field-content byte classes and the normalized field name/value predicates.
// Field-specific grammars build on these; field-line OWS belongs to wire
// parsers, so normalized values never start or end with SP or HTAB.
// OWS / BWS byte: SP or HTAB (RFC 9110 section 5.6.3).
[[nodiscard]] constexpr bool is_http_ows_char(char c) noexcept {
    return c == ' ' || c == '\t';
}

// Removes only SP and HTAB from the ends of an HTTP field value (OWS,
// RFC 9110 section 5.6.3). The result borrows the caller's input.
[[nodiscard]] constexpr std::string_view http_trim_ows(borrowed_text text RUVIA_LIFETIMEBOUND) noexcept {
    auto value = text.view();
    while (!value.empty() && is_http_ows_char(value.front())) {
        value.remove_prefix(1);
    }
    while (!value.empty() && is_http_ows_char(value.back())) {
        value.remove_suffix(1);
    }
    return value;
}

// 256-entry character class tables (picohttpparser/llhttp style): one load
// replaces multi-comparison chains and lets scan loops validate as they move.
inline constexpr std::array<bool, 256> http_token_char_table = [] {
    std::array<bool, 256> table_value{};
    for (unsigned c = '0'; c <= '9'; ++c) {
        table_value[c] = true;
    }
    for (unsigned c = 'A'; c <= 'Z'; ++c) {
        table_value[c] = true;
    }
    for (unsigned c = 'a'; c <= 'z'; ++c) {
        table_value[c] = true;
    }
    for (const unsigned char c : {'!', '#', '$', '%', '&', '\'', '*', '+', '-', '.', '^', '_', '`', '|', '~'}) {
        table_value[c] = true;
    }
    return table_value;
}();

// field-content bytes: HTAB, printable ASCII, and obs-text (0x80-0xFF).
// CR/LF/NUL/other controls and DEL are excluded.
inline constexpr std::array<bool, 256> http_field_value_char_table = [] {
    std::array<bool, 256> table_value{};
    for (unsigned c = 0; c < 256; ++c) {
        table_value[c] = c == '\t' || (c >= 0x20 && c != 0x7F);
    }
    return table_value;
}();

[[nodiscard]] constexpr bool is_http_token_char(unsigned char c) noexcept {
    return http_token_char_table[c];
}

[[nodiscard]] constexpr bool is_http_field_value_char(unsigned char c) noexcept {
    return http_field_value_char_table[c];
}

[[nodiscard]] constexpr std::size_t http_token_prefix_size(std::string_view value) noexcept {
    std::size_t index = 0;
    while (index < value.size() && is_http_token_char(static_cast<unsigned char>(value[index]))) {
        ++index;
    }
    return index;
}

// RFC 9110 §11.2 token68 (also RFC 6750 §2.1 b64token). This checks
// the alphabet and trailing '=' characters, not a particular base encoding.
[[nodiscard]] bool is_valid_http_token68(std::string_view value) noexcept;

// Byte repertoire only. Field parsing separately handles leading/trailing OWS.
[[nodiscard]] constexpr bool is_valid_http_field_value_bytes(std::string_view value) noexcept {
    for (const char ch : value) {
        if (!is_http_field_value_char(static_cast<unsigned char>(ch))) {
            return false;
        }
    }
    return true;
}

// field-name = token.
[[nodiscard]] inline bool is_valid_http_header_name(std::string_view name) noexcept {
    return !name.empty() && http_token_prefix_size(name) == name.size();
}

// A normalized field value: field-content bytes without leading or trailing
// OWS. Wire parsers that accept field-line OWS trim it before this check.
[[nodiscard]] inline bool is_valid_http_header_value(std::string_view value) noexcept {
    if (value.empty()) {
        return true;
    }
    if (is_http_ows_char(value.front()) || is_http_ows_char(value.back())) {
        return false;
    }
    return is_valid_http_field_value_bytes(value);
}

// Validates a single outbound response field: name/normalized-value syntax and
// response-sender semantics for known fields (Content-Type, Content-Encoding,
// Content-Language, Trailer, ETag, Allow, Accept-Ranges, Vary, Accept,
// Accept-Encoding, Date, Last-Modified, Expires, Age, Cache-Control, Retry-After, Server,
// Location, Content-Location, Via, Authentication-Info, Proxy-Authentication-Info,
// Alt-Svc, Accept-Patch, Accept-Query and Capsule-Protocol), without allocating.
// Rejects Forwarded and Alt-Used in responses (RFC 7239 §4, RFC 7838 §5).
// Does not apply request value grammar, request-managed
// field bans, or recipient checks. Callers remain responsible
// for duplicate fields, version-specific connection/framing rules, application
// policies, and whole-response constraints; returning true does not guarantee
// the field is sendable in every response context.
[[nodiscard]] bool is_valid_http_response_field(std::string_view name, std::string_view value) noexcept;

namespace detail {

// Carry quote state across field lines joined by an implicit comma. A final
// backslash quotes that comma, never the first byte of the following line.
[[nodiscard]] constexpr std::size_t http_scan_unquoted_delimiter(std::string_view value, std::size_t start, char delimiter, bool& quoted) noexcept {
    for (std::size_t index = 0; index < value.size(); ++index) {
        const char ch = value[index];
        if (quoted) {
            if (ch == '\\' && index + 1 < value.size()) {
                ++index;
            } else if (ch == '"') {
                quoted = false;
            }
        } else if (ch == '"') {
            quoted = true;
        } else if (ch == delimiter && index >= start) {
            return index;
        }
    }
    return value.size();
}

}  // namespace detail

// Index of the next `delimiter` at or after `start` that is outside an RFC 9110
// section 5.6.4 quoted-string, or value.size() when there is none. A quoted-pair
// (`\"`) does not end the string.
[[nodiscard]] constexpr std::size_t http_find_unquoted_delimiter(std::string_view value, std::size_t start, char delimiter) noexcept {
    bool quoted = false;
    return start >= value.size() ? value.size() : detail::http_scan_unquoted_delimiter(value, start, delimiter, quoted);
}

namespace detail {

// Splits one OWS-trimmed `name=value` segment on its first '=' and hands the
// OWS-trimmed pair to the visitor. A segment without '=' is not a parameter and
// is skipped. Returns the visitor's keep-going result.
template <typename visitor_type>
[[nodiscard]] inline bool http_emit_field_parameter(std::string_view part, visitor_type& visitor) {
    const auto equals = part.find('=');
    if (equals == std::string_view::npos) {
        return true;
    }
    return visitor(http_trim_ows(part.substr(0, equals)), http_trim_ows(part.substr(equals + 1)));
}

}  // namespace detail

// Visits comma-separated field members, treating commas inside quoted strings
// (including escaped quotes) as data. Members are OWS-trimmed and empty members
// are reported; framing-sensitive callers can reject them. Returning false from
// the visitor stops traversal. Views borrow the input field.
template <typename visitor_type>
inline void http_visit_comma_separated_quoted_field_items(std::string_view value, visitor_type&& visitor) {
    std::size_t start = 0;
    for (;;) {
        const auto end = start + http_find_unquoted_delimiter(value.substr(start), 0, ',');
        if (!visitor(http_trim_ows(value.substr(start, end - start))) || end == value.size()) {
            return;
        }
        start = end + 1;
    }
}

// Visits semicolon-separated field parameters while treating semicolons inside
// quoted strings (including escaped quotes) as data. Parameter names and values
// are trimmed of OWS; segments without '=' are ignored. Values keep their
// quotes. Do not use for Cookie: RFC 10025 gives '"' no special meaning there.
// Views borrow the input.
template <typename visitor_type>
inline void http_visit_semicolon_parameters_quoted_field(std::string_view value, visitor_type&& visitor) {
    std::size_t start = 0;
    for (;;) {
        const auto end = start + http_find_unquoted_delimiter(value.substr(start), 0, ';');
        if (!detail::http_emit_field_parameter(http_trim_ows(value.substr(start, end - start)), visitor) || end == value.size()) {
            return;
        }
        start = end + 1;
    }
}

// Removes a surrounding pair of DQUOTE bytes when present; does not unescape
// quoted-pairs. The returned view borrows the input.
[[nodiscard]] constexpr std::string_view http_trim_quoted_field_value(borrowed_text text RUVIA_LIFETIMEBOUND) noexcept {
    auto value = text.view();
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
        value.remove_prefix(1);
        value.remove_suffix(1);
    }
    return value;
}

// True when `predicate` accepts every ';'-separated parameter that follows a
// field value's leading token. Quote-aware; each parameter is OWS-trimmed.
template <typename predicate_type>
[[nodiscard]] inline bool http_all_parameters(std::string_view value, predicate_type&& predicate) {
    auto start = http_find_unquoted_delimiter(value, 0, ';');
    if (start >= value.size()) {
        return true;
    }
    ++start;
    while (start <= value.size()) {
        const auto end = start + http_find_unquoted_delimiter(value.substr(start), 0, ';');
        if (!predicate(http_trim_ows(value.substr(start, end - start)))) {
            return false;
        }
        if (end >= value.size()) {
            return true;
        }
        start = end + 1;
    }
    return true;
}

namespace detail {

enum class quoted_text_step : unsigned char { byte,
    closed,
    incomplete,
    invalid };

// Start just inside the quotes. At a field-line boundary an unpaired
// backslash escapes the implicit comma, whose decoded byte is still ','.
[[nodiscard]] constexpr quoted_text_step read_quoted_text(std::string_view input, std::size_t& position, unsigned char& out) noexcept {
    if (position == input.size()) {
        return quoted_text_step::incomplete;
    }
    auto byte = static_cast<unsigned char>(input[position++]);
    if (byte == '"') {
        return quoted_text_step::closed;
    }
    if (byte == '\\') {
        if (position == input.size()) {
            return quoted_text_step::incomplete;
        }
        byte = static_cast<unsigned char>(input[position++]);
    }
    if (!is_http_field_value_char(byte)) {
        return quoted_text_step::invalid;
    }
    out = byte;
    return quoted_text_step::byte;
}

}  // namespace detail

// Allocation-free RFC 9110 section 5.6.4 quoted-string reader. The input starts
// at the opening DQUOTE; next() validates and decodes one content byte at a time
// (qdtext or the byte of a quoted-pair: HTAB, SP, VCHAR, obs-text) and returns
// false at the closing DQUOTE or on malformed input. closed() tells the two
// apart; consumed() then counts the bytes read, both quotes included. Bytes after
// the closing DQUOTE are never read.
class http_quoted_string_cursor final {
public:
    explicit constexpr http_quoted_string_cursor(borrowed_text input) noexcept :
        input_(input.view()),
        state_(!input_.empty() && input_.front() == '"' ? state_type::open : state_type::failed) {}

    [[nodiscard]] constexpr bool next(unsigned char& out) noexcept {
        if (state_ != state_type::open) {
            return false;
        }
        const auto step = detail::read_quoted_text(input_, position_, out);
        if (step == detail::quoted_text_step::byte) {
            return true;
        }
        state_ = step == detail::quoted_text_step::closed ? state_type::closed : state_type::failed;
        return false;
    }

    [[nodiscard]] constexpr bool closed() const noexcept {
        return state_ == state_type::closed;
    }

    [[nodiscard]] constexpr std::size_t consumed() const noexcept {
        return position_;
    }

private:
    enum class state_type : unsigned char { open,
        closed,
        failed };

    std::string_view input_;
    std::size_t position_{1};
    state_type state_;
};

// Byte length of the well-formed quoted-string that starts `input`, quotes
// included, or 0 when `input` does not start with one.
[[nodiscard]] constexpr std::size_t http_quoted_string_size(std::string_view input) noexcept {
    http_quoted_string_cursor cursor(input);
    unsigned char byte = 0;
    while (cursor.next(byte)) {
    }
    return cursor.closed() ? cursor.consumed() : 0;
}

// True when the whole of `value` is exactly one well-formed quoted-string.
[[nodiscard]] constexpr bool is_http_quoted_string(std::string_view value) noexcept {
    return !value.empty() && http_quoted_string_size(value) == value.size();
}

[[nodiscard]] inline bool is_http_token_or_quoted_string(std::string_view value) noexcept {
    if (value.empty()) {
        return false;
    }
    return value.front() == '"' ? is_http_quoted_string(value) : is_valid_http_header_name(value);
}

// Iterates a comma-delimited HTTP field-name list without allocating. Empty
// members are ignored, including an entirely empty list. Each returned view
// borrows the input. Drain next() until it returns nullopt, then check valid()
// to distinguish end from malformed input.
class http_field_name_list final {
public:
    explicit http_field_name_list(borrowed_text field) noexcept :
        remaining_(field.view()) {}

    [[nodiscard]] std::optional<std::string_view> next() noexcept;

    [[nodiscard]] bool valid() const noexcept {
        return finished_ && valid_;
    }

private:
    std::string_view remaining_;
    bool finished_{false};
    bool valid_{false};
};

// RFC 9110 section 5.6.1 deliberately gives senders and recipients different
// list obligations: senders cannot generate empty members, while recipients
// must ignore a reasonable number of them. The HTTP/1 head-size limit bounds
// recipient work, so the tolerant path remains allocation-free and O(head).
enum class http_field_list_role : std::uint8_t { recipient,
    sender };

enum class http_field_list_parse_status : std::uint8_t { ok,
    malformed,
    rejected };

// The one role-aware list walk (RFC 9110 section 5.6.1) over the quote-aware
// splitter: an empty member is malformed for a sender and skipped for a
// recipient; every other member goes to `visitor`, whose non-ok status stops
// the walk and is returned.
template <typename visitor_type>
[[nodiscard]] inline http_field_list_parse_status http_visit_list_members(std::string_view value, http_field_list_role role, visitor_type&& visitor) {
    auto status = http_field_list_parse_status::ok;
    http_visit_comma_separated_quoted_field_items(value, [&status, role, &visitor](std::string_view member) {
        if (member.empty()) {
            if (role == http_field_list_role::sender) {
                status = http_field_list_parse_status::malformed;
            }
        } else {
            status = visitor(member);
        }
        return status == http_field_list_parse_status::ok;
    });
    return status;
}

// `#token` lists: a member that is not a token is malformed; a visitor that
// returns false rejects the field.
template <typename visitor_type>
[[nodiscard]] inline http_field_list_parse_status http_visit_token_list(std::string_view value, http_field_list_role role, visitor_type&& visitor) {
    return http_visit_list_members(value, role, [&visitor](std::string_view member) {
        if (!is_valid_http_header_name(member)) {
            return http_field_list_parse_status::malformed;
        }
        return visitor(member) ? http_field_list_parse_status::ok : http_field_list_parse_status::rejected;
    });
}

// The first nonempty list member accepted by `predicate`, or an empty view.
// Members are not validated; a quoted-string member is never split.
// The returned view borrows `value`.
template <typename predicate_type>
[[nodiscard]] inline std::string_view http_find_header_token(borrowed_text value RUVIA_LIFETIMEBOUND, predicate_type&& predicate) noexcept(noexcept(static_cast<bool>(predicate(std::declval<std::string_view&>())))) {
    std::string_view found;
    http_visit_comma_separated_quoted_field_items(value.view(), [&found, &predicate](std::string_view member) {
        if (!member.empty() && static_cast<bool>(predicate(member))) {
            found = member;
            return false;
        }
        return true;
    });
    return found;
}

struct http_upgrade_protocol final {
    std::string_view name_;
    std::string_view version_;
};

// On success, output borrows value. On failure, output is unchanged.
[[nodiscard]] inline bool http_parse_upgrade_protocol(borrowed_text value, http_upgrade_protocol& output) noexcept {
    const auto text = value.view();
    const auto slash = text.find('/');
    const auto name = slash == std::string_view::npos ? text : text.substr(0, slash);
    const auto version = slash == std::string_view::npos ? std::string_view{} : text.substr(slash + 1);
    if (!is_valid_http_header_name(name) || (slash != std::string_view::npos && (!is_valid_http_header_name(version) || (version.find('/') != std::string_view::npos)))) {
        return false;
    }
    output = http_upgrade_protocol{.name_ = name, .version_ = version};
    return true;
}

[[nodiscard]] inline bool http_upgrade_protocol_equals(const http_upgrade_protocol& left, const http_upgrade_protocol& right) noexcept {
    // RFC 9110 section 7.8: protocol-name is case-insensitive, while an
    // optional protocol-version remains an exact token.
    return http_ascii_equals_ignore_case(left.name_, right.name_) && left.version_ == right.version_;
}

// Incremental Upgrade list parser. It owns repeated-field/list syntax, while
// the visitor owns policy such as whether a selected protocol was offered.
enum class http_upgrade_field_state : std::uint8_t {
    absent,
    present_without_protocol,
    present_with_protocol,
};

class http_upgrade_protocols final {
public:
    [[nodiscard]] http_field_list_parse_status parse_field(std::string_view field_value, http_field_list_role role) noexcept {
        return parse_field(field_value, role, [](const http_upgrade_protocol&) noexcept {
            return true;
        });
    }

    template <typename visitor_type>
    [[nodiscard]] http_field_list_parse_status parse_field(std::string_view field_value, http_field_list_role role, visitor_type&& visitor) noexcept(noexcept(static_cast<bool>(visitor(std::declval<http_upgrade_protocol&>())))) {
        bool parsed_protocol = false;
        const auto status = http_visit_list_members(field_value, role, [&parsed_protocol, &visitor](std::string_view member) {
            http_upgrade_protocol protocol;
            if (!http_parse_upgrade_protocol(member, protocol)) {
                return http_field_list_parse_status::malformed;
            }
            if (!static_cast<bool>(visitor(protocol))) {
                return http_field_list_parse_status::rejected;
            }
            parsed_protocol = true;
            return http_field_list_parse_status::ok;
        });
        if (status != http_field_list_parse_status::ok) {
            return status;
        }
        if (parsed_protocol) {
            state_ = http_upgrade_field_state::present_with_protocol;
        } else if (state_ == http_upgrade_field_state::absent) {
            state_ = http_upgrade_field_state::present_without_protocol;
        }
        return http_field_list_parse_status::ok;
    }

    [[nodiscard]] bool has_field() const noexcept {
        return state_ != http_upgrade_field_state::absent;
    }

    [[nodiscard]] bool has_protocol() const noexcept {
        return state_ == http_upgrade_field_state::present_with_protocol;
    }

private:
    http_upgrade_field_state state_{http_upgrade_field_state::absent};
};

static_assert(std::is_trivially_copyable_v<http_upgrade_protocols>);
static_assert(sizeof(http_upgrade_protocols) == 1);

}  // namespace ruvia

namespace ruvia::detail {

// Accept-style negotiation fields skip empty list items without a role rule;
// grammar-checked lists use http_visit_list_members.
template <typename visitor_type>
inline void http_visit_comma_separated_quoted(std::string_view value, visitor_type&& visitor) {
    http_visit_comma_separated_quoted_field_items(value, [&visitor](std::string_view item) {
        return item.empty() || visitor(item);
    });
}

}  // namespace ruvia::detail
