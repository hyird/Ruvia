#include "ruvia/websocket_handshake.h"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "fields/http_capsule_fields.h"
#include "fields/http_field_kind.h"
#include "fields/http_field_text.h"
#include "fields/http_field_validation.h"
#include "message/http_connection_fields.h"
#include "message/http_message_access.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http1_server_request.h"
#include "ruvia/http_field_section_budget.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_message.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/http_status.h"
#include "ruvia/websocket_protocol.h"
#include "websocket/websocket_negotiation.h"

namespace ruvia::detail {
namespace {

// RFC 6455 §4.3: even a quoted value must decode to a nonempty token.
// A token outside RFC 7692's 8..15 range declines only this deflate offer.
[[nodiscard]] bool consume_extension_value(std::string_view& input, std::optional<int>* window, http_field_list_role role) noexcept {
    std::array<char, 2> decoded;
    std::string_view token;
    if (input.starts_with('"')) {
        http_quoted_string_cursor quoted(input);
        std::size_t length = 0;
        unsigned char byte = 0;
        while (quoted.next(byte)) {
            if (!is_http_token_char(byte)) {
                return false;
            }
            if (window != nullptr && length < decoded.size()) {
                decoded[length] = static_cast<char>(byte);
            }
            ++length;
        }
        // A token never needs escaping (RFC 9110 §5.6.4). Count the two
        // quotes but no extra wire bytes when generating an offer.
        if (!quoted.closed() || length == 0 || (role == http_field_list_role::sender && quoted.consumed() != length + 2)) {
            return false;
        }
        input.remove_prefix(quoted.consumed());
        if (window == nullptr || length > decoded.size()) {
            return true;
        }
        token = {decoded.data(), length};
    } else {
        token = take_http_token(input);
        if (token.empty()) {
            return false;
        }
    }
    if (window != nullptr) {
        if (token.size() == 1 && (token.front() == '8' || token.front() == '9')) {
            *window = token.front() - '0';
        } else if (token.size() == 2 && token.front() == '1' && token.back() >= '0' && token.back() <= '5') {
            *window = 10 + (token.back() - '0');
        }
    }
    return true;
}

// Check generic syntax for every received extension. Apply RFC 7692 §7
// only when generating or selecting a permessage-deflate offer.
[[nodiscard]] bool consume_extension_parameters(std::string_view input, permessage_deflate_params* deflate, http_field_list_role role) noexcept {
    for (;;) {
        skip_http_ows(input);
        if (input.empty()) {
            return true;
        }
        if (input.front() != ';') {
            return false;
        }
        input.remove_prefix(1);
        skip_http_ows(input);
        const auto parameter = take_http_token(input);
        if (parameter.empty()) {
            return false;
        }
        skip_http_ows(input);
        const bool has_value = input.starts_with('=');
        std::optional<int>* window = nullptr;
        if (deflate != nullptr) {
            auto& params = *deflate;
            if (has_value && !params.server_max_window_bits_ && http_ascii_equals_ignore_case(parameter, "server_max_window_bits")) {
                window = &params.server_max_window_bits_;
            } else if (!params.client_max_window_bits_present_ && http_ascii_equals_ignore_case(parameter, "client_max_window_bits")) {
                params.client_max_window_bits_present_ = true;
                if (has_value) {
                    window = &params.client_max_window_bits_;
                }
            } else if (!has_value && !params.server_no_context_takeover_ && http_ascii_equals_ignore_case(parameter, "server_no_context_takeover")) {
                params.server_no_context_takeover_ = true;
            } else if (!has_value && !params.client_no_context_takeover_ && http_ascii_equals_ignore_case(parameter, "client_no_context_takeover")) {
                params.client_no_context_takeover_ = true;
            } else {
                return false;
            }
        }
        if (has_value) {
            input.remove_prefix(1);
            skip_http_ows(input);
            if (!consume_extension_value(input, window, role) || (window != nullptr && !*window)) {
                return false;
            }
        }
    }
}

[[nodiscard]] http_header_block copy_websocket_response_headers(std::span<const http_header_view> headers, std::string_view subprotocol, std::string_view extension) {
    http_field_section_budget size;
    (void)size.add(websocket_switching_protocols_head_prefix.size() + websocket_accept_key{}.size() + std::string_view("\r\n\r\n").size());
    // The fixed prefix charges bytes but no field slots. Count Upgrade,
    // Connection and Sec-WebSocket-Accept (RFC 6455 §4.2.2) as well.
    const auto generated_fields = 3U + static_cast<std::size_t>(!subprotocol.empty()) + static_cast<std::size_t>(!extension.empty());
    if (headers.size() > max_http_header_fields - generated_fields ||
        (!subprotocol.empty() && !size.add_field("sec-websocket-protocol", subprotocol)) ||
        (!extension.empty() && !size.add_field("sec-websocket-extensions", extension))) {
        throw std::length_error("WebSocket handshake response headers are too large");
    }
    http_unframed_response_sender_validator validator;
    std::size_t storage_bytes = 0;
    for (const auto& header : headers) {
        validate_websocket_response_header(header, validator);
        if (!size.add_field(header.name(), header.value())) {
            throw std::length_error("WebSocket handshake response headers are too large");
        }
        storage_bytes += header.name().size() + header.value().size();
    }
    if (!validator.complete(headers)) {
        throw std::invalid_argument("invalid WebSocket handshake response headers");
    }
    http_header_block result;
    result.reserve(headers.size(), storage_bytes);
    http_date_buffer modified;
    for (const auto& header : headers) {
        result.append_lowercase(header.name(), validator.wire_value(header, modified));
    }
    return result;
}

}  // namespace

websocket_compression websocket_negotiate_permessage_deflate(const http_request& request, websocket_server_deflate_options config) {
    validate_websocket_zlib_options(config.deflater_);
    if (!config.enabled_) {
        return {};
    }
    // Handshake validation already checked every member. Stop at the first
    // usable offer, including when alternatives span multiple field lines.
    std::optional<permessage_deflate_params> selected;
    (void)http_request_access::visit_known_headers(request, http_field_kind::sec_websocket_extensions, [&selected](std::string_view value) noexcept {
        http_visit_comma_separated_quoted_field_items(value, [&selected](std::string_view member) noexcept {
            selected = parse_permessage_deflate_params(member);
            return !selected;
        });
        return !selected;
    });
    if (!selected) {
        return {};
    }
    // An offered client_max_window_bits is accepted but not echoed.
    return {
        .enabled_ = true,
        .server_no_context_takeover_ = !config.context_takeover_ || selected->server_no_context_takeover_,
        .client_no_context_takeover_ = !config.context_takeover_ || selected->client_no_context_takeover_,
        .server_max_window_bits_ = selected->server_max_window_bits_,
    };
}

std::string_view choose_websocket_subprotocol(const websocket_subprotocol_set& offered, std::span<const std::string_view> supported) noexcept {
    if (offered.empty()) {
        return {};
    }
    websocket_subprotocol_set configured;
    std::string_view selected;
    for (const auto protocol : supported) {
        // A malformed entry invalidates the entire preference list, even
        // after the first match.
        if (!configured.append(protocol)) {
            return {};
        }
        if (selected.empty() && offered.contains(protocol)) {
            selected = protocol;
        }
    }
    return selected;
}

std::string_view choose_websocket_subprotocol(const http_request& request, std::span<const std::string_view> supported) noexcept {
    if (supported.empty()) {
        return {};
    }
    websocket_subprotocol_set offered;
    if (!http_request_access::visit_known_headers(request, http_field_kind::sec_websocket_protocol, [&offered](std::string_view value) noexcept {
        return offered.append_offered_list(value);
    })) {
        return {};
    }
    return choose_websocket_subprotocol(offered, supported);
}

bool websocket_request_header_validator::observe_header(http_field_kind kind, std::string_view value) noexcept {
    if (kind == http_field_kind::sec_websocket_version) {
        version_ = value;
        if (version_present_) {
            valid_ = false;
        }
        version_present_ = true;
    } else if (kind == http_field_kind::origin && role_ == http_field_list_role::recipient) {
        // Generic HTTP admission leaves Origin to the application. It is a
        // handshake component here (RFC 6455 §4.2.1), independent of site policy.
        valid_ = valid_ && is_valid_http_origin_field_value(value, role_);
    } else if (kind == http_field_kind::sec_websocket_protocol) {
        protocols_present_ = true;
        if (role_ == http_field_list_role::recipient) {
            valid_ = valid_ && protocols_.append_offered_list(value);
        } else {
            valid_ = valid_ && http_visit_list_members(value, role_, [this](std::string_view member) noexcept {
                return protocols_.append(member) ? http_field_list_parse_status::ok : http_field_list_parse_status::malformed;
            }) == http_field_list_parse_status::ok;
        }
    } else if (kind == http_field_kind::sec_websocket_extensions) {
        extensions_present_ = true;
        valid_ = valid_ && http_visit_list_members(value, role_, [this](std::string_view member) noexcept {
            has_extension_ = true;
            const auto name = take_http_token(member);
            if (name.empty()) {
                return http_field_list_parse_status::malformed;
            }
            permessage_deflate_params params;
            const bool deflate = role_ == http_field_list_role::sender && http_ascii_equals_ignore_case(name, "permessage-deflate");
            return consume_extension_parameters(member, deflate ? &params : nullptr, role_) ? http_field_list_parse_status::ok : http_field_list_parse_status::malformed;
        }) == http_field_list_parse_status::ok;
    }
    return valid_;
}

bool websocket_request_header_validator::offers_valid() const noexcept {
    return valid_ && version_present_ && (!protocols_present_ || !protocols_.empty()) && (!extensions_present_ || has_extension_);
}

bool websocket_request_header_validator::client_offers_valid() const noexcept {
    return offers_valid() && version_ == "13";
}

websocket_handshake_validation_result websocket_request_header_validator::finish(websocket_handshake_validation_options options) const noexcept {
    if (!offers_valid()) {
        return tl::unexpected(websocket_handshake_error::invalid_request);
    }
    const auto version = http_trim_ows(version_);
    if (version != "13") {
        // Only a syntactically valid version enters negotiation (RFC 6455 §§4.3–4.4).
        if ((version.size() > 1 && version.front() == '0') || !parse_integer<std::uint8_t>(version)) {
            return tl::unexpected(websocket_handshake_error::invalid_request);
        }
        return tl::unexpected(websocket_handshake_error::unsupported_version);
    }
    if (options.require_subprotocol_ && choose_websocket_subprotocol(protocols_, options.supported_subprotocols_).empty()) {
        return tl::unexpected(websocket_handshake_error::unsupported_subprotocol);
    }
    return {};
}

const http_field_classification& validate_websocket_response_header(const http_header_view& header, http_unframed_response_sender_validator& validator) {
    const auto name = header.name();
    const auto* field = validator.validate(header);
    if (field == nullptr) {
        throw std::invalid_argument("invalid WebSocket handshake response header");
    }
    if (field->connection_specific() || field->kind_ == http_field_kind::te || is_sec_websocket_header(name) || conflicts_with_websocket_framing(field->kind_, header.value())) {
        throw std::invalid_argument("WebSocket handshake controls this response header");
    }
    return *field;
}

// RFC 9297 §3.4: a single true Item announces Capsule framing, not
// WebSocket frames. Repeated indications do not form a Boolean Item.
[[nodiscard]] static bool requests_capsule_framing(const http_request& request) noexcept {
    return http_request_access::has_known_header(request, http_field_kind::capsule_protocol) && indicates_capsules(request.headers());
}

websocket_handshake_validation_result validate_extended_connect_websocket_headers(const http_request& request, websocket_handshake_validation_options options) noexcept {
    if (requests_capsule_framing(request)) {
        return tl::unexpected(websocket_handshake_error::invalid_request);
    }
    websocket_request_header_validator validator(http_field_list_role::recipient);
    const auto headers = request.headers();
    for (std::size_t index = 0; index < headers.size(); ++index) {
        if (!validator.observe_header(http_request_access::header_kind(request, index), headers[index].value())) {
            return validator.finish(options);
        }
    }
    return validator.finish(options);
}

}  // namespace ruvia::detail

namespace ruvia {

std::optional<permessage_deflate_params> parse_permessage_deflate_params(std::string_view element) noexcept {
    detail::skip_http_ows(element);
    permessage_deflate_params params;
    if (!http_ascii_equals_ignore_case(detail::take_http_token(element), "permessage-deflate") || !detail::consume_extension_parameters(element, &params, http_field_list_role::recipient)) {
        return std::nullopt;
    }
    return params;
}

http1_websocket_handshake_plan prepare_http1_websocket_handshake(const http_request& request, websocket_server_handshake_options options) {
    websocket_accept_key accept;
    encode_websocket_accept(accept, detail::http_request_access::known_header(request, detail::http_field_kind::sec_websocket_key));
    const auto subprotocol = detail::choose_websocket_subprotocol(request, options.supported_subprotocols_);
    const auto compression = detail::websocket_negotiate_permessage_deflate(request, options.deflate_);
    http1_websocket_handshake_plan plan(accept, std::string(subprotocol), compression, {});
    plan.response_headers_ = detail::copy_websocket_response_headers(options.response_headers_, subprotocol, plan.compression_extension_.view());
    return plan;
}

}  // namespace ruvia

namespace ruvia::detail {

// A Sec-WebSocket-Key is the canonical padded base64 of a 16-byte nonce
// (RFC 6455 section 4.1), so exactly 24 characters.
bool is_valid_websocket_key(std::string_view key) noexcept {
    if (key.size() != 24) {
        return false;
    }
    std::array<std::byte, 16> nonce;
    return base64_decode(key, nonce, base64_decode_charset::standard, base64_decode_padding::required) == nonce.size();
}

}  // namespace ruvia::detail

namespace ruvia {

http_protocol_error make_http_protocol_error(websocket_handshake_error error) noexcept {
    switch (error) {
        case websocket_handshake_error::invalid_request:
            return http_protocol_error(http_status::bad_request, static_text{"invalid_websocket_handshake"}, "invalid WebSocket handshake");
        case websocket_handshake_error::unsupported_version:
            // RFC 6455 section 4.4 requires Sec-websocket-Version and uses 400
            // in its example. 426 would instead require HTTP Upgrade fields.
            return http_protocol_error(http_status::bad_request, static_text{"unsupported_websocket_version"}, "unsupported WebSocket version");
        case websocket_handshake_error::unsupported_subprotocol:
            return http_protocol_error(http_status::bad_request, static_text{"unsupported_websocket_subprotocol"}, "no supported WebSocket subprotocol offered");
    }
    return http_protocol_error(http_status::bad_request, static_text{"invalid_websocket_handshake"}, "invalid WebSocket handshake");
}

void apply_websocket_handshake_error_headers(websocket_handshake_error error, http_response& response) {
    if (error == websocket_handshake_error::unsupported_version) {
        response.header("Sec-WebSocket-Version", "13");
    }
}

websocket_handshake_validation_result validate_http1_websocket_handshake(const http_request& request, const http1_request_body_plan& body_plan, websocket_handshake_validation_options options) noexcept {
    if (request.known_method() != http_known_method::get || request.protocol_version() != http_protocol_version::http11 ||
        // RFC 6455 §4.2.1 requires the server's authority, not just a Host field.
        detail::http_request_access::known_header(request, detail::http_field_kind::host).empty() ||
        // RFC 6455 does not forbid Content-Length on the HTTP Upgrade request.
        // The parser-owned framing plan is the authoritative distinction:
        // Content-Length: 0 carries no content, while a positive length or
        // chunked coding still has bytes that must be consumed before the
        // connection can change protocols.
        body_plan.framing().requires_consumption() || detail::requests_capsule_framing(request)) {
        return tl::unexpected(websocket_handshake_error::invalid_request);
    }

    detail::http_connection_options connection_options;
    detail::http_upgrade_protocol_matcher upgrade_matcher({.name_ = "websocket", .version_ = {}}, detail::http_upgrade_match_mode::any_member);
    detail::websocket_request_header_validator websocket_headers(http_field_list_role::recipient);
    std::string_view key;
    std::size_t key_count = 0;

    const auto headers = request.headers();
    for (std::size_t i = 0; i < headers.size(); ++i) {
        const auto kind = detail::http_request_access::header_kind(request, i);
        const auto& header_value = headers[i];
        if (kind == detail::http_field_kind::connection) {
            if (connection_options.parse_field(header_value.value(), detail::http_connection_field_role::request_recipient) != http_field_list_parse_status::ok) {
                return tl::unexpected(websocket_handshake_error::invalid_request);
            }
        } else if (kind == detail::http_field_kind::upgrade) {
            if (upgrade_matcher.observe(header_value.value(), http_field_list_role::recipient) != http_field_list_parse_status::ok) {
                return tl::unexpected(websocket_handshake_error::invalid_request);
            }
        } else if (kind == detail::http_field_kind::sec_websocket_key) {
            key = header_value.value();
            ++key_count;
        } else if (!websocket_headers.observe_header(kind, header_value.value())) {
            return tl::unexpected(websocket_handshake_error::invalid_request);
        }
    }

    if (!connection_options.upgrade() || !upgrade_matcher.matched() || key_count != 1 || !detail::is_valid_websocket_key(key)) {
        return tl::unexpected(websocket_handshake_error::invalid_request);
    }
    return websocket_headers.finish(options);
}

}  // namespace ruvia

namespace ruvia::detail {
namespace {

constexpr std::string_view websocket_guid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
constexpr std::uint64_t max_sha1_message_bytes = (std::numeric_limits<std::uint64_t>::max)() / 8;

[[nodiscard]] std::array<std::uint8_t, 20> sha1(std::string_view first, std::string_view second) noexcept {
    std::uint32_t h0 = 0x67452301U;
    std::uint32_t h1 = 0xEFCDAB89U;
    std::uint32_t h2 = 0x98BADCFEU;
    std::uint32_t h3 = 0x10325476U;
    std::uint32_t h4 = 0xC3D2E1F0U;
    std::array<std::uint8_t, 64> block{};
    const auto total_size = first.size() + second.size();
    const std::uint64_t total_bits = static_cast<std::uint64_t>(total_size) * 8U;
    std::size_t offset = 0;

    const auto byte_at = [first, second](std::size_t index) noexcept {
        return index < first.size() ? static_cast<std::uint8_t>(first[index]) : static_cast<std::uint8_t>(second[index - first.size()]);
    };

    const auto process = [&](const std::array<std::uint8_t, 64>& data) noexcept {
        std::array<std::uint32_t, 80> w{};
        for (std::size_t i = 0; i < 16; ++i) {
            w[i] = (static_cast<std::uint32_t>(data[i * 4]) << 24) | (static_cast<std::uint32_t>(data[i * 4 + 1]) << 16) | (static_cast<std::uint32_t>(data[i * 4 + 2]) << 8) | static_cast<std::uint32_t>(data[i * 4 + 3]);
        }
        for (std::size_t i = 16; i < 80; ++i) {
            w[i] = std::rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }
        auto a = h0;
        auto b = h1;
        auto c = h2;
        auto d = h3;
        auto e = h4;
        for (std::size_t i = 0; i < 80; ++i) {
            std::uint32_t f = 0;
            std::uint32_t k = 0;
            if (i < 20) {
                f = (b & c) | ((~b) & d);
                k = 0x5A827999U;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1U;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDCU;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6U;
            }
            const auto temp = std::rotl(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = std::rotl(b, 30);
            b = a;
            a = temp;
        }
        h0 += a;
        h1 += b;
        h2 += c;
        h3 += d;
        h4 += e;
    };

    while (total_size - offset >= block.size()) {
        for (std::size_t i = 0; i < block.size(); ++i) {
            block[i] = byte_at(offset + i);
        }
        process(block);
        offset += block.size();
    }
    block.fill(0);
    const auto remaining = total_size - offset;
    for (std::size_t i = 0; i < remaining; ++i) {
        block[i] = byte_at(offset + i);
    }
    block[remaining] = 0x80;
    if (remaining >= 56) {
        process(block);
        block.fill(0);
    }
    for (std::size_t i = 0; i < 8; ++i) {
        block[63 - i] = static_cast<std::uint8_t>((total_bits >> (i * 8)) & 0xFF);
    }
    process(block);

    std::array<std::uint8_t, 20> digest{};
    const std::array words{h0, h1, h2, h3, h4};
    for (std::size_t i = 0; i < words.size(); ++i) {
        digest[i * 4] = static_cast<std::uint8_t>((words[i] >> 24) & 0xFF);
        digest[i * 4 + 1] = static_cast<std::uint8_t>((words[i] >> 16) & 0xFF);
        digest[i * 4 + 2] = static_cast<std::uint8_t>((words[i] >> 8) & 0xFF);
        digest[i * 4 + 3] = static_cast<std::uint8_t>(words[i] & 0xFF);
    }
    return digest;
}

}  // namespace
}  // namespace ruvia::detail

namespace ruvia {

void encode_websocket_accept(std::span<char, 28> output, std::string_view key) {
    // Check the raw view before trimming: http_trim_ows() must inspect the last
    // byte, and callers are not otherwise required to prove that a view's
    // advertised size is backed by a full object. The SHA-1 length field is
    // measured in bits and is only 64 bits wide.
    if (key.size() > (std::numeric_limits<std::size_t>::max)() - detail::websocket_guid.size() || key.size() > detail::max_sha1_message_bytes - detail::websocket_guid.size()) {
        throw std::length_error("WebSocket accept input is too large");
    }
    key = http_trim_ows(key);
    const auto digest = detail::sha1(key, detail::websocket_guid);
    (void)base64_encode(output, as_bytes(std::span<const std::uint8_t>(digest)));
}

std::string compute_websocket_accept(std::string_view key) {
    websocket_accept_key output{};
    encode_websocket_accept(output, key);
    return std::string(output.data(), output.size());
}

}  // namespace ruvia
