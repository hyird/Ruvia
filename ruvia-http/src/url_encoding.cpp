#include "ruvia/url_encoding.h"

#include <cstddef>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "http_field_text.h"
#include "http_uri_syntax.h"
#include "ruvia/borrowed_text.h"

namespace ruvia {

namespace {

constexpr auto npos = std::string_view::npos;

// Positions whose literal legality depends on the reference's own structure.
struct uri_reference_layout final {
    // The only '[' and ']' that delimit the authority's IP literal.
    std::size_t ip_literal_open_{npos};
    std::size_t ip_literal_close_{npos};
    // Authority bytes [authority_begin_, userinfo_end_) are userinfo, which
    // cannot carry '@' literally (RFC 3986 section 3.2.1); userinfo_end_ is
    // the delimiting '@'.
    std::size_t authority_begin_{npos};
    std::size_t userinfo_end_{npos};
    // Bytes before this index form the colon-free first segment of a
    // relative-path reference; zero when the reference has a scheme or an
    // authority, or starts with a path, query, or fragment delimiter.
    std::size_t colon_free_end_{0};
};

[[nodiscard]] uri_reference_layout find_uri_reference_layout(std::string_view reference) noexcept {
    uri_reference_layout layout;
    std::size_t authority_begin = 0;
    if (!reference.starts_with("//")) {
        const auto delimiter = reference.find_first_of(":/?#");
        if (delimiter == npos || reference[delimiter] != ':') {
            return layout;
        }
        if (!detail::is_valid_uri_scheme(reference.substr(0, delimiter))) {
            const auto end = reference.find_first_of("/?#", delimiter + 1);
            layout.colon_free_end_ = end == npos ? reference.size() : end;
            return layout;
        }
        if (!reference.substr(delimiter + 1).starts_with("//")) {
            return layout;
        }
        authority_begin = delimiter + 1;
    }
    authority_begin += 2;

    const auto authority_end_index = reference.find_first_of("/?#", authority_begin);
    const auto authority_end = authority_end_index == npos ? reference.size() : authority_end_index;
    const auto authority = reference.substr(authority_begin, authority_end - authority_begin);
    const auto userinfo_end = authority.rfind('@');
    if (userinfo_end != npos) {
        layout.authority_begin_ = authority_begin;
        layout.userinfo_end_ = authority_begin + userinfo_end;
    }
    const auto host_begin = authority_begin + (userinfo_end == npos ? 0 : userinfo_end + 1);
    if (host_begin >= authority_end || reference[host_begin] != '[') {
        return layout;
    }
    const auto close = authority.find(']', host_begin - authority_begin + 1);
    if (close != npos) {
        layout.ip_literal_open_ = host_begin;
        layout.ip_literal_close_ = authority_begin + close;
    }
    return layout;
}

[[nodiscard]] bool uri_reference_keeps_literal(unsigned char byte, std::size_t index, const uri_reference_layout& layout, bool& fragment_seen) noexcept {
    if ((detail::uri_component_mask_table[byte] & detail::uri_mask_reg_name) != 0) {
        return true;
    }
    switch (byte) {
        case '[':
        case ']':
            return index == layout.ip_literal_open_ || index == layout.ip_literal_close_;
        case ':':
            return index >= layout.colon_free_end_;
        case '#': {
            const bool keeps_separator = !fragment_seen;
            fragment_seen = true;
            return keeps_separator;
        }
        case '@':
            return index < layout.authority_begin_ || index >= layout.userinfo_end_;
        case '/':
        case '?':
            return true;
        default:
            return false;
    }
}

template <typename literal_width_type>
[[nodiscard]] std::string_view percent_encode_text(std::string_view input, std::string& storage, literal_width_type literal_width) {
    const auto next_escape = [&](std::size_t cursor) noexcept {
        while (cursor < input.size()) {
            const auto width = literal_width(cursor);
            if (width == 0) {
                break;
            }
            cursor += width;
        }
        return cursor;
    };
    auto cursor = next_escape(0);
    if (cursor == input.size()) {
        return input;
    }
    if (input.size() > storage.max_size() - 2) {
        throw std::length_error("percent-encoded text exceeds string capacity");
    }

    // Only the suffix can expand. Never overwrite a nonempty destination
    // unless even the worst case fits, or a source that aliases it.
    const auto capacity = storage.capacity();
    const bool fits = input.size() <= capacity && input.size() - cursor <= (capacity - input.size()) / 2;
    const bool reuse = (fits || storage.empty()) && !detail::http_text_aliases_string(input, storage);
    std::string staged;
    auto& output = reuse ? storage : staged;
    detail::reserve_geometric(output, input.size() + 2);
    output.clear();
    try {
        std::size_t start = 0;
        for (;;) {
            if (cursor != start) {
                output.append(input.substr(start, cursor - start));
            }
            if (cursor == input.size()) {
                break;
            }
            append_percent_byte(output, static_cast<unsigned char>(input[cursor]));
            start = cursor + 1;
            cursor = next_escape(start);
        }
    } catch (...) {
        // Only initially empty storage or the unpublished candidate can grow.
        output.clear();
        throw;
    }
    if (!reuse) {
        storage = std::move(staged);
    }
    return storage;
}

}  // namespace

std::string_view percent_encode_uri_reference(borrowed_text text, std::string& storage) {
    const auto reference = text.view();
    const auto layout = find_uri_reference_layout(reference);
    bool fragment_seen = false;
    return percent_encode_text(reference, storage, [&](std::size_t i) noexcept -> std::size_t {
        const auto byte = static_cast<unsigned char>(reference[i]);
        if (byte == '%') {
            return decode_percent_byte(reference, i) ? 3 : 0;
        }
        return uri_reference_keeps_literal(byte, i, layout, fragment_seen) ? 1 : 0;
    });
}

std::string_view percent_encode_url_component(borrowed_text text, std::string& storage) {
    const auto input = text.view();
    return percent_encode_text(input, storage, [input](std::size_t i) noexcept -> std::size_t {
        return (detail::uri_component_mask_table[static_cast<unsigned char>(input[i])] & detail::uri_mask_unreserved) != 0 ? 1 : 0;
    });
}

std::optional<std::string_view> decode_url_component(borrowed_text text, std::string& storage, url_decode_mode mode) {
    const auto input = text.view();
    // The literal prefix before the first byte decoding transforms or rejects
    // is copied, not decoded; without such a byte the input is the result.
    std::size_t first = 0;
    if (mode == url_decode_mode::percent || mode == url_decode_mode::path) {
        const auto found = input.find('%');
        if (found == std::string_view::npos) {
            return input;
        }
        first = found;
    } else {
        constexpr std::uint64_t ones = 0x0101010101010101ULL;
        constexpr std::uint64_t highs = 0x8080808080808080ULL;
        while (input.size() - first >= 8) {
            std::uint64_t word = 0;
            std::memcpy(&word, input.data() + first, 8);
            const auto pct = word ^ (ones * 0x25U);
            const auto plus = word ^ (ones * 0x2bU);
            if ((((pct - ones) & ~pct) | ((plus - ones) & ~plus)) & highs) {
                break;
            }
            first += 8;
        }
        for (; first < input.size(); ++first) {
            const char c = input[first];
            if (c == '+' || (c == '%' && (mode != url_decode_mode::form || decode_percent_byte(input, first)))) {
                break;
            }
        }
        if (first == input.size()) {
            return input;
        }
    }
    // A rejecting mode can reuse empty storage only if it need not grow.
    bool reuse_storage = mode == url_decode_mode::form || (storage.empty() && input.size() <= storage.capacity());
    if (reuse_storage && detail::http_text_aliases_string(input, storage)) {
        if (mode == url_decode_mode::form && input.size() <= storage.size() && detail::address_within_closed_range(input.data(), storage.data(), storage.size())) {
            // Form mode cannot reject. The prefix and decoded suffix can
            // compact leftward without overwriting any unread source bytes.
            if (first != 0 && input.data() != storage.data()) {
                std::memmove(storage.data(), input.data(), first);
            }
            const auto size = *decode_url_bytes(input.substr(first), std::span<char>(storage).subspan(first), mode);
            storage.resize(first + size);
            return std::string_view(storage);
        }
        reuse_storage = false;
    }
    std::string staged;
    auto& target = reuse_storage ? storage : staged;
    target.resize(input.size());
    input.copy(target.data(), first);
    const auto size = decode_url_bytes(input.substr(first), std::span<char>(target).subspan(first), mode);
    if (!size) {
        if (reuse_storage) {
            storage.clear();
        }
        return std::nullopt;
    }
    target.resize(first + *size);
    if (&target == &staged) {
        storage = std::move(staged);
    }
    return std::string_view(storage);
}

}  // namespace ruvia
