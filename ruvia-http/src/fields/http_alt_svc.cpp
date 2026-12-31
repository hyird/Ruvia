#include "ruvia/http_alt_svc.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "fields/http_field_text.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header_views.h"
#include "ruvia/url_encoding.h"

namespace ruvia {
namespace {

// RFC 7838 §3 requires a unique wire spelling. The ALPN length bound
// (RFC 7301 §3.1) applies to decoded octets, not the token's wire size.
[[nodiscard]] bool valid_alt_svc_protocol_id(std::string_view token) noexcept {
    std::size_t octets = 0;
    for (std::size_t i = 0; i < token.size(); ++i) {
        if (++octets > 255 || !is_http_token_char(static_cast<unsigned char>(token[i]))) {
            return false;
        }
        if (token[i] == '%') {
            const auto byte = decode_percent_byte(token, i);
            if (!byte || token[i + 1] >= 'a' || token[i + 2] >= 'a' || (*byte != '%' && is_http_token_char(*byte))) {
                return false;
            }
            i += 2;
        }
    }
    return octets != 0;
}

[[nodiscard]] std::string_view alt_svc_authority_text(std::string_view field, std::string& decoded) {
    if (field.find('\\') == std::string_view::npos) {
        return is_http_quoted_string(field) ? field.substr(1, field.size() - 2) : std::string_view{};
    }
    http_quoted_string_cursor cursor(field);
    unsigned char byte = 0;
    while (cursor.next(byte)) {
        decoded.push_back(static_cast<char>(byte));
    }
    return cursor.closed() && cursor.consumed() == field.size() ? std::string_view(decoded) : std::string_view{};
}

[[nodiscard]] std::optional<std::uint64_t> parse_alt_svc_max_age(std::string_view field) noexcept {
    if (!field.starts_with('"')) {
        return parse_saturating_decimal(field);
    }
    http_quoted_string_cursor cursor(field);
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
    return cursor.closed() && cursor.consumed() == field.size() ? std::optional(age) : std::nullopt;
}

[[nodiscard]] bool is_alt_svc_persist_one(std::string_view field) noexcept {
    if (!field.starts_with('"')) {
        return field == "1";
    }
    http_quoted_string_cursor cursor(field);
    unsigned char byte = 0;
    if (!cursor.next(byte) || byte != '1') {
        return false;
    }
    unsigned char extra = 0;
    if (cursor.next(extra)) {
        return false;
    }
    return cursor.closed() && cursor.consumed() == field.size();
}

void parse_alt_svc_member(std::string_view member, http_alt_svc_list& result) {
    // RFC 7838 §3: an unquoted "clear" overrides every alternative.
    if (member == "clear") {
        result.entries_.clear();
        result.clear_ = true;
        return;
    }
    const auto first_semi = http_find_unquoted_delimiter(member, 0, ';');
    const auto alternative = http_trim_ows(member.substr(0, first_semi));
    const auto equals = alternative.find('=');
    const auto protocol_id = alternative.substr(0, equals);
    if (equals == std::string_view::npos || !valid_alt_svc_protocol_id(protocol_id)) {
        return;
    }
    std::string decoded;
    const auto authority = alt_svc_authority_text(alternative.substr(equals + 1), decoded);
    if (authority.empty()) {
        return;
    }
    std::string_view advertised_host;
    port_number port{};
    if (authority.front() == ':') {
        const auto parsed_port = parse_integer<std::uint16_t>(authority.substr(1));
        if (!parsed_port || *parsed_port == 0) {
            return;
        }
        port = port_number(*parsed_port);
    } else {
        const auto parsed_authority = parse_http_authority(authority);
        if (!parsed_authority || parsed_authority->port_kind() != http_authority_port_kind::value || parsed_authority->port()->value() == 0) {
            return;
        }
        port = *parsed_authority->port();
        advertised_host = parsed_authority->host();
    }
    std::uint64_t age = http_alt_svc_default_max_age;
    bool age_seen = false;
    bool persist = false;
    const bool valid = http_all_parameters(member.substr(first_semi), [&](std::string_view parameter) {
        const auto separator = parameter.find('=');
        const auto name = parameter.substr(0, separator);
        if (separator == std::string_view::npos || !is_valid_http_header_name(name)) {
            return false;
        }
        const auto param_value = parameter.substr(separator + 1);
        if (http_ascii_equals_ignore_case(name, "ma")) {
            if (age_seen) {
                return false;
            }
            const auto seconds = parse_alt_svc_max_age(param_value);
            if (!seconds) {
                return false;
            }
            age_seen = true;
            age = *seconds;
        } else if (!is_http_token_or_quoted_string(param_value)) {
            return false;
        } else if (http_ascii_equals_ignore_case(name, "persist") && is_alt_svc_persist_one(param_value)) {
            persist = true;
        }
        return true;
    });
    if (valid) {
        result.entries_.push_back(http_alt_svc_entry{
            .protocol_id_ = std::string(protocol_id),
            .host_ = std::string(advertised_host),
            .port_ = port,
            .max_age_ = age,
            .persist_ = persist,
        });
    }
}

}  // namespace

http_alt_svc_list parse_http_alt_svc(std::string_view field_value) {
    http_alt_svc_list result;
    result.present_ = true;
    bool quoted = false;
    detail::visit_http_list_line(field_value, quoted, [&](std::string_view member, bool) {
        if (!quoted) {
            parse_alt_svc_member(member, result);
        }
        return !result.clear_;
    });
    return result;
}

http_alt_svc_list parse_http_alt_svc(const http_header_range_view& headers) {
    http_alt_svc_list result;
    bool quoted = false;
    detail::http_field_list_text pending;
    for (const auto& field : headers) {
        if (!http_ascii_equals_ignore_case(field.name(), "alt-svc")) {
            continue;
        }
        result.present_ = true;
        detail::visit_http_list_line(field.value(), quoted, [&](std::string_view part, bool continued) {
            if (continued || quoted) {
                pending.append_member(part);
                if (quoted) {
                    return true;
                }
                parse_alt_svc_member(pending.view(), result);
                pending.clear();
            } else {
                parse_alt_svc_member(part, result);
            }
            return !result.clear_;
        });
        if (result.clear_) {
            break;
        }
    }
    return result;
}

}  // namespace ruvia
