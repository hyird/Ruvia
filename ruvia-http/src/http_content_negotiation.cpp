#include "ruvia/http_content_negotiation.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string_view>

#include "http_field_kind.h"
#include "http_field_text.h"
#include "http_message_access.h"
#include "http_message_framing_fields.h"
#include "request_negotiation.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_field_syntax.h"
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

enum class parameter_role : std::uint8_t { media_type,
    range };

constexpr std::size_t offer_batch_size = 8;
struct media_offer;

// No scores are published until the entire range is valid. Filter a local
// list as each constraint arrives instead of storing a second set of values.
struct media_candidates final {
    std::array<media_offer*, offer_batch_size> offers_;
    std::size_t size_{0};

    [[nodiscard]] bool constrain(std::string_view name, std::string_view value) noexcept;
};

struct http_media_type_parameters final {
    static constexpr std::size_t max_parameters = 64;
    static_assert(max_parameters <= (std::numeric_limits<std::uint8_t>::max)());

    // RFC 9110 §5.6.6: name=value is contiguous. A lookup supplies the
    // name length; checking '=' distinguishes a name from a longer prefix.
    struct parameter final {
        const char* data_;
        std::size_t size_;

        [[nodiscard]] std::string_view value_for(std::string_view name) const noexcept {
            if (size_ <= name.size() || data_[name.size()] != '=' || !http_ascii_equals_ignore_case({data_, name.size()}, name)) {
                return {};
            }
            return {data_ + name.size() + 1, size_ - name.size() - 1};
        }
    };
    struct storage_type final {
        std::array<parameter, max_parameters> values_;
        std::array<std::uint8_t, max_parameters> previous_;
    };

    // Each offer owns its bucket heads, but links share the same slice as
    // the borrowed parameters. One-based links leave zero for the chain end.
    storage_type* storage_{};
    std::size_t first_{0};
    std::size_t size_{0};
    std::optional<int> quality_{};
    bool repeated_{false};
    std::array<std::uint8_t, 32> heads_{};

    [[nodiscard]] std::size_t bucket(std::string_view name) const noexcept {
        // The token scanner already visited every byte. For at most 64
        // names, select a short chain without another pass over the token.
        return (name.size() + http_ascii_to_lower(static_cast<unsigned char>(name.back()))) % heads_.size();
    }

    // Even an empty quoted value includes its quotes. Only a miss is empty.
    [[nodiscard]] std::string_view next_value(std::string_view name, std::uint8_t& link) const noexcept {
        while (link != 0) {
            const auto index = link - 1U;
            link = storage_->previous_[index];
            if (const auto value = storage_->values_[index].value_for(name); !value.empty()) {
                return value;
            }
        }
        return {};
    }

    [[nodiscard]] bool parse(std::string_view suffix, const http_media_type_parts& parts, parameter_role role = parameter_role::media_type, media_candidates* candidates = nullptr) noexcept {
        if (suffix.empty()) {
            return true;
        }
        return consume_http_parameters(suffix, [&](std::string_view name, std::string_view& remaining) noexcept {
            if (size_ + static_cast<std::size_t>(quality_.has_value()) == max_parameters) {
                return false;
            }
            // A weight counts against the cap but never constrains the offer.
            if (role == parameter_role::range && http_ascii_equals_ignore_case(name, "q")) {
                if (quality_) {
                    return false;
                }
                // A malformed weight still excludes this range in Accept.
                // Consume it up to the next unquoted separator, not just a token prefix.
                const auto end = http_find_unquoted_delimiter(remaining, 0, ';');
                const auto parsed = parse_http_quality_value(http_trim_ows(remaining.substr(0, end)));
                remaining.remove_prefix(end);
                if (!parsed && !candidates) {
                    return false;
                }
                quality_ = parsed.value_or(0);
                return true;
            }
            const auto parameter_value = consume_http_parameter_value(remaining);
            const auto index = first_ + size_;
            if (index == max_parameters || parameter_value.empty()) {
                return false;
            }
            auto& head = heads_[bucket(name)];
            auto link = head;
            if (!next_value(name, link).empty()) {
                if (!http_media_parameter_can_repeat(name, parts)) {
                    return false;
                }
                repeated_ = true;
            }
            storage_->values_[index] = {name.data(), name.size() + 1 + parameter_value.size()};
            storage_->previous_[index] = head;
            head = static_cast<std::uint8_t>(index + 1);
            ++size_;
            return !candidates || candidates->constrain(name, parameter_value);
        });
    }

    [[nodiscard]] bool contains(std::string_view name, std::string_view value, const http_media_type_parts& parts) const noexcept {
        auto link = heads_[bucket(name)];
        auto parameter_value = next_value(name, link);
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
                auto format = heads_[bucket("format")];
                return is_value(next_value("format", format), "flowed") &&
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
        while (repeated_ && link != 0) {
            const auto other = next_value(name, link);
            if (!other.empty() && http_media_parameter_value_equals(other, value, ascii_case_insensitive)) {
                return true;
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

// Only offsets survive constant evaluation. No string_view relocations or
// runtime construction for the IANA aliases shared by both Accept parsers.
constexpr auto http_charset_registry = [] {
    struct alias final {
        std::string_view label_;
        std::uint16_t mib_;
        bool parameter_only_{false};
    };
    constexpr auto aliases = std::to_array<alias>({
#include "http_charset_registry.inc"
    });
    constexpr auto bounds = [](std::span<const alias> entries) {
        struct sizes final {
            std::size_t total_{};
            std::size_t longest_{};
        } result;
        for (const auto& entry : entries) {
            result.total_ += entry.label_.size();
            result.longest_ = (std::max)(result.longest_, entry.label_.size());
        }
        return result;
    }(aliases);
    static_assert(bounds.total_ <= (std::numeric_limits<std::uint16_t>::max)());
    static_assert(bounds.longest_ <= (std::numeric_limits<std::uint8_t>::max)());

    struct slot final {
        std::uint16_t offset_;
        std::uint16_t mib_;
        std::uint8_t size_;
        bool parameter_only_;
    };
    constexpr auto slot_count = std::bit_ceil(2 * aliases.size());
    struct registry final {
        std::array<char, bounds.total_> text_;
        std::array<slot, slot_count> slots_;
        std::size_t longest_;
    } result{{}, {}, bounds.longest_};
    std::size_t offset = 0;
    for (const auto& entry : aliases) {
        auto index = http_ascii_case_insensitive_hash(entry.label_) % result.slots_.size();
        while (result.slots_[index].size_ != 0) {
            index = (index + 1) % result.slots_.size();
        }
        result.slots_[index] = {static_cast<std::uint16_t>(offset), entry.mib_, static_cast<std::uint8_t>(entry.label_.size()), entry.parameter_only_};
        for (const char byte : entry.label_) {
            result.text_[offset++] = byte;
        }
    }
    return result;
}();

[[nodiscard]] std::uint16_t http_charset_mib(std::string_view label, bool allow_parameter_only = false) noexcept {
    if (label.size() > http_charset_registry.longest_) {
        return 0;
    }
    const auto& slots = http_charset_registry.slots_;
    auto index = http_ascii_case_insensitive_hash(label) % slots.size();
    while (slots[index].size_ != 0) {
        const auto& entry = slots[index];
        if ((allow_parameter_only || !entry.parameter_only_) && http_ascii_equals_ignore_case({http_charset_registry.text_.data() + entry.offset_, entry.size_}, label)) {
            return entry.mib_;
        }
        index = (index + 1) % slots.size();
    }
    return 0;
}

// The media parameter has already passed syntax validation. Borrow as much as
// possible; only quoted-pair escapes require decoding into temporary storage.
[[nodiscard]] std::uint16_t http_media_charset_mib(std::string_view value) noexcept {
    if (value.front() != '"') {
        return http_charset_mib(value);
    }
    const auto label = value.substr(1, value.size() - 2);
    if (label.size() > 2 * http_charset_registry.longest_) {
        return 0;
    }
    if (label.find('\\') == std::string_view::npos) {
        return http_charset_mib(label, true);
    }
    std::array<char, http_charset_registry.longest_> decoded;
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
[[nodiscard]] http_accept_token_match http_accept_token_matches(std::string_view range, std::string_view offered, http_accept_token_match_mode mode, std::optional<std::uint16_t>& offered_charset, std::optional<std::uint16_t>& range_charset) noexcept {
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
        if (*offered_charset != 0) {
            if (!range_charset) {
                range_charset = http_charset_mib(range);
            }
            if (*offered_charset == *range_charset) {
                return http_accept_token_match::exact;
            }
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

struct offer_selection final {
    std::optional<std::string_view> best_;
    int quality_{0};

    void consider(std::string_view offer, int quality) noexcept {
        // Only a strictly higher quality can displace an earlier server choice.
        if (quality > quality_) {
            best_ = offer;
            quality_ = quality;
        }
    }
};

struct token_score final {
    int specificity_{-1};
    int quality_{0};
    std::optional<std::uint16_t> charset_{};
};

void http_accumulate_token_acceptance(std::string_view accept, std::span<const std::string_view> offers, std::span<token_score> scores, http_accept_token_match_mode mode) noexcept {
    http_visit_comma_separated_quoted(accept, [&](std::string_view item) noexcept {
        const auto [range, suffix] = split_http_field_parameters(item);
        std::optional<std::uint16_t> range_charset;
        int quality = -1;
        for (std::size_t i = 0; i < offers.size(); ++i) {
            auto& score = scores[i];
            const auto match = http_accept_token_matches(range, offers[i], mode, score.charset_, range_charset);
            if (match == http_accept_token_match::none) {
                continue;
            }
            const auto specificity = mode == http_accept_token_match_mode::language_prefix && match != http_accept_token_match::wildcard ? static_cast<int>((std::min)(range.size(), static_cast<std::size_t>((std::numeric_limits<int>::max)()))) : static_cast<int>(match);
            if (quality < 0) {
                quality = http_weight_parameter(suffix);
            }
            if (specificity > score.specificity_ || (specificity == score.specificity_ && quality > score.quality_)) {
                score.specificity_ = specificity;
                score.quality_ = quality;
            }
        }
        return true;
    });
}

struct media_offer final {
    http_media_type_parts parts_;
    http_media_type_parameters parameters_;
    int specificity_{-1};
    int quality_{0};
    std::size_t parameter_specificity_{0};
};

bool media_candidates::constrain(std::string_view name, std::string_view value) noexcept {
    std::size_t kept = 0;
    for (std::size_t i = 0; i < size_; ++i) {
        auto* offer = offers_[i];
        if (offer->parameters_.contains(name, value, offer->parts_)) {
            offers_[kept++] = offer;
        }
    }
    size_ = kept;
    return kept != 0;
}

void http_accumulate_media_type_acceptance(std::string_view accept, std::span<media_offer> offers) noexcept {
    http_media_type_parameters::storage_type storage;
    http_visit_comma_separated_quoted(accept, [&](std::string_view item) noexcept {
        const auto [token, suffix] = split_http_field_parameters(item);
        http_media_type_parts range;
        if (!http_parse_media_type_token(token, true, range)) {
            return true;
        }
        const int specificity = range.type_ == "*" ? 0 : (range.subtype_ == "*" ? 1 : 2);
        media_candidates candidates;
        for (auto& offer : offers) {
            if (specificity < offer.specificity_ || offer.parts_.type_.empty() ||
                (specificity > 0 && !http_ascii_equals_ignore_case(range.type_, offer.parts_.type_)) ||
                (specificity == 2 && !http_ascii_equals_ignore_case(range.subtype_, offer.parts_.subtype_))) {
                continue;
            }
            candidates.offers_[candidates.size_++] = &offer;
        }
        http_media_type_parameters parameters{&storage};
        if (candidates.size_ == 0 || !parameters.parse(suffix, range, parameter_role::range, &candidates)) {
            return true;
        }
        const auto quality = parameters.quality_.value_or(1000);
        for (auto* offer : std::span(candidates.offers_).first(candidates.size_)) {
            // A wildcard can carry repeatable calendar parameters, but their
            // repetitions must not match an unrelated representation.
            if (parameters.repeated_ && !offer->parts_.equals("text", "calendar")) {
                continue;
            }
            if (specificity == offer->specificity_ && (parameters.size_ < offer->parameter_specificity_ || (parameters.size_ == offer->parameter_specificity_ && quality <= offer->quality_))) {
                continue;
            }
            offer->specificity_ = specificity;
            offer->parameter_specificity_ = parameters.size_;
            offer->quality_ = quality;
        }
        return true;
    });
}

}  // namespace

std::optional<std::string_view> negotiate_request_media_type(const http_request& request, std::span<const std::string_view> offers) noexcept {
    if (!http_request_access::has_known_header(request, http_field_kind::accept)) {
        return offers.front();
    }
    offer_selection selection;
    http_media_type_parameters::storage_type storage;
    while (!offers.empty() && selection.quality_ < 1000) {
        std::array<media_offer, offer_batch_size> batch;
        std::size_t used = 0;
        std::size_t count = 0;
        for (; count < batch.size() && count < offers.size(); ++count) {
            auto& offer = batch[count];
            offer.parameters_.storage_ = &storage;
            offer.parameters_.first_ = used;
            if (!http_parse_media_type(offers[count], offer.parts_, offer.parameters_)) {
                if (used != 0 && used + offer.parameters_.size_ == http_media_type_parameters::max_parameters) {
                    // Earlier offers filled the scratch space. Give this one
                    // its full 64-parameter allowance in the next batch.
                    break;
                }
                offer.parts_ = {};
                continue;
            }
            used += offer.parameters_.size_;
        }
        const auto candidates = std::span(batch).first(count);
        (void)http_request_access::visit_known_headers(request, http_field_kind::accept, [candidates](std::string_view value) noexcept {
            http_accumulate_media_type_acceptance(value, candidates);
            return true;
        });
        for (std::size_t i = 0; i < count; ++i) {
            selection.consider(offers[i], batch[i].quality_);
        }
        offers = offers.subspan(count);
    }
    return selection.best_;
}

std::optional<std::string_view> negotiate_request_token(const http_request& request, std::span<const std::string_view> offers, http_accept_token_match_mode mode) noexcept {
    const std::string_view name = mode == http_accept_token_match_mode::language_prefix ? "Accept-Language" : "Accept-Charset";
    offer_selection selection;
    while (!offers.empty() && selection.quality_ < 1000) {
        std::array<token_score, offer_batch_size> scores;
        const auto batch = offers.first((std::min)(scores.size(), offers.size()));
        bool present = false;
        for (const auto& header : request.headers()) {
            if (http_ascii_equals_ignore_case(header.name(), name)) {
                present = true;
                http_accumulate_token_acceptance(header.value(), batch, scores, mode);
            }
        }
        if (!present) {
            return offers.front();
        }
        for (std::size_t i = 0; i < batch.size(); ++i) {
            selection.consider(batch[i], scores[i].quality_);
        }
        offers = offers.subspan(batch.size());
    }
    return selection.best_;
}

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
    detail::http_media_type_parameters::storage_type storage;
    detail::http_media_type_parameters parameters{&storage};
    const auto [token, suffix] = detail::split_http_field_parameters(value.view());
    if (!detail::http_parse_media_type_token(token, true, parts) || !parameters.parse(suffix, parts, detail::parameter_role::range)) {
        return std::nullopt;
    }
    return http_media_range{parts.type_, parts.subtype_, parameters.quality_.value_or(1000), parameters.size_};
}

std::string_view http_media_type_only(borrowed_text value) noexcept {
    return detail::split_http_field_parameters(value.view()).token_;
}

bool is_valid_http_content_type_field_value(std::string_view value) noexcept {
    detail::http_media_type_parts parts;
    detail::http_media_type_parameters::storage_type storage;
    detail::http_media_type_parameters parameters{&storage};
    return detail::http_parse_media_type(value, parts, parameters);
}

void http_accept_match::update_media_type(std::string_view field, std::string_view offered) noexcept {
    detail::http_media_type_parameters::storage_type storage;
    detail::media_offer offer{{}, {&storage}, specificity_, quality_, parameter_specificity_};
    if (detail::http_parse_media_type(offered, offer.parts_, offer.parameters_)) {
        detail::http_accumulate_media_type_acceptance(field, {&offer, 1});
        specificity_ = offer.specificity_;
        quality_ = offer.quality_;
        parameter_specificity_ = offer.parameter_specificity_;
    }
}

void http_accept_match::update_token(std::string_view field, std::string_view offered, http_accept_token_match_mode mode) noexcept {
    detail::token_score score{specificity_, quality_};
    detail::http_accumulate_token_acceptance(field, {&offered, 1}, {&score, 1}, mode);
    specificity_ = score.specificity_;
    quality_ = score.quality_;
}

namespace {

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

[[nodiscard]] std::string_view canonical_coding(std::string_view token) noexcept {
    if (is_http_gzip_coding_token(token)) {
        return "gzip";
    }
    return detail::is_http_compress_coding_token(token) ? std::string_view("compress") : token;
}

struct coding_preference final {
    std::string_view token_;
    int explicit_quality_{-1};
};

// Keep one wildcard for the whole set. A later explicit weight, even zero,
// takes precedence over it regardless of field order or spelling.
[[nodiscard]] int request_encoding_weights(const http_request& request, std::span<coding_preference> preferences) noexcept {
    int wildcard = -1;
    (void)detail::http_request_access::visit_known_headers(request, detail::http_field_kind::accept_encoding, [&](std::string_view value) noexcept {
        visit_accept_encoding_members(value, [&](std::string_view token, std::string_view suffix) noexcept {
            if (token == "*") {
                merge_encoding_weight(wildcard, suffix);
                return;
            }
            token = canonical_coding(token);
            for (auto& preference : preferences) {
                if (http_ascii_equals_ignore_case(preference.token_, token)) {
                    merge_encoding_weight(preference.explicit_quality_, suffix);
                }
            }
        });
        return true;
    });
    return wildcard;
}

}  // namespace

std::optional<std::string_view> detail::negotiate_request_encoding(const http_request& request, std::span<const std::string_view> offers) noexcept {
    if (!http_request_access::has_known_header(request, http_field_kind::accept_encoding)) {
        return offers.front();
    }
    offer_selection selection;
    while (!offers.empty() && selection.quality_ < 1000) {
        std::array<coding_preference, offer_batch_size> preferences;
        const auto batch = std::span(preferences).first((std::min)(preferences.size(), offers.size()));
        for (std::size_t i = 0; i < batch.size(); ++i) {
            batch[i].token_ = canonical_coding(offers[i]);
        }
        const auto wildcard = request_encoding_weights(request, batch);
        for (std::size_t i = 0; i < batch.size(); ++i) {
            const http_accepted_encoding_quality quality{batch[i].explicit_quality_, wildcard};
            selection.consider(offers[i], quality.quality(http_ascii_equals_ignore_case(batch[i].token_, "identity")));
        }
        offers = offers.subspan(batch.size());
    }
    return selection.best_;
}

void http_accepted_encoding_quality::update(std::string_view accept_encoding, std::string_view coding) noexcept {
    coding = canonical_coding(coding);
    visit_accept_encoding_members(accept_encoding, [coding, this](std::string_view token, std::string_view suffix) noexcept {
        if (http_ascii_equals_ignore_case(canonical_coding(token), coding)) {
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
            merge_encoding_weight((this->*quality_member(*coding)).explicit_quality_, suffix);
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
    detail::http_header_descriptor_storage<coding_preference, 8> extensions;
    bool accepted = true;
    const auto remember_extension = [&](std::string_view token) {
        token = canonical_coding(token);
        for (const auto& extension : extensions.view()) {
            if (http_ascii_equals_ignore_case(extension.token_, token)) {
                return;
            }
        }
        extensions.append({token});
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
    if (const auto values = extensions.mutable_view(); !values.empty()) {
        const int wildcard_quality = request_encoding_weights(*request, values);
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
