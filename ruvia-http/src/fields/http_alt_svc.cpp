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
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header_views.h"
#include "ruvia/url_encoding.h"
#include "uri/http_uri_syntax.h"

namespace ruvia {
namespace {

// RFC 7838 §3 requires a unique wire spelling. The ALPN length bound
// (RFC 7301 §3.1) applies to decoded octets, not the token's wire size.
[[nodiscard]] bool valid_alt_svc_protocol_id(std::string_view token) noexcept {
    auto octets = token.size();
    if (octets == 0 || octets > 3 * 255) {
        return false;
    }
    for (auto i = token.find('%'); i != token.npos; i = token.find('%', i + 3)) {
        const auto byte = decode_percent_byte(token, i);
        if (!byte || token[i + 1] >= 'a' || token[i + 2] >= 'a' || (*byte != '%' && is_http_token_char(*byte))) {
            return false;
        }
        octets -= 2;
    }
    return octets <= 255;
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
[[nodiscard]] bool parse_alt_svc_authority(std::string_view& field, alt_svc_member& entry) noexcept {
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
    if (!cursor.closed() || port == 0) {
        return false;
    }
    entry.wire_host_ = field.substr(1, host_size);
    entry.port_ = port_number(static_cast<std::uint16_t>(port));
    field.remove_prefix(cursor.consumed());
    return true;
}

[[nodiscard]] std::optional<alt_svc_member> parse_alt_svc_member(std::string_view member, http_field_list_role role) noexcept {
    const auto read_name = [&member, role]() noexcept {
        const auto name = detail::take_http_token(member);
        return detail::consume_parameter_equals(member, role == http_field_list_role::recipient) ? name : std::string_view{};
    };
    alt_svc_member entry{.protocol_id_ = read_name(), .wire_host_ = {}};
    if (!valid_alt_svc_protocol_id(entry.protocol_id_) || !parse_alt_svc_authority(member, entry)) {
        return std::nullopt;
    }
    bool age_seen = false;
    detail::skip_http_ows(member);
    while (!member.empty()) {
        if (member.front() != ';') {
            return std::nullopt;
        }
        member.remove_prefix(1);
        detail::skip_http_ows(member);
        // Accept empty HTTP parameter slots on input only (RFC 9110 §5.6.6).
        if (role == http_field_list_role::recipient && (member.empty() || member.front() == ';')) {
            continue;
        }
        const auto name = read_name();
        const auto value = detail::consume_http_parameter_value(member);
        if (name.empty() || value.empty()) {
            return std::nullopt;
        }
        if (http_ascii_equals_ignore_case(name, "ma")) {
            const auto seconds = detail::parse_delta_seconds(value);
            if (age_seen || !seconds) {
                return std::nullopt;
            }
            age_seen = true;
            entry.max_age_ = *seconds;
        } else if (http_ascii_equals_ignore_case(name, "persist")) {
            // A single decoded '1' has exactly these three wire spellings.
            if (value == "1" || value == R"("1")" || value == R"("\1")") {
                entry.persist_ = true;
            } else if (role == http_field_list_role::sender) {
                return std::nullopt;
            }
        }
        detail::skip_http_ows(member);
    }
    return entry;
}

void receive_alt_svc_member(std::string_view member, http_alt_svc_list& result) {
    // RFC 7838 §3: even in an invalid reply, "clear" overrides all entries.
    if (member == "clear") {
        result.entries_.clear();
        result.clear_ = true;
    } else if (const auto entry = parse_alt_svc_member(member, http_field_list_role::recipient)) {
        auto& retained = result.entries_.emplace_back();
        retained.protocol_id_ = entry->protocol_id_;
        retained.host_ = entry->wire_host_;
        retained.port_ = entry->port_;
        retained.max_age_ = entry->max_age_;
        retained.persist_ = entry->persist_;
        // A decoded uri-host cannot contain a literal backslash.
        std::erase(retained.host_, '\\');
    }
}

}  // namespace

bool detail::is_valid_generated_alt_svc(std::string_view value) noexcept {
    if (value == "clear") {
        return true;
    }
    // RFC 9110 §5.6.4: only DQUOTE and backslash need quoting. Outside
    // quoted strings the member grammar already excludes backslashes.
    for (auto i = value.find('\\'); i != value.npos; i = value.find('\\', i + 2)) {
        if (i + 1 == value.size() || (value[i + 1] != '"' && value[i + 1] != '\\')) {
            return false;
        }
    }
    return http_visit_list_members(value, http_field_list_role::sender, [](std::string_view member) noexcept {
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
