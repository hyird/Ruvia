#include "ruvia/http_content_negotiation.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "http_field_kind.h"
#include "http_field_text.h"
#include "http_message_access.h"
#include "http_message_framing_fields.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"

// Media-type syntax (RFC 9110 section 8.3.1): splitting a field value into
// type/subtype and parameters, comparing parameter values across token and
// quoted-string forms, and validating a Content-Type field. Matching a media
// type against an Accept media-range (RFC 9110 section 12.5.1) builds on it
// further down this file.

namespace ruvia::detail {

namespace {

[[nodiscard]] std::uint16_t http_media_charset_mib(std::string_view value) noexcept;

struct http_media_type_parts final {
    std::string_view type_;
    std::string_view subtype_;

    [[nodiscard]] bool equals(std::string_view type, std::string_view subtype) const noexcept {
        return http_ascii_equals_ignore_case(type_, type) && http_ascii_equals_ignore_case(subtype_, subtype);
    }
};

// RFC 5545 section 8.1 explicitly permits repeating these parameters.
// A standalone media range may cover text/calendar via either wildcard.
[[nodiscard]] inline bool http_media_parameter_can_repeat(std::string_view name, const http_media_type_parts& parts) noexcept {
    return (http_ascii_equals_ignore_case(name, "component") || http_ascii_equals_ignore_case(name, "optinfo")) &&
        (parts.equals("text", "calendar") || parts.equals("text", "*") || parts.type_ == "*");
}

// Both values have already passed parameter syntax validation. Compare their
// decoded bytes without materializing quoted strings.
[[nodiscard]] inline bool http_media_parameter_value_equals(std::string_view left, std::string_view right, bool ascii_case_insensitive = false) noexcept {
    if (left.front() != '"' && right.front() != '"') {
        return ascii_case_insensitive ? http_ascii_equals_ignore_case(left, right) : left == right;
    }
    struct cursor final {
        std::string_view value_;
        http_quoted_string_cursor quoted_cursor_;
        std::size_t position_{0};

        explicit cursor(std::string_view value) noexcept :
            value_(value),
            quoted_cursor_(value) {}

        [[nodiscard]] bool next(unsigned char& out) noexcept {
            if (value_.front() == '"') {
                return quoted_cursor_.next(out);
            }
            if (position_ == value_.size()) {
                return false;
            }
            out = static_cast<unsigned char>(value_[position_++]);
            return true;
        }
    };
    cursor lhs(left);
    cursor rhs(right);
    while (true) {
        unsigned char lhs_char = 0;
        unsigned char rhs_char = 0;
        const bool has_left = lhs.next(lhs_char);
        const bool has_right = rhs.next(rhs_char);
        if (has_left != has_right) {
            return false;
        }
        if (!has_left) {
            return true;
        }
        if (ascii_case_insensitive) {
            lhs_char = http_ascii_to_lower(lhs_char);
            rhs_char = http_ascii_to_lower(rhs_char);
        }
        if (lhs_char != rhs_char) {
            return false;
        }
    }
}

// Parameters are cached on the stack. A media type or media range with more
// than max_parameters parameters is invalid, which bounds the per-member
// duplicate-name check. Views stay valid only while the parsed field is
// unchanged; parsing and matching never allocate.
struct http_media_type_parameters final {
    static constexpr std::size_t max_parameters = 64;

    struct parameter final {
        const char* name_data_;
        std::size_t name_size_;
        const char* value_data_;
        std::size_t value_size_;

        [[nodiscard]] std::string_view name() const noexcept {
            return {name_data_, name_size_};
        }

        [[nodiscard]] std::string_view value() const noexcept {
            return {value_data_, value_size_};
        }
    };
    // Only the first size_ slots are initialized and read. Plain pointer/length
    // slots avoid constructing string_views for unused slots.
    std::array<parameter, max_parameters> values_;
    std::size_t size_{0};

    template <typename visitor_type>
    [[nodiscard]] bool visit(visitor_type&& visitor) const {
        for (std::size_t i = 0; i < size_; ++i) {
            if (!visitor(values_[i].name(), values_[i].value())) {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] std::size_t find(std::string_view name, std::size_t start = 0) const noexcept {
        for (std::size_t i = start; i < size_; ++i) {
            if (http_ascii_equals_ignore_case(values_[i].name(), name)) {
                return i;
            }
        }
        return size_;
    }

    // A quality output selects Accept semantics: q is parsed as a weight,
    // including an invalid weight's zero quality, rather than a media parameter.
    [[nodiscard]] bool parse(std::string_view suffix, const http_media_type_parts& parts, int* quality = nullptr, bool reject_invalid_quality = false) noexcept {
        size_ = 0;
        if (quality != nullptr) {
            *quality = 1000;
        }
        return http_all_parameters(suffix, [&](std::string_view part) noexcept {
            if (part.empty()) {
                return true;
            }
            const auto equals = part.find('=');
            if (equals == std::string_view::npos || size_ == values_.size()) {
                return false;
            }
            const auto name = part.substr(0, equals);
            const auto parameter_value = part.substr(equals + 1);
            if (!is_valid_http_header_name(name) || parameter_value.empty() || parameter_value != http_trim_ows(parameter_value)) {
                return false;
            }
            if (find(name) != size_ && !http_media_parameter_can_repeat(name, parts)) {
                return false;
            }
            if (quality != nullptr && http_ascii_equals_ignore_case(name, "q")) {
                const auto parsed = parse_http_quality_value(parameter_value);
                if (!parsed && reject_invalid_quality) {
                    return false;
                }
                *quality = parsed.value_or(0);
            } else if (!is_http_token_or_quoted_string(parameter_value)) {
                return false;
            }
            values_[size_++] = {name.data(), name.size(), parameter_value.data(), parameter_value.size()};
            return true;
        });
    }

    [[nodiscard]] bool contains(std::string_view name, std::string_view value, const http_media_type_parts& parts) const noexcept {
        auto index = find(name);
        const auto offered_value = [&](std::size_t position) noexcept {
            return position == size_ ? std::string_view{} : values_[position].value();
        };
        auto parameter_value = offered_value(index);
        const bool charset = http_ascii_equals_ignore_case(name, "charset");
        if (parts.equals("text", "plain")) {
            // RFC 3676 §4: only Flowed opts out of Fixed, and only Yes
            // opts out of DelSp=No on flowed text.
            const auto is_value = [](std::string_view actual, std::string_view expected) noexcept {
                return !actual.empty() && http_media_parameter_value_equals(actual, expected, true);
            };
            if (http_ascii_equals_ignore_case(name, "format")) {
                return http_media_parameter_value_equals(is_value(parameter_value, "flowed") ? "flowed" : "fixed", value, true);
            }
            if (http_ascii_equals_ignore_case(name, "delsp")) {
                return is_value(offered_value(find("format")), "flowed") &&
                    http_media_parameter_value_equals(is_value(parameter_value, "yes") ? "yes" : "no", value, true);
            }
            if (charset && parameter_value.empty()) {
                parameter_value = "US-ASCII";  // RFC 6657 §4.
            }
        } else if (charset && parameter_value.empty() && parts.equals("text", "calendar")) {
            parameter_value = "UTF-8";  // RFC 5545 §3.1.4.
        }
        if (parameter_value.empty()) {
            return false;
        }
        // Parameter value semantics depend on the offered media type. See RFC
        // 2978 section 2.3, RFC 5023 section 12.1, RFC 2387 section 3.1,
        // RFC 5545 section 8.1 and RFC 6047 section 2.4.
        const bool ascii_case_insensitive = charset ||
            (http_ascii_equals_ignore_case(name, "type") && (parts.equals("application", "atom+xml") || parts.equals("multipart", "related"))) ||
            ((http_ascii_equals_ignore_case(name, "method") || http_ascii_equals_ignore_case(name, "component")) && parts.equals("text", "calendar"));
        if (http_media_parameter_value_equals(parameter_value, value, ascii_case_insensitive)) {
            return true;
        }
        if (charset) {
            const auto mib = http_media_charset_mib(value);
            return mib != 0 && mib == http_media_charset_mib(parameter_value);
        }
        if (http_media_parameter_can_repeat(name, parts)) {
            while ((index = find(name, index + 1)) != size_) {
                if (http_media_parameter_value_equals(values_[index].value(), value, ascii_case_insensitive)) {
                    return true;
                }
            }
        }
        return false;
    }
};

[[nodiscard]] inline bool http_parse_media_type_token(std::string_view token, bool allow_wildcard, http_media_type_parts& parts) noexcept {
    const auto slash = token.find('/');
    if (slash == std::string_view::npos) {
        return false;
    }

    parts.type_ = token.substr(0, slash);
    parts.subtype_ = token.substr(slash + 1);
    const bool type_wildcard = parts.type_ == "*";
    const bool subtype_wildcard = parts.subtype_ == "*";
    if ((type_wildcard || subtype_wildcard) && !allow_wildcard) {
        return false;
    }
    if (type_wildcard && !subtype_wildcard) {
        return false;
    }
    return (type_wildcard || is_valid_http_header_name(parts.type_)) && (subtype_wildcard || is_valid_http_header_name(parts.subtype_));
}

template <http_temporary_owning_char_string value_type>
bool http_parse_media_type_token(value_type&&, bool, http_media_type_parts&) = delete;

[[nodiscard]] inline bool http_parse_media_type(std::string_view value, http_media_type_parts& parts, http_media_type_parameters& parameters) noexcept {
    const auto [token, suffix] = split_http_field_parameters(value);
    return http_parse_media_type_token(token, false, parts) && parameters.parse(suffix, parts);
}

template <http_temporary_owning_char_string value_type>
bool http_parse_media_type(value_type&&, http_media_type_parts&, http_media_type_parameters&) = delete;

enum class http_accept_token_match : int {
    none = -1,
    wildcard = 0,
    prefix = 1,
    exact = 2,
};

struct http_charset_entry final {
    std::string_view label_;
    std::uint16_t mib_;
    bool parameter_only_{false};
};

constexpr auto http_charset_registry = std::to_array<http_charset_entry>({
#include "http_charset_registry.inc"
});

[[nodiscard]] std::uint16_t http_charset_mib(std::string_view label, bool allow_parameter_only = false) noexcept {
    const auto folded_less = [](std::string_view left, std::string_view right) noexcept {
        return std::ranges::lexicographical_compare(left, right, {}, http_ascii_to_lower, http_ascii_to_lower);
    };
    const auto entry = std::ranges::lower_bound(http_charset_registry, label, folded_less, &http_charset_entry::label_);
    if (entry == std::ranges::end(http_charset_registry) || (!allow_parameter_only && entry->parameter_only_) || !http_ascii_equals_ignore_case(entry->label_, label)) {
        return 0;
    }
    return entry->mib_;
}

constexpr auto http_max_charset_label_size = [] {
    std::size_t size = 0;
    for (const auto& entry : http_charset_registry) {
        size = (std::max)(size, entry.label_.size());
    }
    return size;
}();

// The media parameter has already passed syntax validation. Borrow as much as
// possible; only quoted-pair escapes require decoding into temporary storage.
[[nodiscard]] std::uint16_t http_media_charset_mib(std::string_view value) noexcept {
    if (value.front() != '"') {
        return http_charset_mib(value);
    }
    const auto label = value.substr(1, value.size() - 2);
    if (label.size() > 2 * http_max_charset_label_size) {
        return 0;
    }
    if (label.find('\\') == std::string_view::npos) {
        return http_charset_mib(label, true);
    }
    std::array<char, http_max_charset_label_size> decoded;
    std::size_t size = 0;
    http_quoted_string_cursor cursor(value);
    unsigned char byte = 0;
    while (cursor.next(byte)) {
        if (size == decoded.size()) {
            return 0;
        }
        decoded[size++] = static_cast<char>(byte);
    }
    return http_charset_mib(std::string_view(decoded.data(), size), true);
}

// RFC 4647 section 3.3.1 basic filtering: a language range matches a tag that
// equals it or extends it at a subtag boundary, so "en" matches "en-US" but
// never "english". Only Accept-Language uses prefix matching; Accept-Charset
// matches registered charset identities (RFC 2978 section 2.3).
[[nodiscard]] http_accept_token_match http_accept_token_matches(std::string_view range, std::string_view offered, http_accept_token_match_mode mode, std::optional<std::uint16_t>& offered_charset) noexcept {
    if (range == "*") {
        return http_accept_token_match::wildcard;
    }
    if (http_ascii_equals_ignore_case(range, offered)) {
        return http_accept_token_match::exact;
    }
    if (mode == http_accept_token_match_mode::language_prefix && offered.size() > range.size() && offered[range.size()] == '-' && http_ascii_equals_ignore_case(range, offered.substr(0, range.size()))) {
        return http_accept_token_match::prefix;
    }
    if (mode == http_accept_token_match_mode::charset) {
        if (!offered_charset.has_value()) {
            offered_charset = http_charset_mib(offered);
        }
        if (*offered_charset != 0 && *offered_charset == http_charset_mib(range)) {
            return http_accept_token_match::exact;
        }
    }
    return http_accept_token_match::none;
}

// Token-based Accept fields allow one optional weight, not media parameters.
// An invalid weight is unacceptable; an absent one defaults to full quality.
[[nodiscard]] int http_weight_parameter(std::string_view suffix) noexcept {
    if (suffix.empty()) {
        return 1000;
    }
    const auto weight = http_trim_ows(suffix.substr(1));
    if (weight.size() < 3 || http_ascii_to_lower(static_cast<unsigned char>(weight[0])) != 'q' || weight[1] != '=') {
        return 0;
    }
    return parse_http_quality_value(weight.substr(2)).value_or(0);
}

void http_accumulate_token_acceptance(std::string_view accept, std::string_view offered, http_accept_token_match_mode mode, int& best_specificity, int& best_quality) noexcept {
    std::optional<std::uint16_t> offered_charset;
    http_visit_comma_separated_quoted(accept, [&](std::string_view item) noexcept {
        const auto [range, suffix] = split_http_field_parameters(item);
        const auto match = http_accept_token_matches(range, offered, mode, offered_charset);
        if (match == http_accept_token_match::none) {
            return true;
        }
        const auto specificity = mode == http_accept_token_match_mode::language_prefix && match != http_accept_token_match::wildcard ? static_cast<int>((std::min)(range.size(), static_cast<std::size_t>((std::numeric_limits<int>::max)()))) : static_cast<int>(match);
        const auto quality = http_weight_parameter(suffix);
        if (specificity > best_specificity || (specificity == best_specificity && quality > best_quality)) {
            best_specificity = specificity;
            best_quality = quality;
        }
        return true;
    });
}

[[nodiscard]] int http_media_range_match_specificity(std::string_view range, const http_media_type_parts& offered_parts, const http_media_type_parameters& offered_parameters, std::size_t& parameter_count, int& quality) noexcept {
    http_media_type_parts range_parts;
    const auto [token, suffix] = split_http_field_parameters(range);
    if (!http_parse_media_type_token(token, true, range_parts)) {
        return -1;
    }
    if (range_parts.type_ != "*" && !http_ascii_equals_ignore_case(range_parts.type_, offered_parts.type_)) {
        return -1;
    }
    if (range_parts.subtype_ != "*" && !http_ascii_equals_ignore_case(range_parts.subtype_, offered_parts.subtype_)) {
        return -1;
    }
    http_media_type_parameters parameters;
    if (!parameters.parse(suffix, offered_parts, &quality)) {
        return -1;
    }
    parameter_count = 0;
    if (!parameters.visit([&](std::string_view name, std::string_view value) noexcept {
        if (http_ascii_equals_ignore_case(name, "q")) {
            return true;
        }
        if (!offered_parameters.contains(name, value, offered_parts)) {
            return false;
        }
        ++parameter_count;
        return true;
    })) {
        return -1;
    }
    return range_parts.type_ == "*" ? 0 : (range_parts.subtype_ == "*" ? 1 : 2);
}

void http_accumulate_media_type_acceptance(std::string_view accept, std::string_view offered, int& best_specificity, std::size_t& best_parameter_count, int& best_quality) noexcept {
    http_media_type_parts offered_parts;
    http_media_type_parameters offered_parameters;
    if (!http_parse_media_type(offered, offered_parts, offered_parameters)) {
        return;
    }
    http_visit_comma_separated_quoted(accept, [offered_parts, &offered_parameters, &best_specificity, &best_parameter_count, &best_quality](std::string_view item) noexcept {
        int quality = 1000;
        std::size_t parameter_count = 0;
        const auto specificity = http_media_range_match_specificity(item, offered_parts, offered_parameters, parameter_count, quality);
        if (specificity >= 0) {
            if (specificity > best_specificity || (specificity == best_specificity && (parameter_count > best_parameter_count || (parameter_count == best_parameter_count && quality > best_quality)))) {
                best_specificity = specificity;
                best_parameter_count = parameter_count;
                best_quality = quality;
            }
        }
        return true;
    });
}

}  // namespace
}  // namespace ruvia::detail
namespace ruvia {

std::optional<int> parse_http_quality_value(std::string_view value) noexcept {
    if (value == "0" || value == "1") {
        return value.front() == '1' ? 1000 : 0;
    }
    if (value.size() < 2 || value.size() > 5 || value[1] != '.' || (value[0] != '0' && value[0] != '1')) {
        return std::nullopt;
    }
    int quality = value[0] == '1' ? 1000 : 0;
    int scale = 100;
    for (std::size_t index = 2; index < value.size(); ++index) {
        if (value[index] < '0' || value[index] > '9' || (value[0] == '1' && value[index] != '0')) {
            return std::nullopt;
        }
        quality += (value[index] - '0') * scale;
        scale /= 10;
    }
    return quality;
}

std::optional<http_media_range> parse_http_media_range(borrowed_text value) noexcept {
    detail::http_media_type_parts parts;
    detail::http_media_type_parameters parameters;
    int quality = 1000;
    const auto [token, suffix] = detail::split_http_field_parameters(value.view());
    if (!detail::http_parse_media_type_token(token, true, parts) || !parameters.parse(suffix, parts, &quality, true)) {
        return std::nullopt;
    }
    const bool has_quality = parameters.find("q") != parameters.size_;
    return http_media_range{parts.type_, parts.subtype_, quality, parameters.size_ - static_cast<std::size_t>(has_quality)};
}

std::string_view http_media_type_only(borrowed_text value) noexcept {
    return detail::split_http_field_parameters(value.view()).token_;
}

bool is_valid_http_content_type_field_value(std::string_view value) noexcept {
    detail::http_media_type_parts parts;
    detail::http_media_type_parameters parameters;
    return detail::http_parse_media_type(value, parts, parameters);
}

void http_accept_match::update_media_type(std::string_view field, std::string_view offered) noexcept {
    detail::http_accumulate_media_type_acceptance(field, offered, specificity_, parameter_specificity_, quality_);
}

void http_accept_match::update_token(std::string_view field, std::string_view offered, http_accept_token_match_mode mode) noexcept {
    detail::http_accumulate_token_acceptance(field, offered, mode, specificity_, quality_);
}

namespace {

[[nodiscard]] int& explicit_quality(http_response_coding_qualities& qualities, http_content_coding coding) noexcept {
    switch (coding) {
        case http_content_coding::gzip:
            return qualities.gzip_.explicit_quality_;
        case http_content_coding::deflate:
            return qualities.deflate_.explicit_quality_;
        case http_content_coding::brotli:
            return qualities.brotli_.explicit_quality_;
        case http_content_coding::zstd:
            return qualities.zstd_.explicit_quality_;
        case http_content_coding::identity:
            break;
    }
    return qualities.identity_.explicit_quality_;
}

// Keep the shared quote-aware list walk, but let each consumer decide
// whether the member's weight is relevant before parsing it.
template <typename visitor_type>
void visit_accept_encoding_members(std::string_view accept_encoding, visitor_type&& visitor) noexcept {
    detail::http_visit_comma_separated_quoted(accept_encoding, [&visitor](std::string_view item) noexcept {
        const auto [token, suffix] = detail::split_http_field_parameters(item);
        visitor(token, suffix);
        return true;
    });
}

void merge_encoding_weight(int& quality, std::string_view suffix) noexcept {
    quality = (std::max)(quality, detail::http_weight_parameter(suffix));
}

[[nodiscard]] std::string_view canonical_extension_coding(std::string_view token) noexcept {
    return detail::is_http_compress_coding_token(token) ? std::string_view("compress") : token;
}

}  // namespace

void http_accepted_encoding_quality::update(std::string_view accept_encoding, std::string_view coding) noexcept {
    const bool gzip_coding = is_http_gzip_coding_token(coding);
    const bool compress_coding = detail::is_http_compress_coding_token(coding);
    visit_accept_encoding_members(accept_encoding, [coding, gzip_coding, compress_coding, this](std::string_view token, std::string_view suffix) noexcept {
        const bool explicit_match = gzip_coding ? is_http_gzip_coding_token(token) : (compress_coding ? detail::is_http_compress_coding_token(token) : http_ascii_equals_ignore_case(token, coding));
        if (explicit_match) {
            merge_encoding_weight(explicit_quality_, suffix);
        } else if (token == "*") {
            merge_encoding_weight(wildcard_quality_, suffix);
        }
    });
}

bool http_accepts_encoding(std::string_view accept_encoding, std::string_view coding) noexcept {
    if (accept_encoding.empty()) {
        return http_ascii_equals_ignore_case(coding, "identity");
    }
    http_accepted_encoding_quality quality;
    quality.update(accept_encoding, coding);
    return quality.accepts(http_ascii_equals_ignore_case(coding, "identity"));
}

void http_response_coding_qualities::update(std::string_view accept_encoding) noexcept {
    if (!field_present_) {
        field_present_ = true;
        if (accept_encoding == "gzip, deflate, br, zstd") {
            has_non_empty_item_ = true;
            gzip_.explicit_quality_ = 1000;
            deflate_.explicit_quality_ = 1000;
            brotli_.explicit_quality_ = 1000;
            zstd_.explicit_quality_ = 1000;
            return;
        }
        if (accept_encoding == "gzip, deflate, br" || accept_encoding == "br, gzip, deflate") {
            has_non_empty_item_ = true;
            gzip_.explicit_quality_ = 1000;
            deflate_.explicit_quality_ = 1000;
            brotli_.explicit_quality_ = 1000;
            return;
        }
        if (accept_encoding == "gzip, deflate") {
            has_non_empty_item_ = true;
            gzip_.explicit_quality_ = 1000;
            deflate_.explicit_quality_ = 1000;
            return;
        }
        if (accept_encoding == "gzip") {
            has_non_empty_item_ = true;
            gzip_.explicit_quality_ = 1000;
            return;
        }
        if (accept_encoding == "*") {
            has_non_empty_item_ = true;
            for (auto* coding_quality : {&gzip_, &deflate_, &brotli_, &zstd_, &identity_}) {
                coding_quality->wildcard_quality_ = 1000;
            }
            return;
        }
    }
    visit_accept_encoding_members(accept_encoding, [this](std::string_view token, std::string_view suffix) noexcept {
        has_non_empty_item_ = true;
        if (const auto coding = parse_http_content_coding_token(token)) {
            merge_encoding_weight(explicit_quality(*this, *coding), suffix);
        } else if (token == "*") {
            const int weight = detail::http_weight_parameter(suffix);
            for (auto* coding_quality : {&gzip_, &deflate_, &brotli_, &zstd_, &identity_}) {
                coding_quality->wildcard_quality_ = (std::max)(coding_quality->wildcard_quality_, weight);
            }
        }
    });
}

bool http_accepts_encoding(const http_request& request, std::string_view coding) noexcept {
    http_accepted_encoding_quality quality;
    bool present = false;
    (void)detail::http_request_access::visit_known_headers(request, detail::http_field_kind::accept_encoding, [&](std::string_view value) noexcept {
        present = true;
        quality.update(value, coding);
        return true;
    });
    return !present || quality.accepts(http_ascii_equals_ignore_case(coding, "identity"));
}

bool http_response_coding_selection::accepts(std::string_view coding, const http_request& request) const noexcept {
    if (const auto known = parse_http_content_coding_token(coding)) {
        return accepts(*known);
    }
    return http_accepts_encoding(request, coding);
}

http_response_content_coding_status evaluate_http_response_content_coding(const http_response_coding_selection& selection, const http_response& response, const http_request* request) {
    if (!detail::response_has_known_header(response, detail::response_header_content_encoding)) {
        return http_response_content_coding_status::absent;
    }
    const bool evaluate_extensions = request != nullptr && detail::http_request_access::has_known_header(*request, detail::http_field_kind::accept_encoding);
    struct extension_quality final {
        std::string_view token_;
        int explicit_quality_{-1};
    };
    std::array<extension_quality, 8> local{};
    std::size_t local_size = 0;
    std::vector<extension_quality> overflow;
    const auto extensions = [&]() noexcept -> std::span<extension_quality> {
        return overflow.empty() ? std::span(local.data(), local_size) : std::span(overflow);
    };
    bool accepted = true;
    const auto remember_extension = [&](std::string_view token) {
        token = canonical_extension_coding(token);
        for (const auto& extension : extensions()) {
            if (http_ascii_equals_ignore_case(extension.token_, token)) {
                return;
            }
        }
        if (overflow.empty() && local_size < local.size()) {
            local[local_size++] = {token};
        } else {
            if (overflow.empty()) {
                overflow.reserve(local.size() * 2);
                overflow.insert(overflow.end(), local.begin(), local.end());
            }
            overflow.push_back({token});
        }
    };
    for (const auto& header : response.headers()) {
        if (detail::http_response_header_access::known_bit(header) != detail::response_header_content_encoding) {
            continue;
        }
        const auto status = detail::visit_http_content_coding_field(header.value(), http_field_list_role::recipient, [&](std::string_view token, std::optional<http_content_coding> coding) {
            if (coding.has_value()) {
                accepted = accepted && selection.accepts(*coding);
            } else if (accepted && evaluate_extensions) {
                remember_extension(token);
            }
            return true;
        });
        // Grammar errors take precedence over the negotiated refusal.
        if (status != http_field_list_parse_status::ok) {
            return http_response_content_coding_status::invalid;
        }
    }
    if (!accepted) {
        return http_response_content_coding_status::not_acceptable;
    }
    if (const auto values = extensions(); !values.empty()) {
        // All extensions share the same wildcard. Only explicit preferences
        // need one value per coding.
        int wildcard_quality = -1;
        (void)detail::http_request_access::visit_known_headers(*request, detail::http_field_kind::accept_encoding, [values, &wildcard_quality](std::string_view value) noexcept {
            visit_accept_encoding_members(value, [values, &wildcard_quality](std::string_view token, std::string_view suffix) noexcept {
                if (token == "*") {
                    merge_encoding_weight(wildcard_quality, suffix);
                    return;
                }
                token = canonical_extension_coding(token);
                for (auto& extension : values) {
                    if (http_ascii_equals_ignore_case(extension.token_, token)) {
                        merge_encoding_weight(extension.explicit_quality_, suffix);
                        break;
                    }
                }
            });
            return true;
        });
        for (const auto& extension : values) {
            const http_accepted_encoding_quality quality{.explicit_quality_ = extension.explicit_quality_, .wildcard_quality_ = wildcard_quality};
            if (!quality.accepts()) {
                return http_response_content_coding_status::not_acceptable;
            }
        }
    }
    return http_response_content_coding_status::accepted;
}

http_response_coding_selection http_response_coding_selection_for(const http_request& request) noexcept {
    http_response_coding_qualities qualities;
    // Every field line contributes: RFC 9110 section 5.3 combines repeated list fields.
    (void)detail::http_request_access::visit_known_headers(request, detail::http_field_kind::accept_encoding, [&qualities](std::string_view value) noexcept {
        qualities.update(value);
        return true;
    });
    return http_response_coding_selection::from_qualities(qualities);
}
}  // namespace ruvia
