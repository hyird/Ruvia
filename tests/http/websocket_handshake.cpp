#include "ruvia/websocket_handshake.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>
#include <zlib.h>

#include "content_decoding_fixture.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http1_client_request.h"
#include "ruvia/http1_client_response.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/websocket_client_handshake.h"
#include "ruvia/websocket_frame.h"
#include "ruvia/websocket_protocol.h"
#include "websocket_fixture.h"

namespace {

using ruvia::http_request;
using ruvia::validate_http1_websocket_handshake;
using ruvia::test::parse_http1_request_message;

http_request parse_request(std::string_view raw_request) {
    auto parsed_value = parse_http1_request_message(raw_request);
    return std::move(parsed_value.state_).take_parsed_request().request_;
}

[[nodiscard]] auto validate_request(std::string_view raw_request) {
    const auto parsed_value = parse_http1_request_message(raw_request);
    return validate_http1_websocket_handshake(parsed_value.state_.request(), parsed_value.state_.body_plan());
}

[[nodiscard]] bool accepts_request(std::string_view raw_request) {
    return validate_request(raw_request).has_value();
}

[[nodiscard]] bool rejects_request(std::string_view raw_request) {
    return !validate_request(raw_request).has_value();
}

std::string_view valid_handshake() {
    return "GET /ws HTTP/1.1\r\n"
           "Host: example.test\r\n"
           "Connection: Upgrade\r\n"
           "Upgrade: websocket\r\n"
           "Sec-WebSocket-Version: 13\r\n"
           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
           "\r\n";
}

std::string_view post_handshake() {
    return "POST /ws HTTP/1.1\r\n"
           "Host: example.test\r\n"
           "Connection: Upgrade\r\n"
           "Upgrade: websocket\r\n"
           "Sec-WebSocket-Version: 13\r\n"
           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
           "\r\n";
}

std::string_view http10_handshake() {
    return "GET /ws HTTP/1.0\r\n"
           "Connection: Upgrade\r\n"
           "Upgrade: websocket\r\n"
           "Sec-WebSocket-Version: 13\r\n"
           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
           "\r\n";
}

std::string_view content_length_zero_handshake() {
    return "GET /ws HTTP/1.1\r\n"
           "Host: example.test\r\n"
           "Connection: Upgrade\r\n"
           "Upgrade: websocket\r\n"
           "Sec-WebSocket-Version: 13\r\n"
           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
           "Content-Length: 0\r\n"
           "\r\n";
}

std::string_view content_length_one_handshake() {
    return "GET /ws HTTP/1.1\r\n"
           "Host: example.test\r\n"
           "Connection: Upgrade\r\n"
           "Upgrade: websocket\r\n"
           "Sec-WebSocket-Version: 13\r\n"
           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
           "Content-Length: 1\r\n"
           "\r\n"
           "x";
}

}  // namespace

TEST(Ruvia, ws_public_subprotocol_set_validates_unique_tokens) {
    ruvia::websocket_subprotocol_set protocols;
    EXPECT_TRUE(protocols.append_list(", chat, superchat,"));
    EXPECT_TRUE(protocols.contains("chat"));
    EXPECT_TRUE(protocols.contains("superchat"));
    EXPECT_TRUE(!protocols.append("chat"));
    EXPECT_TRUE(!protocols.append_list("other, chat"));
    EXPECT_TRUE(protocols.contains("other"));
    EXPECT_TRUE(!protocols.append("bad token"));

    // A received offer skips repeats instead of failing (RFC 6455 4.2.1).
    ruvia::websocket_subprotocol_set offered;
    EXPECT_TRUE(offered.append_offered_list("chat, chat"));
    EXPECT_TRUE(offered.append_offered_list("superchat, chat"));
    EXPECT_TRUE(offered.contains("chat"));
    EXPECT_TRUE(offered.contains("superchat"));
    EXPECT_TRUE(!offered.append_offered_list("chat, bad token"));
}

TEST(Ruvia, ws_full_subprotocol_set_skips_only_repeated_received_offers) {
    std::array<std::string, ruvia::max_websocket_subprotocols> names;
    ruvia::websocket_subprotocol_set protocols;
    for (std::size_t i = 0; i < names.size(); ++i) {
        names[i] = "chat." + std::to_string(names.size() - i);
        ASSERT_TRUE(protocols.append(names[i]));
    }
    EXPECT_TRUE(protocols.append_offered_list("chat.1, chat.64"));
    EXPECT_FALSE(protocols.append_list("chat.1"));
    EXPECT_FALSE(protocols.append_offered_list("chat.1, Chat.1"));
    EXPECT_FALSE(protocols.contains("Chat.1"));
    for (const auto& name : names) {
        EXPECT_TRUE(protocols.contains(name)) << name;
    }
}

TEST(Ruvia, ws_subprotocol_offers_require_http_tokens_and_skip_repeats) {
    const auto with_protocols = [](std::string_view fields_value) {
        std::string request(valid_handshake());
        request.insert(request.size() - 2, fields_value);
        return request;
    };

    EXPECT_TRUE(accepts_request(with_protocols("Sec-WebSocket-Protocol: , chat,, superchat,\r\n")));
    // Subprotocol identifiers are case-sensitive, so these are distinct.
    EXPECT_TRUE(accepts_request(with_protocols("Sec-WebSocket-Protocol: chat, Chat\r\n")));

    EXPECT_TRUE(rejects_request(with_protocols("Sec-WebSocket-Protocol: bad token\r\n")));
    EXPECT_TRUE(rejects_request(with_protocols("Sec-WebSocket-Protocol: \"chat\"\r\n")));
    EXPECT_TRUE(rejects_request(with_protocols("Sec-WebSocket-Protocol: , ,\r\n")));
    // Uniqueness binds the sending client (RFC 6455 section 4.1 item 10); the
    // server's checks (section 4.2.1) have no rule for a repeated offer.
    EXPECT_TRUE(accepts_request(with_protocols("Sec-WebSocket-Protocol: chat, chat\r\n")));
    EXPECT_TRUE(
        accepts_request(with_protocols("Sec-WebSocket-Protocol: chat\r\n"
                                       "Sec-WebSocket-Protocol: superchat, chat\r\n")));
    constexpr std::array<std::string_view, 1> supported{"chat"};
    // 请求头借用原始报文，握手完成前必须保持报文存储存活。
    const auto repeated_wire = with_protocols("Sec-WebSocket-Protocol: chat, chat\r\n");
    const auto repeated = parse_request(repeated_wire);
    const auto selected = ruvia::prepare_http1_websocket_handshake(repeated, {.supported_subprotocols_ = supported});
    EXPECT_TRUE(selected.subprotocol() == "chat");

    std::string too_many = "Sec-WebSocket-Protocol: ";
    for (std::size_t i = 0; i <= ruvia::max_websocket_subprotocols; ++i) {
        if (i != 0) {
            too_many.append(", ");
        }
        too_many.append("protocol-");
        too_many.append(std::to_string(i));
    }
    too_many.append("\r\n");
    EXPECT_TRUE(rejects_request(with_protocols(too_many)));
}

TEST(Ruvia, ws_required_subprotocol_rejects_offers_without_a_supported_entry) {
    const auto with_protocols = [](std::string_view fields_value) {
        std::string request(valid_handshake());
        request.insert(request.size() - 2, fields_value);
        return request;
    };
    constexpr std::array<std::string_view, 2> supported{"chat.v2", "chat.v1"};
    const auto validate = [&](std::string_view raw_request, bool required) {
        const auto parsed_value = parse_http1_request_message(raw_request);
        return validate_http1_websocket_handshake(parsed_value.state_.request(), parsed_value.state_.body_plan(), {.supported_subprotocols_ = std::span<const std::string_view>(supported), .require_subprotocol_ = required});
    };
    const auto accepts = [&](std::string_view raw_request, bool required) {
        return validate(raw_request, required).has_value();
    };

    // Not required: an offer sharing nothing is still a valid handshake.
    EXPECT_TRUE(accepts(valid_handshake(), false));
    EXPECT_TRUE(accepts(with_protocols("Sec-WebSocket-Protocol: other\r\n"), false));

    EXPECT_TRUE(accepts(with_protocols("Sec-WebSocket-Protocol: other, chat.v1\r\n"), true));
    for (const std::string_view raw_request :
        {valid_handshake(),
            std::string_view("GET /ws HTTP/1.1\r\nHost: x\r\nConnection: Upgrade\r\n"
                             "Upgrade: websocket\r\nSec-WebSocket-Version: 13\r\n"
                             "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                             "Sec-WebSocket-Protocol: other, Chat.v1\r\n\r\n")}) {
        const auto result_value = validate(raw_request, true);
        EXPECT_FALSE(result_value.has_value());
        if (!result_value) {
            EXPECT_TRUE(ruvia::make_http_protocol_error(result_value.error()).status() == ruvia::http_status::bad_request);
            ruvia::http_response response;
            ruvia::apply_websocket_handshake_error_headers(result_value.error(), response);
            EXPECT_TRUE(!response.header("Sec-WebSocket-Version").has_value());
        }
    }
}

TEST(Ruvia, ws_extension_offers_must_match_the_rfc6455_abnf) {
    const auto with_extensions = [](std::string_view fields_value) {
        std::string request(valid_handshake());
        request.insert(request.size() - 2, fields_value);
        return request;
    };

    EXPECT_TRUE(accepts_request(with_extensions("Sec-WebSocket-Extensions: , x-test; flag; value=token,,\r\n")));
    EXPECT_TRUE(accepts_request(with_extensions("Sec-WebSocket-Extensions: x-test; value=\"to\\ken\"\r\n")));
    EXPECT_TRUE(
        accepts_request(with_extensions("Sec-WebSocket-Extensions: x-test\r\n"
                                        "Sec-WebSocket-Extensions: y-test; value=token\r\n")));

    EXPECT_TRUE(rejects_request(with_extensions("Sec-WebSocket-Extensions: , ,\r\n")));
    EXPECT_TRUE(rejects_request(with_extensions("Sec-WebSocket-Extensions: \"x-test\"\r\n")));
    EXPECT_TRUE(rejects_request(with_extensions("Sec-WebSocket-Extensions: x test\r\n")));
    EXPECT_TRUE(rejects_request(with_extensions("Sec-WebSocket-Extensions: x-test;\r\n")));
    EXPECT_TRUE(rejects_request(with_extensions("Sec-WebSocket-Extensions: x-test;; flag\r\n")));
    EXPECT_TRUE(rejects_request(with_extensions("Sec-WebSocket-Extensions: x-test; =value\r\n")));
    EXPECT_TRUE(rejects_request(with_extensions("Sec-WebSocket-Extensions: x-test; value=\r\n")));
    EXPECT_TRUE(rejects_request(with_extensions("Sec-WebSocket-Extensions: x-test; value=\"bad value\"\r\n")));
    EXPECT_TRUE(rejects_request(with_extensions("Sec-WebSocket-Extensions: x-test; value=\"unterminated\r\n")));
    EXPECT_TRUE(rejects_request(with_extensions("Sec-WebSocket-Extensions: x-test; value=\"token\"junk\r\n")));
}

TEST(Ruvia, ws_valid_request_requires_all_conditions) {
    EXPECT_TRUE(accepts_request(valid_handshake()));

    // Every individual requirement is necessary.
    EXPECT_TRUE(rejects_request(post_handshake()));
    EXPECT_TRUE(rejects_request(http10_handshake()));
    // RFC 6455 permits additional HTTP fields, and RFC 9112 framing makes a
    // zero Content-Length an empty request. Its mere presence must not block
    // an otherwise valid protocol switch.
    EXPECT_TRUE(accepts_request(content_length_zero_handshake()));
    // Actual request content still prevents switching protocols because those
    // octets belong to the HTTP message rather than to the websocket stream.
    EXPECT_TRUE(rejects_request(content_length_one_handshake()));

    constexpr std::string_view no_connection_upgrade =
        "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n";
    EXPECT_TRUE(rejects_request(no_connection_upgrade));

    constexpr std::string_view duplicate_key =
        "GET /ws HTTP/1.1\r\nHost: x\r\nConnection: Upgrade\r\n"
        "Upgrade: websocket\r\nSec-WebSocket-Version: 13\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n";
    EXPECT_TRUE(rejects_request(duplicate_key));

    constexpr std::string_view duplicate_version =
        "GET /ws HTTP/1.1\r\nHost: x\r\nConnection: Upgrade\r\n"
        "Upgrade: websocket\r\nSec-WebSocket-Version: 13\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n";
    EXPECT_TRUE(rejects_request(duplicate_version));

    // The Upgrade header must name "websocket", not another protocol token.
    constexpr std::string_view wrong_upgrade =
        "GET /ws HTTP/1.1\r\nHost: x\r\nConnection: Upgrade\r\n"
        "Upgrade: not-websocket\r\n"
        "Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n";
    EXPECT_TRUE(rejects_request(wrong_upgrade));

    // Sec-websocket-Key present exactly once but not a 16-byte base64 value
    // (RFC 6455 4.1) -> invalid. "YWJj" decodes to 3 bytes.
    constexpr std::string_view bad_key =
        "GET /ws HTTP/1.1\r\nHost: x\r\nConnection: Upgrade\r\n"
        "Upgrade: websocket\r\n"
        "Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: YWJj\r\n\r\n";
    EXPECT_TRUE(rejects_request(bad_key));

    // "...ZR==" decodes to the same 16 bytes as the canonical "...ZQ==",
    // but sets unused base64 padding bits and must therefore be rejected.
    constexpr std::string_view non_canonical_key =
        "GET /ws HTTP/1.1\r\nHost: x\r\nConnection: Upgrade\r\n"
        "Upgrade: websocket\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZR==\r\n\r\n";
    EXPECT_TRUE(rejects_request(non_canonical_key));
}

TEST(Ruvia, ws_unsupported_registered_interim_versions_advertise_13) {
    // IANA's interim versions 4–8 used Sec-WebSocket-Version and the
    // single-key request format. Only RFC 6455 version 13 is supported.
    for (const char version : {'4', '5', '6', '7', '8'}) {
        SCOPED_TRACE(version);
        std::string request(valid_handshake());
        constexpr std::string_view version_field = "Sec-WebSocket-Version: ";
        request.replace(request.find(version_field) + version_field.size(), 2, 1, version);
        const auto result = validate_request(request);
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error(), ruvia::websocket_handshake_error::unsupported_version);
        const auto error = ruvia::make_http_protocol_error(result.error());
        EXPECT_EQ(error.status(), ruvia::http_status::bad_request);
        EXPECT_EQ(std::string_view(error.what()), std::string_view("unsupported WebSocket version"));
        ruvia::http_response response;
        ruvia::apply_websocket_handshake_error_headers(result.error(), response);
        EXPECT_EQ(response.header("Sec-WebSocket-Version"), std::string_view("13"));
    }
}

TEST(Ruvia, ws_upgrade_uses_the_shared_recipient_list_semantics) {
    constexpr std::string_view request =
        "GET /ws HTTP/1.1\r\n"
        "Host: example.test\r\n"
        "Connection: keep-alive\r\n"
        "Connection: , Upgrade,\r\n"
        "Upgrade: custom/1\r\n"
        "Upgrade: , WeBsOcKeT,\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "\r\n";
    EXPECT_TRUE(accepts_request(request));
}

TEST(Ruvia, ws_server_handshake_response_serialization_is_http_owned) {
    const auto request = parse_request(
        "GET /ws HTTP/1.1\r\n"
        "Host: example.test\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Protocol: chat, superchat\r\n"
        "Sec-WebSocket-Extensions: permessage-deflate; server_max_window_bits=15\r\n"
        "\r\n");
    std::string supported = "chat";
    const std::array<std::string_view, 1> supported_views{supported};
    const auto handshake = ruvia::prepare_http1_websocket_handshake(request, {.supported_subprotocols_ = supported_views});
    supported.front() = 'X';

    std::vector<std::string_view> response_parts;
    handshake.for_each_response_part([&response_parts](std::string_view part) {
        response_parts.push_back(part);
    });
    std::string response;
    for (const auto part : response_parts) {
        response.append(part);
    }
    EXPECT_EQ(response,
        std::string("HTTP/1.1 101 Switching Protocols\r\n"
                    "Upgrade: websocket\r\n"
                    "Connection: Upgrade\r\n"
                    "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n"
                    "Sec-WebSocket-Protocol: chat\r\n"
                    "Sec-WebSocket-Extensions: permessage-deflate; "
                    "server_no_context_takeover; client_no_context_takeover; "
                    "server_max_window_bits=15\r\n"
                    "\r\n"));
    EXPECT_TRUE(handshake.compression() == (ruvia::websocket_compression{.enabled_ = true, .server_max_window_bits_ = 15}));
    EXPECT_EQ(handshake.subprotocol(), "chat");
}

TEST(Ruvia, ws_server_handshake_negotiates_directional_context_takeover_independently) {
    const auto request = parse_request(
        "GET /ws HTTP/1.1\r\n"
        "Host: example.test\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Extensions: permessage-deflate; client_no_context_takeover\r\n"
        "\r\n");
    const auto handshake = ruvia::prepare_http1_websocket_handshake(request, {.deflate_ = {.enabled_ = true, .context_takeover_ = true}});
    EXPECT_TRUE(handshake.compression().enabled_);
    EXPECT_TRUE(!handshake.compression().server_no_context_takeover_);
    EXPECT_TRUE(handshake.compression().client_no_context_takeover_);
}

TEST(Ruvia, ws_handshake_copies_application_headers_and_preserves_multiple_cookies) {
    const auto request = parse_request(valid_handshake());
    std::string cookie = "sid=0123456789abcdef; HttpOnly";
    const std::array fields_value{ruvia::http_header_view("Set-Cookie", cookie), ruvia::http_header_view("Set-Cookie", "theme=dark"), ruvia::http_header_view("X-Request-Id", "request-1"), ruvia::http_header_view("Alt-Svc", "h3=\":443\"; ma=86400")};
    const auto handshake = ruvia::prepare_http1_websocket_handshake(request, {.response_headers_ = fields_value});
    cookie.assign(cookie.size(), 'x');
    std::string response;
    handshake.for_each_response_part([&](std::string_view part) {
        response.append(part);
    });
    EXPECT_TRUE((response.find("set-cookie: sid=0123456789abcdef; HttpOnly\r\n") != std::string_view::npos));
    EXPECT_TRUE((response.find("set-cookie: theme=dark\r\n") != std::string_view::npos));
    EXPECT_TRUE((response.find("x-request-id: request-1\r\n") != std::string_view::npos));
    EXPECT_TRUE((response.find("alt-svc: h3=\":443\"; ma=86400\r\n") != std::string_view::npos));
    EXPECT_TRUE(response.ends_with("\r\n\r\n"));
}

TEST(Ruvia, ws_handshake_rejects_application_framing_and_invalid_fields) {
    const auto request = parse_request(valid_handshake());
    for (const auto name : {"Connection", "Upgrade", "Content-Length", "Transfer-Encoding", "Sec-WebSocket-Accept", "Sec-WebSocket-Protocol", "TE", "Trailer", "bad name"}) {
        const std::array fields_value{ruvia::http_header_view(name, "value")};
        bool rejected = false;
        try {
            (void)ruvia::prepare_http1_websocket_handshake(request, {.response_headers_ = fields_value});
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        EXPECT_TRUE(rejected);
    }
    const std::array fields_value{ruvia::http_header_view("Set-Cookie", "sid=a\r\nInjected: value")};
    bool rejected = false;
    try {
        (void)ruvia::prepare_http1_websocket_handshake(request, {.response_headers_ = fields_value});
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    EXPECT_TRUE(rejected);
}

TEST(Ruvia, ws_handshake_budget_covers_status_line_and_final_empty_line) {
    const auto request = parse_request(valid_handshake());
    const auto serialize = [](const ruvia::http1_websocket_handshake_plan& handshake) {
        std::string response;
        handshake.for_each_response_part([&](std::string_view part) {
            response.append(part);
        });
        return response;
    };
    const auto base_size = serialize(ruvia::prepare_http1_websocket_handshake(request, {})).size();
    // "x: " + value + CRLF fills the head to exactly max_http_header_bytes.
    const std::string largest(ruvia::max_http_header_bytes - base_size - 5, 'a');
    const std::array fitting{ruvia::http_header_view("x", largest)};
    EXPECT_EQ(serialize(ruvia::prepare_http1_websocket_handshake(request, {.response_headers_ = fitting})).size(), ruvia::max_http_header_bytes);
    const std::string oversized = largest + 'a';
    const std::array too_large{ruvia::http_header_view("x", oversized)};
    bool rejected = false;
    try {
        (void)ruvia::prepare_http1_websocket_handshake(request, {.response_headers_ = too_large});
    } catch (const std::length_error&) {
        rejected = true;
    }
    EXPECT_TRUE(rejected);
}

TEST(Ruvia, ws_handshake_application_values_are_valid_for_both_http_versions) {
    const auto request = parse_request(valid_handshake());
    for (const auto value : {" leading", "trailing ", "\tleading", "trailing\t"}) {
        const std::array headers{ruvia::http_header_view("X-Test", value)};
        bool rejected = false;
        try {
            (void)ruvia::prepare_http1_websocket_handshake(request, {.response_headers_ = headers});
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        EXPECT_TRUE(rejected);
    }
    const std::array headers{ruvia::http_header_view("X-Test", "")};
    const auto handshake = ruvia::prepare_http1_websocket_handshake(request, {.response_headers_ = headers});
    std::string response;
    handshake.for_each_response_part([&](std::string_view part) {
        response.append(part);
    });
    EXPECT_TRUE((response.find("x-test: \r\n") != std::string_view::npos));
}

namespace {

template <typename subprotocols_type>
concept ws_server_handshake_accepts_subprotocols = requires(subprotocols_type&& subprotocols) { ruvia::websocket_server_handshake_options{.supported_subprotocols_ = std::forward<subprotocols_type>(subprotocols)}; };

template <typename subprotocols_type>
concept ws_handshake_validation_accepts_subprotocols = requires(subprotocols_type&& subprotocols) { ruvia::websocket_handshake_validation_options{.supported_subprotocols_ = std::forward<subprotocols_type>(subprotocols)}; };

static_assert(ws_server_handshake_accepts_subprotocols<const std::vector<std::string_view>&>);
static_assert(!ws_server_handshake_accepts_subprotocols<std::vector<std::string_view>>);
static_assert(!ws_server_handshake_accepts_subprotocols<std::array<std::string_view, 1>>);
static_assert(ws_handshake_validation_accepts_subprotocols<const std::vector<std::string_view>&>);
static_assert(!ws_handshake_validation_accepts_subprotocols<std::vector<std::string_view>>);
static_assert(!ws_handshake_validation_accepts_subprotocols<std::array<std::string_view, 1>>);

template <typename protocol_type>
concept ws_subprotocol_set_accepts_append = requires(ruvia::websocket_subprotocol_set& set, protocol_type&& protocol) { set.append(std::forward<protocol_type>(protocol)); };

template <typename list_type>
concept ws_subprotocol_set_accepts_append_list = requires(ruvia::websocket_subprotocol_set& set, list_type&& list) { set.append_list(std::forward<list_type>(list)); };

template <typename list_type>
concept ws_subprotocol_set_accepts_append_offered_list = requires(ruvia::websocket_subprotocol_set& set, list_type&& list) { set.append_offered_list(std::forward<list_type>(list)); };

static_assert(ws_subprotocol_set_accepts_append<const std::string&>);
static_assert(!ws_subprotocol_set_accepts_append<std::string>);
static_assert(ws_subprotocol_set_accepts_append_list<const std::string&>);
static_assert(!ws_subprotocol_set_accepts_append_list<std::string>);
static_assert(ws_subprotocol_set_accepts_append_offered_list<const std::string&>);
static_assert(!ws_subprotocol_set_accepts_append_offered_list<std::string>);

constexpr std::array<std::uint8_t, 16> nonce{'t', 'h', 'e', ' ', 's', 'a', 'm', 'p', 'l', 'e', ' ', 'n', 'o', 'n', 'c', 'e'};

constexpr std::string_view accept = "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=";

// What a client holds across one opening handshake: the encoded key, the
// negotiation and the application headers it offers.
class client_handshake final {
public:
    explicit client_handshake(std::span<const ruvia::http_header_view> headers = {}, std::span<const std::string_view> protocols = {}, ruvia::websocket_client_deflate_offer deflate = {}) :
        negotiation_({.subprotocols_ = protocols, .deflate_ = deflate}) {
        ruvia::validate_websocket_client_handshake_headers(headers);
        (void)ruvia::base64_encode(key_, ruvia::as_bytes(nonce));
        for (const auto header : headers) {
            headers_.emplace_back(header.name(), header.value());
        }
    }

    [[nodiscard]] std::variant<ruvia::prepared_http1_client_request, ruvia::http1_client_request_buffer_too_small, ruvia::http1_client_request_prepare_error> prepare(const ruvia::http_origin_view& origin, std::string_view target, std::span<char> buffer) const {
        std::vector<ruvia::http_header_view> views;
        for (const auto& header : headers_) {
            views.emplace_back(header.name(), header.value());
        }
        return ruvia::prepare_http1_websocket_client_request(origin, target, key_, negotiation_, views, buffer);
    }

    // The response parser takes a freshly prepared request's exchange state.
    [[nodiscard]] ruvia::http1_client_response_parser parser() const {
        std::array<char, 2048> buffer{};
        auto prepared = prepare(ruvia::http_origin_view::https({.host_ = "example.com"}), "/", buffer);
        if (prepared.index() != 0) {
            throw std::runtime_error("expected prepared handshake request");
        }
        return ruvia::http1_client_response_parser(std::get<0>(std::move(prepared)).take_exchange_state());
    }

    [[nodiscard]] ruvia::http1_parsed_client_response_head parse(std::string_view wire) const {
        auto response_parser = parser();
        auto result_value = response_parser.parse(wire);
        auto* parsed = result_value.get_if<ruvia::http1_parsed_client_response_head>();
        if (parsed == nullptr) {
            throw std::runtime_error("expected parsed response");
        }
        return std::move(*parsed);
    }

    [[nodiscard]] tl::expected<ruvia::websocket_client_negotiation_result_view, ruvia::websocket_client_handshake_error> validate(const ruvia::http1_parsed_client_response_head& response) const {
        return ruvia::validate_http1_websocket_client_response(key_, negotiation_, response);
    }

private:
    std::array<char, 24> key_{};
    ruvia::websocket_client_negotiation negotiation_;
    std::vector<ruvia::http_header> headers_;
};

template <typename head_type>
concept ws_client_negotiation_accepts_response_head = requires(const ruvia::websocket_client_negotiation& negotiation, head_type&& head) {
    ruvia::validate_extended_connect_websocket_client_response(negotiation, std::forward<head_type>(head), ruvia::http_stream_end::keep_open);
};

static_assert(ws_client_negotiation_accepts_response_head<const ruvia::http_client_response_head&>);
static_assert(!ws_client_negotiation_accepts_response_head<ruvia::http_client_response_head>);

std::string valid_response(std::string_view extra = {}) {
    std::string wire =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Accept: ";
    wire += accept;
    wire += "\r\n";
    wire += extra;
    wire += "\r\n";
    return wire;
}

bool rejects_configuration(std::span<const ruvia::http_header_view> headers = {}, std::span<const std::string_view> protocols = {}) {
    try {
        const client_handshake handshake(headers, protocols);
        (void)handshake;
        return false;
    } catch (const std::invalid_argument&) {
        return true;
    }
}

}  // namespace

TEST(Ruvia, http1_websocket_upgrade_does_not_take_a_protocol_version_suffix) {
    const auto with_upgrade_version = [](std::string wire) {
        constexpr std::string_view upgrade = "Upgrade: websocket";
        wire.insert(wire.find(upgrade) + upgrade.size(), "/13");
        return wire;
    };
    const auto request = with_upgrade_version(std::string(valid_handshake()));
    EXPECT_TRUE(rejects_request(request));

    // Generic HTTP can offer a versioned protocol; the WebSocket validator
    // must still reject it after the matching HTTP exchange accepts the 101.
    constexpr std::array fields{
        ruvia::http_header_view{"Connection", "Upgrade"},
        ruvia::http_header_view{"Upgrade", "websocket/13"},
    };
    std::array<char, 1024> buffer{};
    const auto origin = ruvia::http_origin_view::https({.host_ = "example.com"});
    auto preparation = ruvia::prepare_http1_client_request(origin, {.method_ = "GET", .target_ = "/", .headers_ = fields}, buffer);
    auto* prepared = std::get_if<ruvia::prepared_http1_client_request>(&preparation);
    ASSERT_NE(prepared, nullptr);
    ruvia::http1_client_response_parser parser(std::move(*prepared).take_exchange_state());
    const auto response_wire = with_upgrade_version(valid_response());
    const auto response = parser.parse(response_wire);
    const auto* head = response.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_NE(head, nullptr);
    const client_handshake handshake;
    const auto result = handshake.validate(*head);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ruvia::websocket_client_handshake_error::upgrade);
}

TEST(Ruvia, ws_rfc7692_single_element_decodes_quoted_digits_and_distinguishes_valueless_offers) {
    const auto params = ruvia::parse_permessage_deflate_params(" \tPerMessage-Deflate ; server_max_window_bits = \"1\\5\" ; client_max_window_bits \t");
    ASSERT_TRUE(params);
    EXPECT_EQ(params->server_max_window_bits_, 15);
    EXPECT_TRUE(params->client_max_window_bits_present_);
    EXPECT_FALSE(params->client_max_window_bits_);
    for (const auto element : {"permessage-deflate; server_max_window_bits=\"\\08\"", "permessage-deflate; client_max_window_bits=16", "permessage-deflate; client_max_window_bits; CLIENT_MAX_WINDOW_BITS=9", "permessage-deflate; server_no_context_takeover=1", "permessage-deflate, x-test"}) {
        SCOPED_TRACE(element);
        EXPECT_FALSE(ruvia::parse_permessage_deflate_params(element));
    }
}

TEST(Ruvia, ws_deflate_offer_rejection_does_not_skip_remaining_extension_syntax) {
    std::string wire(valid_handshake());
    wire.resize(wire.size() - 2);
    wire.append("Sec-WebSocket-Extensions: permessage-deflate; server_max_window_bits=\"008\"; server_no_context_takeover, permessage-deflate; server_max_window_bits=\"\\8\"\r\n\r\n");
    ASSERT_TRUE(accepts_request(wire));
    const auto request = parse_request(wire);
    const auto plan = ruvia::prepare_http1_websocket_handshake(request, {.deflate_ = {.context_takeover_ = true}});
    EXPECT_EQ(plan.compression(), (ruvia::websocket_compression{.enabled_ = true, .server_no_context_takeover_ = false, .client_no_context_takeover_ = false, .server_max_window_bits_ = 8}));

    wire.insert(wire.size() - 4, ", x-test; bad=\"abc def\"");
    EXPECT_TRUE(rejects_request(wire));
}

TEST(Ruvia, ws_rfc7692_server_preserves_offer_order_across_extension_fields) {
    // Both offers are valid, but their takeover and window preferences differ.
    // Ruvia selects the first acceptable offer without merging the alternatives.
    constexpr std::string_view first = "permessage-deflate; server_no_context_takeover; server_max_window_bits=10";
    constexpr std::string_view second = "permessage-deflate; client_no_context_takeover; server_max_window_bits=13";
    const client_handshake client({}, {}, {.compression_ = {.enabled_ = true, .server_no_context_takeover_ = false, .client_no_context_takeover_ = false}, .offer_client_max_window_bits_ = false});
    for (const bool reverse_order : {false, true}) {
        const auto preferred = reverse_order ? second : first;
        const auto fallback = reverse_order ? first : second;
        const ruvia::websocket_compression expected{
            .enabled_ = true,
            .server_no_context_takeover_ = !reverse_order,
            .client_no_context_takeover_ = reverse_order,
            .server_max_window_bits_ = reverse_order ? 13 : 10,
        };
        for (const std::string_view separator : {", ", "\r\nSec-WebSocket-Extensions: "}) {
            std::string wire_request(valid_handshake());
            wire_request.resize(wire_request.size() - 2);
            // A valid extension list may contain a deflate offer whose window is unsupported.
            wire_request.append("Sec-WebSocket-Extensions: permessage-deflate; server_max_window_bits=7, ").append(preferred).append(separator).append(fallback).append("\r\n\r\n");
            SCOPED_TRACE(wire_request);
            ASSERT_TRUE(accepts_request(wire_request));
            const auto request = parse_request(wire_request);
            const auto handshake = ruvia::prepare_http1_websocket_handshake(request, {.deflate_ = {.context_takeover_ = true}});
            EXPECT_EQ(handshake.compression(), expected);

            std::string wire_response;
            handshake.for_each_response_part([&](std::string_view part) {
                wire_response.append(part);
            });
            const auto response = client.parse(wire_response);
            const auto result = client.validate(response);
            ASSERT_TRUE(result.has_value());
            EXPECT_EQ(result->compression_, expected);
        }
    }
}

TEST(Ruvia, ws_rfc7692_client_accepts_smaller_server_window_with_asymmetric_takeover) {
    const client_handshake client({}, {}, {.compression_ = {
                                               .enabled_ = true,
                                               .server_no_context_takeover_ = true,
                                               .client_no_context_takeover_ = false,
                                               .server_max_window_bits_ = 13,
                                           }});
    // The server can reduce its own window below the offered ceiling and
    // independently pick a window for the client, whose offer left it open.
    const auto wire = valid_response(
        "Sec-WebSocket-Extensions: permessage-deflate; server_no_context_takeover; "
        "server_max_window_bits=11; client_max_window_bits=12\r\n");
    const auto response = client.parse(wire);
    const auto result = client.validate(response);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->compression_, (ruvia::websocket_compression{
                                        .enabled_ = true,
                                        .server_no_context_takeover_ = true,
                                        .client_no_context_takeover_ = false,
                                        .server_max_window_bits_ = 11,
                                        .client_max_window_bits_ = 12,
                                    }));
}

TEST(Ruvia, websocket_client_handshake_prepares_rfc_request) {
    const std::array protocols{std::string_view{"Redfish"}, std::string_view{"mqtt"}};
    const std::array headers{ruvia::http_header_view{"X-Trace", "one"}, ruvia::http_header_view{"User-Agent", "RuviaTest/1"}};
    const client_handshake handshake(headers, protocols);
    std::array<char, 2048> buffer{};
    const auto prepared = handshake.prepare(ruvia::http_origin_view::https({.host_ = "example.com"}), "/chat", buffer);
    const auto* prepared_req = std::get_if<ruvia::prepared_http1_client_request>(&prepared);
    EXPECT_TRUE(prepared_req != nullptr);
    const std::string wire(prepared_req->head());
    EXPECT_TRUE(wire.find("GET /chat HTTP/1.1\r\n") == 0);
    EXPECT_TRUE(wire.find("Host: example.com\r\n") != std::string::npos);
    EXPECT_TRUE(wire.find("Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n") != std::string::npos);
    EXPECT_TRUE(wire.find("sec-websocket-version: 13\r\n") != std::string::npos);
    EXPECT_TRUE(wire.find("sec-websocket-protocol: Redfish, mqtt\r\n") != std::string::npos);
    EXPECT_TRUE(wire.find("User-Agent: RuviaTest/1\r\n") != std::string::npos);
    EXPECT_TRUE(wire.find("X-Trace: one\r\n") != std::string::npos);
}

TEST(Ruvia, ws_subprotocol_selection_uses_server_order_across_request_lines) {
    constexpr std::array offered{std::string_view{"Redfish"}, std::string_view{"mqtt"}};
    constexpr std::array supported{std::string_view{"redfish"}, std::string_view{"mqtt"}, std::string_view{"Redfish"}};
    const client_handshake client({}, offered);
    const auto parsed = parse_http1_request_message(
        "GET /ws HTTP/1.1\r\n"
        "Host: example.test\r\n"
        "Connection: Upgrade\r\n"
        "Upgrade: websocket\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Protocol: Redfish\r\n"
        "sec-websocket-protocol: mqtt\r\n"
        "\r\n");
    ASSERT_TRUE(parsed.head_ready());
    const auto& request = parsed.state_.request();
    ASSERT_TRUE(validate_http1_websocket_handshake(request, parsed.state_.body_plan(),
        {.supported_subprotocols_ = supported, .require_subprotocol_ = true})
            .has_value());

    const auto check_selection = [&](std::span<const std::string_view> preferences, std::string_view expected) {
        const auto plan = ruvia::prepare_http1_websocket_handshake(request, {.supported_subprotocols_ = preferences});
        EXPECT_EQ(plan.subprotocol(), expected);
        std::string wire;
        plan.for_each_response_part([&](std::string_view part) {
            wire.append(part);
        });
        const auto response = client.parse(wire);
        const auto result = client.validate(response);
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(result->selected_subprotocol_, expected);
    };
    check_selection(supported, "mqtt");
    check_selection(std::span(supported).last<1>(), "Redfish");
    check_selection(std::span(supported).first<1>(), "");
    constexpr std::array repeated{std::string_view{"mqtt"}, std::string_view{"mqtt"}};
    constexpr std::array malformed{std::string_view{"mqtt"}, std::string_view{"bad token"}};
    check_selection(repeated, "");
    check_selection(malformed, "");
}

TEST(Ruvia, websocket_client_handshake_matches_subprotocol_case_exactly) {
    const std::array protocols{std::string_view{"chat"}, std::string_view{"Chat"}};
    const client_handshake handshake({}, protocols);
    const auto response = handshake.parse(valid_response("Sec-WebSocket-Protocol: Chat\r\n"));
    const auto result_value = handshake.validate(response);
    EXPECT_TRUE(result_value.has_value());
    if (result_value) {
        EXPECT_EQ(result_value->selected_subprotocol_, std::string_view("Chat"));
    }
}

TEST(Ruvia, websocket_client_handshake_rejects_unoffered_or_duplicate_protocol) {
    const std::array protocols{std::string_view{"chat"}};
    const client_handshake handshake({}, protocols);
    for (const auto response_protocol : {std::string_view{"Chat"}, std::string_view{"chat"}}) {
        const std::string extra = response_protocol == "chat"
            ? "Sec-WebSocket-Protocol: chat\r\nSec-WebSocket-Protocol: chat\r\n"
            : "Sec-WebSocket-Protocol: Chat\r\n";
        const auto response = handshake.parse(valid_response(extra));
        const auto result_value = handshake.validate(response);
        EXPECT_FALSE(result_value.has_value());
        if (!result_value) {
            EXPECT_TRUE(result_value.error() == ruvia::websocket_client_handshake_error::subprotocol);
        }
    }
}

TEST(Ruvia, websocket_client_handshake_rejects_bad_accept_and_extensions) {
    const client_handshake handshake;
    const auto bad = handshake.parse(
        "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Accept: wrong\r\n\r\n");
    EXPECT_TRUE(bad.plan().protocol_upgrade());
    const auto bad_result = handshake.validate(bad);
    EXPECT_FALSE(bad_result.has_value());
    if (!bad_result) {
        EXPECT_TRUE(bad_result.error() == ruvia::websocket_client_handshake_error::accept);
    }

    const auto duplicate = handshake.parse(valid_response("Sec-WebSocket-Accept: " + std::string(accept) + "\r\n"));
    const auto duplicate_result = handshake.validate(duplicate);
    EXPECT_FALSE(duplicate_result.has_value());
    if (!duplicate_result) {
        EXPECT_TRUE(duplicate_result.error() == ruvia::websocket_client_handshake_error::accept);
    }

    const auto response = handshake.parse(valid_response("Sec-WebSocket-Extensions: permessage-deflate\r\n"));
    const auto extension_result = handshake.validate(response);
    EXPECT_FALSE(extension_result.has_value());
    if (!extension_result) {
        EXPECT_TRUE(extension_result.error() == ruvia::websocket_client_handshake_error::extensions);
    }
}

TEST(Ruvia, websocket_client_handshake_parser_accepts_informational_before_upgrade) {
    const client_handshake handshake;
    auto parser = handshake.parser();
    auto informational = parser.parse("HTTP/1.1 103 Early Hints\r\n\r\n");
    EXPECT_TRUE(informational.holds<ruvia::http1_parsed_client_response_head>());
    if (const auto* parsed = informational.get_if<ruvia::http1_parsed_client_response_head>()) {
        EXPECT_TRUE(parsed->plan().informational());
    }
    auto final = parser.parse(valid_response());
    EXPECT_TRUE(final.holds<ruvia::http1_parsed_client_response_head>());
    if (const auto* parsed = final.get_if<ruvia::http1_parsed_client_response_head>()) {
        const auto result_value = handshake.validate(*parsed);
        EXPECT_TRUE(result_value.has_value());
    }
}

TEST(Ruvia, websocket_client_handshake_rejects_invalid_configuration_and_reserved_headers) {
    const std::array bad_space{ruvia::http_header_view{"X-Test", "bad value\r\n"}};
    const std::array bad_comma{ruvia::http_header_view{"X-Test", "bad,\r\nvalue"}};
    const std::array reserved{ruvia::http_header_view{"Host", "evil.example"}};
    const std::array transfer_encoding{ruvia::http_header_view{"Transfer-Encoding", "chunked"}};
    const std::array bad_user_agent{ruvia::http_header_view{"User-Agent", "bad\r\nagent"}};
    const std::array trailer{ruvia::http_header_view{"Trailer", "X-End"}};
    const std::array expect{ruvia::http_header_view{"Expect", "100-continue"}};
    const std::array pseudo{ruvia::http_header_view{":authority", "evil.example"}};
    const std::array extensions{ruvia::http_header_view{"Sec-WebSocket-Extensions", "permessage-deflate"}};
    const std::array duplicate{std::string_view{"chat"}, std::string_view{"chat"}};
    const std::array empty{std::string_view{""}};
    const std::array bad_token{std::string_view{"bad token"}};
    const std::array comma_token{std::string_view{"chat,superchat"}};
    EXPECT_TRUE(rejects_configuration(bad_space));
    EXPECT_TRUE(rejects_configuration(bad_comma));
    EXPECT_TRUE(rejects_configuration(reserved));
    EXPECT_TRUE(rejects_configuration(transfer_encoding));
    EXPECT_TRUE(rejects_configuration(trailer));
    EXPECT_TRUE(rejects_configuration(expect));
    EXPECT_TRUE(rejects_configuration(pseudo));
    EXPECT_TRUE(rejects_configuration(extensions));
    EXPECT_TRUE(rejects_configuration({}, duplicate));
    EXPECT_TRUE(rejects_configuration({}, empty));
    EXPECT_TRUE(rejects_configuration({}, bad_token));
    EXPECT_TRUE(rejects_configuration({}, comma_token));
    EXPECT_TRUE(rejects_configuration(bad_user_agent));
}

namespace {
template <typename fields_type>
concept accepts_negotiation_fields = requires(const ruvia::websocket_client_negotiation& client, fields_type&& fields) {
    client.validate_fields(std::forward<fields_type>(fields));
};

static_assert(accepts_negotiation_fields<std::span<const ruvia::http_header>>);
static_assert(accepts_negotiation_fields<const std::vector<ruvia::http_header>&>);
static_assert(!accepts_negotiation_fields<std::vector<ruvia::http_header>>);
static_assert(!accepts_negotiation_fields<const std::initializer_list<ruvia::http_header>&>);
static_assert(!accepts_negotiation_fields<std::initializer_list<ruvia::http_header>>);

template <typename field_type>
concept accepts_braced_negotiation_fields = requires(const ruvia::websocket_client_negotiation& client, const field_type& field) {
    client.validate_fields({field});
};

static_assert(!accepts_braced_negotiation_fields<ruvia::http_header>);

void add(std::vector<ruvia::http_header>& head, std::string_view name, std::string_view value) {
    head.emplace_back(name, value);
}

}  // namespace

TEST(Ruvia, websocket_client_negotiation_owns_a_long_subprotocol_offer) {
    const auto negotiation = [] {
        const std::string first(180, 'a');
        const std::string second(120, 'b');
        const std::array protocols{std::string_view(first), std::string_view(second)};
        return ruvia::websocket_client_negotiation({.subprotocols_ = protocols});
    }();

    const auto offered = ruvia::find_first_http_header(negotiation.request_fields(), "sec-websocket-protocol");
    ASSERT_TRUE(offered.has_value());
    EXPECT_EQ(*offered, std::string(180, 'a') + ", " + std::string(120, 'b'));

    const std::string selected(120, 'b');
    const std::array response{ruvia::http_header("sec-websocket-protocol", selected)};
    const auto result = negotiation.validate_fields(response);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->selected_subprotocol_, selected);
}

TEST(Ruvia, websocket_client_negotiation_rejects_duplicate_unknown_or_unoffered_selection) {
    ruvia::websocket_client_negotiation client({.deflate_ = {.compression_ = {.enabled_ = true, .server_max_window_bits_ = 10}, .offer_client_max_window_bits_ = false}});
    for (auto extension : std::array{"permessage-deflate", "permessage-deflate; server_no_context_takeover; server_max_window_bits=11", "permessage-deflate; server_no_context_takeover; server_max_window_bits=10; client_max_window_bits=9", "permessage-deflate; server_no_context_takeover; server_max_window_bits=10; unknown", "permessage-deflate; server_no_context_takeover; server_max_window_bits=10; server_max_window_bits=10"}) {
        std::vector<ruvia::http_header> head;

        add(head, "sec-websocket-extensions", extension);
        EXPECT_FALSE(client.validate_fields(head).has_value());
    }
    // A server may add its own window bound without an offer.
    ruvia::websocket_client_negotiation no_server_window_client({.deflate_ = {.compression_ = {.enabled_ = true, .server_no_context_takeover_ = false, .client_no_context_takeover_ = false}}});
    {
        std::vector<ruvia::http_header> head;

        add(head, "sec-websocket-extensions", "permessage-deflate; server_max_window_bits=10");
        EXPECT_TRUE(no_server_window_client.validate_fields(head).has_value());
    }
    // The server may select a larger client window than the offered hint, or
    // none, but the client still never compresses with more than it offered.
    ruvia::websocket_client_negotiation limited_client_window({.deflate_ = {.compression_ = {.enabled_ = true, .server_no_context_takeover_ = false, .client_no_context_takeover_ = false, .client_max_window_bits_ = 9}}});
    for (auto extension : std::array{"permessage-deflate; client_max_window_bits=10", "permessage-deflate"}) {
        std::vector<ruvia::http_header> head;

        add(head, "sec-websocket-extensions", extension);
        auto accepted = limited_client_window.validate_fields(head);
        EXPECT_TRUE(accepted.has_value());
        if (accepted) {
            EXPECT_EQ(accepted->compression_.client_max_window_bits_.value_or(15), 9);
        }
    }
    {
        std::vector<ruvia::http_header> head;

        add(head, "sec-websocket-extensions", "permessage-deflate; client_max_window_bits=8");
        auto accepted = limited_client_window.validate_fields(head);
        EXPECT_TRUE(accepted.has_value());
        if (accepted) {
            EXPECT_EQ(accepted->compression_.client_max_window_bits_.value_or(15), 8);
        }
    }
    // A client takeover preference in an offer is a hint.
    ruvia::websocket_client_negotiation require_client_no_takeover({.deflate_ = {.compression_ = {.enabled_ = true, .server_no_context_takeover_ = false, .client_no_context_takeover_ = true}}});
    {
        std::vector<ruvia::http_header> head;

        add(head, "sec-websocket-extensions", "permessage-deflate");
        auto accepted = require_client_no_takeover.validate_fields(head);
        ASSERT_TRUE(accepted.has_value());
        EXPECT_TRUE(accepted->compression_.client_no_context_takeover_);
    }
    std::vector<ruvia::http_header> head;

    add(head, "sec-websocket-protocol", "unoffered");
    EXPECT_FALSE(client.validate_fields(head).has_value());
}
TEST(Ruvia, websocket_client_negotiation_supports_multiline_and_comma_extensions_while_rejecting_duplicates) {
    ruvia::websocket_client_negotiation client({.deflate_ = {.compression_ = {.enabled_ = true, .server_no_context_takeover_ = false, .server_max_window_bits_ = 12}}});

    // Multi-line Sec-WebSocket-Extensions with empty/comma lines per RFC 6455 §9.1 / RFC 9110 §5.3.
    {
        std::vector<ruvia::http_header> head;
        add(head, "sec-websocket-extensions", ",");
        add(head, "sec-websocket-extensions", " , permessage-deflate; server_max_window_bits=10 , ");
        auto accepted = client.validate_fields(head);
        ASSERT_TRUE(accepted.has_value());
        EXPECT_TRUE(accepted->compression_.enabled_);
        EXPECT_EQ(accepted->compression_.server_max_window_bits_, std::optional<int>(10));
    }

    // Duplicate permessage-deflate across multiple header lines is rejected.
    {
        std::vector<ruvia::http_header> head;
        add(head, "sec-websocket-extensions", "permessage-deflate; server_max_window_bits=10");
        add(head, "sec-websocket-extensions", "permessage-deflate; server_max_window_bits=10");
        auto rejected = client.validate_fields(head);
        ASSERT_FALSE(rejected.has_value());
        EXPECT_EQ(rejected.error(), ruvia::websocket_client_handshake_error::extensions);
    }

    // Duplicate permessage-deflate in a single comma-separated line is rejected.
    {
        std::vector<ruvia::http_header> head;
        add(head, "sec-websocket-extensions", "permessage-deflate; server_max_window_bits=10, permessage-deflate; server_max_window_bits=10");
        auto rejected = client.validate_fields(head);
        ASSERT_FALSE(rejected.has_value());
        EXPECT_EQ(rejected.error(), ruvia::websocket_client_handshake_error::extensions);
    }

    // Unknown extension on a second header line or comma-separated item is rejected.
    {
        std::vector<ruvia::http_header> head;
        add(head, "sec-websocket-extensions", "permessage-deflate; server_max_window_bits=10");
        add(head, "sec-websocket-extensions", "x-unknown-ext");
        auto rejected = client.validate_fields(head);
        ASSERT_FALSE(rejected.has_value());
        EXPECT_EQ(rejected.error(), ruvia::websocket_client_handshake_error::extensions);
    }
    {
        std::vector<ruvia::http_header> head;
        add(head, "sec-websocket-extensions", "permessage-deflate; server_max_window_bits=10, x-unknown-ext");
        auto rejected = client.validate_fields(head);
        ASSERT_FALSE(rejected.has_value());
        EXPECT_EQ(rejected.error(), ruvia::websocket_client_handshake_error::extensions);
    }

    // Present but empty Sec-WebSocket-Extensions violates 1#extension.
    {
        std::vector<ruvia::http_header> head;
        add(head, "sec-websocket-extensions", " , ");
        auto rejected = client.validate_fields(head);
        ASSERT_FALSE(rejected.has_value());
        EXPECT_EQ(rejected.error(), ruvia::websocket_client_handshake_error::extensions);
    }
}

namespace {

template <typename fields_type>
concept ws_client_negotiation_accepts_fields = requires(const ruvia::websocket_client_negotiation& negotiation, fields_type&& fields) { negotiation.validate_fields(std::forward<fields_type>(fields)); };

static_assert(!ws_client_negotiation_accepts_fields<std::array<ruvia::http_header, 1>>);

using namespace ruvia;

using ruvia::test::ws::client;
using ruvia::test::ws::client_endpoint;
using ruvia::test::ws::drain;
using ruvia::test::ws::mask_source;
using ruvia::test::ws::window_probe_prefix;

struct server_endpoint final {
    explicit server_endpoint(websocket_protocol_options options) :
        input_(),
        protocol_(input_, [&] {
            options.message_limit_ = protocol_byte_limit::unlimited();
            return options;
        }()) {}

    http_io_buffer input_;
    websocket_protocol protocol_;
};

// A direction without context takeover produces the same wire bytes whether
// it borrows the shared codecs or owns a per-connection codec, and with the
// shared codecs the connection's resource never holds codec state.

void expect_eight_bit_window_output(websocket_protocol& sender, websocket_frame_masking masking) {
    // A wider-window deflater can encode the repeated block by referring
    // back 1024 bytes. A peer retaining just 256 bytes must still decode it.
    const auto prefix = window_probe_prefix(1024);
    auto payload = prefix + prefix;
    // Still compressible with a Huffman-only sender, which may otherwise
    // elect to send the whole message uncompressed.
    payload.append(1024, 'x');
    ASSERT_EQ(sender.submit_frame(websocket_opcode::binary, payload), websocket_frame_submit_status::accepted);
    http_io_buffer input;
    input.append(drain(sender));
    std::size_t pending = 0;
    const auto parsed = websocket_try_read_frame(input, pending, protocol_byte_limit::unlimited(), {.permessage_deflate_ = true, .masking_ = masking});
    const auto* frame = parsed.get_if<websocket_frame_view>();
    ASSERT_TRUE(frame && frame->compressed());

    std::string compressed(frame->text());
    compressed.append("\0\0\xff\xff", 4);
    std::string decoded(payload.size() + 1, '\0');
    z_stream stream{};
    ASSERT_EQ(inflateInit2(&stream, -8), Z_OK);
    stream.next_in = reinterpret_cast<Bytef*>(compressed.data());
    stream.avail_in = static_cast<uInt>(compressed.size());
    // A large output chunk lets zlib refer to earlier bytes of that chunk
    // without consulting its 256-byte history. Give it one byte at a time.
    std::size_t produced = 0;
    int status = Z_OK;
    while (produced < decoded.size() && status == Z_OK) {
        stream.next_out = reinterpret_cast<Bytef*>(decoded.data() + produced);
        stream.avail_out = 1;
        status = inflate(&stream, Z_NO_FLUSH);
        produced += 1 - stream.avail_out;
    }
    const auto remaining = stream.avail_in;
    EXPECT_EQ(inflateEnd(&stream), Z_OK);
    EXPECT_TRUE(status == Z_OK || status == Z_BUF_ERROR);
    EXPECT_EQ(remaining, 0U);
    EXPECT_EQ(std::string_view(decoded).substr(0, produced), payload);
}
}  // namespace

TEST(Ruvia, ws_public_close_code_rejects_wide_and_reserved_values_before_narrowing) {
    const auto rejects = [](auto input) {
        try {
            (void)websocket_close_code(input);
        } catch (const std::invalid_argument&) {
            return true;
        }
        return false;
    };
    const std::array<std::int64_t, 14> invalid_values{std::numeric_limits<std::int64_t>::min(), -64536, -1, 0, 999, 1004, 1005, 1006, 1015, 1016, 2999, 5000, 66536, std::numeric_limits<std::int64_t>::max()};
    for (const auto input : invalid_values) {
        EXPECT_TRUE(!websocket_close_code::try_from_value(input).has_value());
        EXPECT_TRUE(rejects(input));
    }
    const auto maximum = std::numeric_limits<std::uint64_t>::max();
    EXPECT_TRUE(!websocket_close_code::try_from_value(maximum).has_value());
    EXPECT_TRUE(rejects(maximum));
}

TEST(Ruvia, ws_public_checked_close_codes_preserve_wire_value_and_role_rules) {
    for (const std::uint64_t input : {1000u, 1003u, 1007u, 1014u, 3000u, 3999u, 4000u, 4999u, 1010u}) {
        mask_source source;
        http_io_buffer client_input;
        auto sender = client(client_input, source);
        http_io_buffer server_input;
        websocket_protocol receiver(server_input);
        const auto code = websocket_close_code(input);
        EXPECT_TRUE(sender.submit_close(code, "checked") == websocket_close_submit_status::accepted);
        server_input.append(drain(sender));
        const auto event = receiver.next_event();
        EXPECT_TRUE(event && event->close() && event->close()->close_code() == code);
        EXPECT_TRUE(event && event->close() && event->close()->reason() == "checked");
    }

    http_io_buffer server_input;
    websocket_protocol sender(server_input);
    EXPECT_TRUE(sender.submit_close(websocket_close_code(1010), {}) == websocket_close_submit_status::invalid_code);
    EXPECT_TRUE(sender.submit_frame(websocket_opcode::text, "still-open") == websocket_frame_submit_status::accepted);
    EXPECT_TRUE(sender.submit_close(websocket_close_status::normal_closure, std::string_view("\xff", 1)) == websocket_close_submit_status::invalid_reason);
    EXPECT_TRUE(sender.submit_close(websocket_close_status::normal_closure, std::string(124, 'x')) == websocket_close_submit_status::reason_too_large);
    const std::string reason(123, 'x');
    EXPECT_TRUE(sender.submit_close(websocket_close_status::normal_closure, reason) == websocket_close_submit_status::accepted);
    mask_source source;
    http_io_buffer client_input;
    auto receiver = client(client_input, source);
    client_input.append(drain(sender));
    const auto message = receiver.next_event();
    EXPECT_TRUE(message && message->message() && message->message()->text() == "still-open");
    const auto closed = receiver.next_event();
    EXPECT_TRUE(closed && closed->close() && closed->close()->close_code() == websocket_close_status::normal_closure);
    EXPECT_TRUE(closed && closed->close() && closed->close()->reason() == reason);
}

TEST(Ruvia, ws_server_acknowledges_client_extension_close_without_echoing_client_only_code) {
    mask_source masks;
    http_io_buffer client_input;
    auto client_side = client(client_input, masks);
    websocket_protocol server;

    // A client can report a required extension the server did not negotiate.
    ASSERT_EQ(client_side.submit_close(websocket_close_code(1010), "permessage-deflate"), websocket_close_submit_status::accepted);
    ASSERT_EQ(server.feed(drain(client_side)), websocket_feed_status::accepted);
    const auto request = server.next_event();
    ASSERT_TRUE(request && request->close());
    EXPECT_EQ(request->close()->close_code(), websocket_close_code(1010));
    EXPECT_EQ(request->close()->reason(), "permessage-deflate");

    // The server must acknowledge Close but does not use the client-only code.
    ASSERT_EQ(server.output_plan().frame_text(), std::string_view("\x88\x00", 2));
    EXPECT_EQ(server.output_plan().disposition(), websocket_transport_disposition::end_transport);
    ASSERT_EQ(client_side.feed(drain(server)), websocket_feed_status::accepted);
    server.commit_transport_end();
    const auto reply = client_side.next_event();
    ASSERT_TRUE(reply && reply->close());
    EXPECT_EQ(reply->close()->close_code(), std::nullopt);
    EXPECT_TRUE(reply->close()->reason().empty());
    EXPECT_EQ(client_side.liveness_mode(), websocket_liveness_mode::awaiting_peer_eof);
    client_side.notify_transport_eof();
    EXPECT_EQ(client_side.output_plan().disposition(), websocket_transport_disposition::end_transport);
}

TEST(Ruvia, ws_rfc7692_negotiated_windows_support_empty_and_fragmented_messages) {
    websocket_deflate_codecs shared;
    for (int server_window = 8; server_window <= 15; ++server_window) {
        const int client_window = 23 - server_window;
        SCOPED_TRACE(server_window);
        const client_handshake offer({}, {}, {.compression_ = {.enabled_ = true, .server_max_window_bits_ = server_window, .client_max_window_bits_ = client_window}});
        std::array<char, 2048> request_buffer{};
        const auto prepared = offer.prepare(http_origin_view::https({.host_ = "example.com"}), "/", request_buffer);
        ASSERT_TRUE(std::holds_alternative<prepared_http1_client_request>(prepared));
        const auto request = parse_request(std::get<prepared_http1_client_request>(prepared).head());
        const auto handshake = prepare_http1_websocket_handshake(request);
        std::string wire_response;
        handshake.for_each_response_part([&](std::string_view part) {
            wire_response.append(part);
        });
        const auto response = offer.parse(wire_response);
        const auto accepted = offer.validate(response);
        ASSERT_TRUE(accepted.has_value());
        const auto client_compression = accepted->compression_;
        ASSERT_EQ(handshake.compression().server_max_window_bits_, server_window);
        ASSERT_EQ(client_compression.server_max_window_bits_, server_window);
        // The server may omit the client's hint; only the sender applies it.
        ASSERT_EQ(client_compression.client_max_window_bits_, client_window);

        server_endpoint server({.compression_ = handshake.compression(), .shared_deflate_ = &shared});
        client_endpoint client(client_compression);
        const auto transfer_fragments = [](auto& sender, auto& receiver, std::string_view payload) {
            const std::array fragments{std::string_view{}, payload, std::string_view{}};
            for (std::size_t i = 0; i < fragments.size(); ++i) {
                const bool final = i + 1 == fragments.size();
                ASSERT_EQ(sender.protocol_.submit_frame(websocket_opcode::text, fragments[i], {.final_ = final}),
                    websocket_frame_submit_status::accepted);
                const auto wire = drain(sender.protocol_);
                ASSERT_FALSE(wire.empty());
                // Compressed text on the first frame only; continuations
                // have opcode zero, and FIN belongs only on the last frame.
                const auto expected_frame = (i == 0 ? 0x41U : 0U) | (final ? 0x80U : 0U);
                EXPECT_EQ(static_cast<unsigned char>(wire.front()), expected_frame);
                receiver.input_.append(wire);
                const auto event = receiver.protocol_.next_event();
                if (final) {
                    ASSERT_TRUE(event && event->message());
                    EXPECT_EQ(event->message()->text(), payload);
                } else {
                    EXPECT_FALSE(event);
                }
            }
        };
        const std::string payload(300, 'x');
        for (const auto text : {std::string_view{}, std::string_view(payload)}) {
            transfer_fragments(server, client, text);
            transfer_fragments(client, server, text);
        }
    }
}

TEST(Ruvia, ws_rfc7692_interleaved_senders_keep_separate_fragment_histories) {
    websocket_deflate_codecs shared;
    const websocket_compression compression{.enabled_ = true};
    websocket_protocol first({.compression_ = compression, .shared_deflate_ = &shared});
    websocket_protocol second({.compression_ = compression, .shared_deflate_ = &shared});
    const auto prefix = window_probe_prefix(1024);
    const auto other = std::string(prefix.rbegin(), prefix.rend());
    ASSERT_EQ(first.submit_frame(websocket_opcode::binary, prefix, {.final_ = false}), websocket_frame_submit_status::accepted);
    ASSERT_EQ(second.submit_frame(websocket_opcode::binary, other, {.final_ = false}), websocket_frame_submit_status::accepted);

    const auto finish = [&](websocket_protocol& sender, const std::string& part) {
        ASSERT_EQ(sender.submit_frame(websocket_opcode::binary, part), websocket_frame_submit_status::accepted);
        const auto wire = drain(sender);
        ASSERT_FALSE(wire.empty());
        EXPECT_EQ(static_cast<unsigned char>(wire.front()), 0x42U);
        client_endpoint peer(compression);
        peer.input_.append(wire);
        const auto event = peer.protocol_.next_event();
        ASSERT_TRUE(event && event->message());
        EXPECT_EQ(event->message()->text(), part + part);
    };
    finish(second, other);
    finish(first, prefix);

    // An independent message must decode without either sender's history.
    const auto payload = other + other;
    ASSERT_EQ(first.submit_frame(websocket_opcode::binary, payload), websocket_frame_submit_status::accepted);
    client_endpoint fresh(compression);
    fresh.input_.append(drain(first));
    const auto event = fresh.protocol_.next_event();
    ASSERT_TRUE(event && event->message());
    EXPECT_EQ(event->message()->text(), payload);
}

TEST(Ruvia, ws_rfc7692_server_negotiates_minimum_send_window_with_optional_client_bound) {
    websocket_deflate_codecs shared;
    for (const bool no_takeover : {false, true}) {
        SCOPED_TRACE(no_takeover);
        const client_handshake offer({}, {}, {.compression_ = {.enabled_ = true, .server_no_context_takeover_ = no_takeover, .client_no_context_takeover_ = false, .server_max_window_bits_ = 8}});
        std::array<char, 2048> request_buffer{};
        const auto prepared = offer.prepare(http_origin_view::https({.host_ = "example.com"}), "/", request_buffer);
        const auto* prepared_request = std::get_if<prepared_http1_client_request>(&prepared);
        ASSERT_NE(prepared_request, nullptr);
        EXPECT_NE(prepared_request->head().find("server_max_window_bits=8; client_max_window_bits\r\n"), std::string_view::npos);

        const auto request = parse_request(prepared_request->head());
        const auto handshake = prepare_http1_websocket_handshake(request, {.deflate_ = {.context_takeover_ = true}});
        std::string wire_response;
        handshake.for_each_response_part([&](std::string_view part) {
            wire_response.append(part);
        });
        EXPECT_NE(wire_response.find("server_max_window_bits=8\r\n"), std::string::npos);
        EXPECT_EQ(wire_response.find("client_max_window_bits"), std::string::npos);
        const auto response = offer.parse(wire_response);
        const auto accepted = offer.validate(response);
        ASSERT_TRUE(accepted.has_value());
        ASSERT_EQ(accepted->compression_,
            (websocket_compression{.enabled_ = true, .server_no_context_takeover_ = no_takeover, .client_no_context_takeover_ = false, .server_max_window_bits_ = 8}));

        server_endpoint server({.compression_ = handshake.compression(), .shared_deflate_ = &shared});
        expect_eight_bit_window_output(server.protocol_, websocket_frame_masking::unmasked);

        // With no client bound in the response, the opposite direction may
        // retain a dictionary larger than 16 KiB between messages.
        client_endpoint client(accepted->compression_);
        const auto probe = window_probe_prefix(1024);
        auto seed = probe;
        seed.append(20000 - seed.size(), 'x');
        for (const auto& payload : {std::string_view(seed), std::string_view(probe)}) {
            ASSERT_EQ(client.protocol_.submit_frame(websocket_opcode::binary, payload), websocket_frame_submit_status::accepted);
            const auto wire = drain(client.protocol_);
            if (payload.size() == probe.size()) {
                // This incompressible block can only shrink by referring to
                // the first message, at a distance of 20,000 bytes.
                ASSERT_LT(wire.size(), 128U);
            }
            ASSERT_EQ(server.protocol_.feed(wire), websocket_feed_status::accepted);
            const auto event = server.protocol_.next_event();
            ASSERT_TRUE(event && event->message());
            EXPECT_EQ(event->message()->text(), payload);
        }
    }
}

TEST(Ruvia, ws_rfc7692_client_uses_minimum_send_window_with_maximum_server_window) {
    struct window_selection final {
        std::optional<int> offered_client_window_;
        std::string_view response_;
    };
    const std::array selections{
        window_selection{std::nullopt, "permessage-deflate; server_max_window_bits=15; client_max_window_bits=8"},
        window_selection{15, "permessage-deflate; server_max_window_bits=15; client_max_window_bits=8"},
        window_selection{8, "permessage-deflate; server_max_window_bits=15; client_max_window_bits=15"},
        window_selection{8, "permessage-deflate; server_max_window_bits=15"}
    };
    for (const auto& [offered_client_window, response] : selections) {
        SCOPED_TRACE(response);
        const websocket_client_negotiation negotiation({.deflate_ = {.compression_ = {.enabled_ = true, .server_no_context_takeover_ = false, .client_no_context_takeover_ = false, .client_max_window_bits_ = offered_client_window}}});
        const std::array fields{http_header("sec-websocket-extensions", response)};
        const auto accepted = negotiation.validate_fields(fields);
        ASSERT_TRUE(accepted.has_value());
        ASSERT_EQ(accepted->compression_.server_max_window_bits_, 15);
        ASSERT_EQ(accepted->compression_.client_max_window_bits_, 8);

        client_endpoint client(accepted->compression_);
        expect_eight_bit_window_output(client.protocol_, websocket_frame_masking::masked);
    }
}

TEST(Ruvia, ws_rfc7692_takeover_is_directional_and_survives_uncompressed_messages) {
    const std::string server_pattern =
        "context-takeover-dictionary-seed-9876543210-context-takeover-dictionary-seed-9876543210-"
        "context-takeover-dictionary-seed-9876543210!";
    const std::string client_pattern(server_pattern.rbegin(), server_pattern.rend());
    const std::string plain(4096, 'z');
    websocket_deflate_codecs shared;
    for (const bool server_takeover : {false, true}) {
        SCOPED_TRACE(server_takeover);
        const websocket_compression offered{
            .enabled_ = true,
            .server_no_context_takeover_ = !server_takeover,
            .client_no_context_takeover_ = server_takeover,
            .server_max_window_bits_ = 10,
            .client_max_window_bits_ = 11,
        };
        const client_handshake offer({}, {}, {.compression_ = offered});
        std::array<char, 2048> request_buffer{};
        const auto prepared = offer.prepare(http_origin_view::https({.host_ = "example.com"}), "/", request_buffer);
        const auto* prepared_request = std::get_if<prepared_http1_client_request>(&prepared);
        ASSERT_NE(prepared_request, nullptr);
        const auto request = parse_request(prepared_request->head());
        const auto handshake = prepare_http1_websocket_handshake(request, {.deflate_ = {.context_takeover_ = true}});
        std::string wire_response;
        handshake.for_each_response_part([&](std::string_view part) {
            wire_response.append(part);
        });
        const auto response = offer.parse(wire_response);
        const auto accepted = offer.validate(response);
        ASSERT_TRUE(accepted.has_value());

        server_endpoint server({.compression_ = handshake.compression(), .shared_deflate_ = &shared});
        client_endpoint client(accepted->compression_);
        const auto transfer_compressed = [](auto& sender, auto& receiver, std::string_view payload, std::size_t& wire_size) {
            ASSERT_EQ(sender.protocol_.submit_frame(websocket_opcode::text, payload), websocket_frame_submit_status::accepted);
            const auto wire = drain(sender.protocol_);
            ASSERT_FALSE(wire.empty());
            EXPECT_EQ(static_cast<unsigned char>(wire.front()), 0xc1);
            wire_size = wire.size();
            receiver.input_.append(wire);
            const auto event = receiver.protocol_.next_event();
            ASSERT_TRUE(event && event->message());
            EXPECT_EQ(event->message()->text(), payload);
        };
        const auto transfer_plain = [&](auto& sender, auto& receiver) {
            const std::string_view payload(plain);
            const auto half = payload.size() / 2;
            ASSERT_EQ(sender.protocol_.submit_frame(websocket_opcode::text, payload.substr(0, half), {.final_ = false, .compress_ = false}), websocket_frame_submit_status::accepted);
            const auto first = drain(sender.protocol_);
            ASSERT_FALSE(first.empty());
            EXPECT_EQ(static_cast<unsigned char>(first.front()), 0x01);
            receiver.input_.append(first);
            EXPECT_FALSE(receiver.protocol_.next_event());

            // Compression is a message-level choice; the final continuation
            // stays uncompressed even with the default frame options.
            ASSERT_EQ(sender.protocol_.submit_frame(websocket_opcode::text, payload.substr(half)), websocket_frame_submit_status::accepted);
            const auto last = drain(sender.protocol_);
            ASSERT_FALSE(last.empty());
            EXPECT_EQ(static_cast<unsigned char>(last.front()), 0x80);
            receiver.input_.append(last);
            const auto event = receiver.protocol_.next_event();
            ASSERT_TRUE(event && event->message());
            EXPECT_EQ(event->message()->text(), payload);
        };
        const auto transfer_fallback = [](auto& sender, auto& receiver, bool unmasked) {
            constexpr std::string_view payload = "HELLO";
            ASSERT_EQ(sender.protocol_.submit_frame(websocket_opcode::text, websocket_borrowed_payload(payload)), websocket_frame_submit_status::accepted);
            if (unmasked) {
                EXPECT_EQ(sender.protocol_.output_plan().borrowed_payload_text().data(), payload.data());
            }
            const auto wire = drain(sender.protocol_);
            ASSERT_FALSE(wire.empty());
            EXPECT_EQ(static_cast<unsigned char>(wire.front()), 0x81);
            receiver.input_.append(wire);
            const auto event = receiver.protocol_.next_event();
            ASSERT_TRUE(event && event->message());
            EXPECT_EQ(event->message()->text(), payload);
        };
        std::size_t server_first = 0, client_first = 0, server_repeat = 0, client_repeat = 0;
        transfer_compressed(server, client, server_pattern, server_first);
        transfer_compressed(client, server, client_pattern, client_first);
        transfer_plain(server, client);
        transfer_plain(client, server);
        transfer_fallback(server, client, true);
        transfer_fallback(client, server, false);
        transfer_compressed(server, client, server_pattern, server_repeat);
        transfer_compressed(client, server, client_pattern, client_repeat);
        if (server_takeover) {
            EXPECT_LT(server_repeat, server_first);
            EXPECT_EQ(client_repeat, client_first);
        } else {
            EXPECT_EQ(server_repeat, server_first);
            EXPECT_LT(client_repeat, client_first);
        }
    }
}

TEST(Ruvia, ws_rfc7692_decodes_standard_wire_examples) {
    client_endpoint client({.enabled_ = true, .server_no_context_takeover_ = false});
    const auto receive = [&](std::string_view wire, std::string_view expected) {
        client.input_.append(wire);
        const auto event = client.protocol_.next_event();
        ASSERT_TRUE(event && event->message());
        EXPECT_EQ(event->message()->text(), expected);
    };
    // §7.2.3.1 splits the "Hello" compressed block across two frames.
    client.input_.append(std::string_view("\x41\x03\xf2\x48\xcd", 5));
    EXPECT_FALSE(client.protocol_.next_event());
    receive(std::string_view("\x80\x04\xc9\xc9\x07\x00", 6), "Hello");
    receive("\x81\x05World", "World");
    // §7.2.3.2 references "Hello" from the last compressed message.
    receive(std::string_view("\xc1\x05\xf2\x00\x11\x00\x00", 7), "Hello");
    // §7.2.3.3 has an 11-byte stored-block payload (errata report 8099).
    receive(std::string_view("\xc1\x0b\x00\x05\x00\xfa\xffHello\x00", 13), "Hello");
    // §7.2.3.4 terminates a DEFLATE stream before the empty block.
    receive(std::string_view("\xc1\x08\xf3\x48\xcd\xc9\xc9\x07\x00\x00", 10), "Hello");
    // §7.2.3.5 places an empty stored block between "He" and "llo".
    receive(std::string_view("\xc1\x0d\xf2\x48\x05\x00\x00\x00\xff\xff\xca\xc9\xc9\x07\x00", 15), "Hello");
}

TEST(Ruvia, ws_public_compression_accepts_final_blocks_and_preserves_required_history) {
    for (const bool no_takeover : {false, true}) {
        mask_source mask;
        http_io_buffer input;
        websocket_protocol receiver(input, {.compression_ = (websocket_compression{.enabled_ = true, .server_no_context_takeover_ = no_takeover}), .role_ = websocket_protocol_role::client, .mask_key_generator_ = &mask_source::generate, .mask_key_context_ = &mask});
        // RFC 7692 section 7.2.3.4: BFINAL=1, padding, then an empty block.
        input.append(std::string_view("\xc1\x08\xf3\x48\xcd\xc9\xc9\x07\x00\x00", 10));
        const auto first = receiver.next_event();
        EXPECT_TRUE(first && first->message() && first->message()->text() == "Hello");
        // Two terminated streams within one message share their LZ77 history
        // even when context takeover between messages is disabled.
        input.append(std::string_view("\xc1\x0c\xf3\x48\xcd\xc9\xc9\x07\x00\xf3\x00\x11\x00\x00", 14));
        const auto second = receiver.next_event();
        EXPECT_TRUE(second && second->message() && second->message()->text() == "HelloHello");
        input.append(std::string_view("\xc1\x01\x00", 3));
        const auto empty = receiver.next_event();
        EXPECT_TRUE(empty && empty->message() && empty->message()->text().empty());
        // This message refers back to the preceding message's dictionary.
        input.append(std::string_view("\xc1\x05\xf2\x00\x11\x00\x00", 7));
        const auto event = receiver.next_event();
        if (no_takeover) {
            EXPECT_TRUE(event && event->protocol_error() && event->protocol_error()->close_code() == websocket_close_code(1002));
        } else {
            EXPECT_TRUE(event && event->message() && event->message()->text() == "Hello");
        }
    }
}

TEST(Ruvia, ws_public_compression_rejects_incomplete_empty_block_headers) {
    for (const auto wire : {std::string_view("\xc1\x00", 2), std::string_view("\xc1\x02\x03\x00", 4)}) {
        mask_source mask;
        http_io_buffer input;
        websocket_protocol receiver(input, {.compression_ = (websocket_compression{.enabled_ = true}), .role_ = websocket_protocol_role::client, .mask_key_generator_ = &mask_source::generate, .mask_key_context_ = &mask});
        input.append(wire);
        const auto event = receiver.next_event();
        EXPECT_TRUE(event && event->protocol_error() && event->protocol_error()->close_code() == websocket_close_code(1002));
        EXPECT_TRUE(receiver.submit_frame(websocket_opcode::text, "after-error") == websocket_frame_submit_status::not_open);
    }
}

TEST(Ruvia, websocket_client_handshake_rejects_extra_upgrade_lines_and_tiny_frame_preserves_takeover_window) {
    const client_handshake handshake;
    const auto duplicate_upgrade = handshake.parse(valid_response("Upgrade: websocket\r\n"));
    const auto upgrade_result = handshake.validate(duplicate_upgrade);
    ASSERT_FALSE(upgrade_result.has_value());
    EXPECT_EQ(upgrade_result.error(), ruvia::websocket_client_handshake_error::upgrade);

    // Sending a <= 4-byte uncompressed whole frame between repetitive messages
    // must not wipe the sender's LZ77 context-takeover window.
    const websocket_compression takeover{.enabled_ = true, .server_no_context_takeover_ = false, .client_no_context_takeover_ = false};
    http_io_buffer server_in;
    http_io_buffer client_in;
    mask_source mask;
    websocket_protocol server(server_in, {.compression_ = takeover});
    websocket_protocol client(client_in, {.compression_ = takeover, .role_ = websocket_protocol_role::client, .mask_key_generator_ = &mask_source::generate, .mask_key_context_ = &mask});

    const std::string pattern =
        "context-takeover-dictionary-seed-9876543210-context-takeover-dictionary-seed-9876543210-"
        "context-takeover-dictionary-seed-9876543210!";
    ASSERT_EQ(server.submit_frame(websocket_opcode::text, pattern), websocket_frame_submit_status::accepted);
    const auto first_wire = drain(server);
    client_in.append(first_wire);
    const auto first_msg = client.next_event();
    ASSERT_TRUE(first_msg && first_msg->message() && first_msg->message()->text() == pattern);

    ASSERT_EQ(server.submit_frame(websocket_opcode::text, "ok"), websocket_frame_submit_status::accepted);
    client_in.append(drain(server));
    const auto tiny_msg = client.next_event();
    ASSERT_TRUE(tiny_msg && tiny_msg->message() && tiny_msg->message()->text() == "ok");

    ASSERT_EQ(server.submit_frame(websocket_opcode::text, pattern), websocket_frame_submit_status::accepted);
    const auto second_wire = drain(server);
    // Back-referencing the preserved sliding window makes the second frame
    // substantially smaller than the first compressed emission.
    EXPECT_LT(second_wire.size() + 20, first_wire.size());
    client_in.append(second_wire);
    const auto second_msg = client.next_event();
    ASSERT_TRUE(second_msg && second_msg->message() && second_msg->message()->text() == pattern);
}

TEST(Ruvia, websocket_extended_connect_rejects_connection_specific_response_fields) {
    // RFC 9113 section 8.2.2: these fields are forbidden in HTTP/2 responses.
    const client_handshake handshake;
    const ruvia::websocket_client_negotiation negotiation({});
    for (const auto& [name, value] : std::array<std::pair<std::string_view, std::string_view>, 6>{{
             {"connection", "keep-alive"},
             {"upgrade", "websocket"},
             {"keep-alive", "timeout=5"},
             {"proxy-connection", "keep-alive"},
             {"transfer-encoding", "chunked"},
             {"te", "trailers"},
         }}) {
        SCOPED_TRACE(name);
        const auto response = handshake.parse("HTTP/1.1 200 OK\r\n" + std::string(name) + ": " + std::string(value) + "\r\n\r\n");
        const auto selected = ruvia::validate_extended_connect_websocket_client_response(negotiation, response.head(), ruvia::http_stream_end::keep_open);
        ASSERT_FALSE(selected.has_value());
        EXPECT_EQ(selected.error(), ruvia::websocket_client_handshake_error::forbidden_field);
    }
}
