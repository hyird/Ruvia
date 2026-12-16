#pragma once

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/borrowed_text.h"

namespace ruvia {

class http_response;
class http_response_headers;

namespace detail {
struct http_header_block_access;
struct http_response_header_batch_access;

// The first set high bit identifies the first invalid input byte. DEL detection
// can also mark later bytes, but never changes the position of its first match.
[[nodiscard]] inline std::uint64_t invalid_http_field_value_mask(std::uint64_t bytes_value) noexcept {
    constexpr std::uint64_t ones = 0x0101010101010101ULL;
    constexpr std::uint64_t high_bits = ones * 0x80U;
    constexpr std::uint64_t low_bits = ones * 0x7fU;
    const auto del = bytes_value ^ low_bits;
    // Setting each high bit prevents inter-byte borrow when testing < SP.
    // Exclude original high-bit bytes so obs-text remains valid.
    const auto controls = ~((bytes_value | high_bits) - ones * 0x20U) & ~bytes_value;
    const auto special = (controls | ((del - ones) & ~del)) & high_bits;
    if (special == 0) {
        return 0;
    }
    // This exact HTAB mask cannot carry between bytes or hide a DEL match.
    const auto tabs = bytes_value ^ (ones * 9U);
    const auto tab_bits = ~(((tabs & low_bits) + low_bits) | tabs | low_bits);
    return special & ~tab_bits;
}

[[nodiscard]] inline bool has_invalid_http_field_value_word(std::uint64_t bytes_value) noexcept {
    return invalid_http_field_value_mask(bytes_value) != 0;
}
}  // namespace detail

[[nodiscard]] constexpr bool http_ascii_starts_with_ignore_case(std::string_view text, std::string_view prefix) noexcept {
    return text.size() >= prefix.size() && http_ascii_equals_ignore_case(text.substr(0, prefix.size()), prefix);
}

[[nodiscard]] constexpr bool http_ascii_ends_with_ignore_case(std::string_view text, std::string_view suffix) noexcept {
    return text.size() >= suffix.size() && http_ascii_equals_ignore_case(text.substr(text.size() - suffix.size()), suffix);
}

namespace detail {
inline void http_ascii_lowercase_in_place(char* out, std::size_t size) noexcept {
    std::size_t i = 0;
    for (; i + 8 <= size; i += 8) {
        std::uint64_t w = 0;
        std::memcpy(&w, out + i, 8);
        const std::uint64_t clean = w & 0x7f7f7f7f7f7f7f7fULL;
        const std::uint64_t upper_high = ~w & (clean + 0x3f3f3f3f3f3f3f3fULL) & ~(clean + 0x2525252525252525ULL) & 0x8080808080808080ULL;
        if (upper_high != 0) {
            w |= (upper_high >> 2);
            std::memcpy(out + i, &w, 8);
        }
    }
    for (; i < size; ++i) {
        out[i] = static_cast<char>(http_ascii_to_lower(static_cast<unsigned char>(out[i])));
    }
}
}  // namespace detail

// Owning copy of `text` with ASCII letters lowercased; other bytes are kept.
[[nodiscard]] inline std::string http_ascii_lowercase(std::string_view text) {
    std::string result(text);
    detail::http_ascii_lowercase_in_place(result.data(), result.size());
    return result;
}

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

// Find the first non-token byte. Independent table loads let valid runs avoid
// one loop branch per byte; the final scan preserves the exact stop position.
[[nodiscard]] inline std::size_t http_token_prefix_size(std::string_view value) noexcept {
    std::size_t index = 0;
    while (value.size() - index >= 4) {
        const auto* bytes_value = value.data() + index;
        // Plain bool operands keep the bitwise '&' branchless without the
        // short-circuit warning on call operands.
        const bool first = is_http_token_char(static_cast<unsigned char>(bytes_value[0]));
        const bool second = is_http_token_char(static_cast<unsigned char>(bytes_value[1]));
        const bool third = is_http_token_char(static_cast<unsigned char>(bytes_value[2]));
        const bool fourth = is_http_token_char(static_cast<unsigned char>(bytes_value[3]));
        if (!(first & second & third & fourth)) {
            break;
        }
        index += 4;
    }
    while (index < value.size() && is_http_token_char(static_cast<unsigned char>(value[index]))) {
        ++index;
    }
    return index;
}

namespace detail {
// Keep bulk-scan register use outside inlined short-value callers.
[[nodiscard]] bool is_valid_long_http_field_value_bytes(const char* data, std::size_t size) noexcept;
}  // namespace detail

// Byte repertoire only. Field parsing separately handles leading/trailing OWS.
[[nodiscard]] inline bool is_valid_http_field_value_bytes(std::string_view value) noexcept {
    const std::size_t size = value.size();
    if (size >= 8) {
        if (size <= 16) {
            std::uint64_t first = 0;
            std::uint64_t last = 0;
            std::memcpy(&first, value.data(), 8);
            std::memcpy(&last, value.data() + size - 8, 8);
            return !detail::has_invalid_http_field_value_word(first) && !detail::has_invalid_http_field_value_word(last);
        }
        if (size > 64) {
            return detail::is_valid_long_http_field_value_bytes(value.data(), size);
        }
        std::size_t index = 0;
        for (; index + 8 <= size; index += 8) {
            std::uint64_t word = 0;
            std::memcpy(&word, value.data() + index, 8);
            if (detail::has_invalid_http_field_value_word(word)) {
                return false;
            }
        }
        if (index < size) {
            std::uint64_t tail = 0;
            std::memcpy(&tail, value.data() + size - 8, 8);
            return !detail::has_invalid_http_field_value_word(tail);
        }
        return true;
    }
    for (std::size_t index = 0; index < size; ++index) {
        if (!is_http_field_value_char(static_cast<unsigned char>(value[index]))) {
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

// 校验单个出站响应字段：上述名称/规范化值语法及响应发送方的已知字段
// 语义（Content-Type、Content-Encoding、Trailer），不分配内存。
// 不应用请求专属字段语义或请求托管字段黑名单，不用于接收方校验。
// 调用方仍负责重复字段、版本相关连接/分帧规则、应用禁改字段政策和
// 完整响应约束；返回 true 不代表该字段在任意响应上下文中都可发送。
[[nodiscard]] bool is_valid_http_response_field(std::string_view name, std::string_view value) noexcept;

// Index of the next `delimiter` at or after `start` that is outside an RFC 9110
// section 5.6.4 quoted-string, or value.size() when there is none. A quoted-pair
// (`\"`) does not end the string. This is the only quote-aware delimiter scan;
// every list and parameter visitor below is built on it.
[[nodiscard]] constexpr std::size_t http_find_unquoted_delimiter(std::string_view value, std::size_t start, char delimiter) noexcept {
    if (start >= value.size()) {
        return value.size();
    }
    bool quoted = false;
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
// quotes. Do not use for Cookie: RFC 6265 gives '"' no special meaning there.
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
        if (position_ == input_.size()) {
            state_ = state_type::failed;
            return false;
        }
        auto byte = static_cast<unsigned char>(input_[position_++]);
        if (byte == '"') {
            state_ = state_type::closed;
            return false;
        }
        if (byte == '\\') {
            if (position_ == input_.size()) {
                state_ = state_type::failed;
                return false;
            }
            byte = static_cast<unsigned char>(input_[position_++]);
        }
        if (!is_http_field_value_char(byte)) {
            state_ = state_type::failed;
            return false;
        }
        out = byte;
        return true;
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

namespace ruvia {

// An owned field returned by protocol parsers and events. The same value type
// represents initial fields and trailers for requests and responses.
class http_header final {
public:
    http_header(std::string_view name, std::string_view value) :
        http_header(name, value, name_case::preserve) {}

    http_header(const http_header& other) :
        bytes_(!other.owned_ ? other.bytes_ : nullptr),
        name_size_(other.name_size_),
        value_size_(other.value_size_),
        owned_(other.owned_) {
        if (owned_) {
            const auto size = name_size_ + value_size_;
            if (size != 0) {
                auto owned = std::make_unique_for_overwrite<char[]>(size);
                std::memcpy(owned.get(), other.bytes_, size);
                bytes_ = owned.release();
            }
        }
    }

    http_header(http_header&& other) noexcept :
        bytes_(std::exchange(other.bytes_, nullptr)),
        name_size_(std::exchange(other.name_size_, 0)),
        value_size_(std::exchange(other.value_size_, 0)),
        owned_(std::exchange(other.owned_, false)) {}

    http_header& operator=(const http_header& other) {
        if (this != &other) {
            http_header replacement(other);
            swap_storage(replacement);
        }
        return *this;
    }

    http_header& operator=(http_header&& other) noexcept {
        if (this != &other) {
            http_header retired(std::move(*this));
            bytes_ = std::exchange(other.bytes_, nullptr);
            name_size_ = std::exchange(other.name_size_, 0);
            value_size_ = std::exchange(other.value_size_, 0);
            owned_ = std::exchange(other.owned_, false);
        }
        return *this;
    }

    ~http_header() noexcept {
        release();
    }

    // Owning boundaries that normalize field names lower-case them while
    // copying, so the field still costs one allocation.
    [[nodiscard]] static http_header with_lowercase_name(std::string_view name, std::string_view value) {
        return http_header(name, value, name_case::lowercase);
    }

    [[nodiscard]] std::string_view name() const& noexcept RUVIA_LIFETIMEBOUND {
        return name_size_ != 0 ? std::string_view(bytes_, name_size_) : std::string_view{};
    }
    std::string_view name() const&& = delete;
    [[nodiscard]] std::string_view value() const& noexcept RUVIA_LIFETIMEBOUND {
        return value_size_ != 0 ? std::string_view(bytes_ + name_size_, value_size_) : std::string_view{};
    }
    std::string_view value() const&& = delete;

private:
    friend class websocket_client_negotiation;
    friend class http_cors_policy;

    constexpr http_header() noexcept = default;

    constexpr http_header(const char* static_bytes, std::size_t name_size, std::size_t value_size) noexcept :
        bytes_(static_bytes),
        name_size_(name_size),
        value_size_(value_size),
        owned_(false) {}

    enum class name_case : std::uint8_t { preserve,
        lowercase };

    http_header(std::string_view name, std::string_view value, name_case casing) :
        http_header(name, value.size(), casing, [value](char* output) noexcept {
            std::memcpy(output, value.data(), value.size());
        }) {}

    template <typename fill_type>
    http_header(std::string_view name, std::size_t value_size, name_case casing, fill_type fill) :
        name_size_(name.size()),
        value_size_(value_size),
        owned_(true) {
        if (value_size_ > (std::numeric_limits<std::size_t>::max)() - name_size_) {
            throw std::length_error("HTTP header storage size overflows size_t");
        }
        const auto size = name_size_ + value_size_;
        if (size != 0) {
            auto owned = std::make_unique_for_overwrite<char[]>(size);
            if (casing == name_case::lowercase) {
                for (std::size_t index = 0; index < name_size_; ++index) {
                    owned[index] = static_cast<char>(http_ascii_to_lower(static_cast<unsigned char>(name[index])));
                }
            } else if (!name.empty()) {
                std::memcpy(owned.get(), name.data(), name_size_);
            }
            if (value_size_ != 0) {
                fill(owned.get() + name_size_);
            }
            bytes_ = owned.release();
        }
    }

    void release() noexcept {
        auto* const bytes = std::exchange(bytes_, nullptr);
        name_size_ = 0;
        value_size_ = 0;
        if (std::exchange(owned_, false) && bytes != nullptr) {
            const std::unique_ptr<const char[]> retired(bytes);
        }
    }

    void swap_storage(http_header& other) noexcept {
        std::swap(bytes_, other.bytes_);
        std::swap(name_size_, other.name_size_);
        std::swap(value_size_, other.value_size_);
        std::swap(owned_, other.owned_);
    }

    const char* bytes_{nullptr};
    std::size_t name_size_{};
    std::size_t value_size_{};
    bool owned_{false};
};

class http_header_view final {
public:
    constexpr http_header_view() noexcept = default;

    constexpr http_header_view(borrowed_text name, borrowed_text value) noexcept :
        name_(name.view()),
        value_(value.view()) {}

    [[nodiscard]] constexpr std::string_view name() const noexcept {
        return name_;
    }

    [[nodiscard]] constexpr std::string_view value() const noexcept {
        return value_;
    }

private:
    std::string_view name_;
    std::string_view value_;
};

// Zero-copy HTTP header-view span held by a request, response, handshake, or
// client option struct. Like borrowed_text, it accepts borrowed spans and
// contiguous owning-container lvalues while rejecting temporary owning
// containers (std::vector, std::array) and initializer_list
// values whose backing storage would expire before the struct is consumed.
using borrowed_http_headers = borrowed_span<http_header_view>;

static_assert(sizeof(borrowed_http_headers) == sizeof(std::span<const http_header_view>));

// Field text must remain valid after the accessor returns.
template <typename field_type>
concept http_header_field = requires(const std::remove_reference_t<field_type>& field) {
    { field.name() } -> std::convertible_to<std::string_view>;
    { field.value() } -> std::convertible_to<std::string_view>;
    requires(!detail::http_temporary_owning_char_string<decltype(field.name())>);
    requires(!detail::http_temporary_owning_char_string<decltype(field.value())>);
};

template <typename range_type>
concept http_header_field_range = std::ranges::forward_range<const std::remove_cvref_t<range_type>> && std::ranges::sized_range<const std::remove_cvref_t<range_type>> && http_header_field<std::ranges::range_reference_t<const std::remove_cvref_t<range_type>>> && requires(std::ranges::iterator_t<const std::remove_cvref_t<range_type>> cursor) {
    // A local const reference must not hide an owning field's rvalue guards.
    requires std::is_reference_v<decltype(*cursor)> || requires {
        { (*cursor).name() } -> std::convertible_to<std::string_view>;
        { (*cursor).value() } -> std::convertible_to<std::string_view>;
    };
};

using http_unique_field_lookup = unique_lookup<std::string_view>;

// Contiguous single-arena owner for decoded HTTP field lines (response heads,
// trailers, and push promises). Avoids per-field string heap allocations while
// exposing value-returning http_header_view iteration and lookups.
class http_header_block final {
public:
    struct entry final {
        std::size_t name_offset_{0};
        std::size_t name_length_{0};
        std::size_t value_offset_{0};
        std::size_t value_length_{0};
    };

    using value_type = http_header_view;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;

    class const_iterator final {
    public:
        using iterator_concept = std::random_access_iterator_tag;
        using iterator_category = std::input_iterator_tag;
        using value_type = http_header_view;
        using difference_type = std::ptrdiff_t;

        struct arrow_proxy final {
            http_header_view value_;

            [[nodiscard]] constexpr const http_header_view* operator->() const noexcept {
                return &value_;
            }
        };

        constexpr const_iterator() noexcept = default;

        [[nodiscard]] http_header_view operator*() const noexcept;
        [[nodiscard]] arrow_proxy operator->() const noexcept {
            return {**this};
        }
        [[nodiscard]] http_header_view operator[](difference_type offset) const noexcept;

        constexpr const_iterator& operator++() noexcept {
            ++index_;
            return *this;
        }
        constexpr const_iterator operator++(int) noexcept {
            auto copy = *this;
            ++index_;
            return copy;
        }
        constexpr const_iterator& operator--() noexcept {
            --index_;
            return *this;
        }
        constexpr const_iterator operator--(int) noexcept {
            auto copy = *this;
            --index_;
            return copy;
        }
        constexpr const_iterator& operator+=(difference_type offset) noexcept {
            index_ = static_cast<std::size_t>(static_cast<difference_type>(index_) + offset);
            return *this;
        }
        constexpr const_iterator& operator-=(difference_type offset) noexcept {
            index_ = static_cast<std::size_t>(static_cast<difference_type>(index_) - offset);
            return *this;
        }
        [[nodiscard]] friend constexpr const_iterator operator+(const_iterator cursor, difference_type offset) noexcept {
            cursor += offset;
            return cursor;
        }
        [[nodiscard]] friend constexpr const_iterator operator+(difference_type offset, const_iterator cursor) noexcept {
            cursor += offset;
            return cursor;
        }
        [[nodiscard]] friend constexpr const_iterator operator-(const_iterator cursor, difference_type offset) noexcept {
            cursor -= offset;
            return cursor;
        }
        [[nodiscard]] friend constexpr difference_type operator-(const const_iterator& left, const const_iterator& right) noexcept {
            return static_cast<difference_type>(left.index_) - static_cast<difference_type>(right.index_);
        }
        [[nodiscard]] constexpr bool operator==(const const_iterator&) const noexcept = default;
        [[nodiscard]] constexpr auto operator<=>(const const_iterator&) const noexcept = default;

    private:
        friend class http_header_block;
        constexpr const_iterator(const http_header_block* owner, std::size_t index) noexcept :
            owner_(owner),
            index_(index) {}

        const http_header_block* owner_{nullptr};
        std::size_t index_{0};
    };

    http_header_block() noexcept = default;

    [[nodiscard]] std::size_t size() const noexcept {
        return entries_.size();
    }
    [[nodiscard]] bool empty() const noexcept {
        return entries_.empty();
    }
    [[nodiscard]] std::size_t storage_bytes() const noexcept {
        return storage_.size();
    }
    [[nodiscard]] std::size_t heap_bytes() const noexcept {
        static const auto inline_capacity = std::string{}.capacity();
        const auto bytes = storage_.capacity() > inline_capacity ? storage_.capacity() : 0;
        const auto entries = entries_.capacity() * sizeof(field_ends);
        return bytes > (std::numeric_limits<std::size_t>::max)() - entries ? (std::numeric_limits<std::size_t>::max)() : bytes + entries;
    }
    // Compact both the field directory and its byte store without reallocating.
    template <typename predicate>
        requires std::is_nothrow_invocable_r_v<bool, predicate&, http_header_view>
    void erase_if(predicate remove) noexcept {
        std::size_t kept = 0, start = 0, removed = 0, run = 0;
        // Move each uninterrupted run of retained fields just once.
        const auto compact_run = [&]() noexcept {
            if (removed != 0 && run != start) {
                std::memmove(storage_.data() + (run - removed), storage_.data() + run, start - run);
            }
        };
        for (std::size_t i = 0; i < size(); ++i) {
            const auto ends = entries_[i];
            if (remove(field_view(start, ends))) {
                compact_run();
                removed += ends.value_end_ - start;
                run = ends.value_end_;
            } else {
                if (kept != i) {
                    entries_[kept] = {ends.name_end_ - removed, ends.value_end_ - removed};
                }
                ++kept;
            }
            start = ends.value_end_;
        }
        if (kept != size()) {
            compact_run();
            entries_.resize(kept);
            storage_.resize(start - removed);
        }
    }
    [[nodiscard]] std::string_view storage_view() const& noexcept RUVIA_LIFETIMEBOUND {
        return storage_;
    }
    std::string_view storage_view() const&& = delete;

    [[nodiscard]] http_header_view operator[](std::size_t index) const& noexcept RUVIA_LIFETIMEBOUND {
        return field_view(index == 0 ? 0 : entries_[index - 1].value_end_, entries_[index]);
    }
    http_header_view operator[](std::size_t) const&& = delete;

    [[nodiscard]] http_header_view front() const& noexcept RUVIA_LIFETIMEBOUND {
        return (*this)[0];
    }
    http_header_view front() const&& = delete;

    [[nodiscard]] http_header_view back() const& noexcept RUVIA_LIFETIMEBOUND {
        return (*this)[entries_.size() - 1];
    }
    http_header_view back() const&& = delete;

    [[nodiscard]] const_iterator begin() const& noexcept RUVIA_LIFETIMEBOUND {
        return {this, 0};
    }
    const_iterator begin() const&& = delete;

    [[nodiscard]] const_iterator end() const& noexcept RUVIA_LIFETIMEBOUND {
        return {this, entries_.size()};
    }
    const_iterator end() const&& = delete;

    [[nodiscard]] const_iterator cbegin() const& noexcept RUVIA_LIFETIMEBOUND {
        return begin();
    }
    const_iterator cbegin() const&& = delete;

    [[nodiscard]] const_iterator cend() const& noexcept RUVIA_LIFETIMEBOUND {
        return end();
    }
    const_iterator cend() const&& = delete;

    [[nodiscard]] std::optional<std::string_view> find(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND;
    std::optional<std::string_view> find(std::string_view) const&& = delete;
    [[nodiscard]] http_unique_field_lookup find_unique(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND;
    http_unique_field_lookup find_unique(std::string_view) const&& = delete;

    void reserve(std::size_t entry_count);
    void reserve(std::size_t entry_count, std::size_t storage_bytes_capacity);
    void clear() noexcept {
        entries_.clear();
        storage_.clear();
    }

    void append(std::string_view name, std::string_view value);
    void append(http_header_view field) {
        append(field.name(), field.value());
    }
    void append_lowercase(std::string_view name, std::string_view value);
    friend bool operator==(const http_header_block& left, const http_header_block& right) noexcept;

private:
    friend struct detail::http_header_block_access;

    // Text is packed without gaps: the previous value ends where this name begins.
    struct field_ends final {
        std::size_t name_end_;
        std::size_t value_end_;

        bool operator==(const field_ends&) const noexcept = default;
    };

    [[nodiscard]] http_header_view field_view(std::size_t start, field_ends ends) const noexcept {
        return {
            std::string_view(storage_.data() + start, ends.name_end_ - start),
            std::string_view(storage_.data() + ends.name_end_, ends.value_end_ - ends.name_end_),
        };
    }

    std::string storage_;
    std::vector<field_ends> entries_;
};

inline http_header_view http_header_block::const_iterator::operator*() const noexcept {
    return (*owner_)[index_];
}

inline http_header_view http_header_block::const_iterator::operator[](difference_type offset) const noexcept {
    return (*owner_)[static_cast<std::size_t>(static_cast<difference_type>(index_) + offset)];
}

class http_header_range_view;

// A message exposing its fields through headers(). The range must survive the
// accessor call: return an lvalue reference or a borrowed range.
template <typename message_type>
concept http_header_field_message = !http_header_field_range<message_type> && requires(const std::remove_cvref_t<message_type>& message) {
    { message.headers() } -> http_header_field_range;
    requires std::ranges::borrowed_range<decltype(message.headers())>;
};

// Anything a function can read header fields from: a sized forward range of
// fields, a message exposing one through headers(), or an already bound view.
template <typename source_type>
concept http_header_field_source = std::same_as<std::remove_cvref_t<source_type>, http_header_range_view> || http_header_field_range<source_type> || http_header_field_message<source_type>;

// The single read-only header parameter: a type-erased view over a field
// range or message, so a function reading fields is declared once, as
// `const http_header_range_view&`, and accepts every header container. It
// borrows the source for the call that receives it and, like argument_list,
// also binds a temporary container: that storage lasts for the full call
// expression. The view is neither copyable nor movable; direct construction
// still requires the source storage to outlive the view.
class http_header_range_view final {
public:
    using accessor_type = http_header_view (*)(const void*, std::size_t) noexcept;

    constexpr http_header_range_view() noexcept = default;

    template <http_header_field_range range_type>
    constexpr http_header_range_view(const range_type& fields RUVIA_LIFETIMEBOUND) noexcept :
        http_header_range_view(fields, bind_range_tag{}) {}

    // A contiguous borrowed range (e.g. span) supplies a data pointer. The
    // view does not retain the range object itself.
    template <http_header_field_range range_type>
        requires std::ranges::contiguous_range<const range_type> && std::ranges::borrowed_range<range_type>
    constexpr http_header_range_view(const range_type& fields) noexcept :
        http_header_range_view(fields, bind_range_tag{}) {}

    template <http_header_field_message message_type>
    constexpr http_header_range_view(const message_type& message RUVIA_LIFETIMEBOUND) noexcept :
        http_header_range_view(message.headers(), bind_range_tag{}) {
        using header_range = decltype(message.headers());
        static_assert(std::same_as<std::remove_cvref_t<header_range>, http_header_range_view> || std::ranges::contiguous_range<header_range> || std::is_lvalue_reference_v<header_range>,
            "A non-contiguous message header range other than http_header_range_view must be returned by reference");
    }

    http_header_range_view(const http_header_range_view&) = delete;
    http_header_range_view& operator=(const http_header_range_view&) = delete;

    [[nodiscard]] constexpr std::size_t size() const noexcept {
        return size_;
    }

    [[nodiscard]] constexpr bool empty() const noexcept {
        return size_ == 0;
    }

    [[nodiscard]] constexpr http_header_view operator[](std::size_t index) const noexcept {
        return at_(data_, index);
    }

    // Iteration is linear for every source; indexed access to a forward-only
    // source advances from its beginning.

    class iterator final {
    public:
        using iterator_concept = std::forward_iterator_tag;
        using iterator_category = std::input_iterator_tag;
        using value_type = http_header_view;
        using difference_type = std::ptrdiff_t;

        constexpr iterator() noexcept = default;
        constexpr iterator(const void* data, accessor_type at, std::size_t index) noexcept :
            data_(data),
            at_(at),
            index_(index) {}

        iterator(const void* data, accessor_type at, std::size_t index,
            void (*begin_cursor)(const void*, std::byte*) noexcept,
            http_header_view (*read_cursor)(const std::byte*) noexcept,
            void (*next_cursor)(std::byte*) noexcept) noexcept :
            iterator(data, at, index) {
            read_cursor_ = read_cursor;
            next_cursor_ = next_cursor;
            begin_cursor(data, cursor_.data());
        }

        [[nodiscard]] constexpr http_header_view operator*() const noexcept {
            return read_cursor_ != nullptr ? read_cursor_(cursor_.data()) : at_(data_, index_);
        }
        constexpr iterator& operator++() noexcept {
            if (next_cursor_ != nullptr) {
                next_cursor_(cursor_.data());
            }
            ++index_;
            return *this;
        }
        constexpr iterator operator++(int) noexcept {
            auto copy = *this;
            ++*this;
            return copy;
        }
        [[nodiscard]] friend constexpr bool operator==(const iterator& left, const iterator& right) noexcept {
            return left.data_ == right.data_ && left.index_ == right.index_;
        }

    private:
        const void* data_{nullptr};
        accessor_type at_{nullptr};
        std::size_t index_{0};
        std::array<std::byte, 4 * sizeof(void*)> cursor_{};
        http_header_view (*read_cursor_)(const std::byte*) noexcept {nullptr};
        void (*next_cursor_)(std::byte*) noexcept {nullptr};
    };

    [[nodiscard]] constexpr iterator begin() const noexcept {
        if (begin_cursor_ != nullptr) {
            return {data_, at_, 0, begin_cursor_, read_cursor_, next_cursor_};
        }
        return {data_, at_, 0};
    }

    [[nodiscard]] constexpr iterator end() const noexcept {
        return {data_, at_, size_};
    }

private:
    struct bind_range_tag final {};

    // A message can already return an erased view. Retain its underlying
    // source and cursor operations, not a pointer to its temporary wrapper.
    constexpr http_header_range_view(const http_header_range_view& fields, bind_range_tag) noexcept :
        data_(fields.data_),
        size_(fields.size_),
        at_(fields.at_),
        begin_cursor_(fields.begin_cursor_),
        read_cursor_(fields.read_cursor_),
        next_cursor_(fields.next_cursor_) {}

    template <http_header_field_range range_type>
    constexpr http_header_range_view(const range_type& fields, bind_range_tag) noexcept :
        size_(std::ranges::size(fields)) {
        if constexpr (std::ranges::contiguous_range<const range_type>) {
            data_ = std::ranges::data(fields);
            at_ = +[](const void* base, std::size_t index) noexcept -> http_header_view {
                const auto& field = static_cast<const std::ranges::range_value_t<const range_type>*>(base)[index];
                return {field.name(), field.value()};
            };
        } else {
            using cursor_type = std::ranges::iterator_t<const range_type>;
            static_assert(std::is_trivially_copyable_v<cursor_type> && sizeof(cursor_type) <= cursor_bytes,
                "Non-contiguous header iterators must fit the allocation-free cursor");
            data_ = &fields;
            at_ = +[](const void* base, std::size_t index) noexcept -> http_header_view {
                const auto& field = *std::ranges::next(std::ranges::begin(*static_cast<const range_type*>(base)), static_cast<std::ranges::range_difference_t<const range_type>>(index));
                return {field.name(), field.value()};
            };
            begin_cursor_ = +[](const void* base, std::byte* storage) noexcept {
                const auto cursor = std::ranges::begin(*static_cast<const range_type*>(base));
                std::memcpy(storage, &cursor, sizeof(cursor));
            };
            read_cursor_ = +[](const std::byte* storage) noexcept -> http_header_view {
                cursor_type cursor;
                std::memcpy(&cursor, storage, sizeof(cursor));
                const auto& field = *cursor;
                return {field.name(), field.value()};
            };
            next_cursor_ = +[](std::byte* storage) noexcept {
                cursor_type cursor;
                std::memcpy(&cursor, storage, sizeof(cursor));
                ++cursor;
                std::memcpy(storage, &cursor, sizeof(cursor));
            };
        }
    }

    const void* data_{nullptr};
    static constexpr std::size_t cursor_bytes = 4 * sizeof(void*);
    std::size_t size_{0};
    accessor_type at_{nullptr};
    void (*begin_cursor_)(const void*, std::byte*) noexcept {nullptr};
    http_header_view (*read_cursor_)(const std::byte*) noexcept {nullptr};
    void (*next_cursor_)(std::byte*) noexcept {nullptr};
};

template <typename source_type>
concept http_borrowed_header_source = http_header_field_source<source_type> &&
    (std::is_lvalue_reference_v<source_type&&> ||
        (http_header_field_range<source_type> && std::ranges::borrowed_range<source_type>) ||
        (http_header_field_message<source_type> && requires(source_type&& source) {
            { std::forward<source_type>(source).headers() } -> http_header_field_range;
            requires std::ranges::borrowed_range<decltype(std::forward<source_type>(source).headers())>;
        }));

namespace detail {

template <http_borrowed_header_source source_type>
[[nodiscard]] constexpr decltype(auto) http_lookup_header_lines(source_type&& source) noexcept {
    if constexpr (!http_header_field_message<source_type>) {
        return std::as_const(source);
    } else if constexpr (std::is_lvalue_reference_v<source_type&&>) {
        return std::as_const(source).headers();
    } else {
        // The borrow check for a temporary message applies to this overload.
        return std::forward<source_type>(source).headers();
    }
}

}  // namespace detail

// Case-insensitive field-name match over any header field source; stops at
// the second occurrence. The found value borrows the source's field storage.
// Only lvalue owners and borrowed views (including temporary spans) may escape.
template <http_borrowed_header_source source_type>
[[nodiscard]] constexpr http_unique_field_lookup find_unique_http_header(source_type&& fields, std::string_view name) noexcept {
    const auto& lines = detail::http_lookup_header_lines(std::forward<source_type>(fields));
    http_unique_field_lookup result;
    for (const auto& field : lines) {
        if (http_ascii_equals_ignore_case(field.name(), name)) {
            result.add_occurrence(field.value());
            if (result.status_ == unique_lookup_status::repeated) {
                break;
            }
        }
    }
    return result;
}

// Singular convenience accessors over received fields select the first
// matching field line (see doc/ruvia-http.md#api-http-header-h) without copying its value.
template <http_borrowed_header_source source_type>
[[nodiscard]] constexpr std::optional<std::string_view> find_first_http_header(source_type&& fields, std::string_view name) noexcept {
    const auto& lines = detail::http_lookup_header_lines(std::forward<source_type>(fields));
    for (const auto& field : lines) {
        if (http_ascii_equals_ignore_case(field.name(), name)) {
            return std::string_view(field.value());
        }
    }
    return std::nullopt;
}

// The single mutable header parameter: a header container edited in place,
// so a function rewriting fields is declared once and accepts an lvalue
// std::vector<http_header>, http_response_headers or http_response. A
// response target keeps its own field rules: names and values are validated
// and a rejected one throws std::invalid_argument. The container is borrowed
// for the duration of the call that receives this parameter.
//
// Each operation below either applies completely or leaves the container
// unchanged, and the removals cannot fail. An edit that writes more than once
// goes through transact().
class editable_http_headers final {
public:
    editable_http_headers(std::vector<http_header>& fields) noexcept :
        target_(&fields) {}
    editable_http_headers(http_response_headers& block) noexcept :
        target_(&block) {}
    editable_http_headers(http_response& response) noexcept;

    // Current field lines. Any mutation below invalidates the view.
    [[nodiscard]] http_header_range_view headers() const noexcept;
    // Erases every line named `name` (case-insensitive); a name no field can
    // carry erases nothing. `name` may borrow from one of this container's own lines.
    void remove(std::string_view name) noexcept;
    // Erases every line whose name `matches`.
    template <typename predicate_type>
        requires std::is_nothrow_invocable_r_v<bool, predicate_type&, std::string_view>
    void remove_if(predicate_type&& matches) noexcept {
        auto invoke = [&matches](std::string_view field_name) noexcept -> bool {
            return static_cast<bool>(matches(field_name));
        };
        remove_matching(&invoke, [](void* context, std::string_view field_name) noexcept -> bool {
            return (*static_cast<decltype(invoke)*>(context))(field_name);
        });
    }
    // Leaves exactly one line for `name`: the first existing line is replaced
    // and later ones are erased, or the line is added.
    void set(std::string_view name, std::string_view value);
    // Adds one more line for `name`, keeping existing ones.
    void append(std::string_view name, std::string_view value);

    // Runs a multi-write edit as one atomic header transaction. Every target
    // (std::vector<http_header>, http_response_headers, or http_response) is
    // edited through a staged candidate copy (with room for `additional_fields`
    // more lines) and published via a noexcept swap/commit only after `edit`
    // returns, so a throwing write leaves the target unchanged.
    template <std::invocable<editable_http_headers> edit_type>
    void transact(edit_type edit, std::size_t additional_fields = 0) {
        run_transaction(
            [](void* callable, editable_http_headers candidate) {
            (*static_cast<edit_type*>(callable))(candidate);
        },
            &edit, additional_fields);
    }

private:
    friend struct detail::http_response_header_batch_access;

    void remove_matching(void* context, bool (*matches)(void*, std::string_view) noexcept) noexcept;
    void run_transaction(void (*edit)(void* callable, editable_http_headers candidate), void* callable, std::size_t additional_fields);

    std::variant<std::vector<http_header>*, http_response_headers*> target_;
};

}  // namespace ruvia

namespace std::ranges {

template <>
inline constexpr bool enable_borrowed_range<ruvia::http_header_range_view> = true;

}  // namespace std::ranges
