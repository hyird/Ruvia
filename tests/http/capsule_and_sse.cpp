#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "content_decoding_fixture.h"
#include "ruvia/byte_view.h"
#include "ruvia/http1_client_request.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_capsule.h"
#include "ruvia/http_connect_udp.h"
#include "ruvia/http_header.h"
#include "ruvia/http_multipart.h"
#include "ruvia/http_server_sent_events.h"

namespace {

using namespace ruvia;
using namespace std::string_view_literals;

template <typename t>
constexpr bool can_make_received_status = requires(t v) { http_received_status::try_from_value(v); };
enum class received_status_enum : unsigned { received_ok = 200 };
static_assert(can_make_received_status<std::int64_t> && can_make_received_status<std::uint64_t> && !can_make_received_status<char> && !can_make_received_status<bool> && !can_make_received_status<float> && !can_make_received_status<double> && !can_make_received_status<long double> && !can_make_received_status<received_status_enum>);

template <typename t>
concept decodes_udp = requires(t&& in) { decode_http_udp_datagram(std::forward<t>(in)); };
template <typename t>
concept prepares_dg = requires(const http_datagram_session& s, t&& in) { s.prepare_datagram(http_datagram_mode::raw, std::forward<t>(in)); };
template <typename t>
concept receives_dg = requires(const http_datagram_session& s, t&& in) { s.receive_datagram(http_datagram_mode::raw, std::forward<t>(in)); };
using byte_ilist = const std::initializer_list<std::byte>&;
static_assert(!decodes_udp<byte_ilist> && !prepares_dg<byte_ilist> && !receives_dg<byte_ilist>);

struct capture final {
    explicit capture(bool expect_datagram = false) noexcept :
        expect_datagram_(expect_datagram) {}
    std::string body_;
    std::uint64_t type_{0};
    std::size_t ends_{0}, calls_{0};
    bool expect_datagram_{false};
    void operator()(http_capsule_event ev) {
        ++calls_;
        if (expect_datagram_) {
            EXPECT_EQ(ev.type_, http_datagram_capsule_type);
        }
        type_ = ev.type_;
        body_.append(as_chars(ev.payload_));
        ends_ += ev.end_capsule_;
    }
    static void fn(void* ctx, http_capsule_event ev) {
        (*static_cast<capture*>(ctx))(ev);
    }
};

struct udp_collector final {
    http_datagram_session session_;
    std::string pending_;
    std::vector<std::string> received_;
    void operator()(http_capsule_event ev) {
        EXPECT_EQ(ev.type_, http_datagram_capsule_type);
        pending_.append(as_chars(ev.payload_));
        if (ev.end_capsule_) {
            const auto r = session_.receive_datagram(http_datagram_mode::connect_udp, as_bytes(pending_));
            ASSERT_TRUE(r && *r);
            received_.emplace_back(as_chars(**r));
            pending_.clear();
        }
    }
};

void append_capsule(std::string& wire, std::uint64_t type, std::string_view value) {
    std::array<char, 16> hdr{};
    const auto n = encode_http_capsule_header(as_mutable_bytes(std::span(hdr)), type, value.size());
    ASSERT_TRUE(n.has_value());
    wire.append(hdr.data(), *n).append(value);
}
std::vector<std::pair<std::uint64_t, std::string>> pull_blocks(http_capsule_decoder& dec, byte_view wire, std::size_t block, http_capsule_retention ret, capture& cap, bool check_step = false) {
    std::vector<std::pair<std::uint64_t, std::string>> out;
    for (std::size_t off = 0; off != wire.size();) {
        const auto n = (std::min)(block, wire.size() - off);
        const auto r = dec.feed_one(wire.subspan(off, n), off + n == wire.size() ? http_stream_end::end_stream : http_stream_end::keep_open, capture::fn, &cap, ret);
        EXPECT_TRUE(!r.holds<http_capsule_decode_failure>() && r.consumed_bytes() > 0 && r.consumed_bytes() <= n);
        if (r.holds<http_capsule_decode_failure>()) {
            break;
        }
        off += r.consumed_bytes();
        if (r.holds<http_capsule_boundary>()) {
            out.emplace_back(cap.type_, std::exchange(cap.body_, {}));
        }
        EXPECT_TRUE(!check_step || ((r.holds<http_capsule_boundary>() || r.holds<decode_need_input>()) && dec.state() == (off == wire.size() ? codec_state::finished : codec_state::active)));
    }
    return out;
}
std::string render_sse(const sse_message& msg) {
    const auto f = format_sse_message(msg);
    return std::string(f.data(), f.size());
}

struct parsed_event final {
    std::string type_, data_, id_;
    bool operator==(const parsed_event&) const = default;
};

std::vector<parsed_event> parse_chunks(sse_parser& parser, std::span<const std::string_view> chunks) {
    std::vector<parsed_event> events;
    for (auto chunk : chunks) {
        while (!chunk.empty() && parser.state() == codec_state::active) {
            const auto r = parser.parse(chunk);
            EXPECT_LE(r.consumed_bytes(), chunk.size());
            chunk.remove_prefix(r.consumed_bytes());
            if (const auto* ev = r.get_if<sse_event>()) {
                events.push_back({std::string(ev->type()), std::string(ev->data()), std::string(ev->last_event_id())});
            } else if (parser.state() == codec_state::active) {
                EXPECT_TRUE(chunk.empty());
            }
        }
    }
    return events;
}
std::vector<parsed_event> parse_chunks(sse_parser& parser, std::initializer_list<std::string_view> chunks) {
    return parse_chunks(parser, std::span<const std::string_view>(chunks.begin(), chunks.size()));
}
std::vector<parsed_event> parse_stream(std::span<const std::string_view> chunks) {
    sse_parser p;
    return parse_chunks(p, chunks);
}
std::vector<parsed_event> parse_stream(std::initializer_list<std::string_view> chunks) {
    return parse_stream(std::span<const std::string_view>(chunks.begin(), chunks.size()));
}
void expect_sse_limit_error(const sse_parse_result& r, sse_parser& p) {
    ASSERT_TRUE(r.holds<sse_parse_failure>() && r.get_if<sse_parse_failure>()->error() == sse_parse_error::event_limit_exceeded && p.state() == codec_state::failed);
}

constexpr auto whatwg_stream = ": comment\nevent: update\nid: 7\ndata: first\ndata:second\ndata\nunknown: x\n\ndata: next\n\nid\ndata:  spaced\n\n"sv;
const std::vector<parsed_event> whatwg_events{{"update", "first\nsecond\n", "7"}, {"message", "next", "7"}, {"message", " spaced", ""}};

}  // namespace

TEST(Ruvia, http_status_reason_and_protocol_error_contracts) {
    EXPECT_TRUE(http_status_code::try_from_value(std::int64_t{100}) == http_status::continue_ && http_status_code::try_from_value(std::uint64_t{599}) == http_status_code(599));
    for (const std::int64_t v : {std::int64_t{99}, std::int64_t{600}, std::int64_t{65736}, std::int64_t{-65336}, (std::numeric_limits<std::int64_t>::min)(), (std::numeric_limits<std::int64_t>::max)()}) {
        EXPECT_FALSE(http_status_code::is_valid_value(v) || http_status_code::try_from_value(v).has_value());
        EXPECT_THROW((void)http_status_code(v), std::invalid_argument);
    }
    for (const std::uint64_t v : {std::uint64_t{65736}, (std::numeric_limits<std::uint64_t>::max)()}) {
        EXPECT_FALSE(http_status_code::is_valid_value(v) || http_status_code::try_from_value(v).has_value());
        EXPECT_THROW((void)http_status_code(v), std::invalid_argument);
    }
    for (const std::int64_t v : {std::int64_t{-1}, std::int64_t{-65336}, std::int64_t{1000}, std::int64_t{65736}, std::int64_t{4'294'967'496}, (std::numeric_limits<std::int64_t>::min)(), (std::numeric_limits<std::int64_t>::max)()}) {
        EXPECT_FALSE(http_received_status::try_from_value(v).has_value());
    }
    for (const std::uint64_t v : {std::uint64_t{1000}, std::uint64_t{65736}, std::uint64_t{4'294'967'496}, (std::numeric_limits<std::uint64_t>::max)() - 65'335, (std::numeric_limits<std::uint64_t>::max)()}) {
        EXPECT_FALSE(http_received_status::try_from_value(v).has_value());
    }
    for (std::uint64_t v = 0; v <= 999; ++v) {
        const auto rec = http_received_status::try_from_value(v);
        ASSERT_TRUE(rec && rec->value() == v && rec->status() == (v >= 100 && v <= 599 ? http_status_code(v) : http_status::internal_server_error));
    }
    for (const auto& [code, phrase] : std::array<std::pair<http_status_code, std::string_view>, 7>{{{http_status::ok, "OK"}, {http_status::not_found, "Not Found"}, {http_status::content_too_large, "Content Too Large"}, {http_status_code(104), ""}, {http_status_code(299), ""}, {http_status_code(499), ""}, {http_status_code(599), ""}}}) {
        EXPECT_EQ(http_reason_phrase(code), phrase);
    }
    std::string source(200, 'x');
    const http_protocol_error bounded(http_status::content_too_large, static_text{"body_too_large"}, source);
    source.assign(200, 'y');
    EXPECT_TRUE(bounded.status() == http_status::content_too_large && bounded.code() == "body_too_large" && std::string_view(bounded.what()).size() == 127U && std::string_view(bounded.what()).find_first_not_of('x') == std::string_view::npos);
    const std::string ch = "\xe4\xb8\xad", fit = std::string(124, 'x') + ch, cross = std::string(125, 'x');
    const static_text inv{"invalid_request"};
    EXPECT_TRUE(std::string_view(http_protocol_error(http_status::bad_request, inv, fit + "x").what()) == fit && std::string_view(http_protocol_error(http_status::bad_request, inv, cross + ch).what()) == cross && std::string_view(http_protocol_error(http_status::bad_request, inv, "invalid \xe4\xff suffix").what()) == "invalid ");
    for (const auto& [err, st] : std::array<std::pair<http_parse_error, http_status_code>, 5>{{{http_parse_error::header_too_large, http_status::request_header_fields_too_large}, {http_parse_error::uri_too_long, http_status::uri_too_long}, {http_parse_error::unsupported_transfer_encoding, http_status::not_implemented}, {http_parse_error::unsupported_http_version, http_status::http_version_not_supported}, {http_parse_error::missing_host, http_status::bad_request}}}) {
        EXPECT_EQ(make_http_protocol_error(err).status(), st);
    }
}

TEST(Ruvia, http_connect_udp_template_format_parse_and_validation) {
    for (const auto host : {"example.test", "192.0.2.6", "2001:db8::42"}) {
        const auto path = format_http_connect_udp_path({.host_ = host, .port_ = 443});
        ASSERT_TRUE(path.has_value());
        const auto target = parse_http_connect_udp_path(*path);
        EXPECT_TRUE(target && target->host_ == host && target->port_ == 443);
    }
    EXPECT_FALSE(format_http_connect_udp_path({.host_ = "fe80::1%eth0", .port_ = 80}).has_value() || format_http_connect_udp_path({.host_ = "[::1]", .port_ = 80}).has_value() || format_http_connect_udp_path({.host_ = "example.test", .port_ = 0}).has_value());
    constexpr auto reg_name = "caf%C3%A9.test"sv;
    constexpr auto expanded = "/.well-known/masque/udp/caf%25C3%25A9.test/53/"sv;
    const auto path = format_http_connect_udp_path({.host_ = reg_name, .port_ = 53});
    ASSERT_TRUE(path);
    EXPECT_EQ(*path, expanded);
    const auto target = parse_http_connect_udp_path(expanded);
    ASSERT_TRUE(target);
    EXPECT_EQ(target->host_, reg_name);
    // A reg-name may contain sub-delimiters, but simple template expansion escapes them.
    constexpr auto encoded = "/.well-known/masque/udp/a%2Bb%3Bc.test/53/"sv;
    const auto expanded_name = format_http_connect_udp_path({.host_ = "a+b;c.test", .port_ = 53});
    ASSERT_TRUE(expanded_name);
    EXPECT_EQ(*expanded_name, encoded);
    const auto parsed_name = parse_http_connect_udp_path(encoded);
    ASSERT_TRUE(parsed_name);
    EXPECT_EQ(parsed_name->host_, "a+b;c.test");
    EXPECT_EQ(parse_http_connect_udp_path("/.well-known/masque/udp/a+b%3Bc.test/53/"), tl::unexpected(http_connect_udp_error::invalid_target));
    EXPECT_EQ(parse_http_connect_udp_path("/.well-known/masque/udp/a%2Bb;c.test/53/"), tl::unexpected(http_connect_udp_error::invalid_target));
    EXPECT_EQ(parse_http_connect_udp_path("/.well-known/masque/udp/bad%25xy.test/53/"), tl::unexpected(http_connect_udp_error::invalid_target));
    EXPECT_EQ(parse_http_connect_udp_path("/.well-known/masque/udp/fe80%3A%3A1%2525eth0/53/"), tl::unexpected(http_connect_udp_error::invalid_target));
    const auto dec = parse_http_connect_udp_path("/.well-known/masque/udp/2001%3Adb8%3A%3A42/%344%33/"), maxp = parse_http_connect_udp_path("/.well-known/masque/udp/example.test/%306%35%35%33%35/");
    ASSERT_TRUE(dec && dec->host_ == "2001:db8::42" && dec->port_ == 443 && maxp && maxp->port_ == 65535);
    for (const auto bad : {"/.well-known/masque/udp/2001:db8::42/443/", "/.well-known/masque/udp/host/65536/", "/.well-known/masque/udp/example.test/%30/", "/.well-known/masque/udp/example.test/6553%36/", "/.well-known/masque/udp/example.test/%2b443/", "/.well-known/masque/udp/example.test/44%/", "/.well-known/masque/udp/example.test/44%00/"}) {
        EXPECT_EQ(parse_http_connect_udp_path(bad), tl::unexpected(http_connect_udp_error::invalid_target)) << bad;
    }
    constexpr auto prefix = "/.well-known/masque/udp/"sv;
    for (std::size_t n = 0; n <= prefix.size(); ++n) {
        EXPECT_EQ(parse_http_connect_udp_path(prefix.substr(0, n)), tl::unexpected(http_connect_udp_error::invalid_path));
    }
    for (const auto bad : {"/.well-known/masque/udp//", "/.well-known/masque/udp/host/", "/.well-known/masque/udp/host/443", "/.well-known/masque/udp/host/443/extra/"}) {
        EXPECT_FALSE(parse_http_connect_udp_path(bad).has_value()) << bad;
    }
}

TEST(Ruvia, http_connect_udp_handshake_authority_and_field_matrix) {
    using enum http_protocol_version;
    using enum http_connect_udp_error;
    const std::array h1_f{http_header_view{"Host", "example.test"}, http_header_view{"Connection", "Upgrade"}, http_header_view{"Upgrade", "connect-udp"}, http_header_view{"Capsule-Protocol", "?1;version=1"}};
    const std::array ws_upg{http_header_view{"Upgrade", "websocket"}};
    EXPECT_TRUE(validate_http_connect_udp_request(http11, {.authority_ = "example.test", .target_ = "/proxy", .headers_ = h1_f}).has_value() && validate_http_connect_udp_response(http11, http_status::switching_protocols, h1_f).has_value());
    EXPECT_FALSE(validate_http_connect_udp_request(http10, {.authority_ = "example.test", .target_ = "/proxy", .headers_ = h1_f}).has_value() || validate_http_connect_udp_request(http11, {.method_ = "CONNECT", .authority_ = "example.test", .target_ = "/proxy", .headers_ = h1_f}).has_value() || validate_http_connect_udp_response(http11, http_status::ok, h1_f).has_value());
    EXPECT_EQ(validate_http_connect_udp_response(http11, http_status::switching_protocols, ws_upg), tl::unexpected(invalid_response));
    const std::array invalid_switches{
        std::array{h1_f[1], h1_f[2], http_header_view{"upgrade", "CONNECT-UDP"}},
        std::array{h1_f[1], http_header_view{"Upgrade", ""}, h1_f[2]},
        std::array{h1_f[1], http_header_view{"Upgrade", "connect-udp, CONNECT-UDP"}, h1_f[3]},
        std::array{h1_f[1], h1_f[2], http_header_view{"connection", "close"}},
    };
    for (const auto& fields : invalid_switches) {
        EXPECT_EQ(validate_http_connect_udp_response(http11, http_status::switching_protocols, fields), tl::unexpected(invalid_response));
    }
    const auto with_body = make_http_request("GET", "/proxy", h1_f, as_bytes("payload"));
    ASSERT_TRUE(with_body);
    EXPECT_EQ(validate_http_connect_udp_request(*with_body), tl::unexpected(invalid_request));
    for (const auto target : {"https://example.test/.well-known/masque/udp/192.0.2.1/443/", "https://example.test/.well-known/masque/udp/192.0.2.1/443/?target=1"}) {
        const auto request = make_http_request("GET", target, h1_f, {});
        ASSERT_TRUE(request) << target;
        EXPECT_TRUE(validate_http_connect_udp_request(*request)) << target;
    }

    std::array auth_f{http_header_view{"Host", ""}, http_header_view{"Connection", "Upgrade"}, http_header_view{"Upgrade", "connect-udp"}};
    for (const auto& [scheme, host, ok] : std::array<std::tuple<std::string_view, std::string_view, bool>, 7>{{{"https", "[0:0:0:0:0:0:0:1]:00443", true}, {"", "[::1]", true}, {"https", " [::1]:443\t", false}, {"https", "[::1]:80", false}, {"", "[::1]:0", false}, {"https", "[::2]:443", false}, {"https", "", false}}}) {
        auth_f[0] = {"Host", host};
        const auto res = validate_http_connect_udp_request(http11, {.scheme_ = scheme, .authority_ = "[::1]:", .target_ = "/proxy", .headers_ = auth_f});
        EXPECT_TRUE(ok ? res.has_value() : (res == tl::unexpected(invalid_request))) << host;
    }
    const std::array dup_host{http_header_view{"Host", "[::1]"}, auth_f[1], auth_f[2], http_header_view{"host", "[::1]"}};
    EXPECT_EQ(validate_http_connect_udp_request(http11, {.authority_ = "[::1]", .target_ = "/proxy", .headers_ = dup_host}), tl::unexpected(invalid_request));

    const std::array host_only{http_header_view{"host", "example.test"}};
    for (const auto version : {http2, http3}) {
        http_request_options options{.method_ = "CONNECT", .target_ = "/proxy", .protocol_version_ = version, .scheme_ = "https", .protocol_ = "connect-udp", .headers_ = host_only};
        const auto missing_authority = make_http_request(options);
        ASSERT_TRUE(missing_authority);
        EXPECT_EQ(validate_http_connect_udp_request(*missing_authority), tl::unexpected(invalid_request));

        options.authority_ = "example.test";
        const auto with_authority = make_http_request(options);
        ASSERT_TRUE(with_authority);
        EXPECT_TRUE(validate_http_connect_udp_request(*with_authority));
    }

    const std::array cap_true{http_header_view{"capsule-protocol", "?1"}}, cap_false{http_header_view{"Capsule-Protocol", "?0"}};
    const std::array upg_f{cap_true[0], http_header_view{"connection", "upgrade"}, http_header_view{"upgrade", "connect-udp"}};
    const std::array ka_f{cap_true[0], http_header_view{"Keep-Alive", "timeout=5"}}, cl0_f{cap_true[0], http_header_view{"Content-Length", "0"}}, cl5_f{cap_true[0], http_header_view{"Content-Length", "5"}}, te_ok{cap_true[0], http_header_view{"te", "trailers"}}, te_bad{cap_true[0], http_header_view{"te", "gzip"}};
    const auto h2 = [](std::string_view m, std::string_view p, std::string_view s, std::span<const http_header_view> h) {
        return http_request_head_view{.method_ = m, .protocol_ = p, .scheme_ = s, .authority_ = "example.test", .target_ = "/proxy", .headers_ = h};
    };
    for (const auto version : {http2, http3}) {
        const auto mixed = h2("CONNECT", "Connect-UDP", "https", cap_true);
        EXPECT_TRUE(validate_http_connect_udp_request(version, mixed));
        EXPECT_TRUE(validate_http_connect_udp_request_to_send(version, mixed));
        const std::array noncanonical{http_header_view{"capsule-protocol", "?1;flag=?1"}};
        const auto extension = h2("CONNECT", "connect-udp", "https", noncanonical);
        EXPECT_TRUE(validate_http_connect_udp_request(version, extension));
        EXPECT_EQ(validate_http_connect_udp_request_to_send(version, extension), tl::unexpected(invalid_capsule_protocol));
    }
    EXPECT_TRUE(validate_http_connect_udp_request(http2, h2("CONNECT", "connect-udp", "https", cap_true)).has_value() && validate_http_connect_udp_request_to_send(http2, h2("CONNECT", "connect-udp", "https", cap_true)).has_value() && validate_http_connect_udp_request(http2, h2("CONNECT", "connect-udp", "https", te_ok)).has_value() && validate_http_connect_udp_request_to_send(http2, h2("CONNECT", "connect-udp", "https", te_ok)).has_value());
    for (const auto& content : {http_request_content_plan::bytes(""sv), http_request_content_plan::bytes("payload"), http_request_content_plan::streaming()}) {
        auto request = h2("CONNECT", "connect-udp", "https", cap_true);
        request.content_ = content;
        EXPECT_EQ(validate_http_connect_udp_request_to_send(http2, request), tl::unexpected(invalid_request));
    }
    EXPECT_EQ(validate_http_connect_udp_request_to_send(http11, {.authority_ = "example.test", .headers_ = h1_f, .expectation_ = http_client_request_expectation::continue_}), tl::unexpected(invalid_request));
    const std::array expect{cap_true[0], http_header_view{"Expect", "100-continue"}};
    EXPECT_EQ(validate_http_connect_udp_request_to_send(http2, h2("CONNECT", "connect-udp", "https", expect)), tl::unexpected(invalid_request));
    std::array te_upgrade{h1_f[0], h1_f[1], h1_f[2], cap_true[0], te_ok[1]};
    const http_request_head_view te_request{.authority_ = "example.test", .headers_ = te_upgrade};
    EXPECT_EQ(validate_http_connect_udp_request_to_send(http11, te_request), tl::unexpected(invalid_request));
    te_upgrade[1] = {"Connection", "Upgrade, TE"};
    EXPECT_TRUE(validate_http_connect_udp_request_to_send(http11, te_request).has_value());
    te_upgrade[4] = {"TE", "chunked"};
    EXPECT_EQ(validate_http_connect_udp_request_to_send(http11, te_request), tl::unexpected(invalid_request));

    for (const auto host : {"example.test", "EXAMPLE.test", "example.test:443", "example.test:"}) {
        const std::array fields{cap_true[0], http_header_view{"host", host}};
        const auto request = h2("CONNECT", "connect-udp", "https", fields);
        EXPECT_TRUE(validate_http_connect_udp_request(http2, request).has_value()) << host;
        EXPECT_TRUE(validate_http_connect_udp_request_to_send(http2, request).has_value()) << host;
        const bool identical = host == "example.test"sv;
        const std::array h1_fields{fields[1], h1_f[1], h1_f[2], cap_true[0]};
        const http_request_head_view h1{.scheme_ = "https", .authority_ = "example.test", .target_ = "/proxy", .headers_ = h1_fields};
        EXPECT_TRUE(validate_http_connect_udp_request(http11, h1).has_value()) << host;
        EXPECT_EQ(validate_http_connect_udp_request_to_send(http11, h1).has_value(), identical) << host;
        EXPECT_EQ(validate_http_connect_udp_request(http3, request).has_value(), identical) << host;
        EXPECT_EQ(validate_http_connect_udp_request_to_send(http3, request).has_value(), identical) << host;
    }
    for (const auto& bad : std::array{h2("GET", "connect-udp", "https", cap_true), h2("CONNECT", "websocket", "https", cap_true), h2("CONNECT", "connect-udp", "", cap_true), h2("CONNECT", "connect-udp", "https", upg_f), h2("CONNECT", "connect-udp", "https", cl0_f), h2("CONNECT", "connect-udp", "https", cl5_f), h2("CONNECT", "connect-udp", "https", te_bad)}) {
        EXPECT_FALSE(validate_http_connect_udp_request(http2, bad).has_value());
    }
    for (const auto& bad : std::array{h2("CONNECT", "connect-udp", "https", te_bad), h2("CONNECT", "connect-udp", "https", ka_f), h2("CONNECT", "connect-udp", "not a valid scheme!", cap_true), h2("CONNECT", "connect-udp", "https", {}), h2("CONNECT", "connect-udp", "https", cap_false)}) {
        EXPECT_FALSE(validate_http_connect_udp_request_to_send(http2, bad).has_value());
    }
    EXPECT_TRUE(validate_http_connect_udp_response(http2, http_status::ok, cap_true).has_value() && !validate_http_connect_udp_response(http2, http_status::switching_protocols, cap_true).has_value());
    for (const std::uint16_t st : {std::uint16_t{204}, std::uint16_t{205}, std::uint16_t{206}}) {
        EXPECT_EQ(validate_http_connect_udp_response(http2, http_status_code(st), cap_true), tl::unexpected(invalid_response));
    }
    for (const std::span<const http_header_view> bad : {std::span<const http_header_view>(upg_f), std::span<const http_header_view>(ka_f), std::span<const http_header_view>(cl0_f), std::span<const http_header_view>(te_ok)}) {
        EXPECT_FALSE(validate_http_connect_udp_response(http2, http_status::ok, bad).has_value());
    }

    const std::array no_cap{http_header_view{"Host", "example.test"}, http_header_view{"Connection", "Upgrade"}, http_header_view{"Upgrade", "connect-udp"}}, list_resp{http_header_view{"Connection", "Upgrade"}, http_header_view{"Upgrade", ", connect-udp,"}, cap_true[0]};
    const std::array dup_cap{cap_true[0], cap_true[0]};
    const auto repeated = h2("CONNECT", "connect-udp", "https", dup_cap);
    EXPECT_TRUE(validate_http_connect_udp_request(http2, repeated));
    EXPECT_EQ(validate_http_connect_udp_request_to_send(http2, repeated), tl::unexpected(invalid_capsule_protocol));
    const std::array list_req{http_header_view{"Host", "example.test"}, http_header_view{"Connection", "Upgrade"}, http_header_view{"Upgrade", ", connect-udp, fallback"}, cap_true[0]};
    EXPECT_TRUE(validate_http_connect_udp_request(http11, {.authority_ = "example.test", .target_ = "/proxy", .headers_ = no_cap}).has_value() && validate_http_connect_udp_response(http11, http_status::switching_protocols, std::span(no_cap).subspan(1)).has_value() && validate_http_connect_udp_response(http2, http_status::ok, dup_cap).has_value() && validate_http_connect_udp_response(http2, http_status::ok, std::span<const http_header_view>{}).has_value());
    for (const auto val : {"1", "?0", "\"yes\""}) {
        const std::array ign{http_header_view{"Capsule-Protocol", val}};
        EXPECT_TRUE(validate_http_connect_udp_request(http2, h2("CONNECT", "connect-udp", "https", ign)).has_value() && validate_http_connect_udp_response(http2, http_status::ok, ign).has_value());
    }
    const auto parsed_list = make_http_request("GET", "/.well-known/masque/udp/192.0.2.1/443/", list_req, {});
    ASSERT_TRUE(parsed_list);
    EXPECT_TRUE(is_http_connect_udp_upgrade_request(*parsed_list));
    EXPECT_TRUE(validate_http_connect_udp_request(*parsed_list));
    EXPECT_TRUE(validate_http_connect_udp_response(http11, http_status::switching_protocols, list_resp));
    for (const auto& [host, conn] : std::array<std::pair<std::string_view, std::string_view>, 3>{{{"example.test", ", Upgrade, Cache-Control, Accept"}, {"invalid@host:99999", "Upgrade"}, {"other.test", "Upgrade"}}}) {
        const std::array bad{http_header_view{"Host", host}, http_header_view{"Connection", conn}, http_header_view{"Upgrade", "connect-udp"}, cap_true[0]};
        EXPECT_FALSE(validate_http_connect_udp_request_to_send(http11, {.method_ = "GET", .authority_ = "example.test", .target_ = "/proxy", .headers_ = bad}).has_value());
    }
    http1_server_request_parser h10_p;
    ASSERT_TRUE(h10_p.parse("GET /.well-known/masque/udp/192.0.2.1/443/ HTTP/1.0\r\nHost: example.test\r\nUpgrade: connect-udp\r\n\r\n").holds<decode_complete>() && !is_http_connect_udp_upgrade_request(h10_p.request()));
}

TEST(Ruvia, http_connect_udp_sender_checks_field_source_and_upgrade_intent) {
    using enum http_protocol_version;
    constexpr http_header_view capsule{"Capsule-Protocol", "?1"};
    constexpr http_header_view host{"Host", "example.test"};
    constexpr http_header_view upgrade{"Upgrade", "connect-udp"};
    constexpr http_header_view connection{"Connection", "Upgrade"};
    constexpr http_header_view condition{"If-Range", "\"v1\""};
    constexpr http_header_view h1[]{host, connection, upgrade, capsule, condition};
    constexpr http_header_view binary[]{capsule, condition};
    for (const auto version : {http11, http2, http3}) {
        const bool legacy = version == http11;
        http_request_head_view request{.method_ = legacy ? "GET" : "CONNECT", .protocol_ = "connect-udp", .authority_ = "example.test", .headers_ = legacy ? std::span<const http_header_view>(h1) : std::span<const http_header_view>(binary)};
        // RFC 9110 §13.1.5: do not generate If-Range without Range;
        // recipients ignore it and intermediaries can preserve it.
        EXPECT_TRUE(validate_http_connect_udp_request(version, request));
        EXPECT_EQ(validate_http_connect_udp_request_to_send(version, request), tl::unexpected(http_connect_udp_error::invalid_request));
        request.field_source_ = http_request_field_source::forwarded;
        EXPECT_TRUE(validate_http_connect_udp_request_to_send(version, request));
    }

    constexpr http_header_view closing[]{host, connection, upgrade, capsule, {"Connection", "close"}};
    EXPECT_EQ(validate_http_connect_udp_request_to_send(http11, {.authority_ = "example.test", .headers_ = closing}), tl::unexpected(http_connect_udp_error::invalid_request));
    constexpr http_header_view valid[]{host, connection, upgrade, capsule};
    EXPECT_EQ(validate_http_connect_udp_request_to_send(http11, {.protocol_ = "websocket", .authority_ = "example.test", .headers_ = valid}), tl::unexpected(http_connect_udp_error::invalid_request));
    constexpr http_header_view repeated[]{capsule, {"Origin", "https://app.example"}, {"origin", "null"}};
    EXPECT_EQ(validate_http_connect_udp_request_to_send(http2, {.method_ = "CONNECT", .protocol_ = "connect-udp", .authority_ = "example.test", .headers_ = repeated}), tl::unexpected(http_connect_udp_error::invalid_request));
}

TEST(Ruvia, http_connect_udp_response_checks_combined_field_lines) {
    using enum http_protocol_version;
    for (const auto version : {http11, http2, http3}) {
        const auto prepare = [version](std::string_view continuation) {
            http_response response;
            response.header("WWW-Authenticate", R"(Digest realm="proxy")");
            response.header("www-authenticate", continuation, http_response_header_mode::append);
            if (version == http11) {
                return prepare_http1_connect_udp_response(std::move(response)).has_value();
            }
            return prepare_http_connect_udp_response(std::move(response), version).has_value();
        };
        EXPECT_TRUE(prepare(R"(nonce="abc", Basic realm="other")"));
        EXPECT_FALSE(prepare(R"(nonce="abc", REALM="other")"));
    }
}

TEST(Ruvia, http_connect_udp_request_and_response_preparation) {
    using enum http_protocol_version;
    http_response h1_r, h2_r, h2_p, body_r;
    h1_r.status(http_status::created);
    h1_r.header("X-Proxy", "test");
    auto prep1 = prepare_http1_connect_udp_response(std::move(h1_r));
    ASSERT_TRUE(prep1 && prep1->headers().header("capsule-protocol") == "?1" && prep1->headers().header("x-proxy") == "test" && prep1->status() == http_status::switching_protocols);
    http_response_head_buffer head;
    ASSERT_TRUE(append_http1_response_head(*prep1, head).has_value());
    EXPECT_TRUE(head.view().starts_with("HTTP/1.1 101 ") && head.view().find("Connection: Upgrade\r\n") != std::string_view::npos && head.view().find("Content-Length:") == std::string_view::npos && head.view().find("Transfer-Encoding:") == std::string_view::npos);

    h2_r.status(http_status::created);
    h2_p.status(http_status::ok);
    h2_p.header("Capsule-Protocol", "?1;version=1");
    auto prep2 = prepare_http_connect_udp_response(std::move(h2_r), http2), prepp = prepare_http_connect_udp_response(std::move(h2_p), http2);
    ASSERT_TRUE(prep2 && prep2->status() == http_status::created && prep2->header("capsule-protocol") == "?1" && !prep2->header("connection") && !prep2->header("upgrade") && prepp && prepp->header("capsule-protocol") == "?1;version=1");

    for (const auto& [name, val, ver] : std::array<std::tuple<std::string_view, std::string_view, http_protocol_version>, 9>{{{"Content-Length", "0", http11}, {"Transfer-Encoding", "test", http11}, {"Content-Type", "application/octet-stream", http11}, {"Content-Encoding", "test", http11}, {"Connection", "test", http11}, {"Upgrade", "test", http11}, {"Trailer", "test", http11}, {"Capsule-Protocol", "?0", http11}, {"Keep-Alive", "timeout=5", http2}}}) {
        http_response inv;
        inv.status(http_status::ok);
        inv.header(name, val);
        if (ver == http11) {
            EXPECT_FALSE(prepare_http1_connect_udp_response(std::move(inv)).has_value()) << name;
        } else {
            EXPECT_FALSE(prepare_http_connect_udp_response(std::move(inv), ver).has_value()) << name;
        }
    }
    for (const std::uint16_t st : {std::uint16_t{204}, std::uint16_t{205}, std::uint16_t{206}}) {
        http_response inv;
        inv.status(http_status_code(st));
        EXPECT_FALSE(prepare_http_connect_udp_response(std::move(inv), http2).has_value());
    }
    body_r.body("forbidden");
    EXPECT_TRUE(!prepare_http1_connect_udp_response(std::move(body_r)).has_value() && prepare_http_connect_udp_response(http_response{}, http11) == tl::unexpected(http_connect_udp_error::invalid_response));

    std::array<char, 4096> buf{};
    const std::array req_f{http_header_view{"Capsule-Protocol", "?1"}, http_header_view{"X-Proxy", "test"}}, with_host{req_f[0], http_header_view{"Host", "[::1]:8443"}};
    const std::array dis_cap{http_header_view{"Capsule-Protocol", "?0"}};
    const auto origin = http_origin_view(ruvia::http_scheme::https, {.host_ = "[::1]", .port_ = 8443});
    const auto run_req = [&](std::string_view tgt, std::span<const http_header_view> hdrs) {
        return prepare_http1_client_request(origin, {.protocol_ = "connect-udp", .target_ = tgt, .headers_ = hdrs}, buf);
    };
    const auto ok = run_req("/udp", req_f), bad_t = run_req("relative", req_f), bad_h = run_req("/udp", with_host);
    const auto* prep = std::get_if<prepared_http1_client_request>(&ok);
    ASSERT_TRUE(prep && prep->head().starts_with("GET /udp HTTP/1.1\r\n") && prep->head().find("Host: [::1]:8443\r\n") != std::string_view::npos && prep->head().find("Upgrade: connect-udp\r\n") != std::string_view::npos && prep->head().find("Content-Length:") == std::string_view::npos && prep->head().find("Transfer-Encoding:") == std::string_view::npos);
    EXPECT_TRUE(std::holds_alternative<http1_client_request_prepare_error>(run_req("/udp", {})) && std::holds_alternative<http1_client_request_prepare_error>(run_req("/udp", dis_cap)));
    EXPECT_TRUE(std::holds_alternative<http1_client_request_prepare_error>(bad_t) && std::get<http1_client_request_prepare_error>(bad_t) == http1_client_request_prepare_error::invalid_target && std::holds_alternative<http1_client_request_prepare_error>(bad_h) && std::get<http1_client_request_prepare_error>(bad_h) == http1_client_request_prepare_error::host_header_managed_by_writer);
}

TEST(Ruvia, http_capsule_sf_and_datagram_session_contracts) {
    for (const auto val : {"?1;bytes=:YQ=:", "?1;bytes=:YQ==:", "?1;bytes=:YQ:", "?1;bytes=:YWJj:", "?1;bytes=:YWJ:", "?1;bytes=:YWJ=:", "?1;bytes=:YR==:", "?1;bytes=::", " ?1  "}) {
        EXPECT_EQ(parse_http_capsule_protocol(val), std::optional<bool>(true)) << val;
    }
    for (const auto val : {"?0", "?0;bytes=:YQ=:"}) {
        EXPECT_EQ(parse_http_capsule_protocol(val), std::optional<bool>(false)) << val;
    }
    for (const auto bad : {"?1, ?0", "true", "?1;bytes=:Y:", "?1;bytes=:Y=:", "?1;bytes=:YWJj=:", "?1;bytes=:YWJ==:", "?1;bytes=:YQ===:", "?1;bytes=:Y=Q:", "?1;bytes=:YQ$:", "?1;bytes=:YQ\n:", "?1;bytes=:YQ", "?1\t", "?1 \t", "\t?1"}) {
        EXPECT_FALSE(parse_http_capsule_protocol(bad).has_value()) << bad;
    }

    std::array<std::byte, 8> prefix{};
    for (const auto id : {std::uint64_t{0}, std::uint64_t{63}, std::uint64_t{64}, std::uint64_t{16384}, std::uint64_t{1} << 30, (std::uint64_t{1} << 62) - 1}) {
        const auto n = encode_http_udp_datagram_prefix(prefix, id);
        ASSERT_TRUE(n.has_value());
        const auto dec = decode_http_udp_datagram(std::span<const std::byte>(prefix).first(*n));
        ASSERT_TRUE(dec && dec->context_id_ == id && dec->payload_.empty());
    }
    EXPECT_TRUE(!decode_http_udp_datagram(byte_view{}).has_value() && encode_http_udp_datagram_prefix(prefix, std::uint64_t{1} << 62) == tl::unexpected(http_capsule_codec_error::value_out_of_range));

    http_datagram_session udp_s, raw_s;
    const auto up = udp_s.prepare_datagram(http_datagram_mode::connect_udp, as_bytes("udp"sv));
    ASSERT_TRUE(up.has_value());
    const std::string wire = std::string(as_chars(up->prefix())) + "udp", oversized(65528, 'x');
    capture cap(true);
    http_capsule_decoder dec;
    ASSERT_TRUE(dec.feed(as_bytes(wire), http_stream_end::end_stream, capture::fn, &cap).holds<decode_complete>());
    const auto urx = udp_s.receive_datagram(http_datagram_mode::connect_udp, as_bytes(cap.body_));
    ASSERT_TRUE(urx && *urx && as_chars(**urx) == "udp");
    cap.body_[0] = 2;
    const auto drop = udp_s.receive_datagram(http_datagram_mode::connect_udp, as_bytes(cap.body_));
    EXPECT_TRUE(drop && !*drop && !udp_s.prepare_datagram(http_datagram_mode::connect_udp, as_bytes(oversized)).has_value());
    udp_s.close_send();
    udp_s.close_receive();
    const auto ucl = udp_s.receive_datagram(http_datagram_mode::connect_udp, as_bytes(cap.body_));
    EXPECT_TRUE(!udp_s.prepare_datagram(http_datagram_mode::connect_udp, as_bytes("udp"sv)).has_value() && ucl && !*ucl);

    const auto opaque = "\1\0\xff"sv;
    const auto rp = raw_s.prepare_datagram(http_datagram_mode::raw, as_bytes(opaque)), ep = raw_s.prepare_datagram(http_datagram_mode::raw, byte_view{});
    ASSERT_TRUE(rp && ep);
    const auto rrx = raw_s.receive_datagram(http_datagram_mode::raw, rp->payload()), erx = raw_s.receive_datagram(http_datagram_mode::raw, ep->payload());
    ASSERT_TRUE(rrx && *rrx && as_chars(**rrx) == opaque && erx && *erx && (*erx)->empty());
    raw_s.close_receive();
    raw_s.close_send();
    const auto rcl = raw_s.receive_datagram(http_datagram_mode::raw, as_bytes(opaque));
    constexpr auto bad_mode = static_cast<http_datagram_mode>(0xff);
    EXPECT_TRUE(rcl && !*rcl && !raw_s.prepare_datagram(http_datagram_mode::raw, byte_view{}).has_value() && raw_s.prepare_datagram(bad_mode, as_bytes("\0udp"sv)) == tl::unexpected(http_datagram_error::invalid_mode) && raw_s.receive_datagram(bad_mode, as_bytes("\0udp"sv)) == tl::unexpected(http_datagram_error::invalid_mode));
}

TEST(Ruvia, http_capsule_decoder_push_pull_state_reset_and_budgets) {
    std::string one, two, three;
    append_capsule(one, 0x1234, "hello");
    two = one;
    append_capsule(two, 0, "");
    http_capsule_decoder dec, lam, pull, state_dec, trunc, ret_dec;
    capture c, lc, pc, c1, c2, ret_c;
    for (const char& b : two) {
        EXPECT_TRUE(dec.feed(as_bytes(std::string_view(&b, 1)), http_stream_end::keep_open, capture::fn, &c).holds<decode_need_input>());
    }
    EXPECT_TRUE(c.body_ == "hello" && c.ends_ == 2U && dec.feed(byte_view{}, http_stream_end::end_stream, capture::fn, &c).holds<decode_complete>());
    EXPECT_TRUE(lam.feed(as_bytes(two), http_stream_end::end_stream, std::ref(lc)).holds<decode_complete>() && lc.body_ == "hello" && lc.ends_ == 2U);
    EXPECT_TRUE(pull.feed_one(as_bytes(two), http_stream_end::end_stream, std::ref(pc)).holds<http_capsule_boundary>() && pc.body_ == "hello");

    EXPECT_TRUE(state_dec.state() == codec_state::active && state_dec.feed(as_bytes(one), http_stream_end::end_stream, capture::fn, &c1).holds<decode_complete>() && state_dec.state() == codec_state::finished && c1.body_ == "hello");
    const auto rep = state_dec.feed(as_bytes(one), http_stream_end::end_stream, capture::fn, &c1);
    EXPECT_TRUE(rep.holds<decode_complete>() && rep.consumed_bytes() == 0U && c1.body_ == "hello");
    state_dec.reset();
    for (std::size_t split = 1; split < one.size(); ++split) {
        const auto cut = state_dec.feed(as_bytes(one).first(split), http_stream_end::end_stream, nullptr, nullptr);
        EXPECT_TRUE(cut.holds<http_capsule_decode_failure>() && cut.get_if<http_capsule_decode_failure>()->error() == http_capsule_decode_error::truncated && state_dec.state() == codec_state::failed);
        state_dec.reset();
    }
    EXPECT_TRUE(state_dec.state() == codec_state::active && state_dec.feed(as_bytes(one), http_stream_end::end_stream, capture::fn, &c2).holds<decode_complete>() && state_dec.state() == codec_state::finished && c2.body_ == "hello");

    const std::vector<std::pair<std::uint64_t, std::string>> expected{{0x123456789ULL, "first"}, {0, ""}, {7, "last"}};
    for (const auto& [type, body] : expected) {
        append_capsule(three, type, body);
    }
    for (const std::size_t block : {std::size_t{1}, std::size_t{3}, three.size()}) {
        http_capsule_decoder pd;
        capture cap;
        EXPECT_EQ(pull_blocks(pd, as_bytes(three), block, http_capsule_retention::all, cap, true), expected);
        const auto end = pd.feed_one(byte_view{}, http_stream_end::end_stream, capture::fn, &cap);
        EXPECT_TRUE(cap.ends_ == 3U && end.holds<decode_complete>() && end.consumed_bytes() == 0U);
    }

    const std::array partial{std::byte{0}, std::byte{3}, std::byte{'a'}};
    const auto tr = trunc.feed_one(partial, http_stream_end::end_stream, nullptr, nullptr);
    EXPECT_TRUE(tr.holds<http_capsule_decode_failure>() && tr.get_if<http_capsule_decode_failure>()->error() == http_capsule_decode_error::truncated && tr.consumed_bytes() == partial.size());
    const auto w = as_bytes("\x17\1x"sv);
    ASSERT_TRUE(ret_dec.feed(w.first(1), http_stream_end::keep_open, std::ref(ret_c)).holds<decode_need_input>());
    EXPECT_THROW((void)ret_dec.feed_one(w.subspan(1), http_stream_end::end_stream, std::ref(ret_c), static_cast<http_capsule_retention>(0xff)), std::invalid_argument);
    ASSERT_TRUE(ret_dec.feed(w.subspan(1), http_stream_end::end_stream, std::ref(ret_c)).holds<decode_complete>() && ret_c.body_ == "x");

    const auto b = ruvia::test::make_multipart_boundary("b");
    EXPECT_THROW((void)multipart_parser({.boundary_ = b, .max_parts_ = 0}), std::invalid_argument);
    EXPECT_THROW((void)multipart_parser({.boundary_ = b, .max_metadata_bytes_ = 0}), std::invalid_argument);
    EXPECT_THROW((void)parse_multipart_body("--b--\r\n", {.boundary_ = b, .max_parts_ = 0}), std::invalid_argument);
    EXPECT_THROW((void)parse_multipart_body("--b--\r\n", {.boundary_ = b, .max_metadata_bytes_ = 0}), std::invalid_argument);
    EXPECT_THROW((void)http_capsule_decoder({.max_capsule_bytes_ = 0}), std::invalid_argument);
}

TEST(Ruvia, http_capsule_reset_during_delivery_preserves_framing_or_fails_the_stream) {
    http_capsule_decoder decoder;
    const auto wire = as_bytes("\x17\x03xyz"sv);
    const auto first = decoder.feed(wire.first(3), http_stream_end::keep_open, [&decoder](http_capsule_event event) {
        EXPECT_EQ(as_chars(event.payload_), "x");
        EXPECT_FALSE(event.end_capsule_);
        EXPECT_THROW(decoder.reset(), std::logic_error);
    });
    ASSERT_TRUE(first.holds<decode_need_input>());
    capture tail;
    ASSERT_TRUE(decoder.feed(wire.subspan(first.consumed_bytes()), http_stream_end::end_stream, std::ref(tail)).holds<decode_complete>());
    EXPECT_EQ(tail.type_, 0x17U);
    EXPECT_EQ(tail.body_, "yz");
    EXPECT_EQ(tail.ends_, 1U);

    decoder.reset();
    const auto reset = [&decoder](http_capsule_event) {
        decoder.reset();
    };
    EXPECT_THROW((void)decoder.feed_one(wire, http_stream_end::end_stream, reset), std::logic_error);
    const auto replay = decoder.feed(wire, http_stream_end::end_stream, nullptr, nullptr);
    ASSERT_TRUE(replay.holds<http_capsule_decode_failure>());
    EXPECT_EQ(replay.get_if<http_capsule_decode_failure>()->error(), http_capsule_decode_error::callback_failed);
    EXPECT_EQ(replay.consumed_bytes(), 0U);
    decoder.reset();
    EXPECT_TRUE(decoder.feed(wire, http_stream_end::end_stream, nullptr, nullptr).holds<decode_complete>());
}

TEST(Ruvia, http_capsule_retention_limits_fin_and_streaming) {
    using enum http_capsule_retention;
    std::string wire, dgrams;
    append_capsule(wire, 0x17, std::string(200, 'u'));
    append_capsule(wire, 0, std::string("\x03", 1) + std::string(200, 'c'));
    append_capsule(wire, 0, std::string("\x40\x00", 2) + "two-byte-zero");
    append_capsule(wire, 0, std::string("\0", 1) + "after");
    append_capsule(wire, 0, std::string("\xc0\x01", 2));
    append_capsule(wire, 0, std::string("\0", 1) + "next");
    const std::vector<std::pair<std::uint64_t, std::string>> kept_expected{{0, std::string("\x40\x00", 2) + "two-byte-zero"}, {0, std::string("\0", 1) + "after"}, {0, std::string("\xc0\x01", 2)}, {0, std::string("\0", 1) + "next"}};
    for (const std::size_t block : {std::size_t{1}, std::size_t{7}, wire.size()}) {
        http_capsule_decoder dec({.max_capsule_bytes_ = 100});
        capture cap;
        EXPECT_TRUE(pull_blocks(dec, as_bytes(wire), block, udp_payloads, cap) == kept_expected && dec.state() == codec_state::finished && cap.ends_ == kept_expected.size());
    }

    append_capsule(dgrams, 0x17, std::string(200, 'u'));
    append_capsule(dgrams, 0, "\x03kept");
    http_capsule_decoder dg_dec({.max_capsule_bytes_ = 100}), frag_dec, push_dec({.max_capsule_bytes_ = 3});
    capture dg_cap, push_cap(true);
    EXPECT_TRUE(dg_dec.feed(as_bytes(dgrams), http_stream_end::end_stream, capture::fn, &dg_cap, datagrams).holds<decode_complete>() && dg_cap.body_ == "\x03kept" && dg_cap.ends_ == 1U);
    for (const auto ret : {all, udp_payloads}) {
        std::string big;
        append_capsule(big, ret == all ? 0x17 : 0, std::string("\0", 1) + std::string(200, 'o'));
        http_capsule_decoder lim({.max_capsule_bytes_ = 100});
        const auto r = lim.feed(as_bytes(big), http_stream_end::keep_open, nullptr, nullptr, ret);
        EXPECT_TRUE(r.holds<http_capsule_decode_failure>() && r.get_if<http_capsule_decode_failure>()->error() == http_capsule_decode_error::limit_exceeded);
    }

    const auto ext_wire = as_bytes("\x17\x03pad\x00\x03one\x40\x40\x00\x40\x69\x00\x00\x03two"sv);
    for (const bool fin_on_dg : {false, true}) {
        const auto suf = ext_wire.subspan(3, ext_wire.size() - 3 - (fin_on_dg ? 0 : 5));
        http_capsule_decoder dec;
        capture cap(true);
        const auto p = dec.feed_one(ext_wire.first(3), http_stream_end::keep_open, std::ref(cap), datagrams), f = dec.feed_one(suf, http_stream_end::end_stream, std::ref(cap), datagrams);
        ASSERT_TRUE(p.holds<decode_need_input>() && p.consumed_bytes() == 3U && f.holds<http_capsule_boundary>() && f.consumed_bytes() == 7U && cap.body_ == "one" && cap.ends_ == 1U && dec.state() == codec_state::active);
        const auto tail = suf.subspan(f.consumed_bytes());
        const auto l = dec.feed_one(tail, http_stream_end::end_stream, std::ref(cap), datagrams);
        EXPECT_TRUE(l.consumed_bytes() == tail.size() && dec.state() == codec_state::finished && (fin_on_dg ? (l.holds<http_capsule_boundary>() && cap.body_ == "onetwo" && cap.ends_ == 2U) : (l.holds<decode_complete>() && cap.body_ == "one" && cap.ends_ == 1U)) && dec.feed_one({}, http_stream_end::keep_open, std::ref(cap), datagrams).holds<decode_complete>());
    }

    const auto p1 = as_bytes("\x17\x00\x00\x03\x00up\x00\x02\x40"sv), p2 = as_bytes("\x00\x36\x02ok\x00\x02\x40\x42\x00\x02\x00z"sv);
    udp_collector col;
    const auto s1 = frag_dec.feed(p1, http_stream_end::keep_open, std::ref(col), udp_payloads), s2 = frag_dec.feed_one(p2, http_stream_end::end_stream, std::ref(col), udp_payloads), s3 = frag_dec.feed_one(p2.subspan(1), http_stream_end::end_stream, std::ref(col), udp_payloads);
    EXPECT_TRUE(s1.holds<decode_need_input>() && s1.consumed_bytes() == p1.size() && s2.holds<http_capsule_boundary>() && s2.consumed_bytes() == 1U && s3.holds<http_capsule_boundary>() && s3.consumed_bytes() == p2.size() - 1 && frag_dec.state() == codec_state::finished && col.received_ == (std::vector<std::string>{"up", "", "z"}));

    for (const auto ret : {all, datagrams}) {
        http_capsule_decoder dec;
        capture cap;
        const auto pre = as_bytes("\0\x03\x40"sv), suf = as_bytes("\x02x\x17\0\0\x01\0"sv);
        ASSERT_TRUE(dec.feed_one(pre, http_stream_end::keep_open, capture::fn, &cap, udp_payloads).holds<decode_need_input>() && cap.body_.empty());
        const auto r2 = dec.feed_one(suf, http_stream_end::end_stream, capture::fn, &cap, ret);
        ASSERT_TRUE(r2.holds<http_capsule_boundary>() && r2.consumed_bytes() == 2U && cap.body_ == "\x40\x02x"sv && cap.ends_ == 1U);
        cap.body_.clear();
        const auto r3 = dec.feed_one(suf.subspan(2), http_stream_end::end_stream, capture::fn, &cap, udp_payloads);
        EXPECT_TRUE(r3.holds<http_capsule_boundary>() && r3.consumed_bytes() == suf.size() - 2 && cap.body_ == "\0"sv && cap.ends_ == 2U && dec.state() == codec_state::finished);
    }

    const auto f1 = "\x40\x17\x80\0\0\007abc"sv, f2 = "defg\xc0\0\0\0\0\0\0\0\x40\003x"sv, f3 = "yz\x40\x36\x40\x02ok"sv;
    const auto ps1 = push_dec.feed(as_bytes(f1), http_stream_end::keep_open, std::ref(push_cap), datagrams);
    ASSERT_TRUE(ps1.holds<decode_need_input>() && ps1.consumed_bytes() == f1.size() && push_cap.calls_ == 0U);
    const auto ps2 = push_dec.feed(as_bytes(f2), http_stream_end::keep_open, std::ref(push_cap), datagrams);
    ASSERT_TRUE(ps2.holds<decode_need_input>() && ps2.consumed_bytes() == f2.size() && push_cap.body_ == "x" && push_cap.ends_ == 0U);
    const auto ps3 = push_dec.feed(as_bytes(f3), http_stream_end::end_stream, std::ref(push_cap), datagrams);
    ASSERT_TRUE(ps3.holds<decode_complete>() && ps3.consumed_bytes() == f3.size() && push_cap.body_ == "xyz" && push_cap.ends_ == 1U);
}

TEST(Ruvia, http_udp_capsule_checks_payload_limit_when_context_id_completes) {
    constexpr auto retention = http_capsule_retention::udp_payloads;
    constexpr auto open = http_stream_end::keep_open;
    // RFC 9000 §16 permits an eight-byte encoding even for Context ID zero.
    std::array<std::byte, 16> header{};
    const auto size = encode_http_capsule_header(header, http_datagram_capsule_type, 8 + 65528);
    ASSERT_TRUE(size);
    const auto prefix = byte_view(header).first(*size);
    const auto context = as_bytes("\xc0\0\0\0\0\0\0\0"sv);
    http_capsule_decoder decoder;
    capture seen;
    ASSERT_TRUE(decoder.feed(prefix, open, std::ref(seen), retention).holds<decode_need_input>());
    ASSERT_TRUE(decoder.feed(context.first(7), open, std::ref(seen), retention).holds<decode_need_input>());
    const auto result = decoder.feed_one(context.last(1), open, std::ref(seen), retention);
    ASSERT_TRUE(result.holds<http_capsule_decode_failure>());
    EXPECT_EQ(result.get_if<http_capsule_decode_failure>()->error(), http_capsule_decode_error::limit_exceeded);
    EXPECT_EQ(seen.calls_, 0U);

    decoder.reset();
    ASSERT_TRUE(decoder.feed(prefix, open, std::ref(seen), retention).holds<decode_need_input>());
    EXPECT_TRUE(decoder.feed(as_bytes("\xc0\0\0\0\0\0\0\1"sv), open, std::ref(seen), retention).holds<decode_need_input>());
    EXPECT_EQ(seen.calls_, 0U);

    std::string wire;
    append_capsule(wire, http_datagram_capsule_type, std::string(as_chars(context)) + std::string(65527, 'x'));
    decoder.reset();
    udp_collector col;
    ASSERT_TRUE(decoder.feed(as_bytes(wire), http_stream_end::end_stream, std::ref(col), retention).holds<decode_complete>());
    ASSERT_EQ(col.received_.size(), 1U);
    EXPECT_EQ(col.received_.front().size(), 65527U);
}

TEST(Ruvia, capsule_header_uses_minimal_widths_and_writes_atomically) {
    std::array<std::byte, 7> header{};
    header.fill(std::byte{0xaa});
    const auto before = header;
    EXPECT_EQ(encode_http_capsule_header(std::span(header).first(5), 64, 16384), tl::unexpected(http_capsule_codec_error::output_too_small));
    EXPECT_EQ(header, before);
    EXPECT_EQ(encode_http_capsule_header(header, 64, std::uint64_t{1} << 62), tl::unexpected(http_capsule_codec_error::value_out_of_range));
    EXPECT_EQ(header, before);
    ASSERT_EQ(encode_http_capsule_header(header, 64, 16384), 6U);
    constexpr std::array expected{std::byte{0x40}, std::byte{0x40}, std::byte{0x80}, std::byte{0}, std::byte{0x40}, std::byte{0}, std::byte{0xaa}};
    EXPECT_EQ(header, expected);
}

TEST(Ruvia, http_udp_capsule_varint_matrix_and_write_plan_lengths) {
    const auto put_vi = [](std::string& w, std::size_t v, unsigned tag) {
        if (tag != 0) {
            w.push_back(static_cast<char>(tag << 6));
            w.append((std::size_t{1} << tag) - 2, '\0');
        }
        w.push_back(static_cast<char>(v));
    };
    const std::string payload("x\0y", 3);
    for (unsigned tt = 0; tt != 4; ++tt) {
        for (unsigned lt = 0; lt != 4; ++lt) {
            for (unsigned ct = 0; ct != 4; ++ct) {
                std::string wire, ctx, unk;
                const auto push = [&](std::size_t type, std::string_view val) {
                    put_vi(wire, type, tt);
                    put_vi(wire, val.size(), lt);
                    wire.append(val);
                };
                put_vi(ctx, 0, ct);
                put_vi(unk, 2, ct);
                unk.append(payload.size() + 1, 'u');
                push(0x17, "\0\x01\0"sv);
                push(0, ctx);
                const auto empty_end = wire.size();
                push(0, unk);
                push(0, ctx + payload);
                const auto payload_end = wire.size();
                push(0x36, "");
                const auto bytes = as_bytes(wire);
                for (std::size_t split = 0; split <= bytes.size(); ++split) {
                    http_capsule_decoder dec({.max_capsule_bytes_ = ctx.size() + payload.size()});
                    udp_collector col;
                    std::vector<std::size_t> bounds;
                    std::size_t off = 0;
                    for (const auto& [part_init, fin] : std::array<std::pair<byte_view, bool>, 2>{{{bytes.first(split), false}, {bytes.subspan(split), true}}}) {
                        auto part = part_init;
                        const auto end = fin ? http_stream_end::end_stream : http_stream_end::keep_open;
                        do {
                            const auto st = dec.feed_one(part, end, std::ref(col), http_capsule_retention::udp_payloads);
                            ASSERT_TRUE(st.consumed_bytes() <= part.size() && (part.empty() || st.consumed_bytes() != 0));
                            off += st.consumed_bytes();
                            part = part.subspan(st.consumed_bytes());
                            if (st.holds<http_capsule_boundary>()) {
                                bounds.push_back(off);
                            } else {
                                ASSERT_TRUE(part.empty() && (fin ? st.holds<decode_complete>() : st.holds<decode_need_input>()));
                            }
                        } while (!part.empty());
                    }
                    EXPECT_TRUE(bounds == (std::vector<std::size_t>{empty_end, payload_end}) && col.received_ == (std::vector<std::string>{"", payload}) && dec.state() == codec_state::finished);
                }
            }
        }
    }

    for (const std::size_t sz : {std::size_t{0}, std::size_t{62}, std::size_t{63}, std::size_t{16382}, std::size_t{16383}, std::size_t{65527}}) {
        std::string data(sz, '\xff');
        if (!data.empty()) {
            data[sz / 2] = '\0';
        }
        udp_collector col;
        const auto planned = col.session_.prepare_datagram(http_datagram_mode::connect_udp, as_bytes(data));
        ASSERT_TRUE(planned.has_value());
        const auto pre = planned->prefix(), body = planned->payload();
        http_capsule_decoder dec;
        for (std::size_t i = 0; i < pre.size(); ++i) {
            const bool last = i + 1 == pre.size() && body.empty();
            const auto st = dec.feed_one(pre.subspan(i, 1), last ? http_stream_end::end_stream : http_stream_end::keep_open, std::ref(col), http_capsule_retention::udp_payloads);
            ASSERT_TRUE(st.consumed_bytes() == 1U && (last ? st.holds<http_capsule_boundary>() : st.holds<decode_need_input>()));
        }
        if (!body.empty()) {
            const auto s1 = dec.feed_one(body.first(sz / 2), http_stream_end::keep_open, std::ref(col), http_capsule_retention::udp_payloads), s2 = dec.feed_one(body.subspan(sz / 2), http_stream_end::end_stream, std::ref(col), http_capsule_retention::udp_payloads);
            ASSERT_TRUE(s1.holds<decode_need_input>() && s1.consumed_bytes() == sz / 2 && s2.holds<http_capsule_boundary>() && s2.consumed_bytes() == body.size() - sz / 2);
        }
        EXPECT_TRUE(dec.state() == codec_state::finished && col.received_ == (std::vector<std::string>{data}));
    }
}

TEST(Ruvia, sse_formatting_validation_and_utf8_round_trip) {
    for (const auto& [msg, expected] : std::array<std::pair<sse_message, std::string_view>, 13>{{{{.data_ = "line1\nline2", .event_ = "update", .id_ = "7", .retry_ = std::chrono::milliseconds{3000}}, "event: update\nid: 7\nretry: 3000\ndata: line1\ndata: line2\n\n"}, {{.retry_ = std::chrono::milliseconds{3000}}, "retry: 3000\n\n"}, {{.event_ = "ping"}, "event: ping\n\n"}, {{}, "\n"}, {{.data_ = ""}, "data: \n\n"}, {{.id_ = std::string_view{}}, "id:\n\n"}, {{.data_ = "hi"}, "data: hi\n\n"}, {{.data_ = "a\rb"}, "data: a\ndata: b\n\n"}, {{.data_ = "a\nb"}, "data: a\ndata: b\n\n"}, {{.data_ = "a\r\nb"}, "data: a\ndata: b\n\n"}, {{.data_ = "a\r\rb"}, "data: a\ndata: \ndata: b\n\n"}, {{.data_ = "caf\xc3\xa9\r\n\xf0\x9f\x98\x80\r\n"}, "data: caf\xc3\xa9\ndata: \xf0\x9f\x98\x80\ndata: \n\n"}, {{.data_ = "caf\xc3\xa9", .event_ = "\xe2\x82\xac", .id_ = "\xf0\x9f\x98\x80"}, "event: \xe2\x82\xac\nid: \xf0\x9f\x98\x80\ndata: caf\xc3\xa9\n\n"}}}) {
        EXPECT_EQ(render_sse(msg), expected);
    }
    EXPECT_TRUE(render_sse({.retry_ = std::chrono::milliseconds{1}}).find("data:") == std::string::npos && render_sse({.data_ = "x\ry\r\rz"}).find('\r') == std::string::npos);
    for (const auto& bad : std::array{sse_message{.data_ = "x", .event_ = "a\nb"}, sse_message{.data_ = "x", .event_ = "a\rb"}, sse_message{.id_ = "1\n2"}, sse_message{.id_ = "a\0b"sv}, sse_message{.retry_ = std::chrono::milliseconds{-1}}, sse_message{.data_ = "\xff"sv}, sse_message{.data_ = "ok\r\n\xc3\r\nnext"}, sse_message{.event_ = "\xc3"sv}, sse_message{.id_ = "\xed\xa0\x80"sv}}) {
        EXPECT_THROW((void)format_sse_message(bad), std::invalid_argument);
    }

    std::string out = "x";
    out.resize(out.capacity(), 'x');
    out.back() = '\r';
    std::string exp = out;
    exp.append("event: ").push_back('\0');
    exp.append("\ndata: ").append(out.size() - 1, 'x').append("\ndata: ").push_back('\0');
    exp.append("\n\n");
    const std::string_view with_nul(out.data(), out.size() + 1);
    append_sse_message(out, {.data_ = with_nul, .event_ = with_nul.substr(out.size())});
    EXPECT_EQ(out, exp);

    std::string comment = "\r\nkeepalive\n\r";
    const std::string_view aliased(comment.data(), comment.size() + 1);
    ruvia::append_sse_comment(comment, aliased);
    EXPECT_EQ(comment, "\r\nkeepalive\n\r:\n: keepalive\n:\n: \0\n\n"sv);

    const auto frame = format_sse_message({.data_ = "\xef\xbb\xbf  caf\xc3\xa9: \r\n\0\xf0\x9f\x98\x80\r"sv, .event_ = " \xe2\x82\xac: update ", .id_ = " \xf0\x9f\x98\x80 ", .retry_ = std::chrono::milliseconds{120}});
    const std::string_view wire = frame;
    const std::vector<parsed_event> rt{{" \xe2\x82\xac: update ", std::string("\xef\xbb\xbf  caf\xc3\xa9: \n\0\xf0\x9f\x98\x80\n"sv), " \xf0\x9f\x98\x80 "}};
    for (std::size_t split = 0; split <= wire.size(); ++split) {
        sse_parser p;
        EXPECT_TRUE(parse_chunks(p, {wire.substr(0, split), wire.substr(split)}) == rt && p.reconnection_time() == std::chrono::milliseconds{120}) << split;
    }
}

TEST(Ruvia, sse_parser_whatwg_fields_chunks_line_endings_bom_retry_and_utf8) {
    sse_parser parser, byte_p, one_p, rp;
    EXPECT_TRUE(parse_chunks(parser, {whatwg_stream}) == whatwg_events && parser.state() == codec_state::active && parser.last_event_id().empty() && parse_chunks(parser, {"id: 9\nevent: ignored\n\n"}).empty() && parser.last_event_id() == "9");
    EXPECT_EQ(parse_chunks(parser, {"data:\n\n"}), (std::vector<parsed_event>{{"message", "", "9"}}));
    for (std::size_t split = 0; split <= whatwg_stream.size(); ++split) {
        EXPECT_EQ(parse_stream({whatwg_stream.substr(0, split), whatwg_stream.substr(split)}), whatwg_events) << split;
    }
    std::vector<parsed_event> byte_evs;
    for (std::size_t i = 0; i < whatwg_stream.size(); ++i) {
        const auto evs = parse_chunks(byte_p, {whatwg_stream.substr(i, 1)});
        byte_evs.insert(byte_evs.end(), evs.begin(), evs.end());
    }
    EXPECT_EQ(byte_evs, whatwg_events);

    constexpr auto in = "data: a\n\ndata: b\n\n: tail"sv, crlf = "data: first\r\n\r\ndata: second\n\n"sv;
    const auto r1 = one_p.parse(in);
    EXPECT_TRUE(r1.holds<sse_event>() && r1.consumed_bytes() == 9U && r1.get_if<sse_event>()->data() == "a");
    const auto r2 = one_p.parse(in.substr(9));
    EXPECT_TRUE(r2.holds<sse_event>() && r2.consumed_bytes() == 9U && r2.get_if<sse_event>()->data() == "b");
    const auto r3 = one_p.parse(in.substr(18));
    EXPECT_TRUE(!r3.holds<sse_event>() && r3.consumed_bytes() == 6U);
    constexpr auto first_sz = "data: first\r\n\r\n"sv.size();
    for (const auto chunk : {crlf, crlf.substr(0, first_sz - 1)}) {
        sse_parser p;
        const auto r = p.parse(chunk);
        ASSERT_TRUE(r.holds<sse_event>() && r.get_if<sse_event>()->data() == "first" && r.consumed_bytes() == (std::min)(first_sz, chunk.size()));
        EXPECT_EQ(parse_chunks(p, {crlf.substr(r.consumed_bytes())}), (std::vector<parsed_event>{{"message", "second", ""}}));
    }

    for (const auto& [chunks, ev] : std::array<std::pair<std::vector<std::string_view>, parsed_event>, 11>{{{{"data: a\r\ndata: b\rdata: c\n\r\n"}, {"message", "a\nb\nc", ""}}, {{"data: a\r", "\ndata: b\r", "\n\r", "\n"}, {"message", "a\nb", ""}}, {{"data: a\r", "data: b\r\r"}, {"message", "a\nb", ""}}, {{"data: a\r", "\r"}, {"message", "a", ""}}, {{"\xEF", "\xBB", "\xBF", "data: x\n\n"}, {"message", "x", ""}}, {{"\xEF\xBB\xBF\xEF\xBB\277data: y\n\ndata: z\n\n"}, {"message", "z", ""}}, {{"\xEF\xBB", "data: y\n\ndata: z\n\n"}, {"message", "z", ""}}, {{"\xEF", "\n\ndata: z\n\n"}, {"message", "z", ""}}, {{"id: a\0b\nevent: \xE2\x82\ndata: \xFF\xC3\ndata: caf\xC3\xA9\n\n"sv}, {"\xEF\xBF\xBD", "\xEF\xBF\xBD\xEF\xBF\xBD\ncaf\xC3\xA9", ""}}, {{"data: \xE2\x82\ndata: \xAC\n\n"}, {"message", "\xEF\xBF\xBD\n\xEF\xBF\xBD", ""}}, {{"data: \xF0\x9F\x92-\xFF-\xF1\x80\x80\n\n"}, {"message", "\xEF\xBF\xBD-\xEF\xBF\xBD-\xEF\xBF\xBD", ""}}}}) {
        EXPECT_EQ(parse_stream(chunks), (std::vector<parsed_event>{ev}));
    }

    EXPECT_TRUE(!rp.reconnection_time().has_value() && parse_chunks(rp, {"retry: 3000\n"}).empty() && rp.reconnection_time() == std::chrono::milliseconds{3000});
    for (const std::string_view bad : {"retry: 12a\n", "retry:\n", "retry\n", "retry: -5\n", "retry:  7\n", "retry: 1.5\n", "retry: +1\n"}) {
        EXPECT_TRUE(parse_chunks(rp, {bad}).empty() && rp.reconnection_time() == std::chrono::milliseconds{3000}) << bad;
    }
    EXPECT_TRUE(parse_chunks(rp, {"retry: 12", "34\r\n"}).empty() && rp.reconnection_time() == std::chrono::milliseconds{1234} && parse_chunks(rp, {"retry: 0\n"}).empty() && rp.reconnection_time() == std::chrono::milliseconds{0} && parse_chunks(rp, {"retry: 99999999999999999999999999\n"}).empty() && rp.reconnection_time() == std::chrono::milliseconds::max());
}

TEST(Ruvia, sse_long_fields_preserve_line_boundaries_and_malformed_subparts) {
    const std::string prefix = std::string(15, 'a') + "中文事件流数据中文事件流数据";
    const auto data = prefix + "\r\n" + std::string(33, 'b') + '\0';
    EXPECT_EQ(format_sse_message({.data_ = data}), "data: " + prefix + "\ndata: " + std::string(33, 'b') + '\0' + "\n\n");
    const auto id = std::string(31, 'i') + '\0' + "ignored";
    const auto broken = prefix + "\xf0\x9f\x92";
    EXPECT_THROW((void)format_sse_message({.id_ = id}), std::invalid_argument);
    EXPECT_THROW((void)format_sse_message({.data_ = broken}), std::invalid_argument);
    const auto message = "id: keep\r\nid: " + id + "\r\ndata: " + broken + "\r\ndata: \x80Z\r\n\r\n";
    const std::string_view wire(message);
    const std::vector<parsed_event> expected{{"message", prefix + "\xef\xbf\xbd\n\xef\xbf\xbdZ", "keep"}};
    for (std::size_t split = 0; split <= wire.size(); ++split) {
        EXPECT_EQ(parse_stream({wire.substr(0, split), wire.substr(split)}), expected) << split;
    }
}

TEST(Ruvia, sse_utf8_repair_preserves_valid_spans_across_line_and_chunk_boundaries) {
    constexpr auto wire = "data:x\r\ndata:123456789abcdef\xf0\x9f\x92-\xff-middle-\xe2\x82-end\r\n\r\n"sv;
    const std::vector<parsed_event> expected{{"message", "x\n123456789abcdef\xef\xbf\xbd-\xef\xbf\xbd-middle-\xef\xbf\xbd-end", ""}};
    for (std::size_t split = 0; split <= wire.size(); ++split) {
        EXPECT_EQ(parse_stream({wire.substr(0, split), wire.substr(split)}), expected) << split;
    }
    EXPECT_EQ(format_sse_message({.data_ = "a\r\n\xc3\xa9\n1234567890"}), "data: a\ndata: \xc3\xa9\ndata: 1234567890\n\n");
}

TEST(Ruvia, sse_replacement_event_type_reuses_the_previous_type_budget) {
    constexpr auto wire = "data:x\r\nevent:old\r\nevent:new\r\n\r\n"sv;
    for (std::size_t split = 0; split <= wire.size(); ++split) {
        sse_parser parser({.event_limit_ = protocol_byte_limit::limited(5)});
        EXPECT_EQ(parse_chunks(parser, {wire.substr(0, split), wire.substr(split)}), (std::vector<parsed_event>{{"new", "x", ""}})) << split;
    }
    sse_parser parser({.event_limit_ = protocol_byte_limit::limited(5)});
    EXPECT_EQ(parse_chunks(parser, {"event:older\nevent\ndata:test\n\n"}), (std::vector<parsed_event>{{"message", "test", ""}}));
    EXPECT_EQ(parse_chunks(parser, {"event:older\nevent:\xff\ndata:x\n\n"}), (std::vector<parsed_event>{{"\xef\xbf\xbd", "x", ""}}));
    expect_sse_limit_error(parser.parse("data:x\nevent:old\nevent:long\n\n"), parser);
}

TEST(Ruvia, sse_decoded_data_limit_applies_before_later_fields) {
    constexpr auto wire = "retry:7\nevent:a\ndata:x\ndata:\xff\r\nretry:9\nevent:\n\n"sv;
    constexpr auto line_end = wire.find('\r') + 1;
    for (std::size_t split = 0; split < line_end; ++split) {
        sse_parser parser({.event_limit_ = protocol_byte_limit::limited(6)});
        ASSERT_TRUE(parser.parse(wire.substr(0, split)).holds<decode_need_input>());
        const auto result = parser.parse(wire.substr(split));
        expect_sse_limit_error(result, parser);
        EXPECT_EQ(result.consumed_bytes(), line_end - split);
        EXPECT_EQ(parser.reconnection_time(), std::chrono::milliseconds{7});
    }
    sse_parser exact({.event_limit_ = protocol_byte_limit::limited(7)});
    EXPECT_EQ(parse_chunks(exact, {wire.substr(0, line_end), wire.substr(line_end)}), (std::vector<parsed_event>{{"message", "x\n\xef\xbf\xbd", ""}}));
    EXPECT_EQ(exact.reconnection_time(), std::chrono::milliseconds{9});
}

TEST(Ruvia, sse_parser_event_limits_nul_id_utf8_repair_and_lifecycle) {
    constexpr auto nul_id = "id: old\r\nid: 12345678\0ignored-suffix\r\ndata: ok\r\n\r\n"sv, off_wire = "data: caf\xc3\xa9 au lait\r\n\r\n"sv, inter_wire = "data: abcdefgh\r\nevent: \xff\r\ndata\r\n\r\n"sv;
    for (std::size_t split = 0; split <= nul_id.size(); ++split) {
        sse_parser p({.event_limit_ = protocol_byte_limit::limited(8)});
        EXPECT_EQ(parse_chunks(p, {nul_id.substr(0, split), nul_id.substr(split)}), (std::vector<parsed_event>{{"message", "ok", "old"}})) << split;
    }
    sse_parser nul_over({.event_limit_ = protocol_byte_limit::limited(8)}), lim8({.event_limit_ = protocol_byte_limit::limited(8)}), lim4({.event_limit_ = protocol_byte_limit::limited(4)}), lim11({.event_limit_ = protocol_byte_limit::limited(11)});
    expect_sse_limit_error(nul_over.parse("id: 123456789\0ignored-suffix\n"sv), nul_over);

    EXPECT_TRUE(parse_chunks(lim8, {"id: 1\ndata: 1234567\n\n"}) == (std::vector<parsed_event>{{"message", "1234567", "1"}}) && parse_chunks(lim8, {": " + std::string(1000, 'c') + "\nignored: " + std::string(1000, 'i') + "\n"}).empty() && lim8.state() == codec_state::active);
    expect_sse_limit_error(lim8.parse("data: 1234\ndata: 567\n\n"), lim8);
    EXPECT_THROW((void)lim8.parse("data: x\n\n"), std::logic_error);
    lim8.finish_input();
    EXPECT_EQ(lim8.state(), codec_state::failed);
    lim8.reset();
    EXPECT_TRUE(lim8.state() == codec_state::active && lim8.last_event_id().empty() && parse_chunks(lim8, {"\xEF\xBB\277data: ok\n\n"}) == (std::vector<parsed_event>{{"message", "ok", ""}}) && parse_chunks(lim8, {"event: 123456789\n"}).empty() && lim8.state() == codec_state::failed);

    constexpr auto fail_end = "data: caf\xc3\xa9 au"sv.size();
    for (std::size_t split = 0; split <= off_wire.size(); ++split) {
        sse_parser p({.event_limit_ = protocol_byte_limit::limited(7)});
        const auto r1 = p.parse(off_wire.substr(0, split));
        if (split >= fail_end) {
            ASSERT_TRUE(r1.holds<sse_parse_failure>() && r1.consumed_bytes() == fail_end);
        } else {
            const auto r2 = p.parse(off_wire.substr(split));
            ASSERT_TRUE(r1.holds<decode_need_input>() && r1.consumed_bytes() == split && r2.holds<sse_parse_failure>() && r1.consumed_bytes() + r2.consumed_bytes() == fail_end);
        }
    }
    for (const std::string_view bad : {"data: \xFF\xFF\n\n", "data: \377ab\n\n", "event: e\ndata: \xFF\n\n", "event: \xFF\xFF\n", "id: \xFF\xFF\n\n"}) {
        expect_sse_limit_error(lim4.parse(bad), lim4);
        EXPECT_TRUE(lim4.last_event_id().empty());
        lim4.reset();
    }
    EXPECT_EQ(parse_chunks(lim4, {"data: \xFF\n\n"}), (std::vector<parsed_event>{{"message", "\xEF\xBF\xBD", ""}}));

    for (std::size_t split = 0; split <= inter_wire.size(); ++split) {
        sse_parser p({.event_limit_ = protocol_byte_limit::limited(13)});
        EXPECT_EQ(parse_chunks(p, {inter_wire.substr(0, split), inter_wire.substr(split)}), (std::vector<parsed_event>{{"\xef\xbf\xbd", "abcdefgh\n", ""}}));
    }
    const auto lr = lim11.parse(inter_wire);
    ASSERT_TRUE(lr.holds<sse_parse_failure>() && lr.consumed_bytes() == inter_wire.find("\r\ndata") + 1);

    sse_parser partial;
    ASSERT_TRUE(partial.parse("data:first\ndata:ascii").holds<decode_need_input>());
    ASSERT_TRUE(partial.parse("\xe2").holds<decode_need_input>());
    sse_parser resumed(std::move(partial));
    EXPECT_EQ(parse_chunks(resumed, {"\x82", "\xac\xff\nid:abc", "\xff\nevent:x", "\xff\n\n"}), (std::vector<parsed_event>{{"x\xef\xbf\xbd", "first\nascii\xe2\x82\xac\xef\xbf\xbd", "abc\xef\xbf\xbd"}}));

    sse_parser p, p2, fin;
    ASSERT_TRUE(p.parse("id: previous\nretry: 30\n\nevent: update\nid: next\ndata: pre").holds<decode_need_input>());
    sse_parser moved(std::move(p));
    EXPECT_TRUE(moved.last_event_id() == "previous" && moved.reconnection_time() == std::chrono::milliseconds{30} && parse_chunks(moved, {"fix\n\n"}) == (std::vector<parsed_event>{{"update", "prefix", "next"}}) && p.state() == codec_state::active && p.last_event_id().empty() && !p.reconnection_time().has_value());
    EXPECT_EQ(parse_chunks(p, {"data: fresh\n\n"}), (std::vector<parsed_event>{{"message", "fresh", ""}}));

    ASSERT_TRUE(p2.parse("id: old\ndata\ndata: 01234567\xff\r").holds<decode_need_input>());
    sse_parser moved2(std::move(p2));
    EXPECT_EQ(parse_chunks(moved2, {"\ndata:\n\n"}), (std::vector<parsed_event>{{"message", "\n01234567\xef\xbf\xbd\n", "old"}}));

    EXPECT_TRUE(parse_chunks(fin, {"id: 9\n\nretry: 50\ndata: pending\n", "id: 10\nretry: 60"}).empty());
    fin.finish_input();
    EXPECT_TRUE(fin.state() == codec_state::finished && fin.last_event_id() == "9" && fin.reconnection_time() == std::chrono::milliseconds{50});
    EXPECT_THROW((void)fin.parse("\n"), std::logic_error);
    fin.reset();
    EXPECT_TRUE(!fin.reconnection_time().has_value() && parse_chunks(fin, {"data: fresh\n\n"}) == (std::vector<parsed_event>{{"message", "fresh", ""}}));
}
