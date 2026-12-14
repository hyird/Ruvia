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

#include "ruvia/http_header.h"
#include "ruvia/http_status.h"

namespace ruvia::detail {

struct http_field_name_member final {
    std::optional<std::string_view> name_;
    bool has_more_{false};
};

// An engaged empty name denotes an empty member; nullopt denotes bad syntax.
// Leave the empty member after a trailing comma for the next call.
[[nodiscard]] inline http_field_name_member read_http_field_name_member(std::string_view& remaining) noexcept {
    const auto skip_ows = [&remaining]() noexcept {
        while (!remaining.empty() && is_http_ows_char(remaining.front())) {
            remaining.remove_prefix(1);
        }
    };
    skip_ows();
    const auto name = remaining.substr(0, http_token_prefix_size(remaining));
    remaining.remove_prefix(name.size());
    skip_ows();
    if (remaining.empty()) {
        return {name, false};
    }
    if (remaining.front() != ',') {
        return {};
    }
    remaining.remove_prefix(1);
    return {name, true};
}

// Ensures capacity for `required` elements before a mutation that must not
// reallocate. Growth at least doubles the current capacity because an exact
// reserve(n) (libc++) would turn a sequence of small appends into quadratic copying.
template <typename container_type>
void reserve_geometric(container_type& container, std::size_t required) {
    const auto capacity = container.capacity();
    if (required <= capacity) {
        return;
    }
    const auto max_size = container.max_size();
    if (required > max_size) {
        throw std::length_error("container capacity overflow");
    }
    const auto doubled = capacity > max_size / 2 ? max_size : capacity * 2;
    container.reserve((std::max)(required, doubled));
}

// Builds comma-separated field text without allocating for short values.
class http_field_list_text final {
public:
    http_field_list_text() noexcept = default;
    http_field_list_text(const http_field_list_text&) = delete;
    http_field_list_text& operator=(const http_field_list_text&) = delete;

    // `member` is nonempty; `suffix` continues it without a separator.
    void append_member(std::string_view member, std::string_view suffix = {}) {
        if (!empty()) {
            append_bytes(", ");
        }
        append_bytes(member);
        if (!suffix.empty()) {
            append_bytes(suffix);
        }
    }

    [[nodiscard]] bool empty() const noexcept {
        return size_ == 0 && overflow_.empty();
    }

    // The next append invalidates the view.
    [[nodiscard]] std::string_view view() const& noexcept {
        return overflow_.empty() ? std::string_view(buffer_.data(), size_) : std::string_view(overflow_);
    }

    std::string_view view() const&& = delete;

    [[nodiscard]] std::string take() && {
        return overflow_.empty() ? std::string(buffer_.data(), size_) : std::move(overflow_);
    }

private:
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

    std::array<char, 256> buffer_;
    std::size_t size_{0};
    std::string overflow_;
};

// A source can borrow a slice of the destination as it grows by appending.
// Store an offset into its original prefix and remember the old NUL separately.
class http_append_text_source final {
public:
    http_append_text_source(std::string_view text, const std::string& output) noexcept :
        prefix_size_(text.size()) {
        if (text.empty()) {
            return;
        }
        if (address_within_closed_range(text.data(), output.data(), output.size())) {
            offset_ = static_cast<std::size_t>(text.data() - output.data());
            if (text.size() - 1 == output.size() - *offset_) {
                --prefix_size_;
                trailing_nul_ = true;
            }
        } else {
            external_ = text.data();
        }
    }

    // Excludes the saved terminator. Reacquire this view after appending.
    [[nodiscard]] std::string_view prefix(const std::string& output) const noexcept {
        if (prefix_size_ == 0) {
            return {};
        }
        return {offset_ ? output.data() + *offset_ : external_, prefix_size_};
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
    std::size_t prefix_size_;
    std::optional<std::size_t> offset_;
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

// The first input byte occupies the low byte, independent of native byte order.
// The caller must provide at least eight readable bytes.
[[nodiscard]] inline std::uint64_t load_http_field_value_word(const char* data) noexcept {
    std::uint64_t bytes;
    std::memcpy(&bytes, data, sizeof(bytes));
    if constexpr (std::endian::native == std::endian::big) {
        bytes = 0;
        for (std::size_t index = 0; index < sizeof(bytes); ++index) {
            bytes |= static_cast<std::uint64_t>(static_cast<unsigned char>(data[index])) << (index * 8);
        }
    }
    return bytes;
}

// invalid_http_field_value_mask is shared with <ruvia/http_header.h>.
[[nodiscard]] inline std::size_t http_field_value_prefix_size(std::string_view value) noexcept {
    std::size_t index = 0;
    while (value.size() - index >= sizeof(std::uint64_t)) {
        const auto bytes_value = load_http_field_value_word(value.data() + index);
        if (const auto invalid = invalid_http_field_value_mask(bytes_value); invalid != 0) {
            return index + static_cast<std::size_t>(std::countr_zero(invalid)) / 8;
        }
        index += sizeof(bytes_value);
    }
    while (index < value.size() && is_http_field_value_char(static_cast<unsigned char>(value[index]))) {
        ++index;
    }
    return index;
}

enum class field_line_folding_policy : std::uint8_t { mime,
    http };

// A fold always starts with CRLF followed by SP/HTAB. Leave bare CR/LF and
// ordinary field separators visible to the protocol's field validator.
[[nodiscard]] inline std::size_t find_field_line_fold(std::string_view input, std::size_t start = 0) noexcept {
    auto position = input.find("\r\n", start);
    while (position != std::string_view::npos) {
        if (position + 2 < input.size() && is_http_ows_char(input[position + 2])) {
            return position;
        }
        position = input.find("\r\n", position + 2);
    }
    return std::string_view::npos;
}

// first_fold comes from find_field_line_fold. The caller owns storage through
// every use of the resulting views; input must not borrow that storage.
// MIME removes only CRLF. HTTP replaces the complete obs-fold, including its
// adjacent OWS/RWS, with SP before field values are interpreted (RFC 9112 5.2).
inline void copy_unfolded_field_lines(std::string_view input, std::size_t first_fold, field_line_folding_policy policy, std::string& storage) {
    storage.clear();
    storage.reserve(input.size());
    std::size_t segment_begin = 0;
    for (auto position = first_fold; position != std::string_view::npos;) {
        auto segment_end = position;
        auto next_segment = position + 2;
        if (policy == field_line_folding_policy::http) {
            while (segment_end > segment_begin && is_http_ows_char(input[segment_end - 1])) {
                --segment_end;
            }
            while (next_segment < input.size() && is_http_ows_char(input[next_segment])) {
                ++next_segment;
            }
        }
        storage.append(input.substr(segment_begin, segment_end - segment_begin));
        if (policy == field_line_folding_policy::http) {
            storage.push_back(' ');
        }
        segment_begin = next_segment;
        position = find_field_line_fold(input, next_segment);
    }
    storage.append(input.substr(segment_begin));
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

// RFC 9110 §5.6.6. A quoted value includes both quotes, so an empty view
// unambiguously reports a missing or malformed value.
[[nodiscard]] inline std::string_view consume_http_parameter_value(std::string_view& input) noexcept {
    const auto size = input.starts_with('"') ? http_quoted_string_size(input) : http_token_prefix_size(input);
    const auto value = input.substr(0, size);
    input.remove_prefix(size);
    return value;
}

// The field-specific reader consumes one value after '='. This lets a
// boundary decode quoted-pairs in the same pass and Accept interpret q.
template <typename reader_type>
[[nodiscard]] inline bool consume_http_parameters(std::string_view suffix, reader_type&& read_value) noexcept {
    const auto skip_ows = [&suffix]() noexcept {
        while (!suffix.empty() && is_http_ows_char(suffix.front())) {
            suffix.remove_prefix(1);
        }
    };
    skip_ows();
    while (!suffix.empty()) {
        if (suffix.front() != ';') {
            return false;
        }
        suffix.remove_prefix(1);
        skip_ows();
        if (suffix.empty() || suffix.front() == ';') {
            continue;
        }
        const auto size = http_token_prefix_size(suffix);
        if (size == 0 || size == suffix.size() || suffix[size] != '=') {
            return false;
        }
        const auto name = suffix.substr(0, size);
        suffix.remove_prefix(size + 1);
        if (suffix.empty() || suffix.front() == ';' || is_http_ows_char(suffix.front()) || !read_value(name, suffix)) {
            return false;
        }
        skip_ows();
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
