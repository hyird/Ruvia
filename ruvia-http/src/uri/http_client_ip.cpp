#include "ruvia/http_client_ip.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fields/http_field_text.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/http_uri.h"
#include "ruvia/ip_address.h"
#include "uri/http_forwarded.h"
#include "uri/http_uri_syntax.h"

namespace ruvia {
namespace {

// "[2001:db8::1]:443" -> "2001:db8::1"; "192.0.2.1:8080" -> "192.0.2.1".
[[nodiscard]] std::string_view extract_forwarded_node_address(std::string_view node_value) noexcept {
    node_value = http_trim_quoted_field_value(http_trim_ows(node_value));
    if (!node_value.empty() && node_value.front() == '[') {
        const auto close = node_value.find(']');
        if (close == std::string_view::npos) {
            return {};
        }
        const auto rest = node_value.substr(close + 1);
        if (!rest.empty() && rest.front() != ':') {
            return {};
        }
        return node_value.substr(1, close - 1);
    }
    const auto colon = node_value.find(':');
    if (colon != std::string_view::npos && node_value.find(':', colon + 1) == std::string_view::npos) {
        return node_value.substr(0, colon);
    }
    return node_value;
}

[[nodiscard]] std::optional<http_scheme> parse_http_scheme_name(std::string_view token) noexcept {
    if (http_ascii_equals_ignore_case(token, "http")) {
        return http_scheme::http;
    }
    if (http_ascii_equals_ignore_case(token, "https")) {
        return http_scheme::https;
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<http_scheme> parse_forwarded_http_scheme(std::string_view token) noexcept {
    return parse_http_scheme_name(http_trim_quoted_field_value(http_trim_ows(token)));
}

struct forwarded_hop final {
    std::optional<ip_address> address_{};
    std::optional<http_scheme> scheme_{};
};

[[nodiscard]] std::optional<ip_address> parse_hop_address(std::string_view node_value) noexcept {
    const auto address_text = extract_forwarded_node_address(node_value);
    if (address_text.empty()) {
        return std::nullopt;
    }
    const auto parsed = ip_address::try_parse(address_text);
    if (!parsed.has_value()) {
        return std::nullopt;
    }
    return parsed->normalized_ipv4();
}

// RFC 7239 §6 uses the same alphabet for obfnode and obfport.
[[nodiscard]] bool valid_obfuscated_identifier(std::string_view text) noexcept {
    return text.size() > 1 && text.front() == '_' && std::ranges::all_of(text.substr(1), [](char c) noexcept {
        return detail::is_uri_alpha(static_cast<unsigned char>(c)) || detail::is_decimal_digit(c) || c == '.' || c == '_' || c == '-';
    });
}

// A valid node need not disclose an IP address. Node ports follow 1*5DIGIT,
// not the URI port or endpoint grammar.
[[nodiscard]] bool parse_forwarded_node(std::string_view value, forwarded_hop* hop = nullptr) noexcept {
    std::string_view name;
    std::string_view port;
    bool has_port = false;
    if (!split_uri_host_port(value, name, port, has_port) || name.empty()) {
        return false;
    }
    if (has_port && !valid_obfuscated_identifier(port) && (port.empty() || port.size() > 5 || !std::ranges::all_of(port, detail::is_decimal_digit))) {
        return false;
    }
    if (http_ascii_equals_ignore_case(name, "unknown") || valid_obfuscated_identifier(name)) {
        return true;
    }
    const bool ipv6 = name.starts_with('[');
    if (ipv6) {
        name = name.substr(1, name.size() - 2);
        if (name.find('%') != std::string_view::npos) {
            return false;
        }
    }
    const auto parsed = ip_address::try_parse(name);
    if (!parsed || (parsed->family() == ip_address_family::ipv6) != ipv6) {
        return false;
    }
    if (hop) {
        hop->address_ = parsed->normalized_ipv4();
    }
    return true;
}

// Only an inspected value with quoted-pairs needs scratch storage. The
// lexical pass already checked the entire quoted-string.
template <typename visitor_type>
[[nodiscard]] bool visit_escaped_forwarded_value(std::string_view value, visitor_type visitor) noexcept {
    std::array<char, max_http_header_bytes> decoded;
    std::size_t size = 0;
    http_quoted_string_cursor cursor(value);
    unsigned char byte = 0;
    while (cursor.next(byte)) {
        if (size == decoded.size()) {
            return false;
        }
        decoded[size++] = static_cast<char>(byte);
    }
    return visitor(std::string_view(decoded.data(), size));
}

template <typename visitor_type>
[[nodiscard]] bool visit_forwarded_value(std::string_view value, visitor_type visitor) noexcept {
    if (value.starts_with('"') && value.find('\\') != std::string_view::npos) {
        return visit_escaped_forwarded_value(value, visitor);
    }
    return visitor(http_trim_quoted_field_value(value));
}

[[nodiscard]] bool valid_forwarded_node(std::string_view value) noexcept {
    return visit_forwarded_value(value, [](std::string_view node) noexcept {
        return parse_forwarded_node(node);
    });
}

template <typename visitor_type>
[[nodiscard]] bool visit_forwarded_pairs(std::string_view element, visitor_type visitor) noexcept {
    // RFC 7239 §4 allows empty slots but no OWS within a forwarded-element.
    while (!element.empty()) {
        if (element.front() == ';') {
            element.remove_prefix(1);
            continue;
        }
        const auto size = http_token_prefix_size(element);
        if (size == 0 || size == element.size() || element[size] != '=') {
            return false;
        }
        const auto name = element.substr(0, size);
        element.remove_prefix(size + 1);
        const auto value = detail::consume_http_parameter_value(element);
        if (value.empty() || (!element.empty() && element.front() != ';')) {
            return false;
        }
        // RFC 7239 §§5.1, 5.3: even when extracting only for/proto, a
        // malformed by or host makes this element an unidentified hop.
        if (http_ascii_equals_ignore_case(name, "by") && !valid_forwarded_node(value)) {
            return false;
        }
        if (http_ascii_equals_ignore_case(name, "host")) {
            // RFC 7239 §5.3 imports Host ABNF, not a TCP endpoint or
            // the distinct 1*5DIGIT node-port grammar of "for" and "by".
            if (!visit_forwarded_value(value, [](std::string_view host) noexcept {
                return detail::is_valid_uri_host_port(host, false);
            })) {
                return false;
            }
        }
        if (!visitor(name, value)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool valid_generated_forwarded_element(std::string_view element) noexcept {
    std::uint64_t seen = 0;
    return visit_forwarded_pairs(element, [element, &seen](std::string_view name, std::string_view value) noexcept {
        // Confirm hash collisions against earlier pairs, not against text
        // inside quoted values. Extension names are also case-insensitive.
        const auto bit = std::uint64_t{1} << (detail::http_ascii_case_insensitive_hash(name) % 64);
        if ((seen & bit) != 0) {
            bool duplicate = false;
            const auto prefix = element.substr(0, static_cast<std::size_t>(name.data() - element.data()));
            http_visit_semicolon_parameters_quoted_field(prefix, [&](std::string_view previous, std::string_view) noexcept {
                duplicate = http_ascii_equals_ignore_case(previous, name);
                return !duplicate;
            });
            if (duplicate) {
                return false;
            }
        }
        seen |= bit;
        if (http_ascii_equals_ignore_case(name, "for")) {
            return valid_forwarded_node(value);
        }
        return !http_ascii_equals_ignore_case(name, "proto") || visit_forwarded_value(value, detail::is_valid_uri_scheme);
    });
}

[[nodiscard]] forwarded_hop parse_rfc7239_element(std::string_view element) noexcept {
    forwarded_hop hop{};
    bool saw_for = false;
    bool saw_proto = false;
    const bool valid = visit_forwarded_pairs(element, [&](std::string_view name, std::string_view value) noexcept {
        if (http_ascii_equals_ignore_case(name, "for")) {
            if (saw_for) {
                hop.address_.reset();
            } else {
                saw_for = true;
                return visit_forwarded_value(value, [&hop](std::string_view node) noexcept {
                    return parse_forwarded_node(node, &hop);
                });
            }
        } else if (http_ascii_equals_ignore_case(name, "proto")) {
            if (saw_proto) {
                hop.scheme_.reset();
            } else {
                saw_proto = true;
                return visit_forwarded_value(value, [&hop](std::string_view scheme) noexcept {
                    hop.scheme_ = parse_http_scheme_name(scheme);
                    return hop.scheme_.has_value() || detail::is_valid_uri_scheme(scheme);
                });
            }
        }
        return true;
    });
    // Keep a malformed element as an unidentified hop rather than skipping it.
    return valid ? hop : forwarded_hop{};
}

// RFC 9110 §5.2: a field-line boundary inside a quoted value contributes
// a comma, not a new hop. Only a fragmented element needs contiguous storage.
[[nodiscard]] forwarded_hop parse_split_forwarded_element(std::string_view header_name, http_header_range_view::iterator line, std::string_view first, http_header_range_view::iterator last_line, std::string_view last) noexcept {
    std::array<char, max_http_header_bytes> buffer;
    if (first.size() >= buffer.size()) {
        return {};
    }
    auto size = first.copy(buffer.data(), first.size());
    while (line != last_line) {
        const auto field = *++line;
        if (!http_ascii_equals_ignore_case(field.name(), header_name)) {
            continue;
        }
        const auto part = line == last_line ? last : http_trim_ows(field.value());
        if (part.size() >= buffer.size() - size) {
            return {};
        }
        buffer[size++] = ',';
        size += part.copy(buffer.data() + size, part.size());
    }
    return parse_rfc7239_element({buffer.data(), size});
}

class forwarding_chain final {
public:
    void append(const http_client_ip_extractor& extractor, forwarded_hop hop) noexcept {
        if (size_ == 0) {
            leftmost_ = hop;
        }
        const bool trusted = hop.address_.has_value() && extractor.is_trusted_proxy(*hop.address_);
        if (trusted) {
            if (awaiting_nearest_trusted_) {
                nearest_trusted_ = hop.address_;
                awaiting_nearest_trusted_ = false;
            }
        } else {
            client_hop_ = hop;
            client_index_ = size_;
            client_identified_ = hop.address_.has_value();
            has_client_hop_ = true;
            nearest_trusted_.reset();
            awaiting_nearest_trusted_ = true;
        }
        ++size_;
    }

    [[nodiscard]] forwarded_hop client() const noexcept {
        if (!has_client_hop_) {
            return leftmost_;
        }
        return {client_identified_ ? client_hop_.address_ : nearest_trusted_, client_hop_.scheme_};
    }

    [[nodiscard]] std::size_t client_index() const noexcept {
        return has_client_hop_ ? client_index_ : 0;
    }

    [[nodiscard]] std::size_t size() const noexcept {
        return size_;
    }

private:
    forwarded_hop leftmost_{};
    forwarded_hop client_hop_{};
    std::optional<ip_address> nearest_trusted_{};
    std::size_t client_index_{0};
    std::size_t size_{0};
    bool has_client_hop_{false};
    bool client_identified_{false};
    bool awaiting_nearest_trusted_{false};
};

[[nodiscard]] std::optional<http_scheme> resolve_x_forwarded_proto_single(const http_header_range_view& headers) noexcept {
    std::string_view single_value{};
    std::size_t line_count = 0;
    for (const auto& field : headers) {
        if (http_ascii_equals_ignore_case(field.name(), "X-Forwarded-Proto")) {
            single_value = field.value();
            ++line_count;
        }
    }
    if (line_count != 1) {
        return std::nullopt;
    }
    const auto trimmed = http_trim_ows(single_value);
    if (trimmed.empty() || trimmed.find(',') != std::string_view::npos) {
        return std::nullopt;
    }
    return parse_forwarded_http_scheme(trimmed);
}

[[nodiscard]] std::optional<http_scheme> resolve_x_forwarded_proto_chain(const http_header_range_view& headers, std::size_t hops_from_right) noexcept {
    std::size_t proto_count = 0;
    for (const auto& field : headers) {
        if (!http_ascii_equals_ignore_case(field.name(), "X-Forwarded-Proto")) {
            continue;
        }
        http_visit_comma_separated_quoted_field_items(field.value(), [&](std::string_view item) noexcept {
            if (!item.empty()) {
                ++proto_count;
            }
            return true;
        });
    }
    if (proto_count == 0) {
        return std::nullopt;
    }
    // A single X-Forwarded-Proto value represents the edge protocol set by the
    // trusted gateway; multi-hop lists right-align with trusted XFF hops so
    // client-prepended entries cannot force a scheme downgrade or upgrade.
    std::size_t target_proto_index = 0;
    if (proto_count > 1) {
        if (proto_count <= hops_from_right) {
            return std::nullopt;
        }
        target_proto_index = proto_count - 1 - hops_from_right;
    }
    std::size_t current_index = 0;
    std::optional<http_scheme> matched_scheme{};
    for (const auto& field : headers) {
        if (!http_ascii_equals_ignore_case(field.name(), "X-Forwarded-Proto")) {
            continue;
        }
        http_visit_comma_separated_quoted_field_items(field.value(), [&](std::string_view item) noexcept {
            if (item.empty()) {
                return true;
            }
            if (current_index == target_proto_index) {
                matched_scheme = parse_forwarded_http_scheme(item);
                ++current_index;
                return false;
            }
            ++current_index;
            return true;
        });
        if (current_index > target_proto_index) {
            break;
        }
    }
    return matched_scheme;
}

[[nodiscard]] std::optional<http_client_ip_result> resolve_from_header(const http_client_ip_extractor& extractor, const ip_address& normalized_peer, std::string_view header_name, http_forwarded_header_kind kind, const http_header_range_view& headers) noexcept {
    if (kind == http_forwarded_header_kind::single_ip) {
        std::string_view single_value{};
        std::size_t line_count = 0;
        for (const auto& field : headers) {
            if (http_ascii_equals_ignore_case(field.name(), header_name)) {
                single_value = field.value();
                ++line_count;
            }
        }
        if (line_count != 1) {
            return std::nullopt;
        }
        const auto trimmed = http_trim_ows(single_value);
        if (trimmed.empty() || trimmed.find(',') != std::string_view::npos) {
            return std::nullopt;
        }
        const auto parsed = parse_hop_address(trimmed);
        if (!parsed.has_value() || extractor.is_trusted_proxy(*parsed)) {
            return std::nullopt;
        }
        const auto scheme = extractor.trust_x_forwarded_proto() ? resolve_x_forwarded_proto_single(headers) : std::nullopt;
        return http_client_ip_result{.address_ = *parsed, .from_forwarded_header_ = true, .scheme_ = scheme};
    }

    forwarding_chain chain;
    bool quoted = false;
    std::string_view first_part;
    auto first_line = headers.begin();
    for (auto line = first_line; line != headers.end(); ++line) {
        const auto field = *line;
        if (!http_ascii_equals_ignore_case(field.name(), header_name)) {
            continue;
        }
        if (kind == http_forwarded_header_kind::rfc7239_forwarded) {
            detail::visit_http_list_line(field.value(), quoted, [&](std::string_view part, bool continued) noexcept {
                if (!quoted) {
                    chain.append(extractor, continued ? parse_split_forwarded_element(header_name, first_line, first_part, line, part) : parse_rfc7239_element(part));
                } else if (!continued) {
                    first_line = line;
                    first_part = part;
                }
                return true;
            });
        } else {
            http_visit_comma_separated_quoted_field_items(field.value(), [&](std::string_view item) noexcept {
                if (!item.empty()) {
                    chain.append(extractor, {.address_ = parse_hop_address(item), .scheme_ = std::nullopt});
                }
                return true;
            });
        }
    }
    if (quoted) {
        chain.append(extractor, {});
    }
    if (chain.size() == 0) {
        return std::nullopt;
    }
    auto resolved = chain.client();
    if (kind == http_forwarded_header_kind::comma_separated_list && extractor.trust_x_forwarded_proto() && http_ascii_equals_ignore_case(header_name, "X-Forwarded-For")) {
        const auto hops_from_right = chain.size() - 1 - chain.client_index();
        resolved.scheme_ = resolve_x_forwarded_proto_chain(headers, hops_from_right);
    }
    if (!resolved.address_.has_value() && !resolved.scheme_.has_value()) {
        return std::nullopt;
    }
    return http_client_ip_result{
        .address_ = resolved.address_.value_or(normalized_peer),
        .from_forwarded_header_ = true,
        .scheme_ = resolved.scheme_,
    };
}

[[nodiscard]] http_forwarded_header_kind resolve_header_kind(std::string_view name, http_forwarded_header_kind configured) {
    switch (configured) {
        case http_forwarded_header_kind::auto_detect:
            if (http_ascii_equals_ignore_case(name, "Forwarded")) {
                return http_forwarded_header_kind::rfc7239_forwarded;
            }
            if (http_ascii_equals_ignore_case(name, "X-Forwarded-For")) {
                return http_forwarded_header_kind::comma_separated_list;
            }
            return http_forwarded_header_kind::single_ip;
        case http_forwarded_header_kind::rfc7239_forwarded:
        case http_forwarded_header_kind::comma_separated_list:
        case http_forwarded_header_kind::single_ip:
            return configured;
    }
    throw std::invalid_argument("invalid forwarding header kind");
}
}  // namespace

bool detail::is_valid_forwarded_field(std::string_view value) noexcept {
    return http_visit_list_members(value, http_field_list_role::sender, [](std::string_view element) noexcept {
        return valid_generated_forwarded_element(element) ? http_field_list_parse_status::ok : http_field_list_parse_status::malformed;
    }) == http_field_list_parse_status::ok;
}

http_client_ip_extractor::http_client_ip_extractor(const http_client_ip_options& config) {
    initialize(config);
}

http_client_ip_extractor::http_client_ip_extractor(http_client_ip_options&& config) {
    initialize(std::move(config));
}

template <typename config_type>
void http_client_ip_extractor::initialize(config_type&& config) {
    enabled_ = config.enabled_;
    trust_x_forwarded_proto_ = config.trust_x_forwarded_proto_;
    constexpr bool move_owned = std::is_rvalue_reference_v<config_type&&>;
    trusted_cidrs_.reserve(config.trusted_proxies_.size());
    for (const auto& cidr_text : config.trusted_proxies_) {
        const auto parsed = ip_cidr::try_parse(cidr_text);
        if (!parsed.has_value()) {
            throw std::invalid_argument("trusted proxy entry must be a valid IP address or CIDR");
        }
        trusted_cidrs_.push_back(*parsed);
    }

    if (config.forwarding_headers_.empty()) {
        compiled_header xff;
        xff.name_.assign("X-Forwarded-For");
        xff.kind_ = http_forwarded_header_kind::comma_separated_list;
        headers_.push_back(std::move(xff));

        compiled_header fwd;
        fwd.name_.assign("Forwarded");
        fwd.kind_ = http_forwarded_header_kind::rfc7239_forwarded;
        headers_.push_back(std::move(fwd));
        return;
    }

    headers_.reserve(config.forwarding_headers_.size());
    for (auto& spec : config.forwarding_headers_) {
        if (!is_valid_http_header_name(spec.name_)) {
            throw std::invalid_argument("forwarding header name must be a valid HTTP field name");
        }
        compiled_header entry;
        entry.kind_ = resolve_header_kind(spec.name_, spec.kind_);
        if constexpr (move_owned) {
            entry.name_ = std::move(spec.name_);
        } else {
            entry.name_.assign(spec.name_);
        }
        headers_.push_back(std::move(entry));
    }
}

bool http_client_ip_extractor::is_trusted_proxy(const ip_address& address) const noexcept {
    return std::ranges::any_of(trusted_cidrs_, [&address](const ip_cidr& cidr) noexcept {
        return cidr.contains(address);
    });
}

bool http_client_ip_extractor::is_trusted_proxy(std::string_view address_text) const noexcept {
    const auto parsed = ip_address::try_parse(address_text);
    return parsed.has_value() && is_trusted_proxy(*parsed);
}

http_client_ip_result http_client_ip_extractor::resolve(const ip_address& peer_ip, const http_header_range_view& headers) const noexcept {
    const auto normalized_peer = peer_ip.normalized_ipv4();
    if (!enabled_ || trusted_cidrs_.empty() || !is_trusted_proxy(normalized_peer)) {
        return {.address_ = normalized_peer, .from_forwarded_header_ = false};
    }
    for (const auto& header_spec : headers_) {
        if (const auto extracted = resolve_from_header(*this, normalized_peer, header_spec.name_, header_spec.kind_, headers)) {
            return *extracted;
        }
    }
    return {.address_ = normalized_peer, .from_forwarded_header_ = false};
}

std::optional<http_client_ip_result> http_client_ip_extractor::resolve(std::string_view peer_ip, const http_header_range_view& headers) const noexcept {
    const auto parsed = ip_address::try_parse(peer_ip);
    if (!parsed.has_value()) {
        return std::nullopt;
    }
    return resolve(*parsed, headers);
}

}  // namespace ruvia
