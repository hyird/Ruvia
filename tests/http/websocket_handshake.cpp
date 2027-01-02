#include "ruvia/websocket_handshake.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>
#include <zlib.h>

#include "content_decoding_fixture.h"
#include "http2_fixture.h"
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

using namespace ruvia;
using namespace ruvia::test::ws;
using namespace std::string_view_literals;
using ruvia::test::parse_http1_request_message;
using header_pair = std::pair<std::string_view, std::string_view>;

template <typename t>
concept srv_opt_sub = requires(t&& s) { websocket_server_handshake_options{.supported_subprotocols_ = std::forward<t>(s)}; };
template <typename t>
concept val_opt_sub = requires(t&& s) { websocket_handshake_validation_options{.supported_subprotocols_ = std::forward<t>(s)}; };
template <typename t>
concept set_append = requires(websocket_subprotocol_set& s, t&& v) { s.append(std::forward<t>(v)); };
template <typename t>
concept set_append_list = requires(websocket_subprotocol_set& s, t&& v) { s.append_list(std::forward<t>(v)); };
template <typename t>
concept set_append_off = requires(websocket_subprotocol_set& s, t&& v) { s.append_offered_list(std::forward<t>(v)); };
template <typename t>
concept ext_head = requires(const websocket_client_negotiation& n, t&& h) { validate_extended_connect_websocket_client_response(n, std::forward<t>(h), http_stream_end::keep_open); };
template <typename t>
concept neg_fields = requires(const websocket_client_negotiation& n, t&& f) { n.validate_fields(std::forward<t>(f)); };
template <typename t>
concept neg_braced = requires(const websocket_client_negotiation& n, const t& f) { n.validate_fields({f}); };

static_assert(srv_opt_sub<const std::vector<std::string_view>&> && !srv_opt_sub<std::vector<std::string_view>> && !srv_opt_sub<std::array<std::string_view, 1>>);
static_assert(val_opt_sub<const std::vector<std::string_view>&> && !val_opt_sub<std::vector<std::string_view>> && !val_opt_sub<std::array<std::string_view, 1>>);
static_assert(set_append<const std::string&> && !set_append<std::string> && set_append_list<const std::string&> && !set_append_list<std::string> && set_append_off<const std::string&> && !set_append_off<std::string>);
static_assert(ext_head<const http_client_response_head&> && !ext_head<http_client_response_head>);
static_assert(neg_fields<std::span<const http_header>> && neg_fields<const std::vector<http_header>&> && !neg_fields<std::vector<http_header>> && !neg_fields<std::array<http_header, 1>> && !neg_fields<const std::initializer_list<http_header>&> && !neg_fields<std::initializer_list<http_header>> && !neg_braced<http_header>);

constexpr std::array<std::uint8_t, 16> sample_nonce{'t', 'h', 'e', ' ', 's', 'a', 'm', 'p', 'l', 'e', ' ', 'n', 'o', 'n', 'c', 'e'};
constexpr auto sample_accept = "s3pPLMBiTxaQ9kYGzzhZRbK+xOo="sv;
constexpr auto base_handshake = "GET /ws HTTP/1.1\r\nHost: example.test\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n"sv;

[[nodiscard]] std::string with_fields(std::string_view extra) {
    std::string req(base_handshake);
    return req.insert(req.size() - 2, extra);
}
[[nodiscard]] http_request parse_request(std::string_view raw) {
    return std::move(parse_http1_request_message(raw).state_).take_parsed_request().request_;
}
[[nodiscard]] auto validate_request(std::string_view raw, websocket_handshake_validation_options options = {}) {
    const auto parsed = parse_http1_request_message(raw);
    return validate_http1_websocket_handshake(parsed.state_.request(), parsed.state_.body_plan(), options);
}
[[nodiscard]] std::string serialize_handshake(const http1_websocket_handshake_plan& plan) {
    std::string wire;
    plan.for_each_response_part([&](std::string_view part) {
        wire.append(part);
    });
    return wire;
}
[[nodiscard]] std::string valid_response(std::string_view extra = {}) {
    return std::string("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: ").append(sample_accept).append("\r\n").append(extra).append("\r\n");
}
[[nodiscard]] tl::expected<websocket_compression, websocket_client_handshake_error> validate_ext(const websocket_client_negotiation& neg, std::span<const header_pair> pairs) {
    std::vector<http_header> head;
    for (const auto& [name, value] : pairs) {
        head.emplace_back(name, value);
    }
    const auto res = neg.validate_fields(head);
    return res ? tl::expected<websocket_compression, websocket_client_handshake_error>(res->compression_) : tl::unexpected(res.error());
}
[[nodiscard]] tl::expected<websocket_compression, websocket_client_handshake_error> validate_ext(const websocket_client_negotiation& neg, std::initializer_list<header_pair> pairs) {
    return validate_ext(neg, std::span<const header_pair>(pairs.begin(), pairs.size()));
}

class client_handshake final {
public:
    explicit client_handshake(std::span<const http_header_view> headers = {}, std::span<const std::string_view> protocols = {}, websocket_client_deflate_offer deflate = {}) :
        negotiation_({.subprotocols_ = protocols, .deflate_ = deflate}) {
        validate_websocket_client_handshake_headers(headers);
        (void)base64_encode(key_, as_bytes(sample_nonce));
        for (const auto h : headers) {
            headers_.emplace_back(h.name(), h.value());
        }
    }
    [[nodiscard]] auto prepare(const http_origin_view& origin, std::string_view target, std::span<char> buffer) const {
        std::vector<http_header_view> views;
        for (const auto& h : headers_) {
            views.emplace_back(h.name(), h.value());
        }
        return prepare_http1_websocket_client_request(origin, target, key_, negotiation_, views, buffer);
    }
    [[nodiscard]] http1_client_response_parser parser() const {
        std::array<char, 2048> buffer{};
        auto prepared = prepare(http_origin_view(ruvia::http_scheme::https, {.host_ = "example.com"}), "/", buffer);
        if (prepared.index() != 0) {
            throw std::runtime_error("expected prepared handshake request");
        }
        return http1_client_response_parser(std::get<0>(std::move(prepared)).take_exchange_state());
    }
    [[nodiscard]] http1_parsed_client_response_head parse(std::string_view wire) const {
        auto p = parser();
        auto result = p.parse(wire);
        if (auto* parsed = result.get_if<http1_parsed_client_response_head>()) {
            return std::move(*parsed);
        }
        throw std::runtime_error("expected parsed response");
    }
    [[nodiscard]] auto validate(const http1_parsed_client_response_head& response) const {
        return validate_http1_websocket_client_response(key_, negotiation_, response);
    }

private:
    std::array<char, 24> key_{};
    websocket_client_negotiation negotiation_;
    std::vector<http_header> headers_;
};

struct test_deflate_pool final {
    std::array<std::unique_ptr<websocket_deflate_encoder>, 80> encoders_{};
    std::unique_ptr<websocket_deflate_decoder> decoder_{};

    [[nodiscard]] static std::size_t index(websocket_deflate_message_options o) noexcept {
        return static_cast<std::size_t>((o.window_bits_ - 8) * 10 + o.compression_level_);
    }

    [[nodiscard]] websocket_deflate_codec_provider provider() noexcept {
        return {
            .acquire_encoder_ = [](void* ctx, websocket_deflate_message_options o) noexcept {
            return std::move(static_cast<test_deflate_pool*>(ctx)->encoders_[index(o)]);
        },
            .release_encoder_ = [](void* ctx, std::unique_ptr<websocket_deflate_encoder> enc) noexcept {
            auto& slot = static_cast<test_deflate_pool*>(ctx)->encoders_[index(enc->options())];
            if (!slot) {
                slot = std::move(enc);
            }
        },
            .acquire_decoder_ = [](void* ctx) noexcept {
            return std::move(static_cast<test_deflate_pool*>(ctx)->decoder_);
        },
            .release_decoder_ = [](void* ctx, std::unique_ptr<websocket_deflate_decoder> dec) noexcept {
            auto& slot = static_cast<test_deflate_pool*>(ctx)->decoder_;
            if (!slot) {
                slot = std::move(dec);
            }
        },
            .context_ = this,
        };
    }
};

struct server_endpoint final {
    explicit server_endpoint(websocket_compression comp, websocket_deflate_codec_provider shared = {}) :
        protocol_(input_, {.receive_message_limit_ = protocol_byte_limit::unlimited(), .send_message_limit_ = protocol_byte_limit::unlimited(), .compression_ = comp, .shared_deflate_ = shared}) {}
    http_io_buffer input_;
    websocket_protocol protocol_;
};

struct negotiated_pair final {
    std::string req_wire_, resp_wire_;
    websocket_compression server_comp_, client_comp_;
};

void negotiate_deflate(const client_handshake& offer, websocket_server_handshake_options srv_opts, negotiated_pair& out) {
    std::array<char, 2048> buf{};
    const auto prep = offer.prepare(http_origin_view(ruvia::http_scheme::https, {.host_ = "example.com"}), "/", buf);
    const auto* req = std::get_if<prepared_http1_client_request>(&prep);
    ASSERT_NE(req, nullptr);
    out.req_wire_.assign(req->head());
    const auto plan = prepare_http1_websocket_handshake(parse_request(out.req_wire_), srv_opts);
    out.server_comp_ = plan.compression();
    out.resp_wire_ = serialize_handshake(plan);
    const auto accepted = offer.validate(offer.parse(out.resp_wire_));
    ASSERT_TRUE(accepted.has_value());
    out.client_comp_ = accepted->compression_;
}

template <typename s_t, typename r_t>
std::size_t send_checked_frame(s_t& s, r_t& r, websocket_opcode op, std::string_view text, unsigned first_byte, websocket_frame_options opts = {}) {
    EXPECT_EQ(s.protocol_.submit_frame(op, text, opts), websocket_frame_submit_status::accepted);
    const auto wire = drain(s.protocol_);
    EXPECT_TRUE(!wire.empty() && static_cast<unsigned char>(wire.front()) == first_byte);
    r.input_.append(wire);
    return wire.size();
}

void expect_eight_bit_window_output(websocket_protocol& sender, websocket_frame_masking masking) {
    const auto prefix = window_probe_prefix(1024);
    auto payload = prefix + prefix;
    payload.append(1024, 'x');
    ASSERT_EQ(sender.submit_frame(websocket_opcode::binary, payload), websocket_frame_submit_status::accepted);
    http_io_buffer input;
    input.append(drain(sender));
    std::size_t pending = 0;
    const auto parsed = websocket_try_read_frame(input, pending, protocol_byte_limit::unlimited(), {.permessage_deflate_ = true, .masking_ = masking});
    const auto* frame = parsed.get_if<websocket_frame_view>();
    ASSERT_TRUE(frame && frame->compressed());

    std::string comp(frame->text()), decoded(payload.size() + 1, '\0');
    comp.append("\0\0\xff\xff", 4);
    z_stream st{};
    ASSERT_EQ(inflateInit2(&st, -8), Z_OK);
    st.next_in = reinterpret_cast<Bytef*>(comp.data());
    st.avail_in = static_cast<uInt>(comp.size());
    std::size_t produced = 0;
    int status = Z_OK;
    while (produced < decoded.size() && status == Z_OK) {
        st.next_out = reinterpret_cast<Bytef*>(decoded.data() + produced);
        st.avail_out = 1;
        status = inflate(&st, Z_NO_FLUSH);
        produced += 1 - st.avail_out;
    }
    const auto rem = st.avail_in;
    EXPECT_TRUE(inflateEnd(&st) == Z_OK && (status == Z_OK || status == Z_BUF_ERROR) && rem == 0U && std::string_view(decoded).substr(0, produced) == payload);
}

}  // namespace

TEST(Ruvia, ws_subprotocol_set_validates_tokens_uniqueness_and_capacity) {
    websocket_subprotocol_set protocols, offered, full;
    EXPECT_TRUE(protocols.append_list(", chat, superchat,") && protocols.contains("chat") && protocols.contains("superchat"));
    EXPECT_FALSE(protocols.append("chat") || protocols.append_list("other, chat") || protocols.append("bad token"));
    EXPECT_TRUE(protocols.contains("other"));

    EXPECT_TRUE(offered.append_offered_list("chat, chat") && offered.append_offered_list("superchat, chat") && offered.contains("chat") && offered.contains("superchat"));
    EXPECT_FALSE(offered.append_offered_list("chat, bad token"));

    std::array<std::string, max_websocket_subprotocols> names;
    for (std::size_t i = 0; i < names.size(); ++i) {
        names[i] = "chat." + std::to_string(names.size() - i);
        ASSERT_TRUE(full.append(names[i]));
    }
    EXPECT_TRUE(full.append_offered_list("chat.1, chat.64"));
    EXPECT_FALSE(full.append_list("chat.1") || full.append_offered_list("chat.1, Chat.1") || full.contains("Chat.1"));
    for (const auto& name : names) {
        EXPECT_TRUE(full.contains(name)) << name;
    }
}

TEST(Ruvia, ws_server_handshake_request_validation_matrix) {
    for (const auto& raw : {std::string(base_handshake), with_fields("Content-Length: 0\r\n"), std::string("GET /ws HTTP/1.1\r\nHost: example.test\r\nConnection: keep-alive\r\nConnection: , Upgrade,\r\nUpgrade: custom/1\r\nUpgrade: , WeBsOcKeT,\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n")}) {
        EXPECT_TRUE(validate_request(raw).has_value()) << raw;
    }
    for (const auto& raw : {
             std::string("POST /ws HTTP/1.1\r\nHost: x\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n"),
             std::string("GET /ws HTTP/1.0\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n"),
             std::string("GET /ws HTTP/1.1\r\nHost:\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n"),
             with_fields("Content-Length: 1\r\n") + "x",
             std::string("GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n"),
             with_fields("Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"),
             with_fields("Sec-WebSocket-Version: 13\r\n"),
             std::string("GET /ws HTTP/1.1\r\nHost: x\r\nConnection: Upgrade\r\nUpgrade: not-websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n"),
             std::string("GET /ws HTTP/1.1\r\nHost: x\r\nConnection: Upgrade\r\nUpgrade: websocket/13\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n"),
             std::string("GET /ws HTTP/1.1\r\nHost: x\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: YWJj\r\n\r\n"),
             std::string("GET /ws HTTP/1.1\r\nHost: x\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZR==\r\n\r\n"),
         }) {
        EXPECT_FALSE(validate_request(raw).has_value()) << raw;
    }

    const auto validate_version = [](std::string_view version) {
        std::string req(base_handshake);
        req.replace(req.find("13\r\n"), 2, version);
        return validate_request(req);
    };
    for (const auto version : {"", "00", "013", "+13", "-1", "13, 8", "13a", "256", "999"}) {
        const auto res = validate_version(version);
        ASSERT_EQ(res, tl::unexpected(websocket_handshake_error::invalid_request)) << version;
        http_response response;
        apply_websocket_handshake_error_headers(res.error(), response);
        EXPECT_FALSE(response.header("Sec-WebSocket-Version").has_value());
    }
    for (const auto version : {"0", "4", "5", "6", "7", "8", "25", "255"}) {
        const auto res = validate_version(version);
        ASSERT_TRUE(!res.has_value() && res.error() == websocket_handshake_error::unsupported_version) << version;
        const auto err = make_http_protocol_error(res.error());
        http_response response;
        apply_websocket_handshake_error_headers(res.error(), response);
        EXPECT_TRUE(err.status() == http_status::bad_request && std::string_view(err.what()) == "unsupported WebSocket version" && response.header("Sec-WebSocket-Version") == "13");
    }
}

TEST(Ruvia, ws_server_handshake_validates_optional_origin_syntax) {
    for (const auto field : {"Origin: null\r\n", "Origin: https://app.example:8443\r\n", "Origin: https://app.example https://app.example\r\n"}) {
        EXPECT_TRUE(validate_request(with_fields(field)).has_value()) << field;
    }
    for (const auto field : {"Origin:\r\n", "Origin: https://app.example/path\r\n", "Origin: null null\r\n"}) {
        EXPECT_EQ(validate_request(with_fields(field)), tl::unexpected(websocket_handshake_error::invalid_request)) << field;
    }
}

TEST(Ruvia, ws_server_subprotocol_offers_and_required_selection) {
    for (const std::string_view ok : {"Sec-WebSocket-Protocol: , chat,, superchat,\r\n", "Sec-WebSocket-Protocol: chat, Chat\r\n", "Sec-WebSocket-Protocol: chat, chat\r\n", "Sec-WebSocket-Protocol: chat\r\nSec-WebSocket-Protocol: superchat, chat\r\n"}) {
        EXPECT_TRUE(validate_request(with_fields(ok)).has_value()) << ok;
    }
    for (const std::string_view bad : {"Sec-WebSocket-Protocol: bad token\r\n", "Sec-WebSocket-Protocol: \"chat\"\r\n", "Sec-WebSocket-Protocol: , ,\r\n"}) {
        EXPECT_FALSE(validate_request(with_fields(bad)).has_value()) << bad;
    }
    constexpr std::array<std::string_view, 1> single_supported{"chat"};
    const auto repeated_wire = with_fields("Sec-WebSocket-Protocol: chat, chat\r\n");
    const auto selected = prepare_http1_websocket_handshake(parse_request(repeated_wire), {.supported_subprotocols_ = single_supported});
    EXPECT_EQ(selected.subprotocol(), "chat");

    std::string too_many = "Sec-WebSocket-Protocol: ";
    for (std::size_t i = 0; i <= max_websocket_subprotocols; ++i) {
        too_many.append(i == 0 ? "" : ", ").append("protocol-").append(std::to_string(i));
    }
    EXPECT_FALSE(validate_request(with_fields(too_many + "\r\n")).has_value());

    constexpr std::array<std::string_view, 2> supported{"chat.v2", "chat.v1"};
    EXPECT_TRUE(validate_request(base_handshake, {.supported_subprotocols_ = supported, .require_subprotocol_ = false}).has_value() && validate_request(with_fields("Sec-WebSocket-Protocol: other\r\n"), {.supported_subprotocols_ = supported, .require_subprotocol_ = false}).has_value() && validate_request(with_fields("Sec-WebSocket-Protocol: other, chat.v1\r\n"), {.supported_subprotocols_ = supported, .require_subprotocol_ = true}).has_value());
    for (const auto& wire : {std::string(base_handshake), with_fields("Sec-WebSocket-Protocol: other, Chat.v1\r\n")}) {
        const auto res = validate_request(wire, {.supported_subprotocols_ = supported, .require_subprotocol_ = true});
        ASSERT_FALSE(res.has_value());
        http_response response;
        apply_websocket_handshake_error_headers(res.error(), response);
        EXPECT_TRUE(make_http_protocol_error(res.error()).status() == http_status::bad_request && !response.header("Sec-WebSocket-Version").has_value());
    }
}

TEST(Ruvia, ws_server_extension_syntax_and_rfc7692_param_parsing) {
    for (const std::string_view ok : {"Sec-WebSocket-Extensions: , x-test; flag; value=token,,\r\n", "Sec-WebSocket-Extensions: x-test; value=\"to\\ken\"\r\n", "Sec-WebSocket-Extensions: x-test\r\nSec-WebSocket-Extensions: y-test; value=token\r\n"}) {
        EXPECT_TRUE(validate_request(with_fields(ok)).has_value()) << ok;
    }
    for (const std::string_view bad : {"Sec-WebSocket-Extensions: , ,\r\n", "Sec-WebSocket-Extensions: \"x-test\"\r\n", "Sec-WebSocket-Extensions: x test\r\n", "Sec-WebSocket-Extensions: x-test;\r\n", "Sec-WebSocket-Extensions: x-test;; flag\r\n", "Sec-WebSocket-Extensions: x-test; =value\r\n", "Sec-WebSocket-Extensions: x-test; value=\r\n", "Sec-WebSocket-Extensions: x-test; value=\"bad value\"\r\n", "Sec-WebSocket-Extensions: x-test; value=\"unterminated\r\n", "Sec-WebSocket-Extensions: x-test; value=\"token\"junk\r\n"}) {
        EXPECT_FALSE(validate_request(with_fields(bad)).has_value()) << bad;
    }

    const auto params = parse_permessage_deflate_params(" \tPerMessage-Deflate ; server_max_window_bits = \"1\\5\" ; client_max_window_bits \t");
    ASSERT_TRUE(params && params->server_max_window_bits_ == 15 && params->client_max_window_bits_present_ && !params->client_max_window_bits_);
    for (const std::string_view bad : {"permessage-deflate; server_max_window_bits=\"\\08\"", "permessage-deflate; client_max_window_bits=16", "permessage-deflate; client_max_window_bits; CLIENT_MAX_WINDOW_BITS=9", "permessage-deflate; server_no_context_takeover=1", "permessage-deflate, x-test"}) {
        EXPECT_FALSE(parse_permessage_deflate_params(bad)) << bad;
    }

    auto wire = with_fields("Sec-WebSocket-Extensions: permessage-deflate; server_max_window_bits=\"008\"; server_no_context_takeover, permessage-deflate; server_max_window_bits=\"\\8\"\r\n");
    ASSERT_TRUE(validate_request(wire).has_value());
    EXPECT_EQ(prepare_http1_websocket_handshake(parse_request(wire), {.deflate_ = {.context_takeover_ = true}}).compression(), (websocket_compression{.enabled_ = true, .server_no_context_takeover_ = false, .client_no_context_takeover_ = false, .server_max_window_bits_ = 8}));
    wire.insert(wire.size() - 4, ", x-test; bad=\"abc def\"");
    EXPECT_FALSE(validate_request(wire).has_value());
}

TEST(Ruvia, ws_server_handshake_serialization_headers_validation_and_budget) {
    const auto full_wire = with_fields("Sec-WebSocket-Protocol: chat, superchat\r\nSec-WebSocket-Extensions: permessage-deflate; server_max_window_bits=15\r\n");
    std::string supported = "chat";
    const std::array<std::string_view, 1> views{supported};
    const auto full_hs = prepare_http1_websocket_handshake(parse_request(full_wire), {.supported_subprotocols_ = views});
    supported.front() = 'X';
    EXPECT_EQ(serialize_handshake(full_hs), "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\nSec-WebSocket-Protocol: chat\r\nSec-WebSocket-Extensions: permessage-deflate; server_no_context_takeover; client_no_context_takeover; server_max_window_bits=15\r\n\r\n");
    EXPECT_TRUE(full_hs.compression() == (websocket_compression{.enabled_ = true, .server_max_window_bits_ = 15}) && full_hs.subprotocol() == "chat");

    const auto asym_hs = prepare_http1_websocket_handshake(parse_request(with_fields("Sec-WebSocket-Extensions: permessage-deflate; client_no_context_takeover\r\n")), {.deflate_ = {.enabled_ = true, .context_takeover_ = true}});
    EXPECT_TRUE(asym_hs.compression().enabled_ && !asym_hs.compression().server_no_context_takeover_ && asym_hs.compression().client_no_context_takeover_);

    const auto request = parse_request(base_handshake);
    std::string cookie = "sid=0123456789abcdef; HttpOnly";
    const std::array fields{http_header_view("Set-Cookie", cookie), http_header_view("Set-Cookie", "theme=dark"), http_header_view("X-Request-Id", "request-1"), http_header_view("Alt-Svc", "h3=\":443\"; ma=86400"), http_header_view("X-Empty", "")};
    const auto handshake = prepare_http1_websocket_handshake(request, {.response_headers_ = fields});
    cookie.assign(cookie.size(), 'x');
    const auto response = serialize_handshake(handshake);
    for (const std::string_view line : {"set-cookie: sid=0123456789abcdef; HttpOnly\r\n", "set-cookie: theme=dark\r\n", "x-request-id: request-1\r\n", "alt-svc: h3=\":443\"; ma=86400\r\n", "x-empty: \r\n"}) {
        EXPECT_NE(response.find(line), std::string::npos) << line;
    }
    EXPECT_TRUE(response.ends_with("\r\n\r\n"));

    for (const auto name : {"Connection", "Upgrade", "Content-Length", "Transfer-Encoding", "Sec-WebSocket-Accept", "Sec-WebSocket-Protocol", "TE", "Trailer", "bad name"}) {
        const std::array bad{http_header_view(name, "value")};
        EXPECT_THROW((void)prepare_http1_websocket_handshake(request, {.response_headers_ = bad}), std::invalid_argument) << name;
    }
    for (const auto value : {"sid=a\r\nInjected: value", " leading", "trailing ", "\tleading", "trailing\t"}) {
        const std::array bad{http_header_view("X-Test", value)};
        EXPECT_THROW((void)prepare_http1_websocket_handshake(request, {.response_headers_ = bad}), std::invalid_argument);
    }

    for (const auto field : {http_header_view{"Content-Type", "not-a-media-type"}, http_header_view{"Content-Encoding", "gzip,"}, http_header_view{"WWW-Authenticate", "Basic,,Bearer"}}) {
        const std::array bad{field};
        EXPECT_THROW((void)prepare_http1_websocket_handshake(request, {.response_headers_ = bad}), std::invalid_argument) << field.name();
    }
    const std::array duplicate{http_header_view{"Content-Type", "text/plain"}, http_header_view{"content-type", "text/html"}};
    EXPECT_THROW((void)prepare_http1_websocket_handshake(request, {.response_headers_ = duplicate}), std::invalid_argument);

    const auto base_size = serialize_handshake(prepare_http1_websocket_handshake(request, {})).size();
    const std::string largest(max_http_header_bytes - base_size - 5, 'a'), oversized = largest + 'a';
    const std::array fitting{http_header_view("x", largest)}, too_large{http_header_view("x", oversized)};
    EXPECT_EQ(serialize_handshake(prepare_http1_websocket_handshake(request, {.response_headers_ = fitting})).size(), max_http_header_bytes);
    EXPECT_THROW((void)prepare_http1_websocket_handshake(request, {.response_headers_ = too_large}), std::length_error);
}

TEST(Ruvia, ws_server_handshake_counts_generated_response_fields) {
    constexpr std::array protocols{"chat"sv};
    const client_handshake client({}, protocols, {.compression_ = {.enabled_ = true}});
    const auto wire = with_fields("Sec-WebSocket-Protocol: chat\r\nSec-WebSocket-Extensions: permessage-deflate\r\n");
    const auto request = parse_request(wire);
    // Three mandatory fields plus both negotiated fields.
    constexpr auto available = max_http_header_fields - 5;
    std::array<http_header_view, available + 1> extra;
    extra.fill({"X-Trace", "hop"});
    extra[0] = {"Last-Modified", "Sun, 01 Jan 2017 00:00:00 GMT"};
    extra[1] = {"Date", "Sat, 31 Dec 2016 23:59:60 GMT"};
    const auto plan = prepare_http1_websocket_handshake(request, {.supported_subprotocols_ = protocols, .response_headers_ = std::span(extra).first(available)});
    const auto serialized = serialize_handshake(plan);
    EXPECT_NE(serialized.find("last-modified: Sat, 31 Dec 2016 23:59:60 GMT\r\n"), std::string::npos);
    const auto response = client.parse(serialized);
    const auto accepted = client.validate(response);
    ASSERT_TRUE(accepted && accepted->selected_subprotocol_ == "chat" && accepted->compression_.enabled_);

    EXPECT_THROW((void)prepare_http1_websocket_handshake(request, {.supported_subprotocols_ = protocols, .response_headers_ = extra}), std::length_error);
}

TEST(Ruvia, ws_rfc7692_offer_order_and_asymmetric_window_negotiation) {
    constexpr auto first = "permessage-deflate; server_no_context_takeover; server_max_window_bits=10"sv, second = "permessage-deflate; client_no_context_takeover; server_max_window_bits=13"sv;
    const client_handshake offer({}, {}, {.compression_ = {.enabled_ = true, .server_no_context_takeover_ = false, .client_no_context_takeover_ = false}, .offer_client_max_window_bits_ = false});
    for (const bool rev : {false, true}) {
        const websocket_compression expected{.enabled_ = true, .server_no_context_takeover_ = !rev, .client_no_context_takeover_ = rev, .server_max_window_bits_ = rev ? 13 : 10};
        for (const std::string_view sep : {", ", "\r\nSec-WebSocket-Extensions: "}) {
            const auto wire = with_fields(std::string("Sec-WebSocket-Extensions: permessage-deflate; server_max_window_bits=7, ").append(rev ? second : first).append(sep).append(rev ? first : second).append("\r\n"));
            ASSERT_TRUE(validate_request(wire).has_value()) << wire;
            const auto hs = prepare_http1_websocket_handshake(parse_request(wire), {.deflate_ = {.context_takeover_ = true}});
            const auto res = offer.validate(offer.parse(serialize_handshake(hs)));
            ASSERT_TRUE(hs.compression() == expected && res.has_value() && res->compression_ == expected);
        }
    }

    const client_handshake asymmetric({}, {}, {.compression_ = {.enabled_ = true, .server_no_context_takeover_ = true, .client_no_context_takeover_ = false, .server_max_window_bits_ = 13}});
    const auto res = asymmetric.validate(asymmetric.parse(valid_response("Sec-WebSocket-Extensions: permessage-deflate; server_no_context_takeover; server_max_window_bits=11; client_max_window_bits=12\r\n")));
    ASSERT_TRUE(res.has_value() && res->compression_ == (websocket_compression{.enabled_ = true, .server_no_context_takeover_ = true, .client_no_context_takeover_ = false, .server_max_window_bits_ = 11, .client_max_window_bits_ = 12}));
}

TEST(Ruvia, ws_client_handshake_request_response_and_subprotocol_matrix) {
    constexpr std::array offered{"Redfish"sv, "mqtt"sv}, repeated{"mqtt"sv, "mqtt"sv}, malformed{"mqtt"sv, "bad token"sv}, case_protos{"chat"sv, "Chat"sv};
    constexpr std::array supported{"redfish"sv, "mqtt"sv, "Redfish"sv};
    constexpr std::array chat_only{"chat"sv};
    const std::array headers{http_header_view{"X-Trace", "one"}, http_header_view{"User-Agent", "RuviaTest/1"}};
    const client_handshake handshake(headers, offered), case_client({}, case_protos), chat_client({}, chat_only), plain;
    std::array<char, 2048> buffer{};
    const auto prepared = handshake.prepare(http_origin_view(ruvia::http_scheme::https, {.host_ = "example.com"}), "/chat", buffer);
    const auto* prepared_req = std::get_if<prepared_http1_client_request>(&prepared);
    ASSERT_TRUE(prepared_req && prepared_req->head().starts_with("GET /chat HTTP/1.1\r\n"));
    for (const std::string_view line : {"Host: example.com\r\n", "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n", "sec-websocket-version: 13\r\n", "sec-websocket-protocol: Redfish, mqtt\r\n", "User-Agent: RuviaTest/1\r\n", "X-Trace: one\r\n"}) {
        EXPECT_NE(prepared_req->head().find(line), std::string_view::npos) << line;
    }

    const auto subproto_wire = with_fields("Sec-WebSocket-Protocol: Redfish\r\nsec-websocket-protocol: mqtt\r\n");
    const auto parsed = parse_http1_request_message(subproto_wire);
    ASSERT_TRUE(parsed.head_ready() && validate_http1_websocket_handshake(parsed.state_.request(), parsed.state_.body_plan(), {.supported_subprotocols_ = supported, .require_subprotocol_ = true}).has_value());
    const auto check_sel = [&](std::span<const std::string_view> prefs, std::string_view expected) {
        const auto plan = prepare_http1_websocket_handshake(parsed.state_.request(), {.supported_subprotocols_ = prefs});
        const auto parsed_resp = handshake.parse(serialize_handshake(plan));
        const auto res = handshake.validate(parsed_resp);
        ASSERT_TRUE(plan.subprotocol() == expected && res.has_value() && res->selected_subprotocol_ == expected);
    };
    check_sel(supported, "mqtt");
    check_sel(std::span(supported).last<1>(), "Redfish");
    check_sel(std::span(supported).first<1>(), "");
    check_sel(repeated, "");
    check_sel(malformed, "");

    const auto case_resp = case_client.parse(valid_response("Sec-WebSocket-Protocol: Chat\r\n"));
    const auto case_res = case_client.validate(case_resp);
    ASSERT_TRUE(case_res.has_value() && case_res->selected_subprotocol_ == "Chat");
    auto parser = plain.parser();
    const auto info = parser.parse("HTTP/1.1 103 Early Hints\r\n\r\n"), final_res = parser.parse(valid_response());
    ASSERT_TRUE(info.holds<http1_parsed_client_response_head>() && info.get_if<http1_parsed_client_response_head>()->plan().informational() && final_res.holds<http1_parsed_client_response_head>() && plain.validate(*final_res.get_if<http1_parsed_client_response_head>()).has_value());

    const auto expect_reject = [](const client_handshake& c, std::string_view raw, websocket_client_handshake_error err) {
        const auto resp = c.parse(raw);
        EXPECT_TRUE(resp.plan().protocol_upgrade() && c.validate(resp) == tl::unexpected(err)) << raw;
    };
    expect_reject(plain, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: wrong\r\n\r\n", websocket_client_handshake_error::accept);
    expect_reject(plain, valid_response("Sec-WebSocket-Accept: " + std::string(sample_accept) + "\r\n"), websocket_client_handshake_error::accept);
    expect_reject(plain, valid_response("Sec-WebSocket-Extensions: permessage-deflate\r\n"), websocket_client_handshake_error::extensions);
    expect_reject(plain, valid_response("Upgrade: websocket\r\n"), websocket_client_handshake_error::upgrade);
    expect_reject(chat_client, valid_response("Sec-WebSocket-Protocol: Chat\r\n"), websocket_client_handshake_error::subprotocol);
    for (const auto selection : {"", "Red", "fish", "Redfish, mqtt"}) {
        expect_reject(handshake, valid_response("Sec-WebSocket-Protocol: " + std::string(selection) + "\r\n"), websocket_client_handshake_error::subprotocol);
    }
    expect_reject(chat_client, valid_response("Sec-WebSocket-Protocol: chat\r\nSec-WebSocket-Protocol: chat\r\n"), websocket_client_handshake_error::subprotocol);

    constexpr std::array ver_fields{http_header_view{"Connection", "Upgrade"}, http_header_view{"Upgrade", "websocket/13"}};
    auto ver_prep = prepare_http1_client_request(http_origin_view(ruvia::http_scheme::https, {.host_ = "example.com"}), {.method_ = "GET", .target_ = "/", .headers_ = ver_fields}, buffer);
    ASSERT_TRUE(std::holds_alternative<prepared_http1_client_request>(ver_prep));
    http1_client_response_parser ver_parser(std::get<prepared_http1_client_request>(std::move(ver_prep)).take_exchange_state());
    std::string ver_wire = valid_response();
    ver_wire.insert(ver_wire.find("Upgrade: websocket") + 18, "/13");
    const auto ver_resp = ver_parser.parse(ver_wire);
    ASSERT_TRUE(ver_resp.holds<http1_parsed_client_response_head>() && plain.validate(*ver_resp.get_if<http1_parsed_client_response_head>()) == tl::unexpected(websocket_client_handshake_error::upgrade));

    for (const auto& h : std::array{http_header_view{"X-Test", "bad value\r\n"}, http_header_view{"X-Test", "bad,\r\nvalue"}, http_header_view{"Host", "evil.example"}, http_header_view{"Transfer-Encoding", "chunked"}, http_header_view{"User-Agent", "bad\r\nagent"}, http_header_view{"Trailer", "X-End"}, http_header_view{"Expect", "100-continue"}, http_header_view{":authority", "evil.example"}, http_header_view{"Sec-WebSocket-Extensions", "permessage-deflate"}}) {
        const std::array single{h};
        EXPECT_THROW((void)client_handshake(single), std::invalid_argument) << h.name();
    }
    for (const auto& bad : std::array<std::vector<std::string_view>, 4>{{{"chat", "chat"}, {""}, {"bad token"}, {"chat,superchat"}}}) {
        EXPECT_THROW((void)client_handshake({}, bad), std::invalid_argument);
    }
}

TEST(Ruvia, ws_http1_client_omits_only_an_empty_query_from_the_resource_name) {
    const http_origin_view origin(http_scheme::https, {.host_ = "example.test"});
    const websocket_client_negotiation negotiation({});
    std::array<char, 24> key{};
    (void)base64_encode(key, as_bytes(sample_nonce));
    std::array<char, 1024> buffer{};
    const auto expect_target = [&](std::string_view target, std::string_view request_line, http_request_field_source source = http_request_field_source::generated) {
        const auto result = prepare_http1_websocket_client_request(origin, target, key, negotiation, {}, buffer, source);
        const auto* request = std::get_if<prepared_http1_client_request>(&result);
        ASSERT_NE(request, nullptr);
        EXPECT_TRUE(request->head().starts_with(request_line)) << request->head();
    };
    expect_target("/chat?", "GET /chat HTTP/1.1\r\n");
    expect_target("/chat??", "GET /chat?? HTTP/1.1\r\n");
    expect_target("/chat?", "GET /chat? HTTP/1.1\r\n", http_request_field_source::forwarded);
}

TEST(Ruvia, ws_client_generates_a_single_origin_and_preserves_forwarded_lists) {
    const http_origin_view origin(http_scheme::https, {.host_ = "example.test"});
    const websocket_client_negotiation negotiation({});
    std::array<char, 24> key{};
    (void)base64_encode(key, as_bytes(sample_nonce));
    std::array<char, 1024> buffer{};
    constexpr std::array origins{http_header_view{"Origin", "https://first.test https://second.test"}};
    EXPECT_THROW(validate_websocket_client_handshake_headers(origins), std::invalid_argument);
    EXPECT_EQ(std::get<http1_client_request_prepare_error>(prepare_http1_websocket_client_request(origin, "/", key, negotiation, origins, buffer)), http1_client_request_prepare_error::invalid_header);
    const auto expect_origin = [&](std::string_view value, http_request_field_source source) {
        const std::array fields{http_header_view{"Origin", value}};
        const auto prepared = prepare_http1_websocket_client_request(origin, "/", key, negotiation, fields, buffer, source);
        ASSERT_TRUE(std::holds_alternative<prepared_http1_client_request>(prepared));
        const auto parsed = parse_http1_request_message(std::get<prepared_http1_client_request>(prepared).head());
        ASSERT_TRUE(parsed.head_ready());
        EXPECT_EQ(parsed.state_.request().header("Origin"), value);
        EXPECT_TRUE(validate_http1_websocket_handshake(parsed.state_.request(), parsed.state_.body_plan()).has_value());
    };
    expect_origin(origins.front().value(), http_request_field_source::forwarded);
    expect_origin("null", http_request_field_source::generated);
    expect_origin("https://first.test:8443", http_request_field_source::generated);
}

TEST(Ruvia, ws_handshake_does_not_advertise_capsule_framing) {
    const http_origin_view origin(http_scheme::https, {.host_ = "example.test"});
    const websocket_client_negotiation negotiation({});
    std::array<char, 24> key{};
    (void)base64_encode(key, as_bytes(sample_nonce));
    std::array<char, 1024> buffer{};
    const auto request = parse_request(base_handshake);
    for (const auto value : {"?1", "?1;ext=1"}) {
        const std::array fields{http_header_view{"Capsule-Protocol", value}};
        EXPECT_THROW(validate_websocket_client_handshake_headers(fields), std::invalid_argument);
        EXPECT_EQ(std::get<http1_client_request_prepare_error>(prepare_http1_websocket_client_request(origin, "/", key, negotiation, fields, buffer)), http1_client_request_prepare_error::invalid_header);
        EXPECT_THROW((void)prepare_http1_websocket_handshake(request, {.response_headers_ = fields}), std::invalid_argument);
        EXPECT_TRUE(std::holds_alternative<prepared_http1_client_request>(prepare_http1_websocket_client_request(origin, "/", key, negotiation, fields, buffer, http_request_field_source::forwarded)));
    }
    constexpr std::array disabled{http_header_view{"Capsule-Protocol", "?0;ext"}};
    const auto prepared = prepare_http1_websocket_client_request(origin, "/", key, negotiation, disabled, buffer);
    ASSERT_TRUE(std::holds_alternative<prepared_http1_client_request>(prepared));
    EXPECT_NE(std::get<prepared_http1_client_request>(prepared).head().find("Capsule-Protocol: ?0;ext\r\n"), std::string_view::npos);
    const auto plan = prepare_http1_websocket_handshake(request, {.response_headers_ = disabled});
    EXPECT_NE(serialize_handshake(plan).find("capsule-protocol: ?0;ext\r\n"), std::string::npos);
}

TEST(Ruvia, ws_handshake_rejects_only_an_active_capsule_indication) {
    const client_handshake client;
    const websocket_client_negotiation negotiation({});
    constexpr auto active = "Capsule-Protocol: ?1;ext=1\r\n"sv;
    EXPECT_EQ(validate_request(with_fields(active)), tl::unexpected(websocket_handshake_error::invalid_request));
    EXPECT_EQ(client.validate(client.parse(valid_response(active))), tl::unexpected(websocket_client_handshake_error::forbidden_field));
    const auto response = client.parse("HTTP/1.1 200 OK\r\nCapsule-Protocol: ?1;ext=1\r\n\r\n");
    EXPECT_EQ(validate_extended_connect_websocket_client_response(negotiation, response.head(), http_stream_end::keep_open), tl::unexpected(websocket_client_handshake_error::forbidden_field));

    for (const auto fields : {"Capsule-Protocol: ?0\r\n", "Capsule-Protocol: 1\r\n", "Capsule-Protocol: ?1\r\nCapsule-Protocol: ?1\r\n"}) {
        EXPECT_TRUE(validate_request(with_fields(fields)).has_value()) << fields;
        EXPECT_TRUE(client.validate(client.parse(valid_response(fields))).has_value()) << fields;
    }
}

TEST(Ruvia, ws_client_request_rejects_noncanonical_nonce_and_extra_offers) {
    const http_origin_view origin(http_scheme::https, {.host_ = "example.test"});
    const websocket_client_negotiation neg({});
    std::array<char, 24> key{};
    (void)base64_encode(key, as_bytes(sample_nonce));
    std::array<char, 1024> buffer{};
    for (const auto field : {http_header_view{"Sec-WebSocket-Protocol", "bad token"}, http_header_view{"sec-websocket-extensions", "permessage-deflate"}, http_header_view{"SEC-WEBSOCKET-Custom", "value"}}) {
        const std::array headers{field};
        EXPECT_THROW(validate_websocket_client_handshake_headers(headers), std::invalid_argument);
        EXPECT_EQ(std::get<http1_client_request_prepare_error>(prepare_http1_websocket_client_request(origin, "/", key, neg, headers, buffer)), http1_client_request_prepare_error::invalid_header);
    }
    key[21] = 'R';  // Nonzero pad bits in the last base64 quantum.
    EXPECT_EQ(std::get<http1_client_request_prepare_error>(prepare_http1_websocket_client_request(origin, "/", key, neg, {}, buffer)), http1_client_request_prepare_error::invalid_header);
}

#if defined(RUVIA_ENABLE_HTTP2)
TEST(Ruvia, ws_extended_connect_sender_validates_offer_members) {
    ruvia::test::http2::http2_pair peers({}, {.enable_connect_protocol_ = true});
    const websocket_client_negotiation negotiation({});
    constexpr std::array capsules{http_header_view{"capsule-protocol", "?1;ext"}};
    EXPECT_EQ(peers.client_.submit_websocket_request_head(negotiation, "https", "example.test", "/ws", capsules), tl::unexpected(http_submit_status::invalid_message));
    EXPECT_TRUE(peers.client_.submit_websocket_request_head(negotiation, "https", "example.test", "/ws", capsules, http_request_field_source::forwarded).has_value());
    constexpr std::array origins{http_header_view{"origin", "https://first.test https://second.test"}};
    EXPECT_EQ(peers.client_.submit_websocket_request_head(negotiation, "https", "example.test", "/ws", origins), tl::unexpected(http_submit_status::invalid_message));
    EXPECT_TRUE(peers.client_.submit_websocket_request_head(negotiation, "https", "example.test", "/ws", origins, http_request_field_source::forwarded).has_value());
    const auto submit = [&](http_header_view field) {
        const std::array fields{http_header_view{"sec-websocket-version", "13"}, field};
        return peers.client_.submit_request_head({.method_ = "CONNECT", .protocol_ = "websocket", .authority_ = "example.test", .headers_ = fields});
    };
    EXPECT_TRUE(submit({"capsule-protocol", "?0;ext"}).has_value());
    for (const auto field : {capsules.front(), origins.front(), http_header_view{"sec-websocket-protocol", "chat,,superchat"}, http_header_view{"sec-websocket-extensions", "permessage-deflate,"}}) {
        EXPECT_EQ(submit(field), tl::unexpected(http_submit_status::invalid_message));
    }
    for (const auto offer : {R"(x-test; value="to\ken")", R"(permessage-deflate; server_max_window_bits="\8")", "permessage-deflate; server_max_window_bits", "permessage-deflate; client_max_window_bits=08", "permessage-deflate; unknown, permessage-deflate", "permessage-deflate, permessage-deflate; server_no_context_takeover; server_no_context_takeover"}) {
        EXPECT_EQ(submit({"sec-websocket-extensions", offer}), tl::unexpected(http_submit_status::invalid_message)) << offer;
    }
    EXPECT_TRUE(submit({"sec-websocket-protocol", "chat, superchat"}).has_value());
    EXPECT_TRUE(submit({"sec-websocket-extensions", "permessage-deflate; client_max_window_bits; server_max_window_bits=\"8\", permessage-deflate"}).has_value());
}

TEST(Ruvia, ws_extended_connect_rejects_capsule_framing_before_accepting_stream) {
    namespace h2 = ruvia::test::http2;
    auto server = h2::server_without_preface();
    const auto block = h2::connect_block("example.test", "websocket", "/ws", {{"sec-websocket-version", "13"}, {"capsule-protocol", "?1"}});
    const auto fed = h2::feed_and_log(server, h2::opening_wire(1, block, false));
    ASSERT_EQ(fed.log_.requests_.size(), 1U);
    const auto request = fed.log_.requests_.front().build_request();
    EXPECT_EQ(server.validate_websocket_handshake(1, request), tl::unexpected(websocket_handshake_error::invalid_request));
}

TEST(Ruvia, ws_extended_connect_rejects_duplicate_response_date_before_accepting_stream) {
    namespace h2 = ruvia::test::http2;
    auto server = h2::server_without_preface();
    const auto block = h2::connect_block("example.test", "websocket", "/ws", {{"sec-websocket-version", "13"}});
    const auto fed = h2::feed_and_log(server, h2::opening_wire(1, block, false));
    ASSERT_EQ(fed.log_.requests_.size(), 1U);
    const auto request = fed.log_.requests_.front().build_request();
    const auto validation = server.validate_websocket_handshake(1, request);
    ASSERT_TRUE(validation.has_value());
    constexpr std::array capsules{http_header_view{"capsule-protocol", "?1;ext"}};
    EXPECT_THROW((void)server.submit_websocket_handshake(1, request, validation, {.response_headers_ = capsules}), std::invalid_argument);
    constexpr auto date = "Tue, 15 Nov 1994 08:12:31 GMT"sv;
    const std::array duplicate{http_header_view{"Date", date}, http_header_view{"date", date}};
    EXPECT_THROW((void)server.submit_websocket_handshake(1, request, validation, {.response_headers_ = duplicate}), std::invalid_argument);
    const std::array single{http_header_view{"Date", date}};
    EXPECT_TRUE(server.submit_websocket_handshake(1, request, validation, {.response_headers_ = single}).has_value());
}
#endif

TEST(Ruvia, ws_client_negotiation_move_transfers_only_the_advertised_offers) {
    constexpr std::array protocols{"chat"sv};
    websocket_client_negotiation source({.subprotocols_ = protocols, .deflate_ = {.compression_ = {.enabled_ = true}}});
    constexpr std::array protocol{http_header_view{"sec-websocket-protocol", "chat"}};
    constexpr std::array extension{http_header_view{"sec-websocket-extensions", "permessage-deflate; server_no_context_takeover"}};
    {
        const websocket_client_negotiation destination(std::move(source));
        EXPECT_TRUE(destination.validate_fields(protocol).has_value());
        EXPECT_TRUE(destination.validate_fields(extension).has_value());
        EXPECT_FALSE(source.validate_fields(protocol).has_value());
        EXPECT_FALSE(source.validate_fields(extension).has_value());
    }
    ASSERT_EQ(source.request_fields().size(), 1U);
    EXPECT_EQ(find_first_http_header(source.request_fields(), "sec-websocket-version"), "13");
    EXPECT_FALSE(source.validate_fields(protocol).has_value());
}

TEST(Ruvia, ws_client_negotiation_subprotocols_extensions_and_extended_connect) {
    const auto long_neg = [] {
        const std::string first(180, 'a'), second(120, 'b');
        const std::array protocols{std::string_view(first), std::string_view(second)};
        return websocket_client_negotiation({.subprotocols_ = protocols});
    }();
    EXPECT_EQ(find_first_http_header(long_neg.request_fields(), "sec-websocket-protocol"), std::string(180, 'a') + ", " + std::string(120, 'b'));
    const std::string selected(120, 'b');
    const std::array long_resp{http_header("sec-websocket-protocol", selected)};
    const auto long_res = long_neg.validate_fields(long_resp);
    ASSERT_TRUE(long_res.has_value() && long_res->selected_subprotocol_ == selected);

    const websocket_client_negotiation strict_client({.deflate_ = {.compression_ = {.enabled_ = true, .server_max_window_bits_ = 10}, .offer_client_max_window_bits_ = false}});
    for (const std::string_view ext : {"permessage-deflate", "permessage-deflate; server_no_context_takeover; server_max_window_bits=11", "permessage-deflate; server_no_context_takeover; server_max_window_bits=10; client_max_window_bits=9", "permessage-deflate; server_no_context_takeover; server_max_window_bits=10; unknown", "permessage-deflate; server_no_context_takeover; server_max_window_bits=10; server_max_window_bits=10"}) {
        EXPECT_FALSE(validate_ext(strict_client, {{"sec-websocket-extensions", ext}}).has_value()) << ext;
    }
    EXPECT_FALSE(validate_ext(strict_client, {{"sec-websocket-protocol", "unoffered"}}).has_value());

    const websocket_client_negotiation open_win({.deflate_ = {.compression_ = {.enabled_ = true, .server_no_context_takeover_ = false, .client_no_context_takeover_ = false}}});
    const websocket_client_negotiation lim_win({.deflate_ = {.compression_ = {.enabled_ = true, .server_no_context_takeover_ = false, .client_no_context_takeover_ = false, .client_max_window_bits_ = 9}}});
    const websocket_client_negotiation hint_no_tk({.deflate_ = {.compression_ = {.enabled_ = true, .server_no_context_takeover_ = false, .client_no_context_takeover_ = true}}});
    const websocket_client_negotiation multi({.deflate_ = {.compression_ = {.enabled_ = true, .server_no_context_takeover_ = false, .server_max_window_bits_ = 12}}});
    EXPECT_TRUE(validate_ext(open_win, {{"sec-websocket-extensions", "permessage-deflate; server_max_window_bits=10"}}).has_value());
    for (const auto& [ext, bits] : std::array<std::pair<std::string_view, int>, 3>{{{"permessage-deflate; client_max_window_bits=10", 9}, {"permessage-deflate", 9}, {"permessage-deflate; client_max_window_bits=8", 8}}}) {
        const auto acc = validate_ext(lim_win, {{"sec-websocket-extensions", ext}});
        ASSERT_TRUE(acc.has_value() && acc->client_max_window_bits_.value_or(15) == bits) << ext;
    }
    const auto hint_res = validate_ext(hint_no_tk, {{"sec-websocket-extensions", "permessage-deflate"}});
    const auto multi_ok = validate_ext(multi, {{"sec-websocket-extensions", " , permessage-deflate; server_max_window_bits=10 , "}});
    ASSERT_TRUE(hint_res && hint_res->client_no_context_takeover_ && multi_ok && multi_ok->enabled_ && multi_ok->server_max_window_bits_ == std::optional<int>(10));
    constexpr auto selection = "permessage-deflate; server_max_window_bits=10"sv;
    for (const auto empty : {""sv, " , "sv}) {
        EXPECT_EQ(validate_ext(multi, {{"Sec-WebSocket-Extensions", empty}, {"sec-websocket-extensions", selection}}), multi_ok);
        EXPECT_EQ(validate_ext(multi, {{"sec-websocket-extensions", selection}, {"Sec-WebSocket-Extensions", empty}}), multi_ok);
        EXPECT_EQ(validate_ext(multi, {{"Sec-WebSocket-Extensions", empty}, {"sec-websocket-extensions", empty}}), tl::unexpected(websocket_client_handshake_error::extensions));
    }

    for (const auto& lines : std::array<std::vector<header_pair>, 5>{{{{"sec-websocket-extensions", "permessage-deflate; server_max_window_bits=10"}, {"sec-websocket-extensions", "permessage-deflate; server_max_window_bits=10"}}, {{"sec-websocket-extensions", "permessage-deflate; server_max_window_bits=10, permessage-deflate; server_max_window_bits=10"}}, {{"sec-websocket-extensions", "permessage-deflate; server_max_window_bits=10"}, {"sec-websocket-extensions", "x-unknown-ext"}}, {{"sec-websocket-extensions", "permessage-deflate; server_max_window_bits=10, x-unknown-ext"}}, {{"sec-websocket-extensions", " , "}}}}) {
        EXPECT_EQ(validate_ext(multi, lines), tl::unexpected(websocket_client_handshake_error::extensions));
    }

    const client_handshake h2_client;
    const websocket_client_negotiation h2_neg({});
    for (const auto& [name, value] : std::array<header_pair, 6>{{{"connection", "keep-alive"}, {"upgrade", "websocket"}, {"keep-alive", "timeout=5"}, {"proxy-connection", "keep-alive"}, {"transfer-encoding", "chunked"}, {"te", "trailers"}}}) {
        const auto response = h2_client.parse("HTTP/1.1 200 OK\r\n" + std::string(name) + ": " + std::string(value) + "\r\n\r\n");
        EXPECT_EQ(validate_extended_connect_websocket_client_response(h2_neg, response.head(), http_stream_end::keep_open), tl::unexpected(websocket_client_handshake_error::forbidden_field)) << name;
    }
}

TEST(Ruvia, ws_upgrade_and_extended_connect_apply_different_success_rules) {
    constexpr std::array protocols{"chat"sv};
    const client_handshake upgrade({}, protocols);
    const websocket_client_negotiation connect({.subprotocols_ = protocols});
    // A non-200 2xx establishes a CONNECT tunnel, not an HTTP/1 Upgrade
    // (RFC 9110 §9.3.6, RFC 8441 §5). The subprotocol still has to match.
    const auto accepted = upgrade.parse("HTTP/1.1 202 Accepted\r\nSec-WebSocket-Protocol: chat\r\n\r\n");
    EXPECT_EQ(upgrade.validate(accepted), tl::unexpected(websocket_client_handshake_error::response_status));
    const auto result = validate_extended_connect_websocket_client_response(connect, accepted.head(), http_stream_end::keep_open);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->selected_subprotocol_, "chat");
    const auto unoffered = upgrade.parse("HTTP/1.1 202 Accepted\r\nSec-WebSocket-Protocol: Chat\r\n\r\n");
    EXPECT_EQ(validate_extended_connect_websocket_client_response(connect, unoffered.head(), http_stream_end::keep_open), tl::unexpected(websocket_client_handshake_error::subprotocol));
}

TEST(Ruvia, ws_close_code_validation_and_role_rules) {
    for (const std::int64_t input : {std::numeric_limits<std::int64_t>::min(), std::int64_t{-64536}, std::int64_t{-1}, std::int64_t{0}, std::int64_t{999}, std::int64_t{1004}, std::int64_t{1005}, std::int64_t{1006}, std::int64_t{1015}, std::int64_t{1016}, std::int64_t{2999}, std::int64_t{5000}, std::int64_t{66536}, std::numeric_limits<std::int64_t>::max()}) {
        EXPECT_FALSE(websocket_close_code::try_from_value(input).has_value());
        EXPECT_THROW((void)websocket_close_code(input), std::invalid_argument);
    }
    constexpr auto u64_max = std::numeric_limits<std::uint64_t>::max();
    EXPECT_FALSE(websocket_close_code::try_from_value(u64_max).has_value());
    EXPECT_THROW((void)websocket_close_code(u64_max), std::invalid_argument);

    mask_source source;
    for (const std::uint64_t input : {1000u, 1003u, 1007u, 1014u, 3000u, 3999u, 4000u, 4999u, 1010u}) {
        http_io_buffer cli_in, srv_in;
        auto sender = client(cli_in, source);
        websocket_protocol receiver(srv_in);
        const auto code = websocket_close_code(input);
        EXPECT_EQ(sender.submit_close(code, "checked"), websocket_close_submit_status::accepted);
        srv_in.append(drain(sender));
        expect_close(receiver, code, "checked");
    }

    http_io_buffer srv_in, cli_in, ext_in;
    websocket_protocol sender(srv_in), ext_server;
    const std::string reason(123, 'x');
    const auto close_payload = "\x03\xe8" + reason;
    EXPECT_FALSE(websocket_close_payload_failure(close_payload));
    EXPECT_EQ(websocket_close_payload_failure(close_payload + "x"), websocket_protocol_failure::protocol_error);
    EXPECT_TRUE(sender.submit_close(websocket_close_code(1010), {}) == websocket_close_submit_status::invalid_code && sender.submit_frame(websocket_opcode::text, "still-open") == websocket_frame_submit_status::accepted && sender.submit_close(websocket_close_status::normal_closure, "\xff"sv) == websocket_close_submit_status::invalid_reason && sender.submit_close(websocket_close_status::normal_closure, std::string(124, 'x')) == websocket_close_submit_status::reason_too_large && sender.submit_close(websocket_close_status::normal_closure, reason) == websocket_close_submit_status::accepted);
    auto receiver = client(cli_in, source);
    cli_in.append(drain(sender));
    expect_message(receiver, "still-open");
    expect_close(receiver, websocket_close_status::normal_closure, reason);

    auto ext_client = client(ext_in, source);
    ASSERT_TRUE(ext_client.submit_close(websocket_close_code(1010), "permessage-deflate") == websocket_close_submit_status::accepted && ext_server.feed(drain(ext_client)) == websocket_feed_status::accepted);
    expect_close(ext_server, websocket_close_code(1010), "permessage-deflate");
    ASSERT_TRUE(ext_server.output_plan().frame_text() == "\x88\x00"sv && ext_server.output_plan().disposition() == websocket_transport_disposition::end_transport && ext_client.feed(drain(ext_server)) == websocket_feed_status::accepted);
    ext_server.commit_transport_end();
    expect_close(ext_client, std::nullopt, "");
    EXPECT_EQ(ext_client.liveness_mode(), websocket_liveness_mode::awaiting_peer_eof);
    ext_client.notify_transport_eof();
    EXPECT_EQ(ext_client.output_plan().disposition(), websocket_transport_disposition::end_transport);
}

TEST(Ruvia, ws_rfc7692_negotiated_windows_and_interleaved_senders) {
    test_deflate_pool shared;
    const std::string payload(300, 'x');
    for (int srv_win = 8; srv_win <= 15; ++srv_win) {
        const int cli_win = 23 - srv_win;
        const client_handshake offer({}, {}, {.compression_ = {.enabled_ = true, .server_max_window_bits_ = srv_win, .client_max_window_bits_ = cli_win}});
        negotiated_pair neg;
        ASSERT_NO_FATAL_FAILURE(negotiate_deflate(offer, {}, neg));
        ASSERT_TRUE(neg.server_comp_.server_max_window_bits_ == srv_win && neg.client_comp_.server_max_window_bits_ == srv_win && neg.client_comp_.client_max_window_bits_ == cli_win);

        server_endpoint server(neg.server_comp_, shared.provider());
        client_endpoint peer(neg.client_comp_);
        const auto xfer = [](auto& s, auto& r, std::string_view text) {
            const std::array frags{""sv, text, ""sv};
            for (std::size_t i = 0; i < frags.size(); ++i) {
                const bool fin = i + 1 == frags.size();
                (void)send_checked_frame(s, r, websocket_opcode::text, frags[i], (i == 0 ? 0x41U : 0U) | (fin ? 0x80U : 0U), {.final_ = fin});
                if (fin) {
                    expect_message(r.protocol_, text);
                } else {
                    EXPECT_FALSE(r.protocol_.next_event());
                }
            }
        };
        for (const auto text : {""sv, std::string_view(payload)}) {
            xfer(server, peer, text);
            xfer(peer, server, text);
        }
    }

    const websocket_compression comp{.enabled_ = true};
    websocket_protocol first({.compression_ = comp, .shared_deflate_ = shared.provider()}), second({.compression_ = comp, .shared_deflate_ = shared.provider()});
    const auto prefix = window_probe_prefix(1024), other = std::string(prefix.rbegin(), prefix.rend()), independent = other + other;
    ASSERT_TRUE(first.submit_frame(websocket_opcode::binary, prefix, {.final_ = false}) == websocket_frame_submit_status::accepted && second.submit_frame(websocket_opcode::binary, other, {.final_ = false}) == websocket_frame_submit_status::accepted);
    const auto finish = [&](websocket_protocol& s, const std::string& part) {
        ASSERT_EQ(s.submit_frame(websocket_opcode::binary, part), websocket_frame_submit_status::accepted);
        const auto wire = drain(s);
        ASSERT_TRUE(!wire.empty() && static_cast<unsigned char>(wire.front()) == 0x42U);
        client_endpoint peer(comp);
        peer.input_.append(wire);
        expect_message(peer.protocol_, part + part);
    };
    finish(second, other);
    finish(first, prefix);
    ASSERT_EQ(first.submit_frame(websocket_opcode::binary, independent), websocket_frame_submit_status::accepted);
    client_endpoint fresh(comp);
    fresh.input_.append(drain(first));
    expect_message(fresh.protocol_, independent);
}

TEST(Ruvia, ws_incomplete_provider_keeps_private_encoder_on_compression_fallback) {
    test_deflate_pool pool;
    auto provider = pool.provider();
    provider.acquire_encoder_ = nullptr;
    constexpr websocket_compression compression{.enabled_ = true, .server_no_context_takeover_ = true};
    websocket_protocol sender({.compression_ = compression, .shared_deflate_ = provider});
    client_endpoint peer(compression);

    // A trial that cannot shrink the message rolls back before sending it plain.
    ASSERT_EQ(sender.submit_frame(websocket_opcode::binary, "hello"), websocket_frame_submit_status::accepted);
    const auto wire = drain(sender);
    EXPECT_EQ(wire, "\x82\x05hello"sv);
    peer.input_.append(wire);
    expect_message(peer.protocol_, "hello", websocket_opcode::binary);
    for (const auto& slot : pool.encoders_) {
        EXPECT_EQ(slot, nullptr);
    }

    const std::string text(256, 'a');
    ASSERT_EQ(sender.submit_frame(websocket_opcode::text, text), websocket_frame_submit_status::accepted);
    peer.input_.append(drain(sender));
    expect_message(peer.protocol_, text, websocket_opcode::text);
}

TEST(Ruvia, ws_rfc7692_minimum_send_windows_and_directional_takeover) {
    test_deflate_pool shared;
    for (const bool no_takeover : {false, true}) {
        const client_handshake offer({}, {}, {.compression_ = {.enabled_ = true, .server_no_context_takeover_ = no_takeover, .client_no_context_takeover_ = false, .server_max_window_bits_ = 8}});
        negotiated_pair neg;
        ASSERT_NO_FATAL_FAILURE(negotiate_deflate(offer, {.deflate_ = {.context_takeover_ = true}}, neg));
        EXPECT_TRUE(neg.req_wire_.find("server_max_window_bits=8; client_max_window_bits\r\n") != std::string::npos && neg.resp_wire_.find("server_max_window_bits=8\r\n") != std::string::npos && neg.resp_wire_.find("client_max_window_bits") == std::string::npos);
        ASSERT_EQ(neg.client_comp_, (websocket_compression{.enabled_ = true, .server_no_context_takeover_ = no_takeover, .client_no_context_takeover_ = false, .server_max_window_bits_ = 8}));

        server_endpoint server(neg.server_comp_, shared.provider());
        expect_eight_bit_window_output(server.protocol_, websocket_frame_masking::unmasked);
        client_endpoint peer(neg.client_comp_);
        const auto probe = window_probe_prefix(1024);
        auto seed = probe;
        seed.append(20000 - seed.size(), 'x');
        for (const auto& text : {std::string_view(seed), std::string_view(probe)}) {
            ASSERT_EQ(peer.protocol_.submit_frame(websocket_opcode::binary, text), websocket_frame_submit_status::accepted);
            const auto wire = drain(peer.protocol_);
            ASSERT_TRUE((text.size() != probe.size() || wire.size() < 128U) && server.protocol_.feed(wire) == websocket_feed_status::accepted);
            expect_message(server.protocol_, text);
        }
    }

    for (const auto& [win, ext] : std::array<std::pair<std::optional<int>, std::string_view>, 4>{{{std::nullopt, "permessage-deflate; server_max_window_bits=15; client_max_window_bits=8"}, {15, "permessage-deflate; server_max_window_bits=15; client_max_window_bits=8"}, {8, "permessage-deflate; server_max_window_bits=15; client_max_window_bits=15"}, {8, "permessage-deflate; server_max_window_bits=15"}}}) {
        const websocket_client_negotiation neg({.deflate_ = {.compression_ = {.enabled_ = true, .server_no_context_takeover_ = false, .client_no_context_takeover_ = false, .client_max_window_bits_ = win}}});
        const auto accepted = validate_ext(neg, {{"sec-websocket-extensions", ext}});
        ASSERT_TRUE(accepted && accepted->server_max_window_bits_ == 15 && accepted->client_max_window_bits_ == 8) << ext;
        client_endpoint peer(*accepted);
        expect_eight_bit_window_output(peer.protocol_, websocket_frame_masking::masked);
    }

    const std::string srv_pat = "context-takeover-dictionary-seed-9876543210-context-takeover-dictionary-seed-9876543210-context-takeover-dictionary-seed-9876543210!", cli_pat(srv_pat.rbegin(), srv_pat.rend()), plain(4096, 'z');
    for (const bool srv_tk : {false, true}) {
        const client_handshake offer({}, {}, {.compression_ = {.enabled_ = true, .server_no_context_takeover_ = !srv_tk, .client_no_context_takeover_ = srv_tk, .server_max_window_bits_ = 10, .client_max_window_bits_ = 11}});
        negotiated_pair neg;
        ASSERT_NO_FATAL_FAILURE(negotiate_deflate(offer, {.deflate_ = {.context_takeover_ = true}}, neg));
        server_endpoint server(neg.server_comp_, shared.provider());
        client_endpoint peer(neg.client_comp_);
        const auto send_comp = [](auto& s, auto& r, std::string_view text) {
            const auto n = send_checked_frame(s, r, websocket_opcode::text, text, 0xc1);
            expect_message(r.protocol_, text);
            return n;
        };
        const auto send_plain = [&](auto& s, auto& r) {
            (void)send_checked_frame(s, r, websocket_opcode::text, std::string_view(plain).substr(0, 2048), 0x01, {.final_ = false, .compress_ = false});
            EXPECT_FALSE(r.protocol_.next_event());
            (void)send_checked_frame(s, r, websocket_opcode::text, std::string_view(plain).substr(2048), 0x80);
            expect_message(r.protocol_, plain);
        };
        const auto send_borrowed = [](auto& s, auto& r, std::string_view text, bool check_ptr) {
            ASSERT_EQ(s.protocol_.submit_borrowed_frame(websocket_opcode::text, text), websocket_frame_submit_status::accepted);
            EXPECT_TRUE(!check_ptr || s.protocol_.output_plan().borrowed_payload_text().data() == text.data());
            const auto wire = drain(s.protocol_);
            ASSERT_TRUE(!wire.empty() && static_cast<unsigned char>(wire.front()) == 0x81);
            r.input_.append(wire);
            expect_message(r.protocol_, text);
        };
        const auto s1 = send_comp(server, peer, srv_pat), c1 = send_comp(peer, server, cli_pat);
        send_plain(server, peer);
        send_plain(peer, server);
        send_borrowed(server, peer, "HELLO", true);
        send_borrowed(peer, server, "HELLO", false);
        send_borrowed(server, peer, "ok", true);
        const auto s2 = send_comp(server, peer, srv_pat), c2 = send_comp(peer, server, cli_pat);
        EXPECT_TRUE(srv_tk ? (s2 + 20 < s1 && c2 == c1) : (s2 == s1 && c2 < c1));
    }
}

TEST(Ruvia, ws_rfc7692_wire_examples_final_blocks_and_invalid_deflate) {
    client_endpoint peer({.enabled_ = true, .server_no_context_takeover_ = false});
    peer.input_.append("\x41\x03\xf2\x48\xcd"sv);
    EXPECT_FALSE(peer.protocol_.next_event());
    for (const auto& [wire, expected] : std::array<header_pair, 6>{{{"\x80\x04\xc9\xc9\x07\x00"sv, "Hello"}, {"\x81\x05World"sv, "World"}, {"\xc1\x05\xf2\x00\x11\x00\x00"sv, "Hello"}, {"\xc1\x0b\x00\x05\x00\xfa\xffHello\x00"sv, "Hello"}, {"\xc1\x08\xf3\x48\xcd\xc9\xc9\x07\x00\x00"sv, "Hello"}, {"\xc1\x0d\xf2\x48\x05\x00\x00\x00\xff\xff\xca\xc9\xc9\x07\x00"sv, "Hello"}}}) {
        peer.input_.append(wire);
        expect_message(peer.protocol_, expected);
    }

    for (const bool no_takeover : {false, true}) {
        mask_source mask;
        http_io_buffer input;
        auto rx = client(input, mask, protocol_byte_limit::unlimited(), {.enabled_ = true, .server_no_context_takeover_ = no_takeover});
        for (const auto& [wire, expected] : std::array<header_pair, 3>{{{"\xc1\x08\xf3\x48\xcd\xc9\xc9\x07\x00\x00"sv, "Hello"}, {"\xc1\x0c\xf3\x48\xcd\xc9\xc9\x07\x00\xf3\x00\x11\x00\x00"sv, "HelloHello"}, {"\xc1\x01\x00"sv, ""}}}) {
            input.append(wire);
            expect_message(rx, expected);
        }
        input.append("\xc1\x05\xf2\x00\x11\x00\x00"sv);
        if (no_takeover) {
            expect_error(rx, 1002);
        } else {
            expect_message(rx, "Hello");
        }
    }

    // The last stored block declares four missing bytes. The restored
    // 00 00 FF FF marker must never become binary application data.
    for (const auto wire : {"\xc1\x00"sv, "\xc1\x02\x03\x00"sv, "\xc2\x05\x00\x04\x00\xfb\xff"sv}) {
        mask_source mask;
        http_io_buffer input;
        auto rx = client(input, mask, protocol_byte_limit::unlimited(), {.enabled_ = true});
        input.append(wire);
        expect_error(rx, 1002);
        EXPECT_EQ(rx.submit_frame(websocket_opcode::text, "after-error"), websocket_frame_submit_status::not_open);
    }
}
