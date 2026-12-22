#include "ruvia/http_alt_svc.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header_views.h"
#include "ruvia/url_encoding.h"

namespace ruvia {
namespace {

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

void parse_alt_svc_field_into(std::string_view field_value, http_alt_svc_list& result) {
    result.present_ = true;
    const auto value = http_trim_ows(field_value);
    if (value == "clear") {
        result.entries_.clear();
        result.clear_ = true;
        return;
    }
    http_visit_comma_separated_quoted_field_items(value, [&](std::string_view member) {
        if (member.empty()) {
            return true;
        }
        // RFC 7838 section 3: "clear" invalidates all alternatives, including
        // others specified in the same response.
        if (member == "clear") {
            result.entries_.clear();
            result.clear_ = true;
            return false;
        }
        const auto first_semi = http_find_unquoted_delimiter(member, 0, ';');
        const auto alternative = http_trim_ows(member.substr(0, first_semi));
        const auto params_tail = first_semi < member.size() ? member.substr(first_semi + 1) : std::string_view{};
        const auto equals = alternative.find('=');
        if (equals == std::string_view::npos) {
            return true;
        }
        const auto protocol_id = http_trim_ows(alternative.substr(0, equals));
        if (!is_valid_http_header_name(protocol_id) || !is_valid_url_encoding(protocol_id)) {
            return true;
        }
        std::string decoded;
        const auto authority = alt_svc_authority_text(http_trim_ows(alternative.substr(equals + 1)), decoded);
        if (authority.empty()) {
            return true;
        }
        std::string_view advertised_host;
        port_number port{};
        if (authority.front() == ':') {
            const auto parsed_port = parse_integer<std::uint16_t>(authority.substr(1));
            if (!parsed_port || *parsed_port == 0) {
                return true;
            }
            port = port_number(*parsed_port);
        } else {
            const auto parsed_authority = parse_http_authority(authority);
            if (!parsed_authority || parsed_authority->port_kind() != http_authority_port_kind::value || parsed_authority->port()->value() == 0) {
                return true;
            }
            port = *parsed_authority->port();
            advertised_host = parsed_authority->host();
        }
        std::uint64_t age = http_alt_svc_default_max_age;
        bool valid = true;
        bool age_seen = false;
        bool persist = false;
        std::size_t param_start = 0;
        while (param_start < params_tail.size()) {
            const auto param_end = param_start + http_find_unquoted_delimiter(params_tail.substr(param_start), 0, ';');
            const auto parameter = http_trim_ows(params_tail.substr(param_start, param_end - param_start));
            const auto separator = parameter.find('=');
            if (separator != std::string_view::npos) {
                const auto param_name = http_trim_ows(parameter.substr(0, separator));
                const auto param_value = http_trim_ows(parameter.substr(separator + 1));
                if (http_ascii_equals_ignore_case(param_name, "ma")) {
                    if (age_seen) {
                        valid = false;
                        break;
                    }
                    age_seen = true;
                    const auto seconds = parse_alt_svc_max_age(param_value);
                    if (!seconds) {
                        valid = false;
                        break;
                    }
                    age = *seconds;
                } else if (http_ascii_equals_ignore_case(param_name, "persist")) {
                    if (is_alt_svc_persist_one(param_value)) {
                        persist = true;
                    }
                }
            }
            if (param_end == params_tail.size()) {
                break;
            }
            param_start = param_end + 1;
        }
        if (!valid) {
            return true;
        }
        result.entries_.push_back(http_alt_svc_entry{
            .protocol_id_ = std::string(protocol_id),
            .host_ = std::string(advertised_host),
            .port_ = port,
            .max_age_ = age,
            .persist_ = persist,
        });
        return true;
    });
}

}  // namespace

http_alt_svc_list parse_http_alt_svc(std::string_view field_value) {
    http_alt_svc_list result;
    parse_alt_svc_field_into(field_value, result);
    return result;
}

http_alt_svc_list parse_http_alt_svc(const http_header_range_view& headers) {
    http_alt_svc_list result;
    for (const auto& field : headers) {
        if (!http_ascii_equals_ignore_case(field.name(), "alt-svc")) {
            continue;
        }
        parse_alt_svc_field_into(field.value(), result);
        if (result.clear_) {
            break;
        }
    }
    return result;
}

}  // namespace ruvia
