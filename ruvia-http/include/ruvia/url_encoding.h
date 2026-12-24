#pragma once

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

#include "ruvia/binary_text_encoding.h"
#include "ruvia/borrowed_text.h"

namespace ruvia {

// percent: RFC 3986 pct-encoded decoding; '+' is literal and a malformed
// escape fails.
// path: percent decoding that also fails on an escape revealing '/' or '\\',
// so decoded path text never gains a segment boundary that routing and
// path-scoped middleware, which split on literal '/' only, never saw.
// form: application/x-www-form-urlencoded; '+' is a space and, like the WHATWG
// percent-decode algorithm, a '%' that starts no valid escape stays literal.
// strict_form: the same '+' conversion, but malformed escapes fail.
enum class url_decode_mode : std::uint8_t { percent,
    path,
    form,
    strict_form };

namespace detail {

[[nodiscard]] inline bool word_has_url_marker(std::uint64_t word, bool form) noexcept {
    constexpr std::uint64_t ones = 0x0101010101010101ULL;
    constexpr std::uint64_t highs = 0x8080808080808080ULL;
    const auto pct = word ^ (ones * '%');
    const auto plus = word ^ (ones * '+');
    const auto hits = ((pct - ones) & ~pct) | (form ? (plus - ones) & ~plus : 0);
    return (hits & highs) != 0;
}

[[nodiscard]] inline bool url_marker_in_first_word(std::string_view text, bool form) noexcept {
    std::uint64_t word = 0;
    std::memcpy(&word, text.data(), 8);
    return word_has_url_marker(word, form);
}

// Avoid a library search per short run in escape-heavy text. If the first
// word contains a marker, process a small window byte by byte before retrying.
inline constexpr std::size_t url_scalar_window = 16;

[[nodiscard]] constexpr std::size_t percent_free_run(std::string_view text) noexcept {
    if (std::is_constant_evaluated() || text.size() < url_scalar_window || url_marker_in_first_word(text, false)) {
        return 0;
    }
    return (std::min)(text.find('%', 8), text.size());
}

}  // namespace detail

// Percent and path modes treat '+' literally; both form modes decode it.
[[nodiscard]] inline bool has_url_encoding(std::string_view value, url_decode_mode mode) noexcept {
    const bool form = mode == url_decode_mode::form || mode == url_decode_mode::strict_form;
    const auto marker = [form](char c) noexcept {
        return c == '%' || (form && c == '+');
    };
    if (value.size() < 8) {
        return std::ranges::any_of(value, marker);
    }
    if (marker(value.front())) {
        return true;
    }
    // Check early '+' as well as '%' before searching a long tail twice.
    for (std::size_t i = 0; i < 32 && value.size() >= 8; i += 8) {
        if (detail::url_marker_in_first_word(value, form)) {
            return true;
        }
        value.remove_prefix(8);
    }
    return value.find('%') != std::string_view::npos || (form && value.find('+') != std::string_view::npos);
}

// Decodes the pct-encoded triplet starting at input[index] (RFC 3986 2.1):
// '%' followed by two hex digits. Returns no value when the triplet is
// truncated, does not start with '%', or contains a non-hex digit.
[[nodiscard]] constexpr std::optional<unsigned char> decode_percent_byte(std::string_view input, std::size_t index) noexcept {
    if (index >= input.size() || input.size() - index < 3 || input[index] != '%') {
        return std::nullopt;
    }
    const auto high = decode_hex_nibble(input[index + 1]);
    const auto low = decode_hex_nibble(input[index + 2]);
    if ((high | low) < 0) {
        return std::nullopt;
    }
    return static_cast<unsigned char>((high << 4) | low);
}

// RFC 3986 section 2.3 unreserved: ALPHA / DIGIT / "-" / "." / "_" / "~".
// Percent-encoding one of these octets is equivalent to spelling it literally
// (section 6.2.2.2), so encoders keep them literal.
[[nodiscard]] constexpr bool is_uri_unreserved_byte(unsigned char byte) noexcept {
    return (byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || byte == '-' || byte == '.' || byte == '_' || byte == '~';
}

// Options controlling percent-encoding output shape.
struct url_encode_options final {
    // Emit '+' instead of "%20" for ASCII space (application/x-www-form-urlencoded).
    bool space_as_plus_{false};
    // Emit lowercase "%xx" hex digits instead of canonical uppercase "%XX".
    bool lowercase_hex_{false};
};

// Appends the pct-encoded triplet for byte. Callers own the policy deciding
// which bytes need escaping. Failure leaves output unchanged.
inline void append_percent_byte(std::string& output, unsigned char byte, bool lowercase_hex = false) {
    const auto digit = [lowercase_hex](unsigned nibble) noexcept -> char {
        return lowercase_hex ? lower_hex_digit(nibble) : upper_hex_digit(nibble);
    };
    const std::array<char, 3> triplet{'%', digit(byte >> 4), digit(byte)};
    output.append(triplet.data(), triplet.size());
}

// Encodes one component: only RFC 3986 unreserved octets remain literal;
// every other octet (including '%' and '+') becomes %XX (or '+' for space when
// options.space_as_plus_ is set). Borrows unchanged input, otherwise replaces
// storage. Input may alias storage. Allocation/length failure preserves
// storage. Owning temporaries are rejected.
[[nodiscard]] std::string_view percent_encode_url_component(borrowed_text text RUVIA_LIFETIMEBOUND, std::string& storage RUVIA_LIFETIMEBOUND, url_encode_options options = {});

// Repairs an application-supplied RFC 3986 URI-reference (for example a
// Location field value) by percent-encoding every byte that cannot appear
// literally at its position. Well-formed pct-encoded triplets and every legal
// byte are kept byte for byte, so a correctly encoded reference is never
// encoded twice (RFC 3986 section 2.4). '[' and ']' stay literal only as the
// authority's IP-literal delimiters, ':' is encoded in the first segment of a
// relative-path reference (section 4.2), '@' inside userinfo is encoded so only
// the delimiting '@' remains (section 3.2.1), and only the first '#' starts the
// fragment. Returns `reference` itself, without allocating, when it needs no
// encoding; otherwise the encoded reference replaces `storage`'s contents and
// the result views `storage`. Failure preserves storage's original contents.
// `reference` may alias `storage`. Keep the input owner alive until the result
// is consumed; owning-string temporaries are rejected even when their particular
// contents would require transformation.
[[nodiscard]] std::string_view percent_encode_uri_reference(borrowed_text reference RUVIA_LIFETIMEBOUND, std::string& storage RUVIA_LIFETIMEBOUND);

namespace detail {
template <typename visitor_type>
[[nodiscard]] bool dispatch_url_encoded_pair_visitor(visitor_type& visitor, std::string_view name, std::string_view value) {
    if constexpr (requires {
                      { visitor(name, value) } -> std::convertible_to<bool>;
                  }) {
        return static_cast<bool>(visitor(name, value));
    } else {
        visitor(name, value);
        return true;
    }
}

}  // namespace detail

[[nodiscard]] inline bool is_valid_url_encoding(std::string_view value) noexcept {
    std::size_t i = 0;
    while (i < value.size()) {
        i += detail::percent_free_run(value.substr(i));
        const auto end = i + (std::min)(value.size() - i, detail::url_scalar_window);
        for (; i < end; ++i) {
            if (value[i] == '%') {
                if (!decode_percent_byte(value, i)) {
                    return false;
                }
                i += 2;
            }
        }
    }
    return true;
}

namespace detail {

// The destination is disjoint or starts at/before the source. Stop only
// between decoded octets, leaving the next complete escape for the next chunk.
[[nodiscard]] constexpr std::optional<std::size_t> decode_url_chunk(std::string_view& input, std::span<char> output, url_decode_mode mode) noexcept {
    const bool form = mode == url_decode_mode::form || mode == url_decode_mode::strict_form;
    std::size_t size = 0;
    std::size_t i = 0;
    while (i < input.size() && size < output.size()) {
        // A triplet may straddle this window: it consumes three input bytes
        // but only one output slot. Validate it against the full input.
        const auto block = input.substr(i, output.size() - size);
        if (const auto n = percent_free_run(block)) {
            if (form) {
                // Forward order also covers in-place and leftward compaction.
                for (std::size_t j = 0; j < n; ++j) {
                    output[size + j] = block[j] == '+' ? ' ' : block[j];
                }
            } else {
                std::memmove(output.data() + size, block.data(), n);
            }
            i += n;
            size += n;
            continue;
        }
        const auto end = i + (std::min)(block.size(), url_scalar_window);
        for (; i < end; ++i) {
            char byte = input[i];
            if (byte == '%') {
                if (const auto decoded = decode_percent_byte(input, i)) {
                    if (mode == url_decode_mode::path && (*decoded == '/' || *decoded == '\\')) {
                        return std::nullopt;
                    }
                    byte = static_cast<char>(*decoded);
                    i += 2;
                } else if (mode != url_decode_mode::form) {
                    return std::nullopt;
                }
            } else if (form && byte == '+') {
                byte = ' ';
            }
            output[size++] = byte;
        }
    }
    input.remove_prefix(i);
    return size;
}

}  // namespace detail

// An output starting strictly inside input is rejected before any write.
// In-place and leftward compaction are safe: each step reads at least as
// many bytes as it writes. Invalid escapes or insufficient output space may
// leave a decoded prefix.
[[nodiscard]] constexpr std::optional<std::size_t> decode_url_bytes(std::string_view input, std::span<char> output, url_decode_mode mode) noexcept {
    if (detail::starts_inside_encoded_text(input, output.data())) {
        return std::nullopt;
    }
    const auto size = detail::decode_url_chunk(input, output, mode);
    return input.empty() ? size : std::nullopt;
}

// Decodes one URL component under `mode`. Returns `input` itself, without
// allocating, when it holds nothing to decode; otherwise the decoded bytes
// replace `storage`'s contents and the result views `storage`. Input `mode`
// rejects returns no value and leaves `storage` unchanged. `input` may alias
// `storage`. Keep its owner alive until the result is consumed; owning-string
// temporaries are rejected regardless of their contents.
[[nodiscard]] std::optional<std::string_view> decode_url_component(borrowed_text text RUVIA_LIFETIMEBOUND, std::string& storage RUVIA_LIFETIMEBOUND, url_decode_mode mode = url_decode_mode::percent);

// Origin-form path identity, the one canonical form shared by route matching,
// path-scoped middleware and fallbacks, and decoded route parameters. A path
// splits into segments on literal '/' only, and each segment is its
// percent-decoded octets. Hex case and encoded unreserved characters therefore
// never make two spellings differ (RFC 3986 6.2.2.1, 6.2.2.2), and an encoded
// "%2F" stays inside its segment instead of becoming a boundary. The form is
// deliberately coarser than RFC 3986 equivalence: an encoded reserved
// character equals its literal ("%3A" and ":"), because a parameter decoded
// from either spelling reads the same value. RFC 9110 4.2.3 only forbids
// splitting equivalent URIs across resources, not merging non-equivalent ones.
//
// The canonical unit at path[index] (index < path.size()) is its literal or
// decoded octet (0-255), uri_path_separator_unit for a literal '/', or -1 for
// a malformed escape; next_uri_path_unit returns it and advances index past it.
inline constexpr int uri_path_separator_unit = 0x100;

[[nodiscard]] constexpr int next_uri_path_unit(std::string_view path, std::size_t& index) noexcept {
    const char c = path[index];
    if (c == '/') {
        ++index;
        return uri_path_separator_unit;
    }
    if (c == '%') {
        const auto byte = decode_percent_byte(path, index);
        if (!byte) {
            ++index;
            return -1;
        }
        index += 3;
        return *byte;
    }
    ++index;
    return static_cast<unsigned char>(c);
}

// Three-way order of two paths by their canonical units: negative, zero or
// positive like std::string_view::compare. A total order over well-formed
// paths, consistent with uri_paths_equivalent, for sorted lookups.
[[nodiscard]] constexpr int compare_uri_paths(std::string_view left, std::string_view right) noexcept {
    std::size_t left_index = 0;
    std::size_t right_index = 0;
    while (left_index < left.size() && right_index < right.size()) {
        const auto left_unit = next_uri_path_unit(left, left_index);
        const auto right_unit = next_uri_path_unit(right, right_index);
        if (left_unit != right_unit) {
            return left_unit < right_unit ? -1 : 1;
        }
    }
    if (left_index < left.size()) {
        return 1;
    }
    return right_index < right.size() ? -1 : 0;
}

// Whether two paths (or two segments) have the same canonical form. Malformed
// escapes never compare equal. Spellings without '%' compare byte for byte.
[[nodiscard]] constexpr bool uri_paths_equivalent(std::string_view left, std::string_view right) noexcept {
    std::size_t left_index = 0;
    std::size_t right_index = 0;
    if (!std::is_constant_evaluated()) {
        while (left.size() - left_index >= 8 && right.size() - right_index >= 8) {
            std::uint64_t lw = 0;
            std::uint64_t rw = 0;
            std::memcpy(&lw, left.data() + left_index, 8);
            std::memcpy(&rw, right.data() + right_index, 8);
            if (lw == rw) {
                if (detail::word_has_url_marker(lw, false)) {
                    break;
                }
                left_index += 8;
                right_index += 8;
                continue;
            }
            if (!detail::word_has_url_marker(lw, false) && !detail::word_has_url_marker(rw, false)) {
                return false;
            }
            break;
        }
    }
    while (left_index < left.size() && right_index < right.size()) {
        const auto left_unit = next_uri_path_unit(left, left_index);
        if (left_unit < 0 || left_unit != next_uri_path_unit(right, right_index)) {
            return false;
        }
    }
    return left_index == left.size() && right_index == right.size();
}

enum class url_empty_pair_policy : std::uint8_t { skip,
    preserve };

// Visits raw, borrowed name/value views in order, including repeated names.
// Empty segments are skipped by default. preserve emits ("", "") for every
// empty segment, including the trailing one and one for empty input.
// A false visitor result stops traversal and returns false; void visits all.
// Percent escapes are not validated. Input must outlive the borrowed views.
template <typename visitor_type>
[[nodiscard]] bool visit_url_encoded_pairs(std::string_view input, visitor_type&& visitor, url_empty_pair_policy empty_pairs = url_empty_pair_policy::skip) {
    auto& visitor_ref = visitor;
    for (;;) {
        if (empty_pairs == url_empty_pair_policy::skip) {
            while (!input.empty() && input.front() == '&') {
                input.remove_prefix(1);
            }
            if (input.empty()) {
                return true;
            }
        }
        // Only the first '=' separates the name; later ones belong to the value.
        std::size_t length = 0;
        while (length < input.size() && input[length] != '=' && input[length] != '&') {
            ++length;
        }
        const auto name = input.substr(0, length);
        input.remove_prefix(length);
        std::string_view value;
        if (!input.empty() && input.front() == '=') {
            input.remove_prefix(1);
            value = input.substr(0, input.find('&'));
            input.remove_prefix(value.size());
        }
        if (!detail::dispatch_url_encoded_pair_visitor(visitor_ref, name, value)) {
            return false;
        }
        if (input.empty()) {
            return true;
        }
        input.remove_prefix(1);
    }
}

}  // namespace ruvia
