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

// RFC 9110 §8.3.1: value case depends on the media type. Negotiation
// knows the offer; Vary can only use the type named by the range.
bool http_media_type_parts::folds_parameter(std::string_view name) const noexcept {
    if (http_ascii_equals_ignore_case(name, "charset")) {
        return true;
    }
    if (http_ascii_equals_ignore_case(type_, "multipart")) {
        return multipart_requirements(subtype_).names_media_type(name);
    }
    if (equals("text", "plain")) {
        return http_ascii_equals_ignore_case(name, "format") || http_ascii_equals_ignore_case(name, "delsp");
    }
    if (equals("text", "markdown")) {
        return http_ascii_equals_ignore_case(name, "variant");
    }
    if (equals("text", "calendar")) {
        return http_ascii_equals_ignore_case(name, "method") || http_ascii_equals_ignore_case(name, "component");
    }
    if (equals("message", "external-body")) {
        return http_ascii_equals_ignore_case(name, "access-type") || http_ascii_equals_ignore_case(name, "permission") || http_ascii_equals_ignore_case(name, "mode");
    }
    return equals("application", "atom+xml") && http_ascii_equals_ignore_case(name, "type");
}

std::optional<message_count> http_media_type_parts::count_parameter(std::string_view name) const noexcept {
    if (equals("message", "partial") && (http_ascii_equals_ignore_case(name, "number") || http_ascii_equals_ignore_case(name, "total"))) {
        return message_count::positive;
    }
    if (equals("message", "external-body") && http_ascii_equals_ignore_case(name, "size")) {
        return message_count::nonnegative;
    }
    return std::nullopt;
}

namespace {

struct charset_match final {
    std::uint16_t mib_{};
    std::uint16_t token_{};
};

[[nodiscard]] charset_match find_media_charset(std::string_view value) noexcept;

// A standalone media range may cover text/calendar via either wildcard.
[[nodiscard]] inline bool http_media_parameter_can_repeat(std::string_view name, const http_media_type_parts& parts) noexcept {
    return repeatable_calendar_parameter(name) &&
        (parts.equals("text", "calendar") || parts.equals("text", "*") || parts.type_ == "*");
}

// RFC 2017 §3.1: URL-word separators disappear after quoted-pair decoding.
// Keep the cursor in wire bytes so a continued range can resume in place.
[[nodiscard]] quoted_text_step read_parameter_byte(std::string_view input, std::size_t& position, unsigned char& byte, parameter_comparison comparison) noexcept {
    quoted_text_step step;
    do {
        step = read_quoted_text(input, position, byte);
    } while (step == quoted_text_step::byte && comparison == parameter_comparison::external_url && is_http_ows_char(static_cast<char>(byte)));
    if (step == quoted_text_step::byte && comparison == parameter_comparison::ascii_insensitive) {
        byte = http_ascii_to_lower(byte);
    }
    return step;
}

// Both values have already passed parameter syntax validation. Compare their
// decoded bytes without materializing quoted strings.
[[nodiscard]] bool http_media_parameter_value_equals(std::string_view left, std::string_view right, parameter_comparison comparison) noexcept {
    if (left.front() != '"' && right.front() != '"') {
        return comparison == parameter_comparison::ascii_insensitive ? http_ascii_equals_ignore_case(left, right) : left == right;
    }
    // Tokens contain neither DQUOTE nor backslash. The same reader can
    // consume both forms, stopping at the closing quote or the token end.
    std::size_t lhs = left.starts_with('"') ? 1 : 0;
    std::size_t rhs = right.starts_with('"') ? 1 : 0;
    unsigned char lhs_char = 0;
    unsigned char rhs_char = 0;
    while (read_parameter_byte(left, lhs, lhs_char, comparison) == quoted_text_step::byte) {
        if (read_parameter_byte(right, rhs, rhs_char, comparison) != quoted_text_step::byte || lhs_char != rhs_char) {
            return false;
        }
    }
    return read_parameter_byte(right, rhs, rhs_char, comparison) != quoted_text_step::byte;
}

[[nodiscard]] bool parameter_is(std::string_view actual, std::string_view expected) noexcept {
    return !actual.empty() && http_media_parameter_value_equals(actual, expected, parameter_comparison::ascii_insensitive);
}

enum class parameter_role : std::uint8_t { media_type,
    checked_media_type,
    generated_media_type,
    range,
    generated_range };

// An advertisement may constrain either fragment count independently.
[[nodiscard]] bool valid_fragment_range(std::string_view number, std::string_view total) noexcept {
    if (number.empty()) {
        return total.empty() || http_message_count_start(total, message_count::positive).has_value();
    }
    return valid_http_fragment_numbers(number, total);
}

// RFC 2046 §5.2.3: advertisements constrain only the supplied parameters.
// Resolve access-type after collecting them: it can follow mode or site.
[[nodiscard]] bool valid_external_body(const auto& lookup, http_media_type_use use) noexcept {
    const bool representation = use == http_media_type_use::content_type || use == http_media_type_use::generated_content_type;
    const auto access = lookup("access-type");
    if ((representation && access.empty()) || access == "\"\"") {
        return false;
    }
    const auto keys = http_external_body_requirements(access, lookup("permission"), lookup("mode"), lookup("size"));
    if (!keys || keys->primary_.empty()) {
        return keys.has_value();
    }
    const auto primary = lookup(keys->primary_);
    if ((representation && primary.empty()) || primary == "\"\"") {
        return false;
    }
    if (keys->primary_ == "url") {
        return primary.empty() || valid_http_external_url(primary, use == http_media_type_use::content_type ? http_field_list_role::recipient : http_field_list_role::sender);
    }
    if (keys->primary_ == "server") {
        return primary.empty() || valid_http_external_server(primary);
    }
    if (keys->secondary_.empty()) {
        return true;
    }
    const auto site = lookup(keys->secondary_);
    return site.empty() ? !representation : valid_http_external_site(site);
}

[[nodiscard]] bool valid_external_body_query(http_sf_parser& parser) noexcept {
    // SF keys are lowercase and unique. Keep just the constraints used by
    // the media type, without imposing the HTTP parameter count on SF.
    struct constraint final {
        std::string_view key_;
        std::string_view value_{};
    };
    std::array<constraint, 8> fields{{{"access-type"}, {"permission"}, {"mode"}, {"size"}, {"name"}, {"site"}, {"server"}, {"url"}}};
    const auto record = [&fields](std::string_view key, std::string_view argument) noexcept {
        if (auto field = std::ranges::find(fields, key, &constraint::key_); field != fields.end()) {
            field->value_ = argument;
        }
        return key != "q";
    };
    const auto lookup = [&fields](std::string_view key) noexcept {
        return std::ranges::find(fields, key, &constraint::key_)->value_;
    };
    return parser.parameters(record) && valid_external_body(lookup, http_media_type_use::generated_accept);
}

// RFC 3676 §4: only flowed plain text can satisfy DelSp. An
// advertisement may leave Format implicit, unlike a representation.
[[nodiscard]] bool valid_generated_delsp(const http_media_type_parts& parts, std::string_view format, std::string_view delsp, http_media_type_use use) noexcept {
    if (delsp.empty() || !http_ascii_equals_ignore_case(parts.type_, "text")) {
        return true;
    }
    return (parts.subtype_ == "*" || http_ascii_equals_ignore_case(parts.subtype_, "plain")) &&
        (parameter_is(delsp, "yes") || parameter_is(delsp, "no")) &&
        (format.empty() ? use != http_media_type_use::generated_content_type : parameter_is(format, "flowed"));
}

// HTTP and Structured Fields supply the same token or quoted spelling.
[[nodiscard]] bool valid_registered_parameter(const http_media_type_parts& parts, std::string_view name, std::string_view value, parameter_role role) noexcept {
    if (!http_ascii_equals_ignore_case(parts.type_, "text")) {
        if (http_ascii_equals_ignore_case(parts.subtype_, "http") && (http_ascii_equals_ignore_case(parts.type_, "message") || http_ascii_equals_ignore_case(parts.type_, "application"))) {
            return valid_encapsulated_http_parameter(name, value);
        }
        if (http_ascii_equals_ignore_case(name, "version") && is_sip_message(parts.type_, parts.subtype_)) {
            return valid_http_sip_version(value);
        }
        if (parts.equals("message", "partial") && http_ascii_equals_ignore_case(name, "id")) {
            return value != "\"\"";
        }
        // RFC 6533 §6.3 forbids even an explicit UTF-8 charset.
        if (parts.equals("message", "global-headers")) {
            return !http_ascii_equals_ignore_case(name, "charset");
        }
        return !parts.equals("application", "atom+xml") || !http_ascii_equals_ignore_case(name, "type") || valid_http_atom_type(value);
    }
    if (http_ascii_equals_ignore_case(name, "charset")) {
        // RFC 6350 §§3.1, 10.1: a vCard charset cannot override UTF-8.
        return http_ascii_equals_ignore_case(parts.subtype_, "vcard") ? parameter_is(value, "utf-8") : valid_http_text_charset(value);
    }
    // RFC 3676 §4 defines fallbacks for unknown values on receipt only.
    if (role != parameter_role::checked_media_type && http_ascii_equals_ignore_case(parts.subtype_, "plain") && http_ascii_equals_ignore_case(name, "format")) {
        return parameter_is(value, "fixed") || parameter_is(value, "flowed");
    }
    if (http_ascii_equals_ignore_case(parts.subtype_, "markdown")) {
        return !http_ascii_equals_ignore_case(name, "variant") || valid_http_markdown_variant(value);
    }
    if (http_ascii_equals_ignore_case(parts.subtype_, "calendar")) {
        return valid_http_calendar_parameter(name, value);
    }
    return !http_ascii_equals_ignore_case(parts.subtype_, "csv") || !http_ascii_equals_ignore_case(name, "header") || valid_http_csv_header(value);
}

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
    [[nodiscard]] std::string_view value_for(std::string_view name) const noexcept {
        auto link = heads_[bucket(name)];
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

    [[nodiscard]] bool parse(std::string_view suffix, const http_media_type_parts& parts, parameter_role role = parameter_role::media_type, media_candidates* candidates = nullptr, multipart_requirements* multipart = nullptr) noexcept {
        if (suffix.empty()) {
            return true;
        }
        const auto field_role = candidates ? http_field_list_role::recipient : http_field_list_role::sender;
        const auto read_parameter = [&](std::string_view name, std::string_view& remaining) noexcept {
            if (size_ + static_cast<std::size_t>(quality_.has_value()) == max_media_parameters) {
                return false;
            }
            // A weight counts against the cap but never constrains the offer.
            if ((role == parameter_role::range || role == parameter_role::generated_range) && http_ascii_equals_ignore_case(name, "q")) {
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
            if (multipart && !multipart->accept(name, parameter_value)) {
                return false;
            }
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
            if (role != parameter_role::media_type && role != parameter_role::range && !valid_registered_parameter(parts, name, parameter_value, role)) {
                return false;
            }
            auto& head = heads_[bucket(name)];
            if (head != 0 && !http_media_parameter_can_repeat(name, parts) && !value_for(name).empty()) {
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

    [[nodiscard]] parameter_comparison comparison_for(std::string_view name, const http_media_type_parts& parts) const noexcept {
        if (http_ascii_equals_ignore_case(name, "url") && parts.equals("message", "external-body") && parameter_is(value_for("access-type"), "url")) {
            return parameter_comparison::external_url;
        }
        return parts.folds_parameter(name) ? parameter_comparison::ascii_insensitive : parameter_comparison::literal;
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
            if (http_ascii_equals_ignore_case(name, "format")) {
                return parameter_is(value, parameter_is(parameter_value, "flowed") ? "flowed" : "fixed");
            }
            if (http_ascii_equals_ignore_case(name, "delsp")) {
                return parameter_is(value_for("format"), "flowed") &&
                    parameter_is(value, parameter_is(parameter_value, "yes") ? "yes" : "no");
            }
            if (charset && parameter_value.empty()) {
                parameter_value = "US-ASCII";  // RFC 6657 §4.
            }
        } else if (const auto count = parts.count_parameter(name)) {
            return equal_http_message_counts(parameter_value, value, *count);
        } else if (parts.equals("message", "external-body")) {
            // RFC 2046 §§5.2.3.1–3: only file transfers define SITE as a DNS name.
            if (parameter_value.empty() && http_ascii_equals_ignore_case(name, "permission")) {
                parameter_value = "read";
            } else if (parameter_value.empty() && http_ascii_equals_ignore_case(name, "mode")) {
                const auto transfer = http_external_transfer(value_for("access-type"));
                if (transfer == external_transfer::other) {
                    return false;
                }
                parameter_value = transfer == external_transfer::tftp ? "netascii" : "ascii";
            } else if (http_ascii_equals_ignore_case(name, "site") && http_external_transfer(value_for("access-type")) != external_transfer::other) {
                return parameter_is(parameter_value, value);
            }
        } else if (charset && parameter_value.empty() && (parts.equals("text", "calendar") || parts.equals("text", "csv") || parts.equals("text", "vcard"))) {
            parameter_value = "UTF-8";  // RFC 5545 §3.1.4, RFC 7111 §5.1 and RFC 6350 §3.1.
        } else if (parameter_value.empty() && http_ascii_equals_ignore_case(name, "version") && is_sip_message(parts.type_, parts.subtype_)) {
            parameter_value = "2.0";  // RFC 3261 §27.5 and RFC 3420 §5.
        }
        if (parameter_value.empty()) {
            return false;
        }
        // Parameter value semantics depend on the offered media type. See RFC
        // 2978 section 2.3, RFC 5023 section 12.1, RFC 2387 section 3.1,
        // RFC 5545 section 8.1 and RFC 6047 section 2.4.
        const auto comparison = comparison_for(name, parts);
        if (http_media_parameter_value_equals(parameter_value, value, comparison)) {
            return true;
        }
        if (charset) {
            const auto mib = find_media_charset(value).mib_;
            return mib != 0 && mib == find_media_charset(parameter_value).mib_;
        }
        while (slots != 0) {
            if (http_media_parameter_value_equals(take_value(), value, comparison)) {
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

// https://www.iana.org/assignments/character-sets/character-sets-1.csv
// One group per MIBenum. Names after a comma are local negotiation
// extensions, not registered aliases for use in shared cache keys.
struct charset_group final {
    std::uint16_t mib_;
    const char* labels_;
};

constexpr charset_group charset_groups[]{
    {3, "us-ascii iso-ir-6 ansi_x3.4-1968 ansi_x3.4-1986 iso_646.irv:1991 iso646-us us ibm367 cp367 csascii,ascii"},
    {4, "iso_8859-1:1987 iso-8859-1 iso-ir-100 iso_8859-1 latin1 l1 ibm819 cp819 csisolatin1"},
    {5, "iso_8859-2:1987 iso-8859-2 iso-ir-101 iso_8859-2 latin2 l2 csisolatin2"},
    {6, "iso_8859-3:1988 iso-8859-3 iso-ir-109 iso_8859-3 latin3 l3 csisolatin3"},
    {7, "iso_8859-4:1988 iso-8859-4 iso-ir-110 iso_8859-4 latin4 l4 csisolatin4"},
    {8, "iso_8859-5:1988 iso-8859-5 iso-ir-144 iso_8859-5 cyrillic csisolatincyrillic"},
    {9, "iso_8859-6:1987 iso-8859-6 iso-ir-127 iso_8859-6 ecma-114 asmo-708 arabic csisolatinarabic"},
    {10, "iso_8859-7:1987 iso-8859-7 iso-ir-126 iso_8859-7 elot_928 ecma-118 greek greek8 csisolatingreek"},
    {11, "iso_8859-8:1988 iso-8859-8 iso-ir-138 iso_8859-8 hebrew csisolatinhebrew"},
    {12, "iso_8859-9:1989 iso-8859-9 iso-ir-148 iso_8859-9 latin5 l5 csisolatin5"},
    {13, "iso-8859-10 iso-ir-157 l6 iso_8859-10:1992 csisolatin6 latin6"},
    {14, "iso_6937-2-add iso-ir-142 csisotextcomm"},
    {15, "jis_x0201 x0201 cshalfwidthkatakana"},
    {16, "jis_encoding csjisencoding"},
    {17, "shift_jis ms_kanji csshiftjis,shift-jis sjis"},
    {18, "extended_unix_code_packed_format_for_japanese euc-jp cseucpkdfmtjapanese"},
    {19, "extended_unix_code_fixed_width_for_japanese cseucfixwidjapanese"},
    {20, "bs_4730 iso-ir-4 iso646-gb gb uk csiso4unitedkingdom"},
    {21, "sen_850200_c iso-ir-11 iso646-se2 se2 csiso11swedishfornames"},
    {22, "it iso-ir-15 iso646-it csiso15italian"},
    {23, "es iso-ir-17 iso646-es csiso17spanish"},
    {24, "din_66003 iso-ir-21 de iso646-de csiso21german"},
    {25, "ns_4551-1 iso-ir-60 iso646-no no csiso60danishnorwegian csiso60norwegian1"},
    {26, "nf_z_62-010 iso-ir-69 iso646-fr fr csiso69french"},
    {27, "iso-10646-utf-1 csiso10646utf1"},
    {28, "iso_646.basic:1983 ref csiso646basic1983"},
    {29, "invariant csinvariant"},
    {30, "iso_646.irv:1983 iso-ir-2 irv csiso2intlrefversion"},
    {31, "nats-sefi iso-ir-8-1 csnatssefi"},
    {32, "nats-sefi-add iso-ir-8-2 csnatssefiadd"},
    {33, "nats-dano iso-ir-9-1 csnatsdano"},
    {34, "nats-dano-add iso-ir-9-2 csnatsdanoadd"},
    {35, "sen_850200_b iso-ir-10 fi iso646-fi iso646-se se csiso10swedish"},
    {36, "ks_c_5601-1987 iso-ir-149 ks_c_5601-1989 ksc_5601 korean csksc56011987"},
    {37, "iso-2022-kr csiso2022kr"},
    {38, "euc-kr cseuckr"},
    {39, "iso-2022-jp csiso2022jp"},
    {40, "iso-2022-jp-2 csiso2022jp2"},
    {41, "jis_c6220-1969-jp jis_c6220-1969 iso-ir-13 katakana x0201-7 csiso13jisc6220jp"},
    {42, "jis_c6220-1969-ro iso-ir-14 jp iso646-jp csiso14jisc6220ro"},
    {43, "pt iso-ir-16 iso646-pt csiso16portuguese"},
    {44, "greek7-old iso-ir-18 csiso18greek7old"},
    {45, "latin-greek iso-ir-19 csiso19latingreek"},
    {46, "nf_z_62-010_(1973) iso-ir-25 iso646-fr1 csiso25french"},
    {47, "latin-greek-1 iso-ir-27 csiso27latingreek1"},
    {48, "iso_5427 iso-ir-37 csiso5427cyrillic"},
    {49, "jis_c6226-1978 iso-ir-42 csiso42jisc62261978"},
    {50, "bs_viewdata iso-ir-47 csiso47bsviewdata"},
    {51, "inis iso-ir-49 csiso49inis"},
    {52, "inis-8 iso-ir-50 csiso50inis8"},
    {53, "inis-cyrillic iso-ir-51 csiso51iniscyrillic"},
    {54, "iso_5427:1981 iso-ir-54 iso5427cyrillic1981 csiso54271981"},
    {55, "iso_5428:1980 iso-ir-55 csiso5428greek"},
    {56, "gb_1988-80 iso-ir-57 cn iso646-cn csiso57gb1988"},
    {57, "gb_2312-80 iso-ir-58 chinese csiso58gb231280"},
    {58, "ns_4551-2 iso646-no2 iso-ir-61 no2 csiso61norwegian2"},
    {59, "videotex-suppl iso-ir-70 csiso70videotexsupp1"},
    {60, "pt2 iso-ir-84 iso646-pt2 csiso84portuguese2"},
    {61, "es2 iso-ir-85 iso646-es2 csiso85spanish2"},
    {62, "msz_7795.3 iso-ir-86 iso646-hu hu csiso86hungarian"},
    {63, "jis_c6226-1983 iso-ir-87 x0208 jis_x0208-1983 csiso87jisx0208"},
    {64, "greek7 iso-ir-88 csiso88greek7"},
    {65, "asmo_449 iso_9036 arabic7 iso-ir-89 csiso89asmo449"},
    {66, "iso-ir-90 csiso90"},
    {67, "jis_c6229-1984-a iso-ir-91 jp-ocr-a csiso91jisc62291984a"},
    {68, "jis_c6229-1984-b iso-ir-92 iso646-jp-ocr-b jp-ocr-b csiso92jisc62991984b"},
    {69, "jis_c6229-1984-b-add iso-ir-93 jp-ocr-b-add csiso93jis62291984badd"},
    {70, "jis_c6229-1984-hand iso-ir-94 jp-ocr-hand csiso94jis62291984hand"},
    {71, "jis_c6229-1984-hand-add iso-ir-95 jp-ocr-hand-add csiso95jis62291984handadd"},
    {72, "jis_c6229-1984-kana iso-ir-96 csiso96jisc62291984kana"},
    {73, "iso_2033-1983 iso-ir-98 e13b csiso2033"},
    {74, "ansi_x3.110-1983 iso-ir-99 csa_t500-1983 naplps csiso99naplps"},
    {75, "t.61-7bit iso-ir-102 csiso102t617bit"},
    {76, "t.61-8bit t.61 iso-ir-103 csiso103t618bit"},
    {77, "ecma-cyrillic iso-ir-111 koi8-e csiso111ecmacyrillic"},
    {78, "csa_z243.4-1985-1 iso-ir-121 iso646-ca csa7-1 csa71 ca csiso121canadian1"},
    {79, "csa_z243.4-1985-2 iso-ir-122 iso646-ca2 csa7-2 csa72 csiso122canadian2"},
    {80, "csa_z243.4-1985-gr iso-ir-123 csiso123csaz24341985gr"},
    {81, "iso_8859-6-e iso-8859-6-e csiso88596e"},
    {82, "iso_8859-6-i iso-8859-6-i csiso88596i"},
    {83, "t.101-g2 iso-ir-128 csiso128t101g2"},
    {84, "iso_8859-8-e iso-8859-8-e csiso88598e"},
    {85, "iso_8859-8-i iso-8859-8-i csiso88598i"},
    {86, "csn_369103 iso-ir-139 csiso139csn369103"},
    {87, "jus_i.b1.002 iso-ir-141 iso646-yu js yu csiso141jusib1002"},
    {88, "iec_p27-1 iso-ir-143 csiso143iecp271"},
    {89, "jus_i.b1.003-serb iso-ir-146 serbian csiso146serbian"},
    {90, "jus_i.b1.003-mac macedonian iso-ir-147 csiso147macedonian"},
    {91, "greek-ccitt iso-ir-150 csiso150 csiso150greekccitt"},
    {92, "nc_nc00-10:81 cuba iso-ir-151 iso646-cu csiso151cuba"},
    {93, "iso_6937-2-25 iso-ir-152 csiso6937add"},
    {94, "gost_19768-74 st_sev_358-88 iso-ir-153 csiso153gost1976874"},
    {95, "iso_8859-supp iso-ir-154 latin1-2-5 csiso8859supp"},
    {96, "iso_10367-box iso-ir-155 csiso10367box"},
    {97, "latin-lap lap iso-ir-158 csiso158lap"},
    {98, "jis_x0212-1990 x0212 iso-ir-159 csiso159jisx02121990"},
    {99, "ds_2089 ds2089 iso646-dk dk csiso646danish"},
    {100, "us-dk csusdk"},
    {101, "dk-us csdkus"},
    {102, "ksc5636 iso646-kr csksc5636"},
    {103, "unicode-1-1-utf-7 csunicode11utf7"},
    {104, "iso-2022-cn csiso2022cn"},
    {105, "iso-2022-cn-ext csiso2022cnext"},
    {106, "utf-8 csutf8,utf8 cp65001"},
    {109, "iso-8859-13 csiso885913"},
    {110, "iso-8859-14 iso-ir-199 iso_8859-14:1998 iso_8859-14 latin8 iso-celtic l8 csiso885914"},
    {111, "iso-8859-15 iso_8859-15 latin-9 csiso885915"},
    {112, "iso-8859-16 iso-ir-226 iso_8859-16:2001 iso_8859-16 latin10 l10 csiso885916"},
    {113, "gbk cp936 ms936 windows-936 csgbk"},
    {114, "gb18030 csgb18030"},
    {115, "osd_ebcdic_df04_15 csosdebcdicdf0415"},
    {116, "osd_ebcdic_df03_irv csosdebcdicdf03irv"},
    {117, "osd_ebcdic_df04_1 csosdebcdicdf041"},
    {118, "iso-11548-1 iso_11548-1 iso_tr_11548-1 csiso115481"},
    {119, "kz-1048 strk1048-2002 rk1048 cskz1048"},
    {1000, "iso-10646-ucs-2 csunicode"},
    {1001, "iso-10646-ucs-4 csucs4"},
    {1002, "iso-10646-ucs-basic csunicodeascii"},
    {1003, "iso-10646-unicode-latin1 csunicodelatin1 iso-10646"},
    {1004, "iso-10646-j-1 csunicodejapanese"},
    {1005, "iso-unicode-ibm-1261 csunicodeibm1261"},
    {1006, "iso-unicode-ibm-1268 csunicodeibm1268"},
    {1007, "iso-unicode-ibm-1276 csunicodeibm1276"},
    {1008, "iso-unicode-ibm-1264 csunicodeibm1264"},
    {1009, "iso-unicode-ibm-1265 csunicodeibm1265"},
    {1010, "unicode-1-1 csunicode11"},
    {1011, "scsu csscsu"},
    {1012, "utf-7 csutf7"},
    {1013, "utf-16be csutf16be,utf16be"},
    {1014, "utf-16le csutf16le,utf16le"},
    {1015, "utf-16 csutf16,utf16"},
    {1016, "cesu-8 cscesu8 cscesu-8"},
    {1017, "utf-32 csutf32,utf32"},
    {1018, "utf-32be csutf32be,utf32be"},
    {1019, "utf-32le csutf32le,utf32le"},
    {1020, "bocu-1 csbocu1 csbocu-1"},
    {1021, "utf-7-imap csutf7imap"},
    {2000, "iso-8859-1-windows-3.0-latin-1 cswindows30latin1"},
    {2001, "iso-8859-1-windows-3.1-latin-1 cswindows31latin1"},
    {2002, "iso-8859-2-windows-latin-2 cswindows31latin2"},
    {2003, "iso-8859-9-windows-latin-5 cswindows31latin5"},
    {2004, "hp-roman8 roman8 r8 cshproman8"},
    {2005, "adobe-standard-encoding csadobestandardencoding"},
    {2006, "ventura-us csventuraus"},
    {2007, "ventura-international csventurainternational"},
    {2008, "dec-mcs dec csdecmcs"},
    {2009, "ibm850 cp850 850 cspc850multilingual"},
    {2010, "ibm852 cp852 852 cspcp852"},
    {2011, "ibm437 cp437 437 cspc8codepage437"},
    {2012, "pc8-danish-norwegian cspc8danishnorwegian"},
    {2013, "ibm862 cp862 862 cspc862latinhebrew"},
    {2014, "pc8-turkish cspc8turkish"},
    {2015, "ibm-symbols csibmsymbols"},
    {2016, "ibm-thai csibmthai"},
    {2017, "hp-legal cshplegal"},
    {2018, "hp-pi-font cshppifont"},
    {2019, "hp-math8 cshpmath8"},
    {2020, "adobe-symbol-encoding cshppsmath"},
    {2021, "hp-desktop cshpdesktop"},
    {2022, "ventura-math csventuramath"},
    {2023, "microsoft-publishing csmicrosoftpublishing"},
    {2024, "windows-31j cswindows31j"},
    {2025, "gb2312 csgb2312"},
    {2026, "big5 csbig5"},
    {2027, "macintosh mac csmacintosh"},
    {2028, "ibm037 cp037 ebcdic-cp-us ebcdic-cp-ca ebcdic-cp-wt ebcdic-cp-nl csibm037"},
    {2029, "ibm038 ebcdic-int cp038 csibm038"},
    {2030, "ibm273 cp273 csibm273"},
    {2031, "ibm274 ebcdic-be cp274 csibm274"},
    {2032, "ibm275 ebcdic-br cp275 csibm275"},
    {2033, "ibm277 ebcdic-cp-dk ebcdic-cp-no csibm277"},
    {2034, "ibm278 cp278 ebcdic-cp-fi ebcdic-cp-se csibm278"},
    {2035, "ibm280 cp280 ebcdic-cp-it csibm280"},
    {2036, "ibm281 ebcdic-jp-e cp281 csibm281"},
    {2037, "ibm284 cp284 ebcdic-cp-es csibm284"},
    {2038, "ibm285 cp285 ebcdic-cp-gb csibm285"},
    {2039, "ibm290 cp290 ebcdic-jp-kana csibm290"},
    {2040, "ibm297 cp297 ebcdic-cp-fr csibm297"},
    {2041, "ibm420 cp420 ebcdic-cp-ar1 csibm420"},
    {2042, "ibm423 cp423 ebcdic-cp-gr csibm423"},
    {2043, "ibm424 cp424 ebcdic-cp-he csibm424"},
    {2044, "ibm500 cp500 ebcdic-cp-be ebcdic-cp-ch csibm500"},
    {2045, "ibm851 cp851 851 csibm851"},
    {2046, "ibm855 cp855 855 csibm855"},
    {2047, "ibm857 cp857 857 csibm857"},
    {2048, "ibm860 cp860 860 csibm860"},
    {2049, "ibm861 cp861 861 cp-is csibm861"},
    {2050, "ibm863 cp863 863 csibm863"},
    {2051, "ibm864 cp864 csibm864"},
    {2052, "ibm865 cp865 865 csibm865"},
    {2053, "ibm868 cp868 cp-ar csibm868"},
    {2054, "ibm869 cp869 869 cp-gr csibm869"},
    {2055, "ibm870 cp870 ebcdic-cp-roece ebcdic-cp-yu csibm870"},
    {2056, "ibm871 cp871 ebcdic-cp-is csibm871"},
    {2057, "ibm880 cp880 ebcdic-cyrillic csibm880"},
    {2058, "ibm891 cp891 csibm891"},
    {2059, "ibm903 cp903 csibm903"},
    {2060, "ibm904 cp904 904 csibbm904"},
    {2061, "ibm905 cp905 ebcdic-cp-tr csibm905"},
    {2062, "ibm918 cp918 ebcdic-cp-ar2 csibm918"},
    {2063, "ibm1026 cp1026 csibm1026"},
    {2064, "ebcdic-at-de csibmebcdicatde"},
    {2065, "ebcdic-at-de-a csebcdicatdea"},
    {2066, "ebcdic-ca-fr csebcdiccafr"},
    {2067, "ebcdic-dk-no csebcdicdkno"},
    {2068, "ebcdic-dk-no-a csebcdicdknoa"},
    {2069, "ebcdic-fi-se csebcdicfise"},
    {2070, "ebcdic-fi-se-a csebcdicfisea"},
    {2071, "ebcdic-fr csebcdicfr"},
    {2072, "ebcdic-it csebcdicit"},
    {2073, "ebcdic-pt csebcdicpt"},
    {2074, "ebcdic-es csebcdices"},
    {2075, "ebcdic-es-a csebcdicesa"},
    {2076, "ebcdic-es-s csebcdicess"},
    {2077, "ebcdic-uk csebcdicuk"},
    {2078, "ebcdic-us csebcdicus"},
    {2079, "unknown-8bit csunknown8bit"},
    {2080, "mnemonic csmnemonic"},
    {2081, "mnem csmnem"},
    {2082, "viscii csviscii"},
    {2083, "viqr csviqr"},
    {2084, "koi8-r cskoi8r"},
    {2085, "hz-gb-2312"},
    {2086, "ibm866 cp866 866 csibm866"},
    {2087, "ibm775 cp775 cspc775baltic"},
    {2088, "koi8-u cskoi8u"},
    {2089, "ibm00858 ccsid00858 cp00858 pc-multilingual-850+euro csibm00858"},
    {2090, "ibm00924 ccsid00924 cp00924 ebcdic-latin9--euro csibm00924"},
    {2091, "ibm01140 ccsid01140 cp01140 ebcdic-us-37+euro csibm01140"},
    {2092, "ibm01141 ccsid01141 cp01141 ebcdic-de-273+euro csibm01141"},
    {2093, "ibm01142 ccsid01142 cp01142 ebcdic-dk-277+euro ebcdic-no-277+euro csibm01142"},
    {2094, "ibm01143 ccsid01143 cp01143 ebcdic-fi-278+euro ebcdic-se-278+euro csibm01143"},
    {2095, "ibm01144 ccsid01144 cp01144 ebcdic-it-280+euro csibm01144"},
    {2096, "ibm01145 ccsid01145 cp01145 ebcdic-es-284+euro csibm01145"},
    {2097, "ibm01146 ccsid01146 cp01146 ebcdic-gb-285+euro csibm01146"},
    {2098, "ibm01147 ccsid01147 cp01147 ebcdic-fr-297+euro csibm01147"},
    {2099, "ibm01148 ccsid01148 cp01148 ebcdic-international-500+euro csibm01148"},
    {2100, "ibm01149 ccsid01149 cp01149 ebcdic-is-871+euro csibm01149"},
    {2101, "big5-hkscs csbig5hkscs"},
    {2102, "ibm1047 ibm-1047 csibm1047"},
    {2103, "ptcp154 csptcp154 pt154 cp154 cyrillic-asian"},
    {2104, "amiga-1251 ami1251 amiga1251 ami-1251 csamiga1251"},
    {2105, "koi7-switched cskoi7switched"},
    {2106, "brf csbrf"},
    {2107, "tscii cstscii"},
    {2108, "cp51932 cscp51932"},
    {2109, "windows-874 cswindows874"},
    {2250, "windows-1250 cswindows1250,cp1250"},
    {2251, "windows-1251 cswindows1251,cp1251"},
    {2252, "windows-1252 cswindows1252,cp1252"},
    {2253, "windows-1253 cswindows1253,cp1253"},
    {2254, "windows-1254 cswindows1254,cp1254"},
    {2255, "windows-1255 cswindows1255,cp1255"},
    {2256, "windows-1256 cswindows1256,cp1256"},
    {2257, "windows-1257 cswindows1257,cp1257"},
    {2258, "windows-1258 cswindows1258,cp1258"},
    {2259, "tis-620 cstis620 iso-8859-11"},
    {2260, "cp50220 cscp50220"},
};

constexpr auto charset_alias_count = [] {
    std::size_t count = 0;
    for (const auto& group : charset_groups) {
        ++count;
        for (auto p = group.labels_; *p; ++p) {
            count += *p == ' ' || *p == ',';
        }
    }
    return count;
}();

constexpr std::size_t charset_bucket_count = 1024;

[[nodiscard]] constexpr std::size_t charset_bucket(std::string_view label) noexcept {
    const auto first = http_ascii_to_lower(static_cast<unsigned char>(label.front()));
    const auto last = http_ascii_to_lower(static_cast<unsigned char>(label.back()));
    return (label.size() * 131 + first * 31U + last) % charset_bucket_count;
}

// Store slices within each group, not a pointer per alias. Links are one-based.
constexpr auto charset_index = [] {
    static_assert(charset_alias_count <= UINT16_MAX);
    struct entry final {
        std::uint16_t group_;
        std::uint16_t next_;
        std::uint8_t offset_;
        std::uint8_t size_;
        bool parameter_only_;
        bool registered_;
    };
    struct index final {
        std::uint16_t heads_[charset_bucket_count]{};
        entry entries_[charset_alias_count]{};
        std::uint16_t tokens_[std::size(charset_groups)]{};
        std::size_t max_size_{};
    } result;
    std::uint16_t count = 0;
    std::uint16_t group_id = 0;
    for (const auto& group : charset_groups) {
        std::size_t start = 0;
        bool registered = true;
        for (std::size_t i = 0;; ++i) {
            const char c = group.labels_[i];
            if (c != ' ' && c != ',' && c != '\0') {
                continue;
            }
            if (i == start || i > UINT8_MAX) {
                throw "invalid charset alias group";
            }
            const std::string_view label(group.labels_ + start, i - start);
            auto& head = result.heads_[charset_bucket(label)];
            const bool token = http_token_prefix_size(label) == label.size();
            result.entries_[count] = {group_id, head, static_cast<std::uint8_t>(start), static_cast<std::uint8_t>(label.size()), !token, registered};
            head = ++count;
            if (registered && token && !result.tokens_[group_id]) {
                result.tokens_[group_id] = head;
            }
            if (c == ',') {
                registered = false;
            }
            result.max_size_ = (std::max)(result.max_size_, label.size());
            if (c == '\0') {
                break;
            }
            start = i + 1;
        }
        ++group_id;
    }
    return result;
}();

[[nodiscard]] charset_match find_charset(std::string_view label, bool quoted = false) noexcept {
    if (label.empty() || label.size() > charset_index.max_size_) {
        return {};
    }
    auto link = charset_index.heads_[charset_bucket(label)];
    while (link != 0) {
        const auto& entry = charset_index.entries_[link - 1U];
        const auto& group = charset_groups[entry.group_];
        if ((quoted || !entry.parameter_only_) && http_ascii_equals_ignore_case({group.labels_ + entry.offset_, entry.size_}, label)) {
            return {group.mib_, entry.registered_ ? charset_index.tokens_[entry.group_] : std::uint16_t{}};
        }
        link = entry.next_;
    }
    return {};
}

// The media parameter has already passed syntax validation. Borrow as much as
// possible; only quoted-pair escapes require decoding into temporary storage.
[[nodiscard]] charset_match find_media_charset(std::string_view value) noexcept {
    if (value.front() != '"') {
        return find_charset(value);
    }
    const auto label = value.substr(1, value.size() - 2);
    if (label.size() > 2 * charset_index.max_size_) {
        return {};
    }
    if (label.find('\\') == std::string_view::npos) {
        return find_charset(label, true);
    }
    std::array<char, charset_index.max_size_> decoded;
    std::size_t size = 0;
    http_quoted_string_cursor cursor(value);
    unsigned char byte = 0;
    while (cursor.next(byte)) {
        if (size == decoded.size()) {
            return {};
        }
        decoded[size++] = static_cast<char>(byte);
    }
    return find_charset(std::string_view(decoded.data(), size), true);
}

// RFC 4647 section 3.3.1 basic filtering: a language range matches a tag that
// equals it or extends it at a subtag boundary, so "en" matches "en-US" but
// never "english". Only Accept-Language uses prefix matching; Accept-Charset
// matches registered charset identities (RFC 2978 section 2.3).
[[nodiscard]] bool http_accept_token_matches(std::string_view range, std::string_view offered, http_accept_token_match_mode mode, std::optional<std::uint16_t>& offered_charset, std::optional<std::uint16_t>& range_charset) noexcept {
    if (mode == http_accept_token_match_mode::language_prefix) {
        return http_ascii_starts_with_ignore_case(offered, range) && (range.size() == offered.size() || offered[range.size()] == '-');
    }
    if (http_ascii_equals_ignore_case(range, offered)) {
        return true;
    }
    if (mode != http_accept_token_match_mode::charset) {
        return false;
    }
    // An unknown range can only match literally. Resolve it once per
    // batch before looking up any of the offered aliases.
    if (!range_charset) {
        range_charset = find_charset(range).mib_;
    }
    if (*range_charset == 0) {
        return false;
    }
    if (!offered_charset) {
        offered_charset = find_charset(offered).mib_;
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
            if (!valid_basic_language_range(range)) {
                return true;
            }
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
        const auto comparison = state.comparison_;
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
            return read_parameter_byte(offered, offset, expected, comparison) == quoted_text_step::byte && byte == expected;
        };
        std::size_t pos = 0;
        std::size_t count = 0;
        unsigned char byte = 0;
        auto step = read_parameter_byte(input, pos, byte, comparison);
        while (step == quoted_text_step::byte && matches(byte)) {
            ++count;
            step = read_parameter_byte(input, pos, byte, comparison);
        }
        if (step == quoted_text_step::closed) {
            if (read_parameter_byte(offered, offset, expected, comparison) != quoted_text_step::closed) {
                continue;
            }
            closed = true;
        } else if (step != quoted_text_step::incomplete || !matches(',') || (comparison != parameter_comparison::external_url && !matches(' '))) {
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
    // RFC 3676 §4: only flowed text/plain can satisfy a DelSp constraint.
    // Neither DelSp nor Format on text/plain can match a quoted value
    // continued across lines, since it necessarily contains a comma.
    if (http_ascii_equals_ignore_case(parts_.type_, "text")) {
        const bool plain = http_ascii_equals_ignore_case(parts_.subtype_, "plain");
        const bool delsp = http_ascii_equals_ignore_case(name, "delsp");
        if (delsp && !plain) {
            return false;
        }
        if (open && plain && (delsp || http_ascii_equals_ignore_case(name, "format"))) {
            return false;
        }
    }
    auto& state = partial_;
    const auto slots = parameters_.matching_slots(name);
    if (slots == 0) {
        if (open || !parameters_.contains(name, value, parts_, slots)) {
            return false;
        }
        // Implicit parameters have no offer slot to mark across field lines.
        const auto bit = http_ascii_equals_ignore_case(name, "charset") ? 1U
            : http_ascii_equals_ignore_case(name, "format")             ? implicit_format
            : http_ascii_equals_ignore_case(name, "delsp")              ? 4U
            : http_ascii_equals_ignore_case(name, "permission")         ? 8U
            : http_ascii_equals_ignore_case(name, "mode")               ? 16U
                                                                        : 32U;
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
    state.values_ = slots;
    state.position_ = std::has_single_bit(slots) ? 1 : 0;
    state.comparison_ = parameters_.comparison_for(name, parts_);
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

std::string_view registered_charset_token(std::string_view value) noexcept {
    const auto token = find_media_charset(value).token_;
    if (!token) {
        return {};
    }
    const auto& entry = charset_index.entries_[token - 1U];
    return {charset_groups[entry.group_].labels_ + entry.offset_, entry.size_};
}

bool valid_http_media_type(std::string_view value, http_media_type_use use, std::string_view enclosing_boundary) noexcept {
    const auto [token, suffix] = split_http_field_parameters(value);
    http_media_type_parts parts;
    const bool accept = use == http_media_type_use::generated_accept;
    if (!http_parse_media_type_token(token, accept ? media_token_use::range : media_token_use::concrete, parts)) {
        return false;
    }
    // RFC 9110 §8.3.3: the boundary identifies the parts of an actual
    // representation, not a media type advertised in Accept-Patch.
    const bool representation = use == http_media_type_use::content_type || use == http_media_type_use::generated_content_type;
    if (representation && http_ascii_equals_ignore_case(parts.type_, "multipart")) {
        const auto boundary = multipart_boundary_from_parameters(suffix, parts.subtype_);
        return boundary && (enclosing_boundary.empty() || !boundary->value().starts_with(enclosing_boundary));
    }
    http_media_type_parameters::storage_type storage;
    http_media_type_parameters parameters{&storage};
    if (use == http_media_type_use::syntax) {
        return parameters.parse(suffix, parts);
    }
    const auto role = accept                       ? parameter_role::generated_range
        : use == http_media_type_use::content_type ? parameter_role::checked_media_type
                                                   : parameter_role::generated_media_type;
    if ((accept || use == http_media_type_use::generated_accept_patch) && !suffix.empty() && http_ascii_equals_ignore_case(parts.type_, "multipart")) {
        // Advertisements constrain only the parameters they actually supply.
        multipart_requirements constraints(parts.subtype_);
        return parameters.parse(suffix, parts, role, nullptr, &constraints);
    }
    if (!parameters.parse(suffix, parts, role)) {
        return false;
    }
    if (use != http_media_type_use::content_type && http_ascii_equals_ignore_case(parts.type_, "text")) {
        const auto delsp = parameters.value_for("delsp");
        if (!delsp.empty()) {
            return valid_generated_delsp(parts, parameters.value_for("format"), delsp, use);
        }
    }
    if (parts.equals("message", "external-body")) {
        return valid_external_body([&parameters](std::string_view key) noexcept {
            return parameters.value_for(key);
        }, use);
    }
    if (parts.equals("message", "partial")) {
        const auto number = parameters.value_for("number");
        const auto total = parameters.value_for("total");
        return representation ? !parameters.value_for("id").empty() && valid_http_fragment_numbers(number, total) : valid_fragment_range(number, total);
    }
    // RFC 7763 §2: Markdown has no default charset.
    return !representation || !parts.equals("text", "markdown") || !parameters.value_for("charset").empty();
}

// RFC 10008 §3: the SF item contains only the media range; its
// parameters are SF Strings or Tokens, not Accept weights.
bool valid_generated_accept_query(std::string_view value) noexcept {
    http_sf_parser parser(value, http_sf_parser::mode::generate_text_list);
    do {
        http_sf_value item;
        http_media_type_parts range;
        if (!parser.item(item) || !http_parse_media_type_token(item.borrowed_, media_token_use::range, range)) {
            return false;
        }
        if (range.equals("message", "external-body")) {
            if (!valid_external_body_query(parser) || !parser.finish_member()) {
                return false;
            }
            continue;
        }
        std::optional<multipart_requirements> multipart;
        if (http_ascii_equals_ignore_case(range.type_, "multipart")) {
            multipart.emplace(range.subtype_);
        }
        std::string_view number, total, format, delsp;
        const auto valid_parameter = [&](std::string_view key, std::string_view argument) noexcept {
            if (key == "q") {
                return false;
            }
            if (multipart) {
                return multipart->accept(key, argument);
            }
            if (key == "number") {
                number = argument;
            } else if (key == "total") {
                total = argument;
            } else if (key == "format") {
                format = argument;
            } else if (key == "delsp") {
                delsp = argument;
            }
            return valid_registered_parameter(range, key, argument, parameter_role::generated_range);
        };
        if (!parser.parameters(valid_parameter) || !valid_generated_delsp(range, format, delsp, http_media_type_use::generated_accept) ||
            (range.equals("message", "partial") && !valid_fragment_range(number, total)) || !parser.finish_member()) {
            return false;
        }
    } while (!parser.empty());
    return true;
}

}  // namespace ruvia::detail

namespace ruvia {

std::optional<std::string_view> negotiate_request_media_type(const http_request& request, std::span<const std::string_view> offers) noexcept {
    const bool has_accept = !offers.empty() && detail::http_request_access::has_known_header(request, detail::http_field_kind::accept);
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
            // RFC 9110 §12.4.1: no preference among concrete media types.
            if (!has_accept) {
                return offers[count];
            }
            used += offer.parameters_.size_;
        }
        const auto current = offers.first(count);
        offers = offers.subspan(count);
        if (!has_accept) {
            continue;  // No valid offer in this batch.
        }
        const auto candidates = std::span(batch).first(count);
        bool quoted = false;
        (void)detail::http_request_access::visit_known_headers(request, detail::http_field_kind::accept, [candidates, &quoted](std::string_view value) noexcept {
            detail::http_accumulate_media_type_acceptance(value, candidates, quoted);
            return true;
        });
        for (std::size_t i = 0; i < count && selection.quality_ < 1000; ++i) {
            selection.consider(current[i], batch[i].quality_);
        }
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
    if (role == http_field_list_role::sender && value.size() > 5) {
        return std::nullopt;
    }
    const auto parse = [role](auto next) noexcept -> std::optional<int> {
        const int first = next();
        const bool one = first == '1';
        const bool integer = one || first == '0';
        int quality = one ? 1000 : 0;
        const int point = integer ? next() : first;
        if (integer && point < 0) {
            return quality;
        }
        if (point != '.' || (!integer && role == http_field_list_role::sender)) {
            return std::nullopt;
        }
        int scale = 100;
        for (int digit = next(); digit >= 0; digit = next()) {
            // Extra decimal places are harmless only when all are zero.
            if (digit < '0' || digit > (one || scale == 0 ? '0' : '9')) {
                return std::nullopt;
            }
            quality += (digit - '0') * scale;
            scale /= 10;
        }
        return integer || scale != 100 ? std::optional(quality) : std::nullopt;
    };
    if (role == http_field_list_role::recipient && value.starts_with('"')) {
        http_quoted_string_cursor cursor(value);
        const auto quality = parse([&cursor]() noexcept -> int {
            unsigned char byte = 0;
            return cursor.next(byte) ? byte : -1;
        });
        return cursor.closed() && cursor.consumed() == value.size() ? quality : std::nullopt;
    }
    return parse([&value]() noexcept -> int {
        if (value.empty()) {
            return -1;
        }
        const auto byte = static_cast<unsigned char>(value.front());
        value.remove_prefix(1);
        return byte;
    });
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
