#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#endif

#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/detail/fnv1a.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_status.h"
#include "ruvia/utf8.h"

namespace ruvia::detail {

[[nodiscard]] constexpr std::uint64_t http_ascii_case_insensitive_hash(std::string_view text) noexcept {
    auto hash = fnv1a_offset_basis;
    for (const char byte : text) {
        hash = fnv1a_accumulate_byte(hash, http_ascii_to_lower(static_cast<unsigned char>(byte)));
    }
    return hash;
}

// Skip whitespace and nested comments between tokens in an unfolded MIME
// field or an RFC 5322 mailbox. An unterminated comment fails the field.
[[nodiscard]] bool http_consume_mime_spacing(std::string_view& input) noexcept;

struct http_field_name_member final {
    std::optional<std::string_view> name_;
    bool has_more_{false};
};

inline void skip_http_ows(std::string_view& input) noexcept {
    while (!input.empty() && is_http_ows_char(input.front())) {
        input.remove_prefix(1);
    }
}

[[nodiscard]] inline std::string_view take_http_token(std::string_view& input) noexcept {
    const auto token = input.substr(0, http_token_prefix_size(input));
    input.remove_prefix(token.size());
    return token;
}

// An engaged empty name denotes an empty member; nullopt denotes bad syntax.
// Leave the empty member after a trailing comma for the next call.
[[nodiscard]] inline http_field_name_member read_http_field_name_member(std::string_view& remaining) noexcept {
    skip_http_ows(remaining);
    const auto name = take_http_token(remaining);
    skip_http_ows(remaining);
    if (remaining.empty()) {
        return {name, false};
    }
    if (remaining.front() != ',') {
        return {};
    }
    remaining.remove_prefix(1);
    return {name, true};
}

// An exact reserve(n) (libc++) would turn small appends into quadratic copying.
template <typename container_type>
[[nodiscard]] std::size_t geometric_capacity(const container_type& container, std::size_t required) {
    const auto capacity = container.capacity();
    if (required <= capacity) {
        return capacity;
    }
    const auto max_size = container.max_size();
    if (required > max_size) {
        throw std::length_error("container capacity overflow");
    }
    const auto doubled = capacity > max_size / 2 ? max_size : capacity * 2;
    return (std::max)(required, doubled);
}

template <typename container_type>
void reserve_geometric(container_type& container, std::size_t required) {
    if (required > container.capacity()) {
        container.reserve(geometric_capacity(container, required));
    }
}

// Builds comma-separated field text without allocating for short values.
class http_field_list_text final {
public:
    http_field_list_text() noexcept = default;
    http_field_list_text(const http_field_list_text&) = delete;
    http_field_list_text& operator=(const http_field_list_text&) = delete;

    // An empty continuation still contributes its joining comma.
    void append_member(std::string_view member, std::string_view suffix = {}) {
        if (!empty()) {
            append_bytes(", ");
        }
        if (!member.empty()) {
            append_bytes(member);
        }
        if (!suffix.empty()) {
            append_bytes(suffix);
        }
    }

    // Discard a partially written suffix, even if it caused a spill.
    void truncate(std::size_t size) noexcept {
        if (overflow_.empty()) {
            size_ = size;
        } else {
            overflow_.resize(size);
        }
    }

    [[nodiscard]] bool empty() const noexcept {
        return size_ == 0 && overflow_.empty();
    }

    void clear() noexcept {
        size_ = 0;
        overflow_.clear();
    }

    // The next append invalidates the view.
    [[nodiscard]] std::string_view view() const& noexcept {
        return overflow_.empty() ? std::string_view(buffer_.data(), size_) : std::string_view(overflow_);
    }

    std::string_view view() const&& = delete;

    [[nodiscard]] std::string take() && {
        return overflow_.empty() ? std::string(buffer_.data(), size_) : std::move(overflow_);
    }

    void append_bytes(std::string_view text) {
        if (!overflow_.empty()) {
            overflow_.append(text);
            return;
        }
        if (text.size() <= buffer_.size() - size_) {
            std::memcpy(buffer_.data() + size_, text.data(), text.size());
            size_ += text.size();
            return;
        }
        if (text.size() > overflow_.max_size() - size_) {
            throw std::length_error("HTTP field list exceeds string capacity");
        }
        overflow_.reserve((std::max)(2 * buffer_.size(), size_ + text.size()));
        overflow_.append(buffer_.data(), size_);
        overflow_.append(text);
    }

private:
    std::array<char, 256> buffer_;
    std::size_t size_{0};
    std::string overflow_;
};

// A source can borrow a slice of the destination as it grows by appending.
// Store an offset into its original prefix and remember the old NUL separately.
class http_append_text_source final {
public:
    http_append_text_source() noexcept = default;

    http_append_text_source(std::string_view text, std::string_view output) noexcept :
        prefix_size_(text.size()) {
        if (text.empty()) {
            return;
        }
        if (address_within_closed_range(text.data(), output.data(), output.size())) {
            offset_ = static_cast<std::size_t>(text.data() - output.data());
            if (text.size() - 1 == output.size() - offset_) {
                --prefix_size_;
                trailing_nul_ = true;
            }
        } else {
            external_ = text.data();
        }
    }

    // Excludes the saved terminator. Reacquire this view after appending.
    [[nodiscard]] std::string_view prefix(std::string_view output) const noexcept {
        if (prefix_size_ == 0) {
            return {};
        }
        return {external_ ? external_ : output.data() + offset_, prefix_size_};
    }

    // `begin` is at most the prefix size. A slice reaching the original
    // terminator includes it even after appends have replaced that byte.
    void append(std::string& output, std::size_t begin = 0, std::size_t count = std::string_view::npos) const {
        const auto bytes = (std::min)(count, prefix_size_ - begin);
        const bool include_nul = trailing_nul_ && bytes < count;
        if (include_nul) {
            if (bytes >= output.max_size() - output.size()) {
                throw std::length_error("HTTP text capacity overflow");
            }
            reserve_geometric(output, output.size() + bytes + 1);
        }
        if (bytes != 0) {
            output.append(prefix(output).data() + begin, bytes);
        }
        if (include_nul) {
            output.push_back('\0');
        }
    }

private:
    const char* external_{nullptr};
    std::size_t prefix_size_{0};
    std::size_t offset_{0};
    bool trailing_nul_{false};
};

[[nodiscard]] inline bool http_text_overlaps(std::string_view left, std::string_view right) noexcept {
    if (left.empty() || right.empty()) {
        return false;
    }
    return address_within_range(left.data(), right.data(), right.size()) || address_within_range(right.data(), left.data(), left.size());
}

// Whether `text` views bytes `storage` owns, its terminator included: growing or
// rewriting `storage` would destroy that input, so the caller owns a copy first.
[[nodiscard]] inline bool http_text_aliases_string(std::string_view text, const std::string& storage) noexcept {
    return http_text_overlaps(text, std::string_view(storage.data(), storage.size() + 1));
}

// Borrowed field descriptors stay inline until their reserved or appended count
// needs heap overflow. Views are rebound after moves, never cached.
template <typename field_type, std::size_t inline_capacity = 32>
class http_header_descriptor_storage final {
    static_assert(inline_capacity > 0 && std::is_trivially_copyable_v<field_type>);

public:
    http_header_descriptor_storage() noexcept = default;

    http_header_descriptor_storage(const http_header_descriptor_storage&) = delete;
    http_header_descriptor_storage& operator=(const http_header_descriptor_storage&) = delete;
    http_header_descriptor_storage(http_header_descriptor_storage&& other) noexcept :
        overflow_(std::exchange(other.overflow_, nullptr)),
        size_(std::exchange(other.size_, 0)),
        capacity_(std::exchange(other.capacity_, inline_capacity)) {
        if (overflow_ == nullptr) {
            std::copy_n(other.inline_.data(), size_, inline_.data());
        }
    }
    http_header_descriptor_storage& operator=(http_header_descriptor_storage&&) = delete;

    ~http_header_descriptor_storage() {
        if (overflow_ != nullptr) {
            std::allocator<field_type>{}.deallocate(overflow_, capacity_);
        }
    }

    void reserve(std::size_t requested_capacity) {
        if (requested_capacity <= capacity_) {
            return;
        }
        reallocate(requested_capacity);
    }

    void append(field_type field) {
        if (size_ == capacity_) {
            grow();
        }
        auto* destination = overflow_ != nullptr ? overflow_ : inline_.data();
        // allocate() starts the array lifetime, not that of its unused slots.
        std::construct_at(destination + size_, field);
        ++size_;
    }

    void clear() noexcept {
        size_ = 0;
    }

    [[nodiscard]] std::size_t size() const noexcept {
        return size_;
    }

    [[nodiscard]] std::span<field_type> mutable_view() & noexcept RUVIA_LIFETIMEBOUND {
        return {overflow_ != nullptr ? overflow_ : inline_.data(), size_};
    }
    std::span<field_type> mutable_view() && = delete;

    [[nodiscard]] std::span<const field_type> view() const& noexcept RUVIA_LIFETIMEBOUND {
        return {overflow_ != nullptr ? overflow_ : inline_.data(), size_};
    }
    std::span<const field_type> view() const&& = delete;

private:
    void grow() {
        constexpr auto maximum = (std::numeric_limits<std::size_t>::max)() / sizeof(field_type);
        if (capacity_ >= maximum) {
            throw std::length_error("too many HTTP header descriptors");
        }
        const auto next_capacity = capacity_ <= maximum / 2 ? capacity_ * 2 : maximum;
        reallocate(next_capacity);
    }

    void reallocate(std::size_t next_capacity) {
        constexpr auto maximum = (std::numeric_limits<std::size_t>::max)() / sizeof(field_type);
        if (next_capacity > maximum) {
            throw std::length_error("too many HTTP header descriptors");
        }
        std::allocator<field_type> allocator;
        auto* next = allocator.allocate(next_capacity);
        // Trivial descriptors cannot throw while copying. Publish only after
        // allocation succeeds, preserving the current fields on failure.
        const auto fields = view();
        std::uninitialized_copy_n(fields.data(), fields.size(), next);
        if (overflow_ != nullptr) {
            allocator.deallocate(overflow_, capacity_);
        }
        overflow_ = next;
        capacity_ = next_capacity;
    }

    // POD request slots stay uninitialized until appended. Every readable slot
    // is fully assigned before publication, without zeroing unused slots.
    std::array<field_type, inline_capacity> inline_;
    field_type* overflow_{nullptr};
    std::size_t size_{0};
    std::size_t capacity_{inline_capacity};
};

[[nodiscard]] constexpr std::size_t http_field_value_prefix_size(std::string_view value) noexcept {
    std::size_t index = 0;
#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
    if (!std::is_constant_evaluated()) {
        while (value.size() - index >= 16) {
            __m128i bytes;
            std::memcpy(&bytes, value.data() + index, sizeof(bytes));
            // Unsigned saturation keeps obs-text valid. HTAB is the only
            // permitted control; CR and LF also delimit the field line.
            const auto controls = _mm_cmpeq_epi8(_mm_subs_epu8(bytes, _mm_set1_epi8(31)), _mm_setzero_si128());
            const auto tabs = _mm_cmpeq_epi8(bytes, _mm_set1_epi8('\t'));
            const auto del = _mm_cmpeq_epi8(bytes, _mm_set1_epi8(127));
            const auto stop = static_cast<unsigned>(_mm_movemask_epi8(_mm_or_si128(_mm_andnot_si128(tabs, controls), del)));
            if (stop != 0) {
                return index + static_cast<std::size_t>(std::countr_zero(stop));
            }
            index += sizeof(bytes);
        }
    }
#endif
    while (index < value.size() && is_http_field_value_char(static_cast<unsigned char>(value[index]))) {
        ++index;
    }
    return index;
}

// RFC 9110 §§5.2, 5.5: inside a quoted string the comma joining two
// field lines is data. Report even empty continuations to the consumer.
// Only recipients may skip empty members outside quotes (§5.6.1).
inline bool visit_http_list_line(std::string_view line, bool& quoted, auto&& visit, http_field_list_role role = http_field_list_role::recipient) {
    for (;;) {
        const bool continued = quoted;
        const auto end = http_scan_unquoted_delimiter(line, 0, ',', quoted);
        const auto part = http_trim_ows(line.substr(0, end));
        if (part.empty() && !continued) {
            if (role == http_field_list_role::sender) {
                return false;
            }
        } else if (!visit(part, continued)) {
            return false;
        }
        if (end == line.size()) {
            return true;
        }
        line.remove_prefix(end + 1);
    }
}

// RFC 9110 §§5.2, 5.5, 5.6.4: inside a quoted-string even the comma
// joining field lines is data. The list walker tracks whether the quote
// is still open; the grammar can resume at the next line without copying.
[[nodiscard]] inline bool consume_http_list_quoted_tail(std::string_view& input) noexcept {
    std::size_t position = 0;
    unsigned char byte = 0;
    quoted_text_step step;
    do {
        step = read_quoted_text(input, position, byte);
    } while (step == quoted_text_step::byte);
    input.remove_prefix(position);
    return step != quoted_text_step::invalid;
}

[[nodiscard]] inline bool consume_http_list_parameter_value(std::string_view& input) noexcept {
    if (input.starts_with('"')) {
        input.remove_prefix(1);
        return consume_http_list_quoted_tail(input);
    }
    const auto size = http_token_prefix_size(input);
    input.remove_prefix(size);
    return size != 0;
}

// Plain comma-delimited token scan for fields whose grammar never permits
// quoted-string (such as Connection and Vary). Empty segments are skipped.
template <typename visitor_type>
inline void http_visit_comma_separated_tokens(std::string_view value, visitor_type&& visitor) {
    for (;;) {
        const auto comma = value.find(',');
        const auto item = http_trim_ows(value.substr(0, comma));
        if (!item.empty() && !visitor(item)) {
            return;
        }
        if (comma == std::string_view::npos) {
            return;
        }
        value.remove_prefix(comma + 1);
    }
}

struct http_field_parameter_split final {
    std::string_view token_;
    std::string_view suffix_;
};

// For fields whose leading token cannot contain quoted strings. Keep the
// first ';' so an absent parameter list is distinct from an empty slot.
[[nodiscard]] inline http_field_parameter_split split_http_field_parameters(std::string_view value RUVIA_LIFETIMEBOUND) noexcept {
    const auto semicolon = value.find(';');
    return {http_trim_ows(value.substr(0, semicolon)), semicolon == std::string_view::npos ? std::string_view{} : value.substr(semicolon)};
}

template <http_temporary_owning_char_string value_type>
http_field_parameter_split split_http_field_parameters(value_type&&) = delete;

// Validate percent-decoded field bytes without materializing the text.
// Each field grammar decides which literals and hex digits it accepts.
class http_field_utf8 final {
public:
    [[nodiscard]] bool accept(unsigned char byte) noexcept {
        if ((byte & 0xc0U) != 0x80U) {
            if (!complete()) {
                return false;
            }
            size_ = 0;
        }
        if (byte >= 0x80) {
            if (size_ == bytes_.size()) {
                return false;
            }
            bytes_[size_++] = static_cast<char>(byte);
        }
        return true;
    }

    [[nodiscard]] bool complete() const noexcept {
        if (size_ == 0) {
            return true;
        }
        const auto sequence = scan_utf8_sequence({bytes_.data(), size_}, 0);
        return sequence.well_formed_ && sequence.length_ == size_;
    }

private:
    std::array<char, 4> bytes_;
    std::size_t size_{0};
};

inline constexpr std::size_t max_mime_parameters = 64;
static_assert(max_mime_parameters <= std::numeric_limits<std::uint64_t>::digits);

// RFC 5545 §8.1 permits these parameters to repeat on text/calendar.
[[nodiscard]] inline bool repeatable_calendar_parameter(std::string_view name) noexcept {
    return http_ascii_equals_ignore_case(name, "component") || http_ascii_equals_ignore_case(name, "optinfo");
}

// HTTP Content-Disposition and MIME parts share case-insensitive parameter
// uniqueness, not the same whitespace, token or filename grammar.
class http_mime_parameter_names final {
public:
    [[nodiscard]] bool record(std::string_view name, std::optional<std::size_t> section = {}, bool repeatable = false) noexcept {
        if (count_ == max_mime_parameters) {
            return false;
        }
        ++count_;
        if (!section && repeatable) {
            return true;
        }
        // A zero mask denotes a standalone value. Numbered sections share
        // the same attribute regardless of the encoding marker (RFC 2231 §3).
        const auto bit = section ? std::uint64_t{1} << *section : 0;
        for (auto& previous : std::span(names_).first(size_)) {
            if (http_ascii_equals_ignore_case({previous.data_, previous.size_}, name)) {
                if (!section || !previous.sections_ || (previous.sections_ & bit)) {
                    return false;
                }
                previous.sections_ |= bit;
                return true;
            }
        }
        names_[size_++] = {name.data(), name.size(), bit};
        return true;
    }

    [[nodiscard]] bool complete() const noexcept {
        for (const auto& name : std::span(names_).first(size_)) {
            if ((name.sections_ & (name.sections_ + 1)) != 0) {
                return false;
            }
        }
        return true;
    }

private:
    // Only the occupied prefix is initialized.
    struct name_ref final {
        const char* data_;
        std::size_t size_;
        std::uint64_t sections_;
    };
    std::array<name_ref, max_mime_parameters> names_;
    std::size_t size_ = 0;
    std::size_t count_ = 0;
};

// Cache-Control and Alt-Svc ma accept an optionally DQUOTE-wrapped
// delta-seconds value (RFC 9111 §1.2.2, RFC 7838 §3.1). Quoted-pairs
// have their RFC 9110 §5.6.4 semantic value, so `"6\0"` equals `60`.
// Overflow saturates; non-digit / empty input remains invalid.
[[nodiscard]] inline std::optional<std::uint64_t> parse_delta_seconds(std::string_view value) noexcept {
    if (!value.starts_with('"')) {
        return parse_saturating_decimal(value);
    }
    http_quoted_string_cursor cursor(value);
    unsigned char byte = 0;
    if (!cursor.next(byte)) {
        return std::nullopt;
    }
    std::uint64_t age = 0;
    do {
        if (byte < '0' || byte > '9') {
            return std::nullopt;
        }
        age = accumulate_decimal_digit(age, static_cast<unsigned>(byte - '0'));
    } while (cursor.next(byte));
    return cursor.closed() && cursor.consumed() == value.size() ? std::optional(age) : std::nullopt;
}

// RFC 9110 §5.6.4. For sender grammars where backslashes occur only
// inside quoted strings. Recipients must still decode all quoted-pairs.
[[nodiscard]] inline bool canonical_quoted_pairs(std::string_view value) noexcept {
    for (auto i = value.find('\\'); i != value.npos; i = value.find('\\', i + 2)) {
        if (i + 1 == value.size() || (value[i + 1] != '"' && value[i + 1] != '\\')) {
            return false;
        }
    }
    return true;
}

// RFC 9110 §5.6.6. A quoted value includes both quotes, so an empty view
// unambiguously reports a missing or malformed value.
[[nodiscard]] inline std::string_view consume_http_parameter_value(std::string_view& input) noexcept {
    const auto size = input.starts_with('"') ? http_quoted_string_size(input) : http_token_prefix_size(input);
    const auto value = input.substr(0, size);
    input.remove_prefix(size);
    return value;
}

// Only an inspected value with quoted-pairs needs scratch storage. The
// lexical pass already checked the entire quoted-string.
template <typename visitor_type>
[[nodiscard]] bool visit_escaped_http_parameter(std::string_view value, visitor_type visitor) noexcept {
    std::array<char, max_http_header_bytes> decoded;
    std::size_t size = 0;
    http_quoted_string_cursor cursor(value);
    unsigned char byte = 0;
    while (cursor.next(byte)) {
        if (size == decoded.size()) {
            return false;
        }
        decoded[size++] = static_cast<char>(byte);
    }
    return visitor(std::string_view(decoded.data(), size));
}

template <typename visitor_type>
[[nodiscard]] bool visit_http_parameter_value(std::string_view value, visitor_type visitor) noexcept {
    if (value.starts_with('"') && value.find('\\') != std::string_view::npos) {
        return visit_escaped_http_parameter(value, visitor);
    }
    return visitor(http_trim_quoted_field_value(value));
}

[[nodiscard]] inline bool consume_parameter_equals(std::string_view& input, bool allow_ows) noexcept {
    if (allow_ows) {
        skip_http_ows(input);
    }
    if (!input.starts_with('=')) {
        return false;
    }
    input.remove_prefix(1);
    if (allow_ows) {
        skip_http_ows(input);
    }
    return !input.empty() && input.front() != ';' && !is_http_ows_char(input.front());
}

// The field-specific reader consumes one value after '='. This lets a
// boundary decode quoted-pairs in the same pass and Accept interpret q.
template <typename reader_type>
[[nodiscard]] inline bool consume_http_parameters(std::string_view suffix, reader_type&& read_value, http_field_list_role role = http_field_list_role::sender) noexcept {
    skip_http_ows(suffix);
    while (!suffix.empty()) {
        if (suffix.front() != ';') {
            return false;
        }
        suffix.remove_prefix(1);
        skip_http_ows(suffix);
        if (suffix.empty() || suffix.front() == ';') {
            continue;
        }
        const auto name = take_http_token(suffix);
        // Only received Accept constraints are matched without storing contiguous name=value slices.
        if (name.empty() || !consume_parameter_equals(suffix, role == http_field_list_role::recipient) || !read_value(name, suffix)) {
            return false;
        }
        skip_http_ows(suffix);
    }
    return true;
}

// The three status-code digits shared by the HTTP/1 status-line and the
// HTTP/2 and HTTP/3 `:status` pseudo-field.
inline constexpr std::size_t http_status_code_token_size = 3;
using http_status_code_token_type = std::array<char, http_status_code_token_size>;

[[nodiscard]] inline constexpr http_status_code_token_type http_status_code_token(http_status_code status) noexcept {
    const auto value = status.value();
    return {static_cast<char>('0' + value / 100), static_cast<char>('0' + (value / 10) % 10), static_cast<char>('0' + value % 10)};
}

[[nodiscard]] inline constexpr std::string_view http_status_code_token_view(const http_status_code_token_type& token RUVIA_LIFETIMEBOUND) noexcept {
    return std::string_view(token.data(), token.size());
}

[[nodiscard]] std::string_view http_status_code_token_view(http_status_code_token_type&&) = delete;

}  // namespace ruvia::detail
