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

#include "fields/http_field_kind.h"
#include "fields/http_field_text.h"
#include "fields/http_negotiation_common.h"
#include "fields/http_sf_parser.h"
#include "message/http_message_access.h"
#include "multipart/http_multipart_syntax.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_request.h"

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

// A standalone media range may cover text/calendar via either wildcard.
[[nodiscard]] inline bool http_media_parameter_can_repeat(std::string_view name, const http_media_type_parts& parts) noexcept {
    return repeatable_calendar_parameter(name) &&
        (parts.equals("text", "calendar") || parts.equals("text", "*") || parts.type_ == "*");
}

[[nodiscard]] bool fold_media_parameter(std::string_view name, const http_media_type_parts& parts) noexcept {
    return http_ascii_equals_ignore_case(name, "charset") ||
        (http_ascii_equals_ignore_case(name, "type") && (parts.equals("application", "atom+xml") || parts.equals("multipart", "related"))) ||
        (http_ascii_equals_ignore_case(name, "protocol") && (parts.equals("multipart", "signed") || parts.equals("multipart", "encrypted"))) ||
        ((http_ascii_equals_ignore_case(name, "method") || http_ascii_equals_ignore_case(name, "component")) && parts.equals("text", "calendar"));
}

// Both values have already passed parameter syntax validation. Compare their
// decoded bytes without materializing quoted strings.
[[nodiscard]] inline bool http_media_parameter_value_equals(std::string_view left, std::string_view right, bool ascii_case_insensitive = false) noexcept {
    if (left.front() != '"' && right.front() != '"') {
        return ascii_case_insensitive ? http_ascii_equals_ignore_case(left, right) : left == right;
    }
    // Tokens contain neither DQUOTE nor backslash. The same reader can
    // consume both forms, stopping at the closing quote or the token end.
    std::size_t lhs = left.starts_with('"') ? 1 : 0;
    std::size_t rhs = right.starts_with('"') ? 1 : 0;
    unsigned char lhs_char = 0;
    unsigned char rhs_char = 0;
    while (read_quoted_text(left, lhs, lhs_char) == quoted_text_step::byte) {
        if (read_quoted_text(right, rhs, rhs_char) != quoted_text_step::byte) {
            return false;
        }
        if (ascii_case_insensitive) {
            lhs_char = http_ascii_to_lower(lhs_char);
            rhs_char = http_ascii_to_lower(rhs_char);
        }
        if (lhs_char != rhs_char) {
            return false;
        }
    }
    return read_quoted_text(right, rhs, rhs_char) != quoted_text_step::byte;
}

enum class parameter_role : std::uint8_t { media_type,
    range,
    generated_range };

struct media_offer;

// No scores are published until the entire range is valid. Filter a local
// list as each constraint arrives instead of storing a second set of values.
struct media_candidates final {
    std::array<media_offer*, offer_batch_size> offers_;
    std::size_t size_{0};

    bool more_{false};

    [[nodiscard]] bool constrain(std::string_view name, std::string_view value, bool open = false) noexcept;
    void resume(std::span<media_offer> offers, std::string_view item, std::string_view& suffix) noexcept;
};

struct http_media_type_parameters final {
    static_assert(max_media_parameters <= std::numeric_limits<std::uint64_t>::digits);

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
        std::array<parameter, max_media_parameters> values_;
        std::array<std::uint8_t, max_media_parameters> previous_;
    };

    // Each offer owns its bucket heads, but links share the same slice as
    // the borrowed parameters. One-based links leave zero for the chain end.
    storage_type* storage_{};
    std::size_t first_{0};
    std::size_t size_{0};
    std::optional<int> quality_{};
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

    // A continued range cannot retain parameter names. Track the matching
    // slots in the offer instead, relative to this offer's storage slice.
    [[nodiscard]] std::uint64_t matching_slots(std::string_view name) const noexcept {
        std::uint64_t slots = 0;
        auto link = heads_[bucket(name)];
        while (link != 0) {
            const auto index = link - 1U;
            if (!storage_->values_[index].value_for(name).empty()) {
                slots |= std::uint64_t{1} << (index - first_);
            }
            link = storage_->previous_[index];
        }
        return slots;
    }

    [[nodiscard]] bool parse(std::string_view suffix, const http_media_type_parts& parts, parameter_role role = parameter_role::media_type, media_candidates* candidates = nullptr) noexcept {
        if (suffix.empty()) {
            return true;
        }
        const auto field_role = candidates ? http_field_list_role::recipient : http_field_list_role::sender;
        const auto read_parameter = [&](std::string_view name, std::string_view& remaining) noexcept {
            if (size_ + static_cast<std::size_t>(quality_.has_value()) == max_media_parameters) {
                return false;
            }
            // A weight counts against the cap but never constrains the offer.
            if (role != parameter_role::media_type && http_ascii_equals_ignore_case(name, "q")) {
                if (quality_) {
                    return false;
                }
                // A malformed weight still excludes this range in Accept.
                // Consume it up to the next unquoted separator, not just a token prefix.
                const auto end = http_find_unquoted_delimiter(remaining, 0, ';');
                // RFC 9110 §12.5.1: generate weight last, but on receipt
                // honor media parameters even when they follow the weight.
                if (role == parameter_role::generated_range && end != remaining.size()) {
                    return false;
                }
                const auto parsed = parse_negotiation_quality(http_trim_ows(remaining.substr(0, end)), field_role);
                remaining.remove_prefix(end);
                if (!parsed && !candidates) {
                    return false;
                }
                quality_ = parsed.value_or(0);
                return true;
            }
            const auto parameter_value = consume_http_parameter_value(remaining);
            if (candidates) {
                // Track constraints by offer slot, never by borrowing range text.
                ++size_;
                if (!parameter_value.empty()) {
                    return candidates->constrain(name, parameter_value);
                }
                if (!candidates->more_ || !remaining.starts_with('"')) {
                    return false;
                }
                const auto fragment = remaining.substr(1);
                remaining = {};
                return candidates->constrain(name, fragment, true);
            }
            const auto index = first_ + size_;
            if (index == max_media_parameters || parameter_value.empty()) {
                return false;
            }
            auto& head = heads_[bucket(name)];
            auto link = head;
            if (!next_value(name, link).empty() && !http_media_parameter_can_repeat(name, parts)) {
                return false;
            }
            storage_->values_[index] = {name.data(), name.size() + 1 + parameter_value.size()};
            storage_->previous_[index] = head;
            head = static_cast<std::uint8_t>(index + 1);
            ++size_;
            return true;
        };
        return consume_http_parameters(suffix, read_parameter, field_role);
    }

    [[nodiscard]] bool contains(std::string_view name, std::string_view value, const http_media_type_parts& parts, std::uint64_t slots) const noexcept {
        const auto take_value = [&]() noexcept {
            const auto index = first_ + static_cast<std::size_t>(std::countr_zero(slots));
            slots &= slots - 1;
            const auto& pair = storage_->values_[index];
            return std::string_view(pair.data_, pair.size_).substr(name.size() + 1);
        };
        auto parameter_value = slots == 0 ? std::string_view{} : take_value();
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
        } else if (charset && parameter_value.empty() && (parts.equals("text", "calendar") || parts.equals("text", "csv") || parts.equals("text", "vcard"))) {
            parameter_value = "UTF-8";  // RFC 5545 §3.1.4, RFC 7111 §5.1 and RFC 6350 §3.1.
        }
        if (parameter_value.empty()) {
            return false;
        }
        // Parameter value semantics depend on the offered media type. See RFC
        // 2978 section 2.3, RFC 5023 section 12.1, RFC 2387 section 3.1,
        // RFC 5545 section 8.1 and RFC 6047 section 2.4.
        const bool ascii_case_insensitive = fold_media_parameter(name, parts);
        if (http_media_parameter_value_equals(parameter_value, value, ascii_case_insensitive)) {
            return true;
        }
        if (charset) {
            const auto mib = http_media_charset_mib(value);
            return mib != 0 && mib == http_media_charset_mib(parameter_value);
        }
        while (slots != 0) {
            if (http_media_parameter_value_equals(take_value(), value, ascii_case_insensitive)) {
                return true;
            }
        }
        return false;
    }
};

enum class media_token_use { concrete,
    range,
    received_accept };

[[nodiscard]] bool http_parse_media_type_token(borrowed_text input, media_token_use use, http_media_type_parts& parts) noexcept {
    const auto token = input.view();
    const auto slash = token.find('/');
    if (slash == std::string_view::npos) {
        if (use != media_token_use::received_accept || token != "*") {
            return false;
        }
        parts = {"*", "*"};
        return true;
    }
    parts = {token.substr(0, slash), token.substr(slash + 1)};
    if (use == media_token_use::received_accept) {
        parts.type_ = http_trim_ows(parts.type_);
        skip_http_ows(parts.subtype_);
    }
    const bool range = use != media_token_use::concrete;
    if (parts.type_ == "*") {
        return range && parts.subtype_ == "*";
    }
    return is_valid_http_header_name(parts.type_) && (parts.subtype_ == "*" ? range : is_valid_http_header_name(parts.subtype_));
}

[[nodiscard]] inline bool http_parse_media_type(std::string_view value, http_media_type_parts& parts, http_media_type_parameters& parameters) noexcept {
    const auto [token, suffix] = split_http_field_parameters(value);
    return http_parse_media_type_token(token, media_token_use::concrete, parts) && parameters.parse(suffix, parts);
}

template <http_temporary_owning_char_string value_type>
bool http_parse_media_type(value_type&&, http_media_type_parts&, http_media_type_parameters&) = delete;

struct charset_alias final {
    std::string_view label_;
    std::uint16_t mib_;
    bool parameter_only_{false};
};

// IANA Character Sets names and aliases for the supported Web charsets.
// Keep common compact UTF labels, ASCII and SJIS spellings as well.
inline constexpr auto http_charset_aliases = std::to_array<charset_alias>({
    {"utf-8", 106},
    {"utf8", 106},
    {"csutf8", 106},
    {"iso-10646-ucs-2", 1000},
    {"csunicode", 1000},
    {"iso-10646-ucs-4", 1001},
    {"csucs4", 1001},
    {"unicode-1-1", 1010},
    {"csunicode11", 1010},
    {"unicode-1-1-utf-7", 103},
    {"csunicode11utf7", 103},
    {"utf-7", 1012},
    {"csutf7", 1012},
    {"utf-7-imap", 1021},
    {"csutf7imap", 1021},
    {"scsu", 1011},
    {"csscsu", 1011},
    {"cesu-8", 1016},
    {"cscesu8", 1016},
    {"cscesu-8", 1016},
    {"bocu-1", 1020},
    {"csbocu1", 1020},
    {"csbocu-1", 1020},
    {"us-ascii", 3},
    {"ascii", 3},
    {"ansi_x3.4-1968", 3},
    {"ansi_x3.4-1986", 3},
    {"cp367", 3},
    {"csascii", 3},
    {"ibm367", 3},
    {"iso-ir-6", 3},
    {"iso646-us", 3},
    {"iso_646.irv:1991", 3, true},
    {"us", 3},
    {"iso-8859-1", 4},
    {"iso_8859-1", 4},
    {"iso_8859-1:1987", 4, true},
    {"iso-ir-100", 4},
    {"csisolatin1", 4},
    {"latin1", 4},
    {"l1", 4},
    {"cp819", 4},
    {"ibm819", 4},
    {"iso-8859-2", 5},
    {"iso_8859-2", 5},
    {"iso_8859-2:1987", 5, true},
    {"iso-ir-101", 5},
    {"csisolatin2", 5},
    {"latin2", 5},
    {"l2", 5},
    {"iso-8859-3", 6},
    {"iso_8859-3", 6},
    {"iso_8859-3:1988", 6, true},
    {"iso-ir-109", 6},
    {"csisolatin3", 6},
    {"latin3", 6},
    {"l3", 6},
    {"iso-8859-4", 7},
    {"iso_8859-4", 7},
    {"iso_8859-4:1988", 7, true},
    {"iso-ir-110", 7},
    {"csisolatin4", 7},
    {"latin4", 7},
    {"l4", 7},
    {"iso-8859-5", 8},
    {"iso_8859-5", 8},
    {"iso_8859-5:1988", 8, true},
    {"iso-ir-144", 8},
    {"cyrillic", 8},
    {"csisolatincyrillic", 8},
    {"iso-8859-6", 9},
    {"iso_8859-6", 9},
    {"iso_8859-6:1987", 9, true},
    {"iso-ir-127", 9},
    {"ecma-114", 9},
    {"asmo-708", 9},
    {"arabic", 9},
    {"csisolatinarabic", 9},
    {"iso-8859-6-e", 81},
    {"iso_8859-6-e", 81},
    {"csiso88596e", 81},
    {"iso-8859-6-i", 82},
    {"iso_8859-6-i", 82},
    {"csiso88596i", 82},
    {"iso-8859-7", 10},
    {"iso_8859-7", 10},
    {"iso_8859-7:1987", 10, true},
    {"iso-ir-126", 10},
    {"elot_928", 10},
    {"ecma-118", 10},
    {"greek", 10},
    {"greek8", 10},
    {"csisolatingreek", 10},
    {"iso-8859-8", 11},
    {"iso_8859-8", 11},
    {"iso_8859-8:1988", 11, true},
    {"iso-ir-138", 11},
    {"hebrew", 11},
    {"csisolatinhebrew", 11},
    {"iso-8859-8-e", 84},
    {"iso_8859-8-e", 84},
    {"csiso88598e", 84},
    {"iso-8859-8-i", 85},
    {"iso_8859-8-i", 85},
    {"csiso88598i", 85},
    {"iso-8859-9", 12},
    {"iso_8859-9", 12},
    {"iso_8859-9:1989", 12, true},
    {"iso-ir-148", 12},
    {"csisolatin5", 12},
    {"latin5", 12},
    {"l5", 12},
    {"iso-8859-10", 13},
    {"iso_8859-10:1992", 13, true},
    {"iso-ir-157", 13},
    {"csisolatin6", 13},
    {"latin6", 13},
    {"l6", 13},
    {"iso-8859-13", 109},
    {"csiso885913", 109},
    {"iso-8859-14", 110},
    {"iso_8859-14", 110},
    {"iso_8859-14:1998", 110, true},
    {"iso-ir-199", 110},
    {"csiso885914", 110},
    {"iso-celtic", 110},
    {"latin8", 110},
    {"l8", 110},
    {"iso-8859-15", 111},
    {"iso_8859-15", 111},
    {"csiso885915", 111},
    {"latin-9", 111},
    {"iso-8859-16", 112},
    {"iso_8859-16", 112},
    {"iso_8859-16:2001", 112, true},
    {"iso-ir-226", 112},
    {"csiso885916", 112},
    {"latin10", 112},
    {"l10", 112},
    {"utf-16", 1015},
    {"utf16", 1015},
    {"csutf16", 1015},
    {"utf-16le", 1014},
    {"utf16le", 1014},
    {"csutf16le", 1014},
    {"utf-16be", 1013},
    {"utf16be", 1013},
    {"csutf16be", 1013},
    {"utf-32", 1017},
    {"utf32", 1017},
    {"csutf32", 1017},
    {"utf-32be", 1018},
    {"utf32be", 1018},
    {"csutf32be", 1018},
    {"utf-32le", 1019},
    {"utf32le", 1019},
    {"csutf32le", 1019},
    {"koi8-r", 2084},
    {"cskoi8r", 2084},
    {"koi8-u", 2088},
    {"cskoi8u", 2088},
    {"gbk", 113},
    {"cp936", 113},
    {"ms936", 113},
    {"windows-936", 113},
    {"csgbk", 113},
    {"gb18030", 114},
    {"csgb18030", 114},
    {"gb2312", 2025},
    {"csgb2312", 2025},
    {"iso-2022-jp", 39},
    {"csiso2022jp", 39},
    {"iso-2022-jp-2", 40},
    {"csiso2022jp2", 40},
    {"iso-2022-kr", 37},
    {"csiso2022kr", 37},
    {"iso-2022-cn", 104},
    {"csiso2022cn", 104},
    {"iso-2022-cn-ext", 105},
    {"csiso2022cnext", 105},
    {"windows-31j", 2024},
    {"cswindows31j", 2024},
    {"tis-620", 2259},
    {"cstis620", 2259},
    {"iso-8859-11", 2259},
    {"shift_jis", 17},
    {"shift-jis", 17},
    {"sjis", 17},
    {"ms_kanji", 17},
    {"csshiftjis", 17},
    {"euc-jp", 18},
    {"extended_unix_code_packed_format_for_japanese", 18},
    {"cseucpkdfmtjapanese", 18},
    {"euc-kr", 38},
    {"cseuckr", 38},
    {"big5", 2026},
    {"csbig5", 2026},
    {"big5-hkscs", 2101},
    {"csbig5hkscs", 2101},
    {"windows-874", 2109},
    {"cswindows874", 2109},
    {"macintosh", 2027},
    {"mac", 2027},
    {"csmacintosh", 2027},
    {"ibm866", 2086},
    {"cp866", 2086},
    {"866", 2086},
    {"csibm866", 2086},
});

// Split same-length aliases by their suffix, including numbered families.
[[nodiscard]] constexpr std::uint8_t charset_bucket(std::string_view label) noexcept {
    return static_cast<std::uint8_t>(label.size() * 31 + http_ascii_to_lower(static_cast<unsigned char>(label.back())));
}

// Zero terminates each one-based chain.
inline constexpr auto charset_index = [] {
    static_assert(http_charset_aliases.size() <= UINT8_MAX);
    struct index final {
        std::array<std::uint8_t, 256> heads_{};
        std::array<std::uint8_t, http_charset_aliases.size()> next_{};
        std::size_t max_size_{};
    } result;
    for (auto i = http_charset_aliases.size(); i != 0; --i) {
        const auto label = http_charset_aliases[i - 1].label_;
        result.max_size_ = (std::max)(result.max_size_, label.size());
        auto& head = result.heads_[charset_bucket(label)];
        result.next_[i - 1] = head;
        head = static_cast<std::uint8_t>(i);
    }
    return result;
}();

[[nodiscard]] std::uint16_t http_charset_mib(std::string_view label, bool allow_parameter_only = false) noexcept {
    if (label.empty() || label.size() > charset_index.max_size_) {
        return 0;
    }
    // IANA assigns Windows-1250..1258 consecutive MIBenums. Also accept
    // the corresponding CP spelling, but never infer other code pages.
    const auto digit = label.back();
    if (digit >= '0' && digit <= '8') {
        const auto prefix = label.substr(0, label.size() - 1);
        if (http_ascii_equals_ignore_case(prefix, "windows-125") || http_ascii_equals_ignore_case(prefix, "cswindows125") || http_ascii_equals_ignore_case(prefix, "cp125")) {
            return static_cast<std::uint16_t>(2250 + (digit - '0'));
        }
    }
    for (auto link = charset_index.heads_[charset_bucket(label)]; link != 0; link = charset_index.next_[link - 1U]) {
        const auto& entry = http_charset_aliases[link - 1U];
        if ((allow_parameter_only || !entry.parameter_only_) && http_ascii_equals_ignore_case(entry.label_, label)) {
            return entry.mib_;
        }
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
    if (label.size() > 2 * charset_index.max_size_) {
        return 0;
    }
    if (label.find('\\') == std::string_view::npos) {
        return http_charset_mib(label, true);
    }
    std::array<char, charset_index.max_size_> decoded;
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
[[nodiscard]] bool http_accept_token_matches(std::string_view range, std::string_view offered, http_accept_token_match_mode mode, std::optional<std::uint16_t>& offered_charset, std::optional<std::uint16_t>& range_charset) noexcept {
    if (mode == http_accept_token_match_mode::language_prefix) {
        if (range.size() > offered.size() || (range.size() < offered.size() && offered[range.size()] != '-')) {
            return false;
        }
        // Accept locale-style separators only in received language ranges.
        return std::equal(range.begin(), range.end(), offered.begin(), [](unsigned char a, unsigned char b) noexcept {
            return (a == '_' && b == '-') || http_ascii_to_lower(a) == http_ascii_to_lower(b);
        });
    }
    if (http_ascii_equals_ignore_case(range, offered)) {
        return true;
    }
    if (mode != http_accept_token_match_mode::charset) {
        return false;
    }
    if (!offered_charset) {
        offered_charset = http_charset_mib(offered);
    }
    if (*offered_charset == 0) {
        return false;
    }
    if (!range_charset) {
        range_charset = http_charset_mib(range);
    }
    return *offered_charset == *range_charset;
}

struct token_score final {
    int specificity_{-1};
    int quality_{0};
    std::optional<std::uint16_t> charset_{};
};

bool http_accumulate_token_acceptance(std::string_view accept, std::span<const std::string_view>& offers, std::span<token_score> scores, http_accept_token_match_mode mode, bool& quoted) noexcept {
    return visit_accept_tokens(accept, quoted, [&](std::string_view range, std::string_view suffix) noexcept {
        if (range.empty()) {
            return true;
        }
        const bool wildcard = range == "*";
        int specificity = wildcard ? 0 : 1;
        if (!wildcard && mode == http_accept_token_match_mode::language_prefix) {
            specificity = static_cast<int>((std::min)(range.size(), static_cast<std::size_t>((std::numeric_limits<int>::max)())));
        }
        std::optional<std::uint16_t> range_charset;
        int quality = -1;
        for (std::size_t i = 0; i < offers.size(); ++i) {
            auto& score = scores[i];
            if (specificity < score.specificity_ || (specificity == score.specificity_ && score.quality_ == 1000)) {
                continue;
            }
            if (!wildcard && !http_accept_token_matches(range, offers[i], mode, score.charset_, range_charset)) {
                continue;
            }
            if (quality < 0) {
                quality = http_weight_parameter(suffix);
            }
            if (specificity > score.specificity_ || quality > score.quality_) {
                score.specificity_ = specificity;
                score.quality_ = quality;
                // Only earlier offers can beat an exact maximum on a tie.
                // A wildcard or prefix can still receive a more specific exclusion.
                if (quality == 1000 && !wildcard && (mode != http_accept_token_match_mode::language_prefix || range.size() == offers[i].size())) {
                    offers = offers.first(i);
                    return !offers.empty();
                }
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
    http_partial_media_match partial_{};

    [[nodiscard]] bool match_fragment(std::string_view& input) noexcept;
    [[nodiscard]] bool constrain(std::string_view name, std::string_view value, bool open) noexcept;
    static constexpr unsigned implicit_format = 2;
};

// Compare directly against quoted offer values. A split always inserts a
// comma, so it cannot match a token, an implicit default or a charset alias.
bool media_offer::match_fragment(std::string_view& input) noexcept {
    auto& state = partial_;
    const bool multiple = !std::has_single_bit(state.values_);
    std::uint64_t kept = 0;
    std::size_t consumed = 0;
    std::size_t decoded = 0;
    std::size_t next = 0;
    bool closed = false;
    for (auto mask = state.values_; mask != 0; mask &= mask - 1) {
        const auto slot = static_cast<std::size_t>(std::countr_zero(mask));
        if (slot >= parameters_.size_) {
            continue;
        }
        const auto& parameter = parameters_.storage_->values_[parameters_.first_ + slot];
        const std::string_view pair(parameter.data_, parameter.size_);
        const auto offered = pair.substr(pair.find('=') + 1);
        if (!offered.starts_with('"')) {
            continue;
        }
        // Calendar parameters can repeat with differently escaped spellings.
        // Once only one value remains, resume at its exact wire offset.
        std::size_t offset = multiple ? 1 : state.position_;
        unsigned char expected = 0;
        if (multiple) {
            std::size_t skipped = 0;
            while (skipped < state.position_ && read_quoted_text(offered, offset, expected) == quoted_text_step::byte) {
                ++skipped;
            }
            if (skipped != state.position_) {
                continue;
            }
        } else if (offset > offered.size()) {
            continue;
        }
        const auto matches = [&](unsigned char byte) noexcept {
            return read_quoted_text(offered, offset, expected) == quoted_text_step::byte &&
                (state.fold_case_ ? http_ascii_to_lower(byte) == http_ascii_to_lower(expected) : byte == expected);
        };
        std::size_t pos = 0;
        std::size_t count = 0;
        unsigned char byte = 0;
        auto step = read_quoted_text(input, pos, byte);
        while (step == quoted_text_step::byte && matches(byte)) {
            ++count;
            step = read_quoted_text(input, pos, byte);
        }
        if (step == quoted_text_step::closed) {
            if (read_quoted_text(offered, offset, expected) != quoted_text_step::closed) {
                continue;
            }
            closed = true;
        } else if (step != quoted_text_step::incomplete || !matches(',') || !matches(' ')) {
            continue;
        }
        kept |= std::uint64_t{1} << slot;
        consumed = pos;
        decoded = count + 2;
        next = offset;
    }
    if (kept == 0) {
        return false;
    }
    input.remove_prefix(consumed);
    state.values_ = closed ? 0 : kept;
    state.position_ = std::has_single_bit(kept) ? next : state.position_ + decoded;
    return true;
}

bool media_offer::constrain(std::string_view name, std::string_view value, bool open) noexcept {
    auto& state = partial_;
    const auto slots = parameters_.matching_slots(name);
    if (slots == 0) {
        if (open || !parameters_.contains(name, value, parts_, slots)) {
            return false;
        }
        // Only charset, format and delsp can match without an explicit slot.
        const auto bit = http_ascii_equals_ignore_case(name, "charset") ? 1U : http_ascii_equals_ignore_case(name, "format") ? implicit_format
                                                                                                                             : 4U;
        if ((state.defaults_ & bit) != 0) {
            return false;
        }
        state.defaults_ |= static_cast<std::uint8_t>(bit);
        return true;
    }
    if ((state.seen_ & slots) != 0 && !http_media_parameter_can_repeat(name, parts_)) {
        return false;
    }
    state.seen_ |= slots;
    if (!open) {
        return parameters_.contains(name, value, parts_, slots);
    }
    if (parts_.equals("text", "plain") && (http_ascii_equals_ignore_case(name, "format") || http_ascii_equals_ignore_case(name, "delsp"))) {
        return false;
    }
    state.values_ = slots;
    state.position_ = std::has_single_bit(slots) ? 1 : 0;
    state.fold_case_ = fold_media_parameter(name, parts_);
    return match_fragment(value) && state.values_ != 0;
}

bool media_candidates::constrain(std::string_view name, std::string_view value, bool open) noexcept {
    std::size_t kept = 0;
    for (std::size_t i = 0; i < size_; ++i) {
        auto* offer = offers_[i];
        if (offer->constrain(name, value, open)) {
            offers_[kept++] = offer;
        }
    }
    size_ = kept;
    return kept != 0;
}

void media_candidates::resume(std::span<media_offer> offers, std::string_view item, std::string_view& suffix) noexcept {
    for (auto& offer : offers) {
        auto& partial = offer.partial_;
        if (partial.specificity_ < 0) {
            continue;
        }
        if (partial.values_ != 0) {
            auto remaining = item;
            if (!offer.match_fragment(remaining)) {
                partial.specificity_ = -1;
                continue;
            }
            suffix = remaining;
        } else if (size_ == 0) {
            // A split weight contains an implicit comma. All candidates
            // share its zero quality and the same following parameters.
            bool inside = true;
            suffix = item.substr(http_scan_unquoted_delimiter(item, 0, ';', inside));
        }
        offers_[size_++] = &offer;
    }
}

void http_accumulate_media_type_acceptance(std::string_view accept, std::span<media_offer> offers, bool& quoted) noexcept {
    visit_http_list_line(accept, quoted, [&](std::string_view item, bool continued) noexcept {
        http_media_type_parts range;
        http_media_type_parameters parameters;
        media_candidates candidates;
        candidates.more_ = quoted;
        int specificity = -1;
        std::string_view suffix;
        if (continued) {
            candidates.resume(offers, item, suffix);
            if (candidates.size_ == 0) {
                return true;
            }
            // All surviving offers matched the same range prefix. Only
            // publish another continuation once the suffix has parsed.
            const auto& prefix = candidates.offers_.front()->partial_;
            specificity = prefix.specificity_;
            parameters.size_ = prefix.count_;
            if (prefix.quality_ >= 0) {
                parameters.quality_ = prefix.quality_;
            }
            for (auto* offer : std::span(candidates.offers_).first(candidates.size_)) {
                offer->partial_.specificity_ = -1;
            }
        } else {
            const auto split = split_http_field_parameters(item);
            suffix = split.suffix_;
            if (!http_parse_media_type_token(split.token_, media_token_use::received_accept, range)) {
                return true;
            }
            specificity = range.type_ == "*" ? 0 : (range.subtype_ == "*" ? 1 : 2);
            for (auto& offer : offers) {
                if (specificity < offer.specificity_ || offer.parts_.type_.empty() ||
                    (specificity > 0 && !http_ascii_equals_ignore_case(range.type_, offer.parts_.type_)) ||
                    (specificity == 2 && !http_ascii_equals_ignore_case(range.subtype_, offer.parts_.subtype_))) {
                    continue;
                }
                offer.partial_ = {};
                candidates.offers_[candidates.size_++] = &offer;
            }
        }
        if (candidates.size_ == 0 || !parameters.parse(suffix, range, parameter_role::range, &candidates)) {
            return true;
        }
        const auto quality = parameters.quality_.value_or(1000);
        for (auto* offer : std::span(candidates.offers_).first(candidates.size_)) {
            if (quoted) {
                offer->partial_.specificity_ = specificity;
                offer->partial_.count_ = static_cast<std::uint8_t>(parameters.size_);
                offer->partial_.quality_ = parameters.quality_.value_or(-1);
                continue;
            }
            // RFC 9110 §12.5.1 Table 5: implicit Fixed is a fallback, not
            // an extra constraint. Prefer a direct match on equal counts.
            const bool fallback = (offer->partial_.defaults_ & media_offer::implicit_format) != 0;
            const auto rank = 2 * (parameters.size_ - fallback) + !fallback;
            if (specificity == offer->specificity_ && (rank < offer->parameter_specificity_ || (rank == offer->parameter_specificity_ && quality <= offer->quality_))) {
                continue;
            }
            offer->specificity_ = specificity;
            offer->parameter_specificity_ = rank;
            offer->quality_ = quality;
        }
        return true;
    });
}

}  // namespace

bool valid_http_media_type(std::string_view value, http_media_type_use use, std::string_view enclosing_boundary) noexcept {
    const auto [token, suffix] = split_http_field_parameters(value);
    http_media_type_parts parts;
    const bool accept = use == http_media_type_use::generated_accept;
    if (!http_parse_media_type_token(token, accept ? media_token_use::range : media_token_use::concrete, parts)) {
        return false;
    }
    // RFC 9110 §8.3.3: the boundary identifies the parts of an actual
    // representation, not a media type advertised in Accept-Patch.
    if (use == http_media_type_use::content_type && http_ascii_equals_ignore_case(parts.type_, "multipart")) {
        const auto boundary = multipart_boundary_from_parameters(suffix, parts.subtype_);
        return boundary && (enclosing_boundary.empty() || !boundary->value().starts_with(enclosing_boundary));
    }
    http_media_type_parameters::storage_type storage;
    return http_media_type_parameters{&storage}.parse(suffix, parts, accept ? parameter_role::generated_range : parameter_role::media_type);
}

// RFC 10008 §3: the SF item contains only the media range; its
// parameters are SF Strings or Tokens, not Accept weights.
bool valid_generated_accept_query(std::string_view value) noexcept {
    http_sf_parser parser(value, http_sf_parser::mode::generate_text_list);
    do {
        http_sf_value item;
        http_media_type_parts range;
        if (!parser.item(item) || !http_parse_media_type_token(item.borrowed_, media_token_use::range, range) || !parser.parameters() || !parser.finish_member()) {
            return false;
        }
    } while (!parser.empty());
    return true;
}

}  // namespace ruvia::detail

namespace ruvia {

std::optional<std::string_view> negotiate_request_media_type(const http_request& request, std::span<const std::string_view> offers) noexcept {
    if (!offers.empty() && !detail::http_request_access::has_known_header(request, detail::http_field_kind::accept)) {
        return offers.front();
    }
    detail::offer_selection selection;
    detail::http_media_type_parameters::storage_type storage;
    while (!offers.empty() && selection.quality_ < 1000) {
        std::array<detail::media_offer, detail::offer_batch_size> batch;
        std::size_t used = 0;
        std::size_t count = 0;
        for (; count < batch.size() && count < offers.size(); ++count) {
            auto& offer = batch[count];
            offer.parameters_.storage_ = &storage;
            offer.parameters_.first_ = used;
            if (!detail::http_parse_media_type(offers[count], offer.parts_, offer.parameters_)) {
                if (used != 0 && used + offer.parameters_.size_ == detail::max_media_parameters) {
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
        bool quoted = false;
        (void)detail::http_request_access::visit_known_headers(request, detail::http_field_kind::accept, [candidates, &quoted](std::string_view value) noexcept {
            detail::http_accumulate_media_type_acceptance(value, candidates, quoted);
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
    const auto kind = mode == http_accept_token_match_mode::language_prefix ? detail::http_field_kind::accept_language : detail::http_field_kind::accept_charset;
    if (!offers.empty() && !detail::http_request_access::has_known_header(request, kind)) {
        return offers.front();
    }
    detail::offer_selection selection;
    while (!offers.empty() && selection.quality_ < 1000) {
        std::array<detail::token_score, detail::offer_batch_size> scores;
        const auto batch = offers.first((std::min)(scores.size(), offers.size()));
        bool quoted = false;
        auto pending = batch;
        (void)detail::http_request_access::visit_known_headers(request, kind, [&](std::string_view value) noexcept {
            return detail::http_accumulate_token_acceptance(value, pending, scores, mode, quoted);
        });
        for (std::size_t i = 0; i < batch.size() && selection.quality_ < 1000; ++i) {
            selection.consider(batch[i], scores[i].quality_);
        }
        offers = offers.subspan(batch.size());
    }
    return selection.best_;
}

std::optional<int> detail::parse_negotiation_quality(std::string_view value, http_field_list_role role) noexcept {
    if (role == http_field_list_role::recipient && value.size() >= 2 && value.front() == '"' && value.back() == '"') {
        value = value.substr(1, value.size() - 2);
    }
    const bool one = value.starts_with('1');
    if (one || value.starts_with('0')) {
        value.remove_prefix(1);
        if (value.empty()) {
            return one ? 1000 : 0;
        }
    } else if (role == http_field_list_role::sender || value.size() < 2) {
        return std::nullopt;
    }
    // Accept fixed-precision padding only when the weight is exact in thousandths.
    if (!value.starts_with('.') || (role == http_field_list_role::sender && value.size() > 4)) {
        return std::nullopt;
    }
    value.remove_prefix(1);
    int quality = one ? 1000 : 0;
    for (int scale = one ? 0 : 100; scale && !value.empty(); scale /= 10) {
        const char digit = value.front();
        if (digit < '0' || digit > '9') {
            return std::nullopt;
        }
        quality += (digit - '0') * scale;
        value.remove_prefix(1);
    }
    if (value.find_first_not_of('0') != std::string_view::npos) {
        return std::nullopt;
    }
    return quality;
}

std::optional<int> parse_http_quality_value(std::string_view value) noexcept {
    return detail::parse_negotiation_quality(value, http_field_list_role::sender);
}

std::optional<http_media_range> parse_http_media_range(borrowed_text value) noexcept {
    detail::http_media_type_parts parts;
    detail::http_media_type_parameters::storage_type storage;
    detail::http_media_type_parameters parameters{&storage};
    const auto [token, suffix] = detail::split_http_field_parameters(value.view());
    if (!detail::http_parse_media_type_token(token, detail::media_token_use::range, parts) || !parameters.parse(suffix, parts, detail::parameter_role::range)) {
        return std::nullopt;
    }
    return http_media_range{parts.type_, parts.subtype_, parameters.quality_.value_or(1000), parameters.size_};
}

std::string_view http_media_type_only(borrowed_text value) noexcept {
    return detail::split_http_field_parameters(value.view()).token_;
}

bool is_valid_http_content_type_field_value(std::string_view value) noexcept {
    return detail::valid_http_media_type(value, detail::http_media_type_use::content_type);
}

void http_accept_match::update_media_type(std::string_view field, std::string_view offered) noexcept {
    detail::http_media_type_parameters::storage_type storage;
    detail::media_offer offer{{}, {&storage}, specificity_, quality_, parameter_specificity_, partial_};
    if (detail::http_parse_media_type(offered, offer.parts_, offer.parameters_)) {
        detail::http_accumulate_media_type_acceptance(field, {&offer, 1}, quoted_);
        specificity_ = offer.specificity_;
        quality_ = offer.quality_;
        parameter_specificity_ = offer.parameter_specificity_;
        partial_ = offer.partial_;
    }
}

void http_accept_match::update_token(std::string_view field, std::string_view offered, http_accept_token_match_mode mode) noexcept {
    detail::token_score score{specificity_, quality_};
    std::span<const std::string_view> pending{&offered, 1};
    detail::http_accumulate_token_acceptance(field, pending, {&score, 1}, mode, quoted_);
    specificity_ = score.specificity_;
    quality_ = score.quality_;
}

}  // namespace ruvia
