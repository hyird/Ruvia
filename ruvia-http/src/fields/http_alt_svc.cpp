#include "ruvia/http_alt_svc.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "fields/http_advertisement_payload.h"
#include "fields/http_field_text.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header_views.h"
#include "ruvia/url_encoding.h"
#include "uri/http_uri_syntax.h"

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

struct alt_svc_member final {
    std::string_view protocol_id_;
    std::string_view wire_host_;
    port_number port_{};
    std::uint64_t max_age_{http_alt_svc_default_max_age};
    bool persist_{false};
};

// RFC 7838 §3: quoted [uri-host] ":" port. Validate decoded bytes, but
// leave the host in wire storage until a recipient retains the alternative.
[[nodiscard]] bool parse_alt_svc_authority(std::string_view field, alt_svc_member& entry) noexcept {
    http_quoted_string_cursor cursor(field);
    unsigned char byte = 0;
    if (!cursor.next(byte)) {
        return false;
    }
    std::size_t host_size = 0;
    if (byte == '[') {
        if (!detail::consume_quoted_ip_literal(cursor)) {
            return false;
        }
        host_size = cursor.consumed() - 1;
        if (!cursor.next(byte) || byte != ':') {
            return false;
        }
    } else {
        while (byte != ':') {
            if (byte == '%') {
                if (!cursor.next(byte) || decode_hex_nibble(static_cast<char>(byte)) < 0 ||
                    !cursor.next(byte) || decode_hex_nibble(static_cast<char>(byte)) < 0) {
                    return false;
                }
            } else if ((detail::uri_component_mask_table[byte] & detail::uri_mask_reg_name) == 0) {
                return false;
            }
            host_size = cursor.consumed() - 1;
            if (!cursor.next(byte)) {
                return false;
            }
        }
    }
    std::uint32_t port = 0;
    while (cursor.next(byte)) {
        if (byte < '0' || byte > '9') {
            return false;
        }
        port = port * 10 + (byte - '0');
        if (port > 65535) {
            return false;
        }
    }
    if (!cursor.closed() || cursor.consumed() != field.size() || port == 0) {
        return false;
    }
    entry.wire_host_ = field.substr(1, host_size);
    entry.port_ = port_number(static_cast<std::uint16_t>(port));
    return true;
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

[[nodiscard]] std::optional<alt_svc_member> parse_alt_svc_member(std::string_view member, http_field_list_role role) noexcept {
    const auto first_semi = http_find_unquoted_delimiter(member, 0, ';');
    const auto alternative = http_trim_ows(member.substr(0, first_semi));
    const auto equals = alternative.find('=');
    alt_svc_member entry{.protocol_id_ = alternative.substr(0, equals), .wire_host_ = {}};
    if (equals == std::string_view::npos || !valid_alt_svc_protocol_id(entry.protocol_id_) || !parse_alt_svc_authority(alternative.substr(equals + 1), entry)) {
        return std::nullopt;
    }
    bool age_seen = false;
    const bool valid = http_all_parameters(member.substr(first_semi), [&](std::string_view parameter) noexcept {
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
            entry.max_age_ = *seconds;
        } else if (!is_http_token_or_quoted_string(param_value)) {
            return false;
        } else if (http_ascii_equals_ignore_case(name, "persist")) {
            if (is_alt_svc_persist_one(param_value)) {
                entry.persist_ = true;
            } else if (role == http_field_list_role::sender) {
                return false;
            }
        }
        return true;
    });
    return valid ? std::optional(entry) : std::nullopt;
}

void receive_alt_svc_member(std::string_view member, http_alt_svc_list& result) {
    // RFC 7838 §3: even in an invalid reply, "clear" overrides all entries.
    if (member == "clear") {
        result.entries_.clear();
        result.clear_ = true;
    } else if (const auto entry = parse_alt_svc_member(member, http_field_list_role::recipient)) {
        auto& retained = result.entries_.emplace_back(http_alt_svc_entry{
            .protocol_id_ = std::string(entry->protocol_id_),
            .host_ = std::string(entry->wire_host_),
            .port_ = entry->port_,
            .max_age_ = entry->max_age_,
            .persist_ = entry->persist_,
        });
        // A decoded uri-host cannot contain a literal backslash.
        std::erase(retained.host_, '\\');
    }
}

}  // namespace

bool detail::is_valid_generated_alt_svc(std::string_view value) noexcept {
    return value == "clear" || http_visit_list_members(value, http_field_list_role::sender, [](std::string_view member) noexcept {
        return parse_alt_svc_member(member, http_field_list_role::sender) ? http_field_list_parse_status::ok : http_field_list_parse_status::malformed;
    }) == http_field_list_parse_status::ok;
}

http_alt_svc_list parse_http_alt_svc(std::string_view field_value) {
    http_alt_svc_list result;
    result.present_ = true;
    bool quoted = false;
    detail::visit_http_list_line(field_value, quoted, [&](std::string_view member, bool) {
        if (!quoted) {
            receive_alt_svc_member(member, result);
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
                receive_alt_svc_member(pending.view(), result);
                pending.clear();
            } else {
                receive_alt_svc_member(part, result);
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
