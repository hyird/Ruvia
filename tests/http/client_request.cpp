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
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include "content_decoding_fixture.h"
#include "ruvia/http1_chunked_body.h"
#include "ruvia/http1_client_request.h"
#include "ruvia/http1_client_response.h"
#include "ruvia/http1_connection_plan.h"
#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http2_connection.h"
#endif
#include "ruvia/http_client_redirect.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_uri.h"

namespace client_request_tests {

using namespace ruvia;

namespace {

// Borrowed request content refuses owning temporaries; lvalues and views still bind.
template <typename value_type>
concept content_bytes_binds = requires(value_type&& value) { http_request_content_plan::bytes(std::forward<value_type>(value)); };
static_assert(content_bytes_binds<std::span<const std::byte>> && content_bytes_binds<const std::vector<std::byte>&>);
static_assert(!content_bytes_binds<std::vector<std::byte>> && !content_bytes_binds<std::array<std::byte, 2>>);
static_assert(!content_bytes_binds<std::string>);
static_assert(!content_bytes_binds<std::initializer_list<std::byte>> && !content_bytes_binds<const std::initializer_list<std::byte>&>);

template <typename element_type>
concept content_bytes_binds_braced = requires(element_type byte) { http_request_content_plan::bytes({byte}); };
static_assert(!content_bytes_binds_braced<std::byte>);

http_origin_view origin_for(std::string_view host, std::uint16_t port, http_scheme scheme = http_scheme::http) {
    return scheme == http_scheme::https ? http_origin_view(http_scheme::https, {.host_ = host, .port_ = port}) : http_origin_view(http_scheme::http, {.host_ = host, .port_ = port});
}

bool all_eq(std::span<const char> buf, char expected) {
    return std::ranges::all_of(buf, [expected](char c) {
        return c == expected;
    });
}

template <std::size_t n = 2048>
struct prepared_fixture final {
    std::array<char, n> buffer_{};
    http1_client_request_prepare_result result_;

    prepared_fixture(const http_origin_view& origin, const http_request_head_view& request, http1_client_request_wire_policy policy = {}) :
        result_(prepare_http1_client_request(origin, request, buffer_, policy)) {}
};

[[nodiscard]] http1_client_request_prepare_error prepare_error(const http_request_head_view& request, http1_client_request_wire_policy policy = {}) {
    std::array<char, 512> buffer{};
    const auto result = prepare_http1_client_request(http_origin_view(http_scheme::https, {.host_ = "example.test"}), request, buffer, policy);
    const auto* failure = std::get_if<http1_client_request_prepare_error>(&result);
    if (failure == nullptr) {
        throw std::runtime_error("test expected request preparation to fail");
    }
    return *failure;
}

auto prepare_field_request(unsigned entry, std::span<const http_header_view> fields, std::span<char> output, http_request_field_source source) {
    const auto origin = http_origin_view(http_scheme::https, {.host_ = "example.test"});
    const http_request_head_view req = entry == 0 ? http_request_head_view{.headers_ = fields, .field_source_ = source} : (entry == 1 ? http_request_head_view{.method_ = "POST", .headers_ = fields, .content_ = http_request_content_plan::streaming(0), .field_source_ = source} : http_request_head_view{.method_ = "CONNECT", .authority_ = "example.test:443", .headers_ = fields, .field_source_ = source});
    return prepare_http1_client_request(origin, req, output);
}

void check_resolved_target(const http_origin_view& origin, std::string_view current, std::string_view location, std::string_view expected) {
    const auto result = resolve_http_client_redirect_target(origin, {.current_target_ = current, .location_ = location});
    ASSERT_TRUE(result.has_value() && !result->cross_origin() && result->target() == expected) << location;
}

void check_redirect_failure(const http_origin_view& origin, std::string_view current, std::string_view location, http_client_redirect_resolution_error expected) {
    const auto result = resolve_http_client_redirect_target(origin, {.current_target_ = current, .location_ = location});
    ASSERT_TRUE(!result.has_value() && result.error() == expected) << location;
}

struct expected_redirect final {
    http_scheme scheme_;
    std::string_view host_;
    std::uint16_t port_;
    std::string_view target_;
    bool cross_origin_;
};

void check_resolved_redirect(const http_origin_view& origin, std::string_view current, std::string_view location, const expected_redirect& expected) {
    const auto result = resolve_http_client_redirect_target(origin, {.current_target_ = current, .location_ = location});
    ASSERT_TRUE(result.has_value() && result->scheme() == expected.scheme_ && result->host() == expected.host_ && result->port() == expected.port_ && result->target() == expected.target_ && result->cross_origin() == expected.cross_origin_) << location;
}

http1_request_content_writer chunked_request_writer() {
    std::array<char, 1024> head{};
    auto prepared = prepare_http1_client_request(http_origin_view(http_scheme::http, {.host_ = "example.com"}), {.method_ = "POST", .content_ = http_request_content_plan::streaming()}, head);
    return http1_request_content_writer(std::get<prepared_http1_client_request>(prepared));
}

}  // namespace

TEST(Ruvia, http_client_origin_target_and_authority_validation) {
    EXPECT_TRUE(is_valid_http_origin_form_target("/ok%2F?q=%7B%7D"));
    for (const std::string_view bad : {"*", "", "relative", "/bad#fragment", "/bad\\path", "/bad%zz", "/bad%", "/bad%2"}) {
        EXPECT_FALSE(is_valid_http_origin_form_target(bad)) << bad;
    }

    for (const auto& [host, port, scheme] : {std::tuple<std::string_view, std::uint16_t, http_scheme>{"example.com", 80, http_scheme::http}, {"[::1]", 443, http_scheme::https}, {"[v1.future]", 80, http_scheme::http}, {"example.com", 0, http_scheme::http}}) {
        EXPECT_NO_THROW((void)origin_for(host, port, scheme));
    }
    for (const std::string_view bad_host : {std::string_view(""), std::string_view("bad host"), std::string_view("::1"), std::string_view("[::1"), std::string_view("example.com:80"), std::string_view("bad?host"), std::string_view("[::::]"), std::string_view("[v.future]"), std::string_view("caf\xC3\xA9.example"), std::string_view("api\0.internal", 13)}) {
        EXPECT_THROW((void)origin_for(bad_host, 80), std::exception) << bad_host;
    }

    for (const std::string_view ok : {"https://example.com", "https://example.com.", "https://sub.example.com.:8443", "https://exa_mple.com", "https://-example.com", "https://example..com", "https://.", "http://127.0.0.1:8080", "https://[::]", "https://[::1]", "https://[0:0:1::1]", "custom+scheme://sub-domain.example:65535", "custom+scheme://sub-domain.example:0"}) {
        EXPECT_TRUE(ruvia::is_valid_http_serialized_origin(ok)) << ok;
    }
    for (const std::string_view bad : {"", "null", "HTTPS://example.com", "https://EXAMPLE.com", "https://example.com/", "https://exa%6dple.com", "https://123", "https://1.2.3", "https://127.0.0.1.", "https://example.123", "https://example.0x10", "https://[v1.future]", "https://[::A]", "https://[::0001]", "https://[1:2:3:4:5:6:7::]", "https://[1::0:0:1]", "https://[0:0:1::1:1:1]", "https://example.com:", "https://example.com:0443", "http://example.com:80", "https://example.com:443", "ws://example.com:80", "wss://example.com:443", "ftp://example.com:21", "https://example.com:65536", "custom+scheme://sub-domain.example:00001", "custom+scheme://sub-domain.example:99999", "https://example.com:123456"}) {
        EXPECT_FALSE(ruvia::is_valid_http_serialized_origin(bad)) << bad;
    }

    for (const auto& [origin, expected] : {std::pair{http_origin_view(http_scheme::http, {.host_ = "example.com"}), std::string_view("example.com")}, {http_origin_view(http_scheme::https, {.host_ = "example.com"}), "example.com"}, {origin_for("example.com", 8080), "example.com:8080"}, {origin_for("example.com", 80, http_scheme::https), "example.com:80"}, {origin_for("example.com", 443), "example.com:443"}, {origin_for("[::1]", 80), "[::1]"}, {origin_for("[::1]", 8080), "[::1]:8080"}, {origin_for("[2001:db8::1]", 443, http_scheme::https), "[2001:db8::1]"}, {origin_for("[v1.future]", 8080), "[v1.future]:8080"}, {origin_for("example.com", 0), "example.com:0"}}) {
        EXPECT_EQ(format_http_origin_authority(origin), expected);
    }
}

TEST(Ruvia, http1_client_request_preparation_canonical_plan_content_and_close) {
    const auto origin = http_origin_view(http_scheme::https, {.host_ = "example.test"});
    const http_header_view headers[] = {{"X-Test", "one"}};
    const prepared_fixture gated_fix(origin, {.method_ = "POST", .target_ = "/items?q=1", .headers_ = headers, .content_ = http_request_content_plan::bytes("payload"), .expectation_ = ruvia::http_client_request_expectation::continue_});
    const auto* prepared = std::get_if<prepared_http1_client_request>(&gated_fix.result_);
    ASSERT_NE(prepared, nullptr);
    EXPECT_EQ(prepared->head(), "POST /items?q=1 HTTP/1.1\r\nHost: example.test\r\nX-Test: one\r\nContent-Length: 7\r\nExpect: 100-continue\r\n\r\n");
    EXPECT_TRUE(prepared->continue_gated() && prepared->content().without_content() == nullptr && prepared->content().known_length_content() != nullptr && prepared->content().known_length_content()->text() == "payload");

    const std::array<std::byte, 7> raw_bytes{std::byte{'p'}, std::byte{'a'}, std::byte{'y'}, std::byte{'l'}, std::byte{'o'}, std::byte{'a'}, std::byte{'d'}};
    const auto byte_content = http_request_content_plan::bytes(std::span<const std::byte>(raw_bytes));
    EXPECT_TRUE(byte_content.known_length_content() != nullptr && byte_content.known_length_content()->text() == "payload");

    // Absent vs explicit empty content.
    const http_request_head_view absent{.method_ = "GET"};
    EXPECT_TRUE(absent.content_.without_content() != nullptr && absent.content_.known_length_content() == nullptr);
    const prepared_fixture absent_fix(origin, absent);
    const auto* absent_req = std::get_if<prepared_http1_client_request>(&absent_fix.result_);
    ASSERT_TRUE(absent_req != nullptr && absent_req->content().without_content() != nullptr && !absent_req->continue_gated() && absent_req->head().find("Content-Length") == std::string_view::npos);

    const http_request_head_view empty{.method_ = "POST", .content_ = http_request_content_plan::bytes("")};
    ASSERT_TRUE(empty.content_.without_content() == nullptr && empty.content_.known_length_content() != nullptr && empty.content_.known_length_content()->text() == "");
    const prepared_fixture empty_fix(origin, empty);
    const auto* empty_req = std::get_if<prepared_http1_client_request>(&empty_fix.result_);
    ASSERT_TRUE(empty_req != nullptr && empty_req->content().known_length_content() != nullptr && !empty_req->continue_gated() && empty_req->content().known_length_content()->text() == "" && empty_req->head().find("Content-Length: 0\r\n") != std::string_view::npos);

    // Explicit Connection: close binds exchange close signal; close policy emits Connection: close.
    const http_header_view close_hdr[] = {{"Connection", "close"}};
    prepared_fixture explicit_close(origin, {.headers_ = close_hdr});
    auto* close_req = std::get_if<prepared_http1_client_request>(&explicit_close.result_);
    ASSERT_NE(close_req, nullptr);
    auto parser = ruvia::http1_client_response_parser(std::move(*close_req).take_exchange_state());
    const auto response = parser.parse("HTTP/1.1 204 No Content\r\n\r\n");
    const auto* parsed = response.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_TRUE(parsed != nullptr && parsed->plan().framing() != nullptr && parsed->plan().framing()->kind() == ruvia::http1_framing_kind::no_content);
    EXPECT_EQ(parsed->plan().close_policy(), http1_close_policy::close_after_response);

    const prepared_fixture generated_close(origin, {}, {.close_policy_ = http1_close_policy::close_after_response});
    ASSERT_TRUE(std::holds_alternative<prepared_http1_client_request>(generated_close.result_));
    EXPECT_EQ(std::get<prepared_http1_client_request>(generated_close.result_).head(), "GET / HTTP/1.1\r\nHost: example.test\r\nConnection: close\r\n\r\n");
}

// RFC 9110 §9.1: extension methods are case-sensitive tokens.
TEST(Ruvia, http_client_serializes_extension_method_case_and_origin_target) {
    constexpr std::string_view target = "/Reports/Weekly?format=Full";
    const auto origin = http_origin_view(http_scheme::https, {.host_ = "example.test"});
#if defined(RUVIA_ENABLE_HTTP2)
    auto client = ruvia::http2_connection::client();
    auto server = ruvia::http2_connection::server();
    ruvia::test::output_relay relay;
#endif
    for (const std::string_view method : {"Report-Status", "report-status"}) {
        SCOPED_TRACE(method);
        const http_request_head_view request{.method_ = method, .scheme_ = "https", .authority_ = "example.test", .target_ = target};
        const prepared_fixture fixture(origin, request);
        const auto* prepared = std::get_if<prepared_http1_client_request>(&fixture.result_);
        ASSERT_NE(prepared, nullptr);
        EXPECT_EQ(prepared->head().substr(0, prepared->head().find("\r\n")), std::string(method) + " /Reports/Weekly?format=Full HTTP/1.1");
#if defined(RUVIA_ENABLE_HTTP2)
        const auto submitted = client.submit_request_head(request);
        ASSERT_TRUE(submitted.has_value());
        relay.transfer(client, server);
        const auto event = server.next_event();
        ASSERT_TRUE(event && event->request_head());
        EXPECT_EQ(event->request_head()->stream_id(), *submitted);
        const auto received = event->request_head()->build_request();
        EXPECT_TRUE(received.method() == method && received.target() == target);
        const auto end = server.next_event();
        ASSERT_TRUE(end && end->message_end());
#endif
    }
}

TEST(Ruvia, http1_client_request_preparation_target_forms_proxy_and_connect) {
    constexpr http1_client_request_wire_policy absolute{.target_form_ = ruvia::http1_request_target_form::absolute};

    const prepared_fixture ext(http_origin_view(http_scheme::https, {.host_ = "example.test", .port_ = 8443}), {.method_ = "PROPFIND", .target_ = "/dav"});
    ASSERT_TRUE(std::holds_alternative<prepared_http1_client_request>(ext.result_) && std::get<prepared_http1_client_request>(ext.result_).head().starts_with("PROPFIND /dav HTTP/1.1\r\nHost: example.test:8443\r\n"));

    EXPECT_EQ(prepare_error({.method_ = "GET", .target_ = "*"}), http1_client_request_prepare_error::invalid_target);
    EXPECT_EQ(prepare_error({.target_ = "https://example.test/path"}), http1_client_request_prepare_error::invalid_target);
    EXPECT_EQ(prepare_error({.method_ = "CONNECT", .target_ = "example.test:443"}), http1_client_request_prepare_error::invalid_connect_authority);
    EXPECT_EQ(prepare_error({.method_ = "CONNECT", .authority_ = "example.test:0"}), http1_client_request_prepare_error::invalid_connect_authority);
    EXPECT_EQ(prepare_error({}, {.target_form_ = static_cast<ruvia::http1_request_target_form>(0xFF)}), http1_client_request_prepare_error::invalid_target_form);
    EXPECT_EQ(prepare_error({.method_ = "CONNECT", .authority_ = "example.test:443"}, absolute), http1_client_request_prepare_error::invalid_target_form);

    // CONNECT authority-form (host & IPv6).
    const prepared_fixture conn_host(http_origin_view(http_scheme::https, {.host_ = "example.test"}), {.method_ = "CONNECT", .authority_ = "example.test:443"});
    ASSERT_TRUE(std::holds_alternative<prepared_http1_client_request>(conn_host.result_));
    const auto& conn = std::get<prepared_http1_client_request>(conn_host.result_);
    EXPECT_TRUE(conn.head() == "CONNECT example.test:443 HTTP/1.1\r\nHost: example.test:443\r\n\r\n" && conn.content().without_content() != nullptr);
    const prepared_fixture conn_v6(http_origin_view(http_scheme::https, {.host_ = "[::1]"}), {.method_ = "CONNECT", .authority_ = "[::1]:443"});
    ASSERT_TRUE(std::holds_alternative<prepared_http1_client_request>(conn_v6.result_) && std::get<prepared_http1_client_request>(conn_v6.result_).head().starts_with("CONNECT [::1]:443 HTTP/1.1\r\nHost: [::1]:443\r\n"));

    // OPTIONS target scope & forward-proxy absolute-form (RFC 9112 §§3.2.1-3.2.4).
    const auto v6_origin = http_origin_view(http_scheme::http, {.host_ = "[::1]", .port_ = 8001});
    for (const auto& [target, policy, expected] : {std::tuple<std::string_view, http1_client_request_wire_policy, std::string_view>{"*", {}, "OPTIONS * HTTP/1.1\r\nHost: [::1]:8001\r\n\r\n"}, {"/items?q=red%20fox", {}, "OPTIONS /items?q=red%20fox HTTP/1.1\r\nHost: [::1]:8001\r\n\r\n"}, {"*", absolute, "OPTIONS http://[::1]:8001 HTTP/1.1\r\nHost: [::1]:8001\r\n\r\n"}, {"/items?q=red%20fox", absolute, "OPTIONS http://[::1]:8001/items?q=red%20fox HTTP/1.1\r\nHost: [::1]:8001\r\n\r\n"}}) {
        const prepared_fixture fix(v6_origin, {.method_ = "OPTIONS", .target_ = target}, policy);
        ASSERT_TRUE(std::holds_alternative<prepared_http1_client_request>(fix.result_));
        EXPECT_EQ(std::get<prepared_http1_client_request>(fix.result_).head(), expected);
    }

    const http_request_head_view item_req{.target_ = "/items?q=1"};
    const prepared_fixture default_port(http_origin_view(http_scheme::http, {.host_ = "example.test"}), item_req, absolute);
    const prepared_fixture origin_form(http_origin_view(http_scheme::http, {.host_ = "example.test"}), item_req);
    const prepared_fixture explicit_port(http_origin_view(http_scheme::https, {.host_ = "[::1]", .port_ = 8443}), item_req, absolute);
    const prepared_fixture streaming_abs(http_origin_view(http_scheme::https, {.host_ = "example.test"}), {.method_ = "POST", .target_ = "/upload", .content_ = http_request_content_plan::streaming(3)}, absolute);
    EXPECT_EQ(std::get<prepared_http1_client_request>(default_port.result_).head(), "GET http://example.test/items?q=1 HTTP/1.1\r\nHost: example.test\r\n\r\n");
    EXPECT_EQ(std::get<prepared_http1_client_request>(origin_form.result_).head(), "GET /items?q=1 HTTP/1.1\r\nHost: example.test\r\n\r\n");
    const auto explicit_head = std::get<prepared_http1_client_request>(explicit_port.result_).head();
    EXPECT_EQ(explicit_head, "GET https://[::1]:8443/items?q=1 HTTP/1.1\r\nHost: [::1]:8443\r\n\r\n");
    EXPECT_EQ(std::get<prepared_http1_client_request>(streaming_abs.result_).head(), "POST https://example.test/upload HTTP/1.1\r\nHost: example.test\r\nContent-Length: 3\r\n\r\n");

    const auto received = ruvia::test::parse_http1_request_message(explicit_head);
    ASSERT_TRUE(received.complete() && received.state_.request().target_form() == ruvia::http_request_target_form::absolute && received.state_.request().authority() == "[::1]:8443" && received.state_.request().path() == "/items");

    std::array<char, 40> small{};
    const auto too_small = prepare_http1_client_request(http_origin_view(http_scheme::http, {.host_ = "example.test"}), item_req, small, absolute);
    const auto* req_bytes = std::get_if<http1_client_request_buffer_too_small>(&too_small);
    ASSERT_TRUE(req_bytes != nullptr && req_bytes->required_head_bytes() == std::get<prepared_http1_client_request>(default_port.result_).head().size());
}

TEST(Ruvia, http1_client_request_preparation_field_ownership_and_syntax) {
    for (const auto& [name, value, err] : {std::tuple<std::string_view, std::string_view, http1_client_request_prepare_error>{"Host", "other.test", http1_client_request_prepare_error::host_header_managed_by_writer}, {"Content-Length", "7", http1_client_request_prepare_error::content_length_managed_by_writer}, {"Transfer-Encoding", "chunked", http1_client_request_prepare_error::transfer_encoding_unsupported}, {"Trailer", "Digest", http1_client_request_prepare_error::trailer_requires_chunked_content}, {"Expect", "100-continue", http1_client_request_prepare_error::expect_header_managed_by_writer}}) {
        const http_header_view hdr[] = {{name, value}};
        EXPECT_EQ(prepare_error({.method_ = "POST", .headers_ = hdr, .content_ = http_request_content_plan::bytes("payload")}), err) << name;
    }

    for (const auto& [name, first, second] : {std::tuple<std::string_view, std::string_view, std::string_view>{"Access-Control-Request-Method", "GET", "POST"}, {"Authorization", "Bearer first", "Bearer second"}, {"Content-Type", "text/plain", "application/json"}, {"If-Modified-Since", "Sun, 06 Nov 1994 08:49:37 GMT", "Mon, 07 Nov 1994 08:49:37 GMT"}, {"If-Range", "\"first\"", "\"second\""}, {"If-Unmodified-Since", "Sun, 06 Nov 1994 08:49:37 GMT", "Mon, 07 Nov 1994 08:49:37 GMT"}, {"Origin", "https://first.test", "https://second.test"}, {"Proxy-Authorization", "Bearer first", "Bearer second"}, {"Range", "bytes=0-1", "bytes=2-3"}, {"Sec-WebSocket-Key", "first", "second"}, {"Sec-WebSocket-Version", "13", "12"}, {"User-Agent", "first/1", "second/2"}}) {
        const http_header_view hdrs[] = {{name, first}, {name, second}};
        EXPECT_EQ(prepare_error({.headers_ = hdrs}), http1_client_request_prepare_error::invalid_header) << name;
    }

    for (const auto& bad : {http_header_view{"Origin", "https://example.test/path"}, {"Access-Control-Request-Method", "GET, POST"}, {"Access-Control-Request-Headers", "X-Good, Bad Header"}, {"Content-Type", "text/plain; charset"}, {"Content-Type", "text/plain; charset="}, {"Content-Type", "text/plain; charset =utf-8"}, {"Content-Type", "text/plain; charset=utf-8; CHARSET=latin1"}, {"Content-Type", "text/plain; charset=\"unterminated"}, {"Content-Encoding", "gzip;level=9"}, {"Content-Encoding", "bad coding"}, {"Content-Encoding", ",gzip"}, {"Content-Encoding", "gzip,"}}) {
        const http_header_view hdr[] = {bad};
        EXPECT_EQ(prepare_error({.method_ = "POST", .headers_ = hdr, .content_ = http_request_content_plan::bytes("body")}), http1_client_request_prepare_error::invalid_header) << bad.name();
    }

    const auto origin = http_origin_view(http_scheme::https, {.host_ = "example.test"});
    const http_header_view valid_cors[] = {{"Origin", "https://first.test https://second.test"}, {"Access-Control-Request-Method", "GET"}, {"Access-Control-Request-Headers", "X-First"}, {"Access-Control-Request-Headers", "X-Second, X-Third"}};
    EXPECT_TRUE(std::holds_alternative<prepared_http1_client_request>(prepared_fixture(origin, {.headers_ = valid_cors}).result_));
    for (const auto& ok : {http_header_view{"Content-Type", "text/plain; charset=\"utf-8\""}, {"Content-Encoding", "deflate"}, {"Content-Encoding", "gzip, br"}}) {
        const http_header_view hdr[] = {ok};
        EXPECT_TRUE(std::holds_alternative<prepared_http1_client_request>(prepared_fixture(origin, {.method_ = "POST", .headers_ = hdr, .content_ = http_request_content_plan::bytes("body")}).result_));
    }
}

TEST(Ruvia, http1_client_checks_combined_lists_and_if_range_before_writing) {
    constexpr auto generated = http_request_field_source::generated;
    std::array<char, 512> output{};
    const auto reject = [&](std::span<const http_header_view> fields) {
        output.fill('z');
        const auto result = prepare_field_request(0, fields, output, generated);
        ASSERT_TRUE(std::holds_alternative<http1_client_request_prepare_error>(result));
        EXPECT_EQ(std::get<http1_client_request_prepare_error>(result), http1_client_request_prepare_error::invalid_header);
        EXPECT_TRUE(all_eq(output, 'z'));
    };
    constexpr http_header_view repeated_key[]{{"Priority", "u=3"}, {"X-Extra", "1"}, {"priority", "i, u=1"}};
    reject(repeated_key);
    const auto forwarded_keys = prepare_field_request(0, repeated_key, output, http_request_field_source::forwarded);
    ASSERT_TRUE(std::holds_alternative<prepared_http1_client_request>(forwarded_keys));
    EXPECT_NE(std::get<prepared_http1_client_request>(forwarded_keys).head().find("Priority: u=3\r\nX-Extra: 1\r\npriority: i, u=1\r\n"), std::string_view::npos);
    constexpr http_header_view split_keys[]{{"Priority", "u=3"}, {"priority", "i"}};
    const auto split = prepare_field_request(0, split_keys, output, generated);
    ASSERT_TRUE(std::holds_alternative<prepared_http1_client_request>(split));
    EXPECT_NE(std::get<prepared_http1_client_request>(split).head().find("Priority: u=3\r\npriority: i\r\n"), std::string_view::npos);
    constexpr http_header_view validator{"If-Range", R"("v1")"};
    constexpr http_header_view range{"Range", "bytes=0-1"};
    reject(std::span{&validator, 1});
    for (const auto& pair : {std::array{validator, range}, std::array{range, validator}}) {
        const auto result = prepare_field_request(0, pair, output, generated);
        const auto* prepared = std::get_if<prepared_http1_client_request>(&result);
        ASSERT_NE(prepared, nullptr);
        EXPECT_NE(prepared->head().find("\r\nIf-Range: \"v1\"\r\n"), std::string_view::npos);
        EXPECT_NE(prepared->head().find("\r\nRange: bytes=0-1\r\n"), std::string_view::npos);
    }
    for (const auto& [name, single, other] : {std::tuple<std::string_view, std::string_view, std::string_view>{"If-Match", "*", "\"v1\""}, {"If-None-Match", "\"v1\"", "*"}, {"If-None-Match", "*", "*"}, {"If-Match", "", "\"v1\""}, {"Accept", "text/plain", ""}, {"Accept-Encoding", "", "gzip"}}) {
        SCOPED_TRACE(name);
        const http_header_view fields[]{{name, single}, {"X-Extra", "present"}, {name, other}};
        reject(fields);
    }
    constexpr http_header_view duplicate_limit[]{{"Max-Forwards", "1"}, {"max-forwards", "1"}};
    constexpr http_header_view duplicate_date[]{{"Date", "Sun, 06 Nov 1994 08:49:37 GMT"}, {"date", "Sun, 06 Nov 1994 08:49:37 GMT"}};
    constexpr http_header_view duplicate_referer[]{{"Referer", "/first"}, {"referer", "/second"}};
    constexpr http_header_view duplicate_location[]{{"Content-Location", "/v1"}, {"Content-location", "/v2"}};
    constexpr http_header_view duplicate_range[]{{"Content-Range", "bytes 0-1/4"}, {"content-range", "bytes 2-3/4"}};
    constexpr http_header_view duplicate_capsule[]{{"capsule-protocol", "?0"}, {"Capsule-Protocol", "?1"}};
    constexpr http_header_view invalid_early[]{{"Early-Data", "0"}};
    reject(invalid_early);
    EXPECT_TRUE(std::holds_alternative<http1_client_request_prepare_error>(prepare_field_request(0, invalid_early, output, http_request_field_source::forwarded)));
    constexpr http_header_view duplicate_early[]{{"Early-Data", "1"}, {"early-data", "1"}};
    constexpr http_header_view duplicate_from[]{{"From", "a@example.org"}, {"from", "b@example.org"}};
    constexpr http_header_view duplicate_etag[]{{"ETag", "\"one\""}, {"etag", "W/\"two\""}};
    constexpr http_header_view duplicate_modified[]{{"Last-Modified", "Sun, 06 Nov 1994 08:49:37 GMT"}, {"last-modified", "Sun, 06 Nov 1994 08:49:37 GMT"}};
    for (const auto fields : {std::span{duplicate_limit}, std::span{duplicate_date}, std::span{duplicate_referer}, std::span{duplicate_location}, std::span{duplicate_range}, std::span{duplicate_capsule}, std::span{duplicate_early}, std::span{duplicate_from}, std::span{duplicate_etag}, std::span{duplicate_modified}}) {
        reject(fields);
        EXPECT_TRUE(std::holds_alternative<http1_client_request_prepare_error>(prepare_field_request(0, fields, output, http_request_field_source::forwarded)));
    }
    for (const auto field : {http_header_view{"Referer", "/old#fragment"}, {"From", "a@b, c@d"}, {"ETag", "unquoted"}, {"Last-Modified", "Sunday, 06-Nov-94 08:49:37 GMT"}, {"Content-Type", "multipart/mixed"}, {"Priority", "u=2, ext=@0"}, {"Set-Cookie", "a=b"}, {"WWW-Authenticate", "Basic"}, {"Accept-Query", "application/sql"}, {"Accept-Patch", "text/patch"}, {"Content-Location", "bad escape%"}, {"Content-Range", "bytes 4-3/*"}, {"Content-Language", "en_US"}, {"Capsule-Protocol", "1"}, {"Priority", "u=9, i=?1"}, {"Content-Digest", "custom=:YQ:"}, {"Want-Repr-Digest", "sha-512=11"}, {"CDN-Cache-Control", "max-age=60"}, {"User-Agent", "agent/"}, {"Forwarded", "for=192.0.2.1;FoR=unknown"}, {"Origin", "https://a.test https://a.test"}, {"Authorization", "Digest realm = \"old\""}, {"Proxy-Authorization", "Custom a=b,"}}) {
        const std::array fields{field};
        reject(fields);
        const auto forwarded = prepare_field_request(0, fields, output, http_request_field_source::forwarded);
        const auto* wire = std::get_if<prepared_http1_client_request>(&forwarded);
        ASSERT_NE(wire, nullptr);
        EXPECT_NE(wire->head().find(field.value()), std::string_view::npos);
    }
    for (const auto& [name, alternate, value] : {std::tuple<std::string_view, std::string_view, std::string_view>{"Accept-Language", "accept-language", "es-419"}, {"Accept-Charset", "accept-charset", "utf-8"}, {"Content-Language", "content-language", "fr-CA"}, {"Content-Encoding", "content-encoding", "gzip"}, {"Via", "via", "1.1 relay"}, {"Cache-Control", "cache-control", "max-stale"}, {"Link", "link", "</a>; rel=next"}}) {
        SCOPED_TRACE(name);
        const http_header_view empty[]{{name, ""}};
        const auto single = prepare_field_request(0, empty, output, generated);
        ASSERT_TRUE(std::holds_alternative<prepared_http1_client_request>(single));
        for (const auto& fields : {std::array{empty[0], http_header_view{alternate, value}}, std::array{http_header_view{alternate, value}, empty[0]}}) {
            reject(fields);
            const auto forwarded = prepare_field_request(0, fields, output, http_request_field_source::forwarded);
            EXPECT_TRUE(std::holds_alternative<prepared_http1_client_request>(forwarded));
        }
    }
    constexpr http_header_view valid[]{{"If-Match", "*"}, {"If-None-Match", "\"first\""}, {"if-none-match", "W/\"next\""}, {"Accept-Encoding", "*"}, {"accept-encoding", "br;q=0"}, {"Accept-Language", "es-419"}, {"accept-language", "*;q=0.1"}, {"Accept-Charset", "utf-8"}, {"accept-charset", "iso-8859-5;q=0.8"}, {"Max-Forwards", "0"}};
    const auto result = prepare_field_request(0, valid, output, generated);
    const auto* prepared = std::get_if<prepared_http1_client_request>(&result);
    ASSERT_NE(prepared, nullptr);
    EXPECT_NE(prepared->head().find("If-None-Match: \"first\"\r\nif-none-match: W/\"next\"\r\n"), std::string_view::npos);
    EXPECT_NE(prepared->head().find("Accept-Language: es-419\r\naccept-language: *;q=0.1\r\n"), std::string_view::npos);
    EXPECT_NE(prepared->head().find("Accept-Charset: utf-8\r\naccept-charset: iso-8859-5;q=0.8\r\n"), std::string_view::npos);
}

TEST(Ruvia, http1_client_combines_cookie_fields_on_the_wire) {
    const auto origin = http_origin_view(http_scheme::https, {.host_ = "example.test"});
    constexpr std::string_view expected = "GET / HTTP/1.1\r\nHost: example.test\r\nCookie: a=1; b=2; c=3\r\nX-Tag: kept\r\n\r\n";
    constexpr std::string_view last = "b=2; c=3";
    for (const auto source : {http_request_field_source::generated, http_request_field_source::forwarded}) {
        std::array<char, expected.size()> output{};
        std::ranges::copy(last, output.begin());
        const http_header_view fields[] = {{"Cookie", ""}, {"cookie", "a=1"}, {"X-Tag", "kept"}, {"Cookie", ""}, {"CoOkIe", std::string_view(output.data(), last.size())}};
        const auto result = prepare_http1_client_request(origin, {.headers_ = fields, .field_source_ = source}, output);
        const auto* ready = std::get_if<prepared_http1_client_request>(&result);
        ASSERT_NE(ready, nullptr);
        EXPECT_EQ(ready->head(), expected);
    }

    // Only the emitted field counts against the limit, alongside Host.
    std::array<http_header_view, max_http_header_fields + 1> fields{};
    fields.fill({"X", "v"});
    fields[0] = {"Cookie", "a=1"};
    fields[1] = {"cookie", "b=2"};
    const prepared_fixture exact(origin, {.headers_ = std::span(fields).first(max_http_header_fields)});
    const auto* ready = std::get_if<prepared_http1_client_request>(&exact.result_);
    ASSERT_NE(ready, nullptr);
    EXPECT_NE(ready->head().find("\r\nCookie: a=1; b=2\r\n"), std::string_view::npos);
    EXPECT_EQ(prepare_error({.headers_ = fields}), http1_client_request_prepare_error::header_too_large);

    // CONNECT-UDP adds Host and two switch fields. Four crumbs still
    // consume just one slot, leaving room for all three generated fields.
    fields[2] = {"Cookie", "c=3"};
    fields[3] = {"Cookie", "d=4"};
    fields[4] = {"Capsule-Protocol", "?1"};
    const prepared_fixture udp(origin, {.protocol_ = "connect-udp", .headers_ = std::span(fields).first(max_http_header_fields)});
    const auto* handshake = std::get_if<prepared_http1_client_request>(&udp.result_);
    ASSERT_NE(handshake, nullptr);
    EXPECT_NE(handshake->head().find("\r\nCookie: a=1; b=2; c=3; d=4\r\n"), std::string_view::npos);
    EXPECT_NE(handshake->head().find("\r\nConnection: Upgrade\r\n"), std::string_view::npos);
    EXPECT_NE(handshake->head().find("\r\nUpgrade: connect-udp\r\n"), std::string_view::npos);
    EXPECT_EQ(prepare_error({.protocol_ = "connect-udp", .headers_ = fields}), http1_client_request_prepare_error::header_too_large);
}

TEST(Ruvia, http_client_query_requires_media_type_even_without_content) {
    const auto origin = http_origin_view(http_scheme::https, {.host_ = "example.test"});
    constexpr http_header_view type[]{{"Content-Type", "application/sql"}};
    for (const auto content : {http_request_content_plan::none(), http_request_content_plan::bytes(""), http_request_content_plan::streaming(0), http_request_content_plan::bytes("SELECT 1"), http_request_content_plan::streaming()}) {
        http_request_head_view request{.method_ = "QUERY", .authority_ = "example.test", .content_ = content};
        EXPECT_EQ(prepare_error(request), http1_client_request_prepare_error::invalid_header);
#if defined(RUVIA_ENABLE_HTTP2)
        auto client = http2_connection::client();
        EXPECT_EQ(client.submit_request_head(request), tl::unexpected(http_submit_status::invalid_message));
#endif
        request.headers_ = type;
        const prepared_fixture typed(origin, request);
        const auto* prepared = std::get_if<prepared_http1_client_request>(&typed.result_);
        ASSERT_NE(prepared, nullptr);
        EXPECT_NE(prepared->head().find("\r\nContent-Type: application/sql\r\n"), std::string_view::npos);
#if defined(RUVIA_ENABLE_HTTP2)
        const auto submitted = client.submit_request_head(request);
        ASSERT_TRUE(submitted.has_value());
        EXPECT_EQ(*submitted, 1U);
#endif
    }
    const prepared_fixture extension(origin, {.method_ = "query"});
    const prepared_fixture forwarded(origin, {.method_ = "QUERY", .field_source_ = http_request_field_source::forwarded});
    EXPECT_TRUE(std::holds_alternative<prepared_http1_client_request>(extension.result_));
    EXPECT_TRUE(std::holds_alternative<prepared_http1_client_request>(forwarded.result_));
}

TEST(Ruvia, http1_client_disallows_generated_trace_credentials) {
    const auto origin = http_origin_view(http_scheme::https, {.host_ = "example.test"});
    for (const auto& field : {http_header_view{"Authorization", "Bearer example"}, {"proxy-Authorization", "Basic dGVzdA=="}, {"CoOkIe", "a=1"}}) {
        const http_header_view fields[] = {field};
        EXPECT_EQ(prepare_error({.method_ = "TRACE", .headers_ = fields}), http1_client_request_prepare_error::invalid_header);
        const prepared_fixture extension(origin, {.method_ = "trace", .headers_ = fields});
        EXPECT_TRUE(std::holds_alternative<prepared_http1_client_request>(extension.result_));
        const prepared_fixture forwarded(origin, {.method_ = "TRACE", .headers_ = fields, .field_source_ = http_request_field_source::forwarded});
        EXPECT_TRUE(std::holds_alternative<prepared_http1_client_request>(forwarded.result_));
    }
}

TEST(Ruvia, http1_client_request_preparation_hop_by_hop_and_te_contracts) {
    struct hop_failure final {
        std::array<http_header_view, 2> headers_;
        std::size_t count_;
        http1_client_request_prepare_error err_;
    };
    for (const auto& item : {hop_failure{{http_header_view{"Connection", "close,"}, {}}, 1, http1_client_request_prepare_error::invalid_connection}, {{{http_header_view{"Connection", "close;parameter"}, {}}}, 1, http1_client_request_prepare_error::invalid_connection}, {{{http_header_view{"Upgrade", "websocket"}, {}}}, 1, http1_client_request_prepare_error::upgrade_connection_option_required}, {{{http_header_view{"Connection", "Upgrade"}, http_header_view{"Upgrade", "websocket/"}}}, 2, http1_client_request_prepare_error::invalid_upgrade}, {{{http_header_view{"TE", "trailers"}, {}}}, 1, http1_client_request_prepare_error::te_connection_option_required}}) {
        EXPECT_EQ(prepare_error({.headers_ = std::span(item.headers_.data(), item.count_)}), item.err_);
    }

    for (const std::string_view opt : {"Host", "close, content-length", "EXPECT, keep-alive", "Cache-Control", "Trailer", "Authorization", "Cookie", "Range", "Transfer-Encoding", "close, transfer-encoding", "Forwarded", "close, X-Forwarded-For", "x-forwarded-proto", "keep-alive, X-FORWARDED-HOST", "www-authenticate", "X-Hop, Authentication-Info", "CONTENT-LANGUAGE", "Content-Location", "Via", "Content-Digest", "repr-digest", "Want-Content-Digest", "want-repr-digest", "Priority", "close, EARLY-DATA"}) {
        const http_header_view hdr[] = {{"Connection", opt}};
        EXPECT_EQ(prepare_error({.method_ = "POST", .headers_ = hdr, .content_ = http_request_content_plan::bytes("payload")}), http1_client_request_prepare_error::invalid_connection) << opt;
    }

    const auto origin = http_origin_view(http_scheme::https, {.host_ = "example.test"});
    const http_header_view keep_alive[] = {{"Keep-Alive", "timeout=5"}};
    EXPECT_EQ(prepare_error({.headers_ = keep_alive}), http1_client_request_prepare_error::invalid_connection);
    const http_header_view valid_hop[] = {keep_alive[0], {"Connection", "keep-alive"}, {"Connection", "Upgrade, TE, X-Hop, Proxy-Authorization"}, {"Upgrade", "custom/1, websocket"}, {"TE", "trailers"}, {"X-Hop", "value"}, {"X-Forwarded-For", "192.0.2.1"}};
    EXPECT_TRUE(std::holds_alternative<prepared_http1_client_request>(prepared_fixture(origin, {.headers_ = valid_hop}).result_));

    const auto prep_te = [&](std::string_view value) -> std::optional<http1_client_request_prepare_error> {
        const http_header_view hdrs[] = {{"Connection", "TE"}, {"TE", value}};
        std::array<char, 512> buf{};
        const auto res = prepare_http1_client_request(origin, {.headers_ = hdrs}, buf);
        if (const auto* err = std::get_if<http1_client_request_prepare_error>(&res)) {
            return *err;
        }
        EXPECT_TRUE(std::holds_alternative<prepared_http1_client_request>(res));
        return std::nullopt;
    };
    for (const std::string_view ok : {"", "trailers", "gzip", "deflate;q=0.5", "deflate;Q=0.5", "GZip ; q=1.000", "gzip;q=0, trailers", "trailers , TRAILERS"}) {
        EXPECT_FALSE(prep_te(ok).has_value()) << ok;
    }
    for (const std::string_view bad : {",trailers", "trailers,", "trailers,,gzip", "chunked", "br", "x-gzip ; q=1.000", "trailers;q=0.5", "gzip;q=1.001", "gzip;q=.5", "gzip;q=0.5000", "gzip;q=\"0.5\"", "gzip;q =0.5", "gzip;q= 0.5", "gzip; q = 0.5", "gzip;level=1", "gzip;q=0.5;level=1", "gzip; q", "gzip;q="}) {
        EXPECT_EQ(prep_te(bad), http1_client_request_prepare_error::invalid_header) << bad;
    }
}

TEST(Ruvia, http1_client_alt_used_is_singleton_and_forwarded_values_keep_their_grammar) {
    constexpr http_header_view repeated[]{{"Alt-Used", "first.example"}, {"alt-used", "second.example:8443"}};
    EXPECT_EQ(prepare_error({.headers_ = repeated}), http1_client_request_prepare_error::invalid_header);
    constexpr http_header_view legacy[]{{"Alt-Used", "invalid host"}};
    const auto origin = http_origin_view(http_scheme::https, {.host_ = "example.test"});
    const prepared_fixture forwarded(origin, {.headers_ = legacy, .field_source_ = http_request_field_source::forwarded});
    const auto* request = std::get_if<prepared_http1_client_request>(&forwarded.result_);
    ASSERT_NE(request, nullptr);
    EXPECT_NE(request->head().find("\r\nAlt-Used: invalid host\r\n"), std::string_view::npos);
}

TEST(Ruvia, http1_client_proxy_connection_requires_its_own_connection_option) {
    constexpr http_header_view unpaired[]{{"pRoXy-Connection", "keep-alive"}, {"Connection", "keep-alive"}};
    const auto origin = http_origin_view(http_scheme::http, {.host_ = "example.test"});
    std::array<char, 256> head{};
    for (const auto source : {http_request_field_source::generated, http_request_field_source::forwarded}) {
        head.fill('#');
        const auto result = prepare_http1_client_request(origin, {.headers_ = unpaired, .field_source_ = source}, head);
        EXPECT_EQ(std::get<http1_client_request_prepare_error>(result), http1_client_request_prepare_error::invalid_connection);
        EXPECT_TRUE(all_eq(head, '#'));
    }
    constexpr http_header_view paired[]{unpaired[0], unpaired[1], {"Connection", "X-Hop, PrOxY-CoNnEcTiOn"}};
    const auto result = prepare_http1_client_request(origin, {.headers_ = paired}, head);
    const auto* request = std::get_if<prepared_http1_client_request>(&result);
    ASSERT_NE(request, nullptr);
    EXPECT_NE(request->head().find("\r\npRoXy-Connection: keep-alive\r\n"), std::string_view::npos);
    EXPECT_NE(request->head().find("\r\nConnection: X-Hop, PrOxY-CoNnEcTiOn\r\n"), std::string_view::npos);
}

TEST(Ruvia, http1_client_request_preparation_expect_policy_and_method_content) {
    const auto origin = http_origin_view(http_scheme::https, {.host_ = "example.test"});
    const http_header_view raw_expect[] = {{"Expect", "100-Continue"}};
    EXPECT_EQ(prepare_error({.method_ = "POST", .headers_ = raw_expect, .content_ = http_request_content_plan::bytes("x")}), http1_client_request_prepare_error::expect_header_managed_by_writer);
    EXPECT_EQ(prepare_error({.method_ = "POST", .expectation_ = ruvia::http_client_request_expectation::continue_}), http1_client_request_prepare_error::expectation_without_content);
    EXPECT_EQ(prepare_error({.method_ = "POST", .content_ = http_request_content_plan::bytes(""), .expectation_ = ruvia::http_client_request_expectation::continue_}), http1_client_request_prepare_error::expectation_without_content);

    const prepared_fixture nonempty(origin, {.method_ = "POST", .content_ = http_request_content_plan::bytes("x"), .expectation_ = ruvia::http_client_request_expectation::continue_});
    const auto* nonempty_req = std::get_if<prepared_http1_client_request>(&nonempty.result_);
    ASSERT_TRUE(nonempty_req != nullptr && nonempty_req->continue_gated() && nonempty_req->head().find("Expect: 100-continue\r\n") != std::string_view::npos);

    constexpr auto bad_close = http1_client_request_wire_policy{.close_policy_ = static_cast<http1_close_policy>(0xFF)};
    constexpr auto bad_exp = static_cast<http_client_request_expectation>(0xFF);
    for (const auto& [req, pol, err] : {std::tuple<http_request_head_view, http1_client_request_wire_policy, http1_client_request_prepare_error>{{}, bad_close, http1_client_request_prepare_error::invalid_close_policy}, {{.expectation_ = http_client_request_expectation::continue_}, bad_close, http1_client_request_prepare_error::invalid_close_policy}, {{.expectation_ = bad_exp}, {}, http1_client_request_prepare_error::invalid_expectation}, {{.method_ = "CONNECT", .authority_ = "example.test:443"}, bad_close, http1_client_request_prepare_error::invalid_close_policy}, {{.method_ = "CONNECT", .authority_ = "example.test:443", .expectation_ = bad_exp}, {}, http1_client_request_prepare_error::invalid_expectation}}) {
        EXPECT_EQ(prepare_error(req, pol), err);
    }

    EXPECT_EQ(prepare_error({.method_ = "TRACE", .content_ = http_request_content_plan::bytes("trace body")}), http1_client_request_prepare_error::content_forbidden_for_method);
    EXPECT_EQ(prepare_error({.method_ = "OPTIONS", .content_ = http_request_content_plan::bytes("options body")}), http1_client_request_prepare_error::options_content_type_required);
    const http_header_view bad_ct[] = {{"Content-Type", "invalid"}};
    EXPECT_EQ(prepare_error({.method_ = "OPTIONS", .headers_ = bad_ct, .content_ = http_request_content_plan::bytes("options body")}), http1_client_request_prepare_error::invalid_header);
    const http_header_view ok_ct[] = {{"Content-Type", "application/json"}};
    const prepared_fixture opt_ok(origin, {.method_ = "OPTIONS", .headers_ = ok_ct, .content_ = http_request_content_plan::bytes("options body")});
    ASSERT_TRUE(std::holds_alternative<prepared_http1_client_request>(opt_ok.result_) && std::get<prepared_http1_client_request>(opt_ok.result_).content().known_length_content()->text() == "options body");

    for (const std::string_view method : {"OPTIONS", "TRACE"}) {
        const prepared_fixture empty_bytes(http_origin_view(http_scheme::http, {.host_ = "example.test"}), {.method_ = method, .content_ = http_request_content_plan::bytes("")});
        const auto* b = std::get_if<prepared_http1_client_request>(&empty_bytes.result_);
        ASSERT_TRUE(b != nullptr && b->content().known_length_content() != nullptr && b->content().known_length_content()->text() == "");
        const auto expected_head = method == "TRACE" ? "TRACE / HTTP/1.1\r\nHost: example.test\r\n\r\n" : "OPTIONS / HTTP/1.1\r\nHost: example.test\r\nContent-Length: 0\r\n\r\n";
        EXPECT_EQ(b->head(), expected_head);
        const prepared_fixture empty_stream(http_origin_view(http_scheme::http, {.host_ = "example.test"}), {.method_ = method, .content_ = http_request_content_plan::streaming(0)});
        const auto* s = std::get_if<prepared_http1_client_request>(&empty_stream.result_);
        ASSERT_TRUE(s != nullptr && s->content().streaming_content() != nullptr && s->content().streaming_content()->expected_length() == ruvia::http_content_length{0});
        EXPECT_EQ(s->head(), expected_head);
        http1_request_content_writer writer(*s);
        const auto finish = writer.plan_finish({});
        ASSERT_TRUE(finish.has_value());
        EXPECT_TRUE(finish->empty());
    }
}

TEST(Ruvia, http1_client_frames_empty_generated_representations) {
    const auto origin = http_origin_view(http_scheme::https, {.host_ = "example.test"});
    constexpr http_header_view type[]{{"Content-Type", "text/plain"}};
    for (const std::string_view method : {"POST", "PUT", "PATCH", "QUERY"}) {
        SCOPED_TRACE(method);
        const prepared_fixture generated(origin, {.method_ = method, .headers_ = type});
        const auto* request = std::get_if<prepared_http1_client_request>(&generated.result_);
        ASSERT_NE(request, nullptr);
        EXPECT_EQ(request->head(), std::string(method) + " / HTTP/1.1\r\nHost: example.test\r\nContent-Type: text/plain\r\nContent-Length: 0\r\n\r\n");
        EXPECT_EQ(request->content().declared_length(), http_content_length{0});
    }

    constexpr http_header_view offer[]{{"Connection", "Upgrade"}, {"Upgrade", "echo/1"}, {"Capsule-Protocol", "?1"}};
    for (const auto& request : {http_request_head_view{.method_ = "post"}, http_request_head_view{.method_ = "POST", .headers_ = offer}, http_request_head_view{.method_ = "POST", .field_source_ = http_request_field_source::forwarded}}) {
        const prepared_fixture unchanged(origin, request);
        const auto* prepared = std::get_if<prepared_http1_client_request>(&unchanged.result_);
        ASSERT_NE(prepared, nullptr);
        EXPECT_EQ(prepared->head().find("Content-Length"), std::string_view::npos);
    }
}

TEST(Ruvia, http1_client_trace_omits_synthesized_zero_length) {
    const auto origin = http_origin_view(http_scheme::https, {.host_ = "example.test"});
    const auto empty = http_request_content_plan::known_length(0);
    const prepared_fixture trace(origin, {.method_ = "TRACE", .content_ = empty});
    const auto* request = std::get_if<prepared_http1_client_request>(&trace.result_);
    ASSERT_NE(request, nullptr);
    EXPECT_EQ(request->head(), "TRACE / HTTP/1.1\r\nHost: example.test\r\n\r\n");
    EXPECT_NE(request->content().without_content(), nullptr);
    EXPECT_EQ(prepare_error({.method_ = "TRACE", .content_ = http_request_content_plan::known_length(1)}), http1_client_request_prepare_error::content_forbidden_for_method);

    for (const std::string_view method : {"POST", "trace"}) {
        const prepared_fixture other(origin, {.method_ = method, .content_ = empty});
        const auto* prepared = std::get_if<prepared_http1_client_request>(&other.result_);
        ASSERT_NE(prepared, nullptr);
        EXPECT_NE(prepared->head().find("\r\nContent-Length: 0\r\n"), std::string_view::npos);
        EXPECT_EQ(prepared->content().declared_length(), http_content_length{0});
    }
}

TEST(Ruvia, http1_client_request_preparation_buffer_limits_and_atomicity) {
    const auto origin = http_origin_view(http_scheme::https, {.host_ = "example.test"});
    const http_request_head_view upload{.method_ = "POST", .target_ = "/upload", .content_ = http_request_content_plan::bytes("body")};
    std::array<char, 8> small{};
    small.fill('z');
    const auto too_small = prepare_http1_client_request(origin, upload, small);
    const auto* req_bytes = std::get_if<http1_client_request_buffer_too_small>(&too_small);
    ASSERT_TRUE(req_bytes != nullptr && all_eq(small, 'z'));
    const prepared_fixture enough(origin, upload);
    ASSERT_TRUE(std::holds_alternative<prepared_http1_client_request>(enough.result_));
    EXPECT_EQ(req_bytes->required_head_bytes(), std::get<prepared_http1_client_request>(enough.result_).head().size());

    std::array<http_header_view, 80> many_hdrs{};
    many_hdrs.fill({"X-Test", "x"});
    EXPECT_TRUE(std::holds_alternative<prepared_http1_client_request>(prepared_fixture(origin, {.headers_ = many_hdrs}).result_));
    std::string oversized(ruvia::max_http_header_bytes, 'a');
    oversized.front() = '/';
    EXPECT_EQ(prepare_error({.target_ = oversized}), http1_client_request_prepare_error::header_too_large);

    std::array<char, 128> untouched{};
    untouched.fill('q');
    const auto bad_method = prepare_http1_client_request(origin, {.method_ = "GET\r"}, untouched);
    const auto* bad_err = std::get_if<http1_client_request_prepare_error>(&bad_method);
    EXPECT_TRUE(bad_err != nullptr && *bad_err == http1_client_request_prepare_error::invalid_method && all_eq(untouched, 'q'));
    EXPECT_FALSE(ruvia::http1_client_request_prepare_error_message(http1_client_request_prepare_error::invalid_method).empty());

    // Generated fields count toward max_http_header_fields.
    std::array<http_header_view, ruvia::max_http_header_fields> fields{};
    fields.fill({"X-Test", "x"});
    const auto verify_cap = [&](http_request_head_view req, http1_client_request_wire_policy pol, std::size_t generated) {
        const auto allowed = fields.size() - generated;
        req.headers_ = std::span(fields).first(allowed);
        std::array<char, 4096> out{};
        const auto ok = prepare_http1_client_request(origin, req, out, pol);
        const auto* wire = std::get_if<prepared_http1_client_request>(&ok);
        ASSERT_NE(wire, nullptr);
        EXPECT_EQ(static_cast<std::size_t>(std::ranges::count(wire->head(), '\n')), ruvia::max_http_header_fields + 2);

        req.headers_ = std::span(fields).first(allowed + 1);
        out.fill('z');
        const auto rej = prepare_http1_client_request(origin, req, out, pol);
        const auto* err = std::get_if<http1_client_request_prepare_error>(&rej);
        EXPECT_TRUE(err != nullptr && *err == http1_client_request_prepare_error::header_too_large && all_eq(out, 'z'));
    };
    verify_cap({}, {}, 1);
    verify_cap({.method_ = "POST"}, {}, 2);
    verify_cap({.method_ = "POST", .content_ = http_request_content_plan::streaming(1)}, {}, 2);
    verify_cap({.method_ = "POST", .content_ = http_request_content_plan::streaming(), .expectation_ = ruvia::http_client_request_expectation::continue_}, {.close_policy_ = http1_close_policy::close_after_response}, 4);
}

TEST(Ruvia, http1_client_capsule_upgrade_checks_generated_framing) {
    constexpr http_header_view offer[]{{"Connection", "Upgrade"}, {"Upgrade", "echo/1"}, {"Capsule-Protocol", "?1;ext"}};
    for (const auto content : {http_request_content_plan::bytes(""), http_request_content_plan::streaming()}) {
        EXPECT_EQ(prepare_error({.headers_ = offer, .content_ = content}), http1_client_request_prepare_error::invalid_header);
    }
    constexpr http_header_view described[]{offer[0], offer[1], offer[2], {"Content-Type", "text/plain"}};
    EXPECT_EQ(prepare_error({.headers_ = described}), http1_client_request_prepare_error::invalid_header);
}

TEST(Ruvia, http1_client_masque_offer_requires_a_bodyless_get) {
    for (const auto protocols : {"echo, Connect-UDP", "Connect-IP, echo"}) {
        SCOPED_TRACE(protocols);
        const http_header_view offer[]{{"Connection", "Upgrade"}, {"Upgrade", protocols}};
        EXPECT_EQ(prepare_error({.method_ = "POST", .headers_ = offer}), http1_client_request_prepare_error::invalid_upgrade);
        EXPECT_EQ(prepare_error({.headers_ = offer}, {.close_policy_ = http1_close_policy::close_after_response}), http1_client_request_prepare_error::invalid_close_policy);
        for (const auto content : {http_request_content_plan::bytes(""), http_request_content_plan::streaming()}) {
            EXPECT_EQ(prepare_error({.headers_ = offer, .content_ = content}), http1_client_request_prepare_error::content_forbidden_for_method);
        }
        for (const auto field : {http_header_view{"Content-Type", "application/octet-stream"}, {"Content-Encoding", "gzip"}, {"Trailer", ""}}) {
            const http_header_view described[]{offer[0], offer[1], field};
            EXPECT_EQ(prepare_error({.headers_ = described}), http1_client_request_prepare_error::invalid_header);
        }
    }
}

TEST(Ruvia, http1_client_connect_udp_errors_proxy_utf8_and_forwarding) {
    const auto origin = http_origin_view(http_scheme::https, {.host_ = "example.test", .port_ = 443});
    constexpr http_header_view capsule{"Capsule-Protocol", "?1"};
    std::array<char, 256> untouched{};
    untouched.fill('z');
    const auto expect_udp_err = [&](std::string_view target, std::span<const http_header_view> hdrs, http1_client_request_prepare_error expected) {
        const auto res = prepare_http1_client_request(origin, {.protocol_ = "connect-udp", .target_ = target, .headers_ = hdrs}, untouched);
        const auto* err = std::get_if<http1_client_request_prepare_error>(&res);
        EXPECT_TRUE(err != nullptr && *err == expected && all_eq(untouched, 'z')) << target;
    };

    const http_header_view valid_cap[] = {capsule};
    const auto closing = prepare_http1_client_request(origin, {.protocol_ = "connect-udp", .target_ = "/udp", .headers_ = valid_cap}, untouched, {.close_policy_ = http1_close_policy::close_after_response});
    const auto* closing_error = std::get_if<http1_client_request_prepare_error>(&closing);
    ASSERT_NE(closing_error, nullptr);
    EXPECT_EQ(*closing_error, http1_client_request_prepare_error::invalid_close_policy);
    EXPECT_TRUE(all_eq(untouched, 'z'));
    std::string huge_target(max_http_header_bytes, 'a');
    huge_target.front() = '/';
    for (const auto& [target, err] : {std::pair<std::string_view, http1_client_request_prepare_error>{"relative", http1_client_request_prepare_error::invalid_target}, {"*", http1_client_request_prepare_error::invalid_target}, {huge_target, http1_client_request_prepare_error::header_too_large}}) {
        expect_udp_err(target, valid_cap, err);
    }
    for (const auto& [extra, err] : {std::pair{http_header_view{"Host", "example.test"}, http1_client_request_prepare_error::host_header_managed_by_writer}, {{"Content-Length", "0"}, http1_client_request_prepare_error::content_length_managed_by_writer}, {{"Transfer-Encoding", "chunked"}, http1_client_request_prepare_error::transfer_encoding_unsupported}, {{"Trailer", "X-Test"}, http1_client_request_prepare_error::trailer_requires_chunked_content}, {{"Expect", "100-continue"}, http1_client_request_prepare_error::expect_header_managed_by_writer}, {{"Connection", "keep-alive"}, http1_client_request_prepare_error::invalid_connection}, {{"Upgrade", "websocket"}, http1_client_request_prepare_error::invalid_upgrade}, {{"Content-Type", "application/octet-stream"}, http1_client_request_prepare_error::invalid_header}}) {
        const http_header_view hdrs[] = {capsule, extra};
        expect_udp_err("/udp", hdrs, err);
    }

    std::array<char, 1024> output{};
    const http_request_head_view utf8_udp{.protocol_ = "connect-udp", .target_ = "/udp/\xE7\x9B\xAE", .headers_ = valid_cap};
    const auto strict = prepare_http1_client_request(origin, utf8_udp, output);
    ASSERT_TRUE(std::holds_alternative<http1_client_request_prepare_error>(strict) && std::get<http1_client_request_prepare_error>(strict) == http1_client_request_prepare_error::invalid_target);
    const auto proxy = prepare_http1_client_request(origin, utf8_udp, output, {.request_target_policy_ = ruvia::http_request_target_policy::proxy_preserve_utf8});
    ASSERT_TRUE(std::holds_alternative<prepared_http1_client_request>(proxy) && std::get<prepared_http1_client_request>(proxy).head().starts_with("GET /udp/\xE7\x9B\xAE HTTP/1.1\r\n"));

    const http_header_view fwd_hdrs[] = {capsule, {"Origin", "https://example.test/path"}};
    constexpr auto forwarded_src = ruvia::http_request_field_source::forwarded;
    EXPECT_TRUE(std::holds_alternative<http1_client_request_prepare_error>(prepare_http1_client_request(origin, {.protocol_ = "connect-udp", .target_ = "/udp", .headers_ = fwd_hdrs}, output)));
    const auto fwd = prepare_http1_client_request(origin, {.protocol_ = "connect-udp", .target_ = "/udp", .headers_ = fwd_hdrs, .field_source_ = forwarded_src}, output);
    const auto* fwd_req = std::get_if<prepared_http1_client_request>(&fwd);
    ASSERT_NE(fwd_req, nullptr);
    ruvia::http1_server_request_parser upstream;
    ASSERT_TRUE(upstream.parse(fwd_req->head()).holds<ruvia::decode_complete>());
    EXPECT_TRUE(upstream.request().header("Origin") == fwd_hdrs[1].value() && upstream.request().header("Upgrade") == "connect-udp");
    for (const auto& forbidden : {http_header_view{"Content-Type", "invalid"}, {"Content-Length", "0"}, {"Upgrade", "connect-udp"}, {"Connection", "Upgrade"}, {"Origin", "bad\r\nInjected: yes"}}) {
        const http_header_view invalid[] = {capsule, forbidden};
        EXPECT_TRUE(std::holds_alternative<http1_client_request_prepare_error>(prepare_http1_client_request(origin, {.protocol_ = "connect-udp", .target_ = "/udp", .headers_ = invalid, .field_source_ = forwarded_src}, output)));
    }
    EXPECT_TRUE(std::holds_alternative<http1_client_request_prepare_error>(prepare_http1_client_request(origin, {.protocol_ = "connect-udp", .target_ = "/udp", .field_source_ = static_cast<ruvia::http_request_field_source>(0xff)}, output)));
}

TEST(Ruvia, http1_client_preserves_reserved_and_legacy_codings_only_when_forwarding) {
    std::array<char, 1024> output{};
    for (const auto field : {http_header_view{"Content-Encoding", "identity"}, {"Content-Encoding", "gzip, IdEntity"}, {"Content-Encoding", "br, X-Gzip"}, {"Content-Encoding", "x-compress"}, {"Accept-Encoding", "br, x-gzip;q=0"}, {"Accept-Encoding", "X-Compress ;q=0.5"}}) {
        const http_header_view fields[] = {field};
        const auto generated = prepare_field_request(0, fields, output, http_request_field_source::generated);
        ASSERT_TRUE(std::holds_alternative<http1_client_request_prepare_error>(generated));
        EXPECT_EQ(std::get<http1_client_request_prepare_error>(generated), http1_client_request_prepare_error::invalid_header);
        const auto forwarded = prepare_field_request(0, fields, output, http_request_field_source::forwarded);
        const auto* prepared = std::get_if<prepared_http1_client_request>(&forwarded);
        ASSERT_NE(prepared, nullptr);
        http1_server_request_parser upstream;
        ASSERT_TRUE(upstream.parse(prepared->head()).holds<decode_complete>());
        EXPECT_EQ(upstream.request().header(field.name()), field.value());
    }
}

TEST(Ruvia, http1_client_forwarding_preserves_received_fields_and_security) {
    constexpr auto generated_src = ruvia::http_request_field_source::generated;
    constexpr auto forwarded_src = ruvia::http_request_field_source::forwarded;
    std::array<char, 1024> output{};

    for (const auto& field : {http_header_view{"Content-Type", "not-a-media-type"}, {"Origin", "https://example.test/path"}, {"Access-Control-Request-Method", "GET, POST"}, {"Access-Control-Request-Headers", "X-Good, Bad Header"}, {"Via", ", 1.0 relay,,"}, {"Content-Encoding", ",,"}, {"Content-Encoding", ", gzip,, br,"}, {"Content-Encoding", ", unknown-coding,,"}, {"Accept", ",text/html,"}, {"Accept-Encoding", "gzip,,br"}, {"Accept-Language", "en-*"}, {"Accept-Charset", "utf-8;q=1.1"}, {"Cache-Control", R"(max-age="60",, no-store)"}, {"Date", "Sun Nov  6 08:49:37 1994"}, {"Max-Forwards", "+1"}, {"If-Range", "\"unpaired\""}, {"If-Range", "W/\"weak\""}, {"If-None-Match", ",\"v1\","}, {"If-Modified-Since", "Sunday, 06-Nov-94 08:49:37 GMT"}, {"Range", "bytes=0-1,,"}}) {
        const std::string wire = "GET / HTTP/1.1\r\nHost: example.test\r\n" + std::string(field.name()) + ": " + std::string(field.value()) + "\r\n\r\n";
        ruvia::http1_server_request_parser incoming;
        ASSERT_TRUE(incoming.parse(wire).holds<ruvia::decode_complete>() && incoming.request().header(field.name()) == field.value());
        const http_header_view fields[] = {{field.name(), *incoming.request().header(field.name())}};
        for (unsigned entry = 0; entry != 3; ++entry) {
            output.fill('z');
            EXPECT_TRUE(std::holds_alternative<http1_client_request_prepare_error>(prepare_field_request(entry, fields, output, generated_src)) && all_eq(output, 'z'));
            const auto fwd = prepare_field_request(entry, fields, output, forwarded_src);
            const auto* prepared = std::get_if<prepared_http1_client_request>(&fwd);
            ASSERT_NE(prepared, nullptr);
            ruvia::http1_server_request_parser upstream;
            ASSERT_TRUE(upstream.parse(prepared->head()).holds<ruvia::decode_complete>());
            EXPECT_TRUE(upstream.request().header(field.name()) == field.value() && upstream.request().header("Host") == (entry < 2 ? "example.test" : "example.test:443"));
        }
    }

    for (unsigned entry = 0; entry != 3; ++entry) {
        for (const auto& field : {http_header_view{"X-Test", "ok\r\nInjected: yes"}, {"Bad Name", "value"}, {"Host", "example.test"}, {"Content-Length", "0"}, {"Expect", "100-continue"}, {"Transfer-Encoding", "chunked"}, {"Content-Encoding", ", gzip;level=9,"}, {"Content-Encoding", ", bad coding,"}, {"Connection", "Content-Type"}, {"Connection", "X-Forwarded-For"}, {"Upgrade", ",websocket,"}, {"TE", ",trailers,"}}) {
            output.fill('z');
            const http_header_view fields[] = {field};
            EXPECT_TRUE(std::holds_alternative<http1_client_request_prepare_error>(prepare_field_request(entry, fields, output, forwarded_src)) && all_eq(output, 'z'));
        }
        for (const auto& field : {http_header_view{"Content-Type", "invalid"}, {"Origin", "invalid"}, {"Access-Control-Request-Method", "GET, POST"}, {"Authorization", "Bearer token"}, {"User-Agent", "agent"}, {"If-Modified-Since", "invalid"}, {"If-Unmodified-Since", "invalid"}}) {
            const http_header_view dup[] = {field, field};
            EXPECT_TRUE(std::holds_alternative<http1_client_request_prepare_error>(prepare_field_request(entry, dup, output, forwarded_src)));
        }
        EXPECT_TRUE(std::holds_alternative<http1_client_request_prepare_error>(prepare_field_request(entry, {}, output, static_cast<ruvia::http_request_field_source>(0xff))));
    }

    // Forwarded Upgrade with empty list members preserves 101 protocol transition.
    ruvia::http1_server_request_parser up_in;
    ASSERT_TRUE(up_in.parse("GET / HTTP/1.1\r\nHost: example.test\r\nConnection: Upgrade\r\nUpgrade: , websocket,,\r\n\r\n").holds<ruvia::decode_complete>() && up_in.request().header("Upgrade") == ", websocket,,");
    const http_header_view up_hdrs[] = {{"Connection", "Upgrade"}, {"Upgrade", *up_in.request().header("Upgrade")}};
    EXPECT_TRUE(std::holds_alternative<http1_client_request_prepare_error>(prepare_field_request(0, up_hdrs, output, generated_src)));
    auto up_fwd = prepare_field_request(0, up_hdrs, output, forwarded_src);
    auto* up_req = std::get_if<prepared_http1_client_request>(&up_fwd);
    ASSERT_TRUE(up_req != nullptr && up_req->head().find("Upgrade: , websocket,,\r\n") != std::string_view::npos);
    ruvia::http1_client_response_parser ok_resp(std::move(*up_req).take_exchange_state());
    const auto r101 = ok_resp.parse("HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n\r\n");
    ASSERT_TRUE(r101.holds<ruvia::http1_parsed_client_response_head>() && r101.get_if<ruvia::http1_parsed_client_response_head>()->plan().protocol_upgrade());
    auto up_fwd2 = prepare_field_request(0, up_hdrs, output, forwarded_src);
    ruvia::http1_client_response_parser bad_resp(std::move(std::get<prepared_http1_client_request>(up_fwd2)).take_exchange_state());
    EXPECT_TRUE(bad_resp.parse("HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: other\r\n\r\n").holds<ruvia::http1_client_response_parse_failure>());
    const http_header_view bad_up[] = {up_hdrs[0], {"Upgrade", ",websocket/,"}};
    EXPECT_TRUE(std::holds_alternative<http1_client_request_prepare_error>(prepare_field_request(0, bad_up, output, forwarded_src)));

    // Forwarding OPTIONS content without inventing Content-Type across known/streaming/chunked entries.
    const auto incoming = ruvia::test::parse_http1_request_message("OPTIONS / HTTP/1.1\r\nHost: example.test\r\nContent-Length: 4\r\n\r\nbody");
    ASSERT_TRUE(incoming.complete() && incoming.body_ == "body");
    const auto origin = http_origin_view(http_scheme::https, {.host_ = "example.test"});
    for (unsigned entry = 0; entry != 3; ++entry) {
        const auto prep = [&](std::string_view method, ruvia::http_request_field_source src) {
            const auto content = entry == 0 ? http_request_content_plan::bytes(incoming.body_) : http_request_content_plan::streaming(entry == 1 ? std::optional<ruvia::http_content_length>{4} : std::nullopt);
            return prepare_http1_client_request(origin, {.method_ = method, .content_ = content, .field_source_ = src}, output);
        };
        EXPECT_EQ(std::get<http1_client_request_prepare_error>(prep("OPTIONS", generated_src)), http1_client_request_prepare_error::options_content_type_required);
        EXPECT_EQ(std::get<http1_client_request_prepare_error>(prep("TRACE", forwarded_src)), http1_client_request_prepare_error::content_forbidden_for_method);
        auto fwd_opt = prep("OPTIONS", forwarded_src);
        const auto* prepared = std::get_if<prepared_http1_client_request>(&fwd_opt);
        ASSERT_NE(prepared, nullptr);
        std::string wire(prepared->head());
        if (entry == 0) {
            wire.append(*prepared->content().known_length_content()->text());
        } else {
            http1_request_content_writer writer(*prepared);
            const auto chunk = writer.plan_chunk(incoming.body_);
            ASSERT_TRUE(chunk.has_value());
            wire.append(chunk->prefix()).append(incoming.body_).append(chunk->suffix());
            writer.commit_chunk();
            std::array<char, 32> final_buf{};
            const auto finish = writer.plan_finish(final_buf);
            ASSERT_TRUE(finish.has_value());
            wire.append(*finish);
            writer.commit_finish();
        }
        const auto upstream = ruvia::test::parse_http1_request_message(wire);
        ASSERT_TRUE(upstream.complete() && upstream.body_ == incoming.body_ && !upstream.state_.request().header("Content-Type"));
    }
}

TEST(Ruvia, http_client_redirect_status_plan_and_unique_header) {
    using namespace ruvia::http_status;
    for (const ruvia::http_status_code status : {moved_permanently, found, see_other, temporary_redirect, permanent_redirect}) {
        EXPECT_TRUE(is_http_redirect_status(status));
    }
    for (const ruvia::http_status_code status : {ok, no_content, multiple_choices, not_modified, use_proxy, ruvia::http_status_code(306), ruvia::http_status_code(399), not_found}) {
        EXPECT_FALSE(is_http_redirect_status(status));
    }

    using action = http_client_redirect_request_action;
    const std::string ext_method(128, 'X');
    for (const auto& [method, status, expected] : {std::tuple<std::string_view, ruvia::http_status_code, action>{"PUT", see_other, action::get_without_content}, {"HEAD", see_other, action::drop_content}, {"POST", found, action::get_without_content}, {"POST", moved_permanently, action::get_without_content}, {"PUT", moved_permanently, action::preserve}, {"post", moved_permanently, action::preserve}, {"POST", temporary_redirect, action::preserve}, {ext_method, permanent_redirect, action::preserve}}) {
        EXPECT_EQ(plan_http_client_redirect_request(method, status), expected);
    }

    using ruvia::unique_lookup_status;
    const auto parsed = ruvia::test::parse_response("GET", "HTTP/1.1 302 Found\r\nLocation:\r\nContent-Length: 0");
    EXPECT_TRUE(parsed.head_.unique_header("location").status_ == unique_lookup_status::found && parsed.head_.unique_header("location").value_.empty());
    EXPECT_EQ(parsed.head_.unique_header("missing").status_, unique_lookup_status::absent);
    const auto repeated = ruvia::test::parse_response("GET", "HTTP/1.1 302 Found\r\nLocation: /first\r\nLOCATION: /second\r\nContent-Length: 0");
    EXPECT_TRUE(repeated.head_.unique_header("Location").status_ == unique_lookup_status::repeated && repeated.head_.unique_header("Location").value_.empty() && repeated.head_.header("location") == "/first");
}

TEST(Ruvia, http_client_authority_classification_and_ipv6_equivalence) {
    using status = http_client_origin_authority_status;
    const auto non_default = origin_for("example.com", 8080);
    EXPECT_EQ(classify_http_client_origin_authority(non_default, "example.com:8080"), status::same_origin);
    for (const std::string_view diff : {"example.com", "example.com:9090", "other.com:8080", "example.com:0", "example.com:"}) {
        EXPECT_EQ(classify_http_client_origin_authority(non_default, diff), status::different_origin);
    }
    EXPECT_EQ(classify_http_client_origin_authority(non_default, "user@example.com:8080"), status::invalid_authority);
    EXPECT_EQ(classify_http_client_origin_authority(non_default, "example.com:99999"), status::invalid_authority);

    for (const auto& [orig, auth, expected] : {std::tuple{http_origin_view(http_scheme::http, {.host_ = "example.com"}), std::string_view("example.com"), status::same_origin}, {http_origin_view(http_scheme::http, {.host_ = "example.com"}), "EXAMPLE.com:", status::same_origin}, {http_origin_view(http_scheme::http, {.host_ = "example.com"}), "exa%6dple.com", status::same_origin}, {http_origin_view(http_scheme::http, {.host_ = "!example"}), "%21example", status::different_origin}, {http_origin_view(http_scheme::https, {.host_ = "example.com"}), "example.com", status::same_origin}, {http_origin_view(http_scheme::http, {.host_ = "example.com", .port_ = 0}), "example.com:0", status::same_origin}, {http_origin_view(http_scheme::http, {.host_ = "example.com", .port_ = 0}), "example.com", status::different_origin}, {origin_for("[::1]", 8080), "[::1]:8080", status::same_origin}, {origin_for("[::1]", 8080), "[::2]:8080", status::different_origin}, {origin_for("[::1]", 8080), "[::1]:", status::different_origin}, {http_origin_view(http_scheme::http, {.host_ = "[v1.future]"}), "[V1.FUTURE]:", status::same_origin}}) {
        EXPECT_EQ(classify_http_client_origin_authority(orig, auth), expected) << auth;
    }

    for (const auto& [compressed, expanded] : {std::pair<std::string_view, std::string_view>{"[::]", "[0:0:0:0:0:0:0:0]"}, {"[::1]", "[0:0:0:0:0:0:0:1]"}, {"[::1]", "[::0.0.0.1]"}, {"[1::]", "[1:0:0:0:0:0:0:0]"}, {"[1:2:3:4:5:6:7::]", "[1:2:3:4:5:6:7:0]"}, {"[1::2:3:4:5:6:7]", "[1:0:2:3:4:5:6:7]"}, {"[2001:db8:0:1::2:3]", "[2001:0DB8:0:1:0:0:2:3]"}, {"[::ffff:c000:201]", "[::ffff:192.0.2.1]"}, {"[1:2:3:4:5:6:c000:201]", "[1:2:3:4:5:6:192.0.2.1]"}}) {
        for (const bool rev : {false, true}) {
            const auto src = rev ? expanded : compressed;
            const auto dst = rev ? compressed : expanded;
            const auto orig = http_origin_view(http_scheme::http, {.host_ = src});
            EXPECT_EQ(classify_http_client_origin_authority(orig, dst), status::same_origin);
            check_resolved_target(orig, "/previous", "http://" + std::string(dst) + "/next", "/next");
            EXPECT_EQ(classify_http_client_origin_authority(orig, std::string(dst) + ":81"), status::different_origin);
        }
    }
    const auto v4mapped = http_origin_view(http_scheme::http, {.host_ = "[::ffff:192.0.2.1]"});
    for (const std::string_view diff : {"[::ffff:192.0.2.2]", "[::192.0.2.1]", "192.0.2.1", "[v1.future]"}) {
        EXPECT_EQ(classify_http_client_origin_authority(v4mapped, diff), status::different_origin);
    }
    const auto cross = resolve_http_client_redirect_target(v4mapped, {.current_target_ = "/", .location_ = "https://[::ffff:c000:201]/"});
    ASSERT_TRUE(cross.has_value() && cross->cross_origin());
}

TEST(Ruvia, http_client_redirect_resolution_rfc3986_and_validation) {
    const auto rfc_origin = http_origin_view(http_scheme::http, {.host_ = "a"});
    constexpr std::string_view base = "/b/c/d;p?q";
    for (const auto& [ref, target] : {std::pair<std::string_view, std::string_view>{"g", "/b/c/g"}, {"./g", "/b/c/g"}, {"g/", "/b/c/g/"}, {"/g", "/g"}, {"?y", "/b/c/d;p?y"}, {"g?y", "/b/c/g?y"}, {"#s", "/b/c/d;p?q"}, {"g#s", "/b/c/g"}, {"g?y#s", "/b/c/g?y"}, {";x", "/b/c/;x"}, {"g;x", "/b/c/g;x"}, {"g;x?y#s", "/b/c/g;x?y"}, {"", "/b/c/d;p?q"}, {".", "/b/c/"}, {"./", "/b/c/"}, {"..", "/b/"}, {"../", "/b/"}, {"../g", "/b/g"}, {"../..", "/"}, {"../../", "/"}, {"../../g", "/g"}, {"../../../g", "/g"}, {"../../../../g", "/g"}, {"/./g", "/g"}, {"/../g", "/g"}, {"g.", "/b/c/g."}, {".g", "/b/c/.g"}, {"g..", "/b/c/g.."}, {"..g", "/b/c/..g"}, {"./../g", "/b/g"}, {"./g/.", "/b/c/g/"}, {"g/./h", "/b/c/g/h"}, {"g/../h", "/b/c/h"}, {"g;x=1/./y", "/b/c/g;x=1/y"}, {"g;x=1/../y", "/b/c/y"}, {"g?y/./x", "/b/c/g?y/./x"}, {"g?y/../x", "/b/c/g?y/../x"}, {"g#s/./x", "/b/c/g"}, {"g#s/../x", "/b/c/g"}, {"/a//.", "/a//"}, {"g//.", "/b/c/g//"}, {"/a//../b", "/a/b"}, {"../spec/./%2e/%2E%2e/a%2Fb?", "/b/spec/%2e/%2E%2e/a%2Fb?"}}) {
        check_resolved_target(rfc_origin, base, ref, target);
    }
    check_resolved_redirect(rfc_origin, base, "//g", {http_scheme::http, "g", 80, "/", true});
    for (const auto& [reference, has_path] : {std::pair{"//g", false}, {"http://g?#s", false}, {"//g/", true}, {"http://g/.", true}, {"#s", true}, {"?", true}}) {
        const auto resolved = resolve_http_client_redirect_target(rfc_origin, {.current_target_ = base, .location_ = reference});
        ASSERT_TRUE(resolved) << reference;
        EXPECT_EQ(resolved->has_path(), has_path) << reference;
    }
    for (const std::string_view location : {"g:h", "foo:", "file:///path", "FILE:/path%3F#part", "file://[::1]/", "custom://user:pw@[::1]:123456/x?", "ws://example.test/chat%23room", "WsS://[::1]:443/chat?room=%23a", "ftp://user@host/file"}) {
        check_redirect_failure(rfc_origin, base, location, http_client_redirect_resolution_error::unsupported_scheme);
    }
    for (const std::string_view location : {"custom://[broken/path", "urn:example:%zz", "custom:/path?q=%", "custom://host:nan/", "file:relative", "file://host", "file://user@host/path", "file://host:80/path", "file:////path", "file:/path?", "ws:chat", "wss:///chat", "ws://user@host/", "WsS://host/#", "ws://host/chat#part", "ftp:/file", "FTP://user@:21/file"}) {
        check_redirect_failure(rfc_origin, base, location, http_client_redirect_resolution_error::invalid_location);
    }
    check_redirect_failure(rfc_origin, base, "http:g", http_client_redirect_resolution_error::invalid_location);

    const auto origin = http_origin_view(http_scheme::http, {.host_ = "example.com"});
    constexpr std::string_view current = "/base/dir/page?old=1";
    for (const auto& [loc, expected] : {std::pair<std::string_view, std::string_view>{"/new/path", "/new/path"}, {"http://example.com/next", "/next"}, {"//example.com/rel", "/rel"}, {"http://EXA%6dPLE.com:/normalized", "/normalized"}, {"next", "/base/dir/next"}, {"../other/./item", "/base/other/item"}, {"?new=2", "/base/dir/page?new=2"}, {"#fragment", current}, {"/next#part/one?x=%2F:@!$&'()*+,;=", "/next"}, {"", current}, {"/a/../b#section", "/b"}, {"//example.com?#", "/?"}, {"http://example.com?#", "/?"}, {"./chapter:2", "/base/dir/chapter:2"}}) {
        check_resolved_target(origin, current, loc, expected);
    }
    check_resolved_target(origin, "/?old=1", "next", "/next");
    for (const std::string_view cross_loc : {"http://evil.com/next", "https://example.com/next"}) {
        const auto res = resolve_http_client_redirect_target(origin, {.current_target_ = "/current", .location_ = cross_loc});
        ASSERT_TRUE(res.has_value() && res->cross_origin());
    }
    check_redirect_failure(origin, "*", "/next", http_client_redirect_resolution_error::invalid_current_target);
    for (const std::string_view invalid : {std::string_view("https://user@example.com/next"), std::string_view("https://example.com:99999/next"), std::string_view("http://user@example.com/next"), std::string_view("http://example.com:99999/next"), std::string_view("http:/broken"), std::string_view("/next#bad fragment"), std::string_view("/next#%zz"), std::string_view("/next#[bad]"), std::string_view("/next#first#second"), std::string_view("/bad space/../next"), std::string_view("/%/../next"), std::string_view("/%zz/../next"), std::string_view("/[bad]/../next"), std::string_view("/bad\\path/../next"), std::string_view("/bad\tpath/../next"), std::string_view("/bad\r\npath/../next"), std::string_view("/bad\0path/../next", 17), std::string_view("/bad\x7f/../next"), std::string_view("/caf\xc3\xa9/../next"), std::string_view("bad space/../next"), std::string_view("%zz/../next"), std::string_view("[bad]/../next"), std::string_view("http://example.com/%zz/../next"), std::string_view("//example.com/[bad]/../next"), std::string_view("/next/%00/.")}) {
        check_redirect_failure(origin, "/base/page", invalid, http_client_redirect_resolution_error::invalid_location);
    }
    for (const std::string_view valid : {"/bad%20space/../next", "/%25/../next", "/%5Bbad%5D/../next", "http://example.com/%25/../next", "//example.com/%25/../next"}) {
        check_resolved_target(origin, "/base/page", valid, "/next");
    }
    check_resolved_target(origin, "/base/page", "/%00/../next?value=%00", "/next?value=%00");

    for (const std::string_view path : {"/a/./page", "/a/../page", "/a//.", "/a/.."}) {
        const std::string cur = std::string(path) + "?old=1";
        check_resolved_target(origin, cur, "", cur);
        check_resolved_target(origin, cur, "#fragment", cur);
        check_resolved_target(origin, cur, "?new=2", std::string(path) + "?new=2");
        check_resolved_target(origin, cur, "?", std::string(path) + "?");
    }
    check_resolved_target(origin, "/a/../page?old=1", "//example.com", "/");
    check_resolved_target(origin, "/a/../page?old=1", "next", "/next");
    check_resolved_target(origin, "/one/./two//page?old=1", "stage/./leaf/../../../../next?raw=%00", "/one/next?raw=%00");
    check_resolved_target(origin, "/page?", "", "/page?");
}

TEST(Ruvia, http_client_redirect_cross_origin_storage_and_proxy_utf8) {
    const auto https_origin = http_origin_view(http_scheme::https, {.host_ = "example.test"});
    for (const auto len : {24U, 320U}) {
        const auto dir = "/catalog/" + std::string(len, 'a');
        const auto cur = dir + "/index;lang=en?old=yes";
        check_resolved_target(https_origin, cur, "./sub//../item;v=2?name=a%2Fb&empty=#details", dir + "/sub/item;v=2?name=a%2Fb&empty=");
        check_resolved_target(https_origin, cur, "../list/./", "/catalog/list/");
        check_resolved_target(https_origin, cur, "../../..?", "/?");
        check_resolved_target(https_origin, dir + "//index", ".?name=a%2Fb", dir + "//?name=a%2Fb");
        check_redirect_failure(https_origin, cur, "../list/%00", http_client_redirect_resolution_error::invalid_location);
        check_resolved_target(https_origin, cur, "?", dir + "/index;lang=en?");
    }

    const auto origin = origin_for("example.com", 80);
    for (const auto& [cur, loc, expected] : {std::tuple<std::string_view, std::string_view, expected_redirect>{"/a/b?old=1", "c?x=1", {http_scheme::http, "example.com", 80, "/a/c?x=1", false}}, {"/a/b", "http://example.com/x", {http_scheme::http, "example.com", 80, "/x", false}}, {"/a/b", "HTTP://EXAMPLE.COM:80/x", {http_scheme::http, "EXAMPLE.COM", 80, "/x", false}}, {"/a/b", "https://other.example/path?q=1", {http_scheme::https, "other.example", 443, "/path?q=1", true}}, {"/a/b", "http://example.com:8080/x", {http_scheme::http, "example.com", 8080, "/x", true}}, {"/a/b", "https://example.com/x", {http_scheme::https, "example.com", 443, "/x", true}}, {"/a/b", "//other.example/p", {http_scheme::http, "other.example", 80, "/p", true}}, {"/a/b", "https://other.example/a/../b#frag", {http_scheme::https, "other.example", 443, "/b", true}}, {"/a/b", "http://[::1]:8080/x", {http_scheme::http, "[::1]", 8080, "/x", true}}}) {
        check_resolved_redirect(origin, cur, loc, expected);
    }

    constexpr std::string_view pct_loc = "http://%62%C3%BcCHER.example?";
    const auto link = ruvia::parse_http_url(pct_loc);
    ASSERT_TRUE(link && link->authority().host_kind() == ruvia::http_host_kind::reg_name && link->authority().host() == "%62%C3%BcCHER.example" && link->query() && link->query()->empty() && link->target()[0] == "/" && link->target()[1] == "?");
    check_resolved_redirect(http_origin_view(http_scheme::http, {.host_ = "b%c3%bccher.example"}), "/previous?old=1", pct_loc, {http_scheme::http, "%62%C3%BcCHER.example", 80, "/?", false});

    // Zero-copy take_target() storage transfer and named-owner copy independence.
    const std::string long_target = "/" + std::string(512, 'x') + "?q=1";
    const std::string long_loc = "https://other.example" + long_target;
    auto moved = resolve_http_client_redirect_target(origin, {.current_target_ = "/", .location_ = long_loc});
    ASSERT_TRUE(moved.has_value());
    const auto* storage = moved->target().data();
    const auto transferred = std::move(*moved).take_target();
    EXPECT_TRUE(transferred == long_target && transferred.data() == storage && moved->target().empty() && moved->host() == "other.example" && moved->cross_origin());

    std::string owned_cur("/a/b");
    std::string owned_loc("https://other.example:8443/next");
    const auto copied = resolve_http_client_redirect_target(origin, {.current_target_ = owned_cur, .location_ = owned_loc});
    owned_cur.assign("/mutated");
    owned_loc.assign("https://wrong.example/");
    ASSERT_TRUE(copied.has_value() && copied->host() == "other.example" && copied->target() == "/next");

    constexpr std::string_view utf8_cur = "/\xE7\x9B\xAE\xE5\xBD\x95/[a]/item";
    constexpr std::string_view utf8_loc = "../\xE6\x96\xB0|b?q=\xE5\x80\xBC#\xE9\x94\x9A";
    constexpr auto proxy_policy = ruvia::http_request_target_policy::proxy_preserve_utf8;
    check_redirect_failure(origin, utf8_cur, utf8_loc, http_client_redirect_resolution_error::invalid_current_target);
    const auto proxy_red = resolve_http_client_redirect_target(origin, {.current_target_ = utf8_cur, .location_ = utf8_loc, .request_target_policy_ = proxy_policy});
    ASSERT_TRUE(proxy_red.has_value() && proxy_red->target() == "/\xE7\x9B\xAE\xE5\xBD\x95/\xE6\x96\xB0|b?q=\xE5\x80\xBC");
    for (const std::string_view bad_loc : {"/a\\b", "/%00", "/%ZZ", "/\x80", "/ok#\xFF"}) {
        const auto fail = resolve_http_client_redirect_target(origin, {.current_target_ = utf8_cur, .location_ = bad_loc, .request_target_policy_ = proxy_policy});
        ASSERT_TRUE(!fail.has_value() && fail.error() == http_client_redirect_resolution_error::invalid_location) << bad_loc;
    }
    std::array<char, 512> head{};
    EXPECT_EQ(std::get<http1_client_request_prepare_error>(prepare_http1_client_request(origin, {.method_ = "GET", .target_ = utf8_cur}, head)), http1_client_request_prepare_error::invalid_target);
    const auto proxy_req = prepare_http1_client_request(origin, {.method_ = "GET", .target_ = utf8_cur}, head, {.request_target_policy_ = proxy_policy});
    ASSERT_TRUE(std::holds_alternative<prepared_http1_client_request>(proxy_req) && std::get<prepared_http1_client_request>(proxy_req).head().starts_with("GET " + std::string(utf8_cur) + " HTTP/1.1\r\n"));
    EXPECT_EQ(std::get<http1_client_request_prepare_error>(prepare_http1_client_request(origin, {.method_ = "GET", .target_ = "/ok"}, head, {.request_target_policy_ = static_cast<ruvia::http_request_target_policy>(99)})), http1_client_request_prepare_error::invalid_target);
}

TEST(Ruvia, http1_streaming_request_chunked_upload_and_trailers) {
    std::array<char, 4096> head{};
    const auto prepared = prepare_http1_client_request(http_origin_view(http_scheme::https, {.host_ = "example.com"}), {.method_ = "POST", .content_ = http_request_content_plan::streaming()}, head);
    const auto* req = std::get_if<prepared_http1_client_request>(&prepared);
    ASSERT_TRUE(req != nullptr && req->content().streaming_content() != nullptr && req->head() == "POST / HTTP/1.1\r\nHost: example.com\r\nTransfer-Encoding: chunked\r\n\r\n");

    ruvia::http1_request_content_writer writer(*req);
    const auto empty = writer.plan_chunk(std::span<const char>{});
    ASSERT_TRUE(empty.has_value() && empty->prefix().empty() && empty->payload().empty() && empty->suffix().empty());
    writer.commit_chunk();
    EXPECT_EQ(writer.committed_payload_bytes(), 0U);

    const std::string payload = "hello";
    const auto chunk = writer.plan_chunk(payload);
    ASSERT_TRUE(chunk.has_value() && chunk->prefix() == "5\r\n" && chunk->suffix() == "\r\n");
    writer.commit_chunk();

    std::array<char, 128> finish_buf{};
    const http_header_view trailers[] = {{"Digest", "value"}};
    const auto final_chunk = writer.plan_finish(finish_buf, trailers);
    ASSERT_TRUE(final_chunk.has_value() && *final_chunk == "0\r\nDigest: value\r\n\r\n");
    EXPECT_FALSE(writer.plan_chunk(payload).has_value());
    writer.commit_finish();
    EXPECT_TRUE(writer.finished());
}

// RFC 9110 §6.6.2: Trailer declarations require chunked framing and reject forbidden fields.
TEST(Ruvia, http1_streaming_request_declares_and_validates_trailers) {
    const auto origin = http_origin_view(http_scheme::http, {.host_ = "example.com"});
    const http_header_view declared[] = {{"Trailer", "Digest"}};
    std::array<char, 1024> head{};
    const auto chunked = prepare_http1_client_request(origin, {.method_ = "POST", .headers_ = declared, .content_ = http_request_content_plan::streaming()}, head);
    const auto* req = std::get_if<prepared_http1_client_request>(&chunked);
    ASSERT_TRUE(req != nullptr && req->head() == "POST / HTTP/1.1\r\nHost: example.com\r\nTrailer: Digest\r\nTransfer-Encoding: chunked\r\n\r\n");

    ruvia::http1_request_content_writer writer(*req);
    std::array<char, 128> finish_buf{};
    finish_buf.fill('X');
    const http_header_view forbidden_trailer[] = {{"Content-Length", "0"}};
    EXPECT_TRUE(!writer.plan_finish(finish_buf, forbidden_trailer).has_value() && finish_buf.front() == 'X');
    constexpr http_header_view repeated[]{{"Content-Digest", "a=:YQ==:"}, {"content-digest", "a=:Yg==:"}};
    const auto duplicate_key = writer.plan_finish(finish_buf, repeated);
    ASSERT_FALSE(duplicate_key.has_value());
    EXPECT_EQ(duplicate_key.error(), http1_request_content_write_error::invalid_trailer);
    EXPECT_TRUE(all_eq(finish_buf, 'X'));
    const http_header_view valid_trailer[] = {{"Digest", "value"}};
    EXPECT_TRUE(writer.plan_finish(finish_buf, valid_trailer).has_value());

    EXPECT_EQ(std::get<http1_client_request_prepare_error>(prepare_http1_client_request(origin, {.method_ = "POST", .headers_ = declared, .content_ = http_request_content_plan::streaming(3)}, head)), http1_client_request_prepare_error::trailer_requires_chunked_content);
    const http_header_view empty_decl[] = {{"Trailer", ""}};
    const auto fixed = prepare_http1_client_request(origin, {.method_ = "POST", .headers_ = empty_decl, .content_ = http_request_content_plan::streaming(3)}, head);
    const auto* fixed_request = std::get_if<prepared_http1_client_request>(&fixed);
    ASSERT_NE(fixed_request, nullptr);
    EXPECT_EQ(fixed_request->head(), "POST / HTTP/1.1\r\nHost: example.com\r\nTrailer: \r\nContent-Length: 3\r\n\r\n");
    const http_header_view forbidden_decl[] = {{"Trailer", "Content-Length"}};
    EXPECT_EQ(std::get<http1_client_request_prepare_error>(prepare_http1_client_request(origin, {.method_ = "POST", .headers_ = forbidden_decl, .content_ = http_request_content_plan::streaming()}, head)), http1_client_request_prepare_error::invalid_header);
}

TEST(Ruvia, http1_request_etag_is_unique_across_head_and_trailers) {
    constexpr http_header_view fields[]{{"ETag", "\"head\""}};
    const prepared_fixture prepared(origin_for("example.test", 80), {.method_ = "POST", .headers_ = fields, .content_ = http_request_content_plan::streaming()});
    http1_request_content_writer writer(std::get<prepared_http1_client_request>(prepared.result_));
    constexpr http_header_view tail[]{{"eTag", "W/\"tail\""}};
    std::array<char, 64> output;
    output.fill('z');
    EXPECT_EQ(writer.plan_finish(output, tail), tl::unexpected(http1_request_content_write_error::invalid_trailer));
    EXPECT_TRUE(all_eq(output, 'z'));
    const auto finish = writer.plan_finish(output);
    ASSERT_TRUE(finish.has_value());
    EXPECT_EQ(*finish, "0\r\n\r\n");

    auto other = chunked_request_writer();
    constexpr http_header_view duplicate[]{{"ETag", "\"one\""}, tail[0]};
    EXPECT_EQ(other.plan_finish(output, duplicate), tl::unexpected(http1_request_content_write_error::invalid_trailer));
    const auto with_tail = other.plan_finish(output, tail);
    ASSERT_TRUE(with_tail.has_value());
    EXPECT_EQ(*with_tail, "0\r\neTag: W/\"tail\"\r\n\r\n");
}

TEST(Ruvia, http1_request_combines_te_and_trailer_field_lines_before_sending) {
    const auto origin = http_origin_view(http_scheme::http, {.host_ = "example.test"});
    std::array<char, 512> head{};
    // Even an empty TE is hop-by-hop, including when forwarding application fields.
    constexpr http_header_view empty_te[]{{"te", ""}};
    for (const auto source : {http_request_field_source::generated, http_request_field_source::forwarded}) {
        EXPECT_EQ(prepare_error({.headers_ = empty_te, .field_source_ = source}), http1_client_request_prepare_error::te_connection_option_required);
    }
    for (const auto& [name, value] : {std::pair{"TE", "trailers"}, std::pair{"Trailer", "Digest"}}) {
        const http_header_view single[] = {{"Connection", "TE"}, {name, ""}};
        const auto request = prepare_http1_client_request(origin, {.method_ = "POST", .headers_ = single, .content_ = http_request_content_plan::streaming()}, head);
        const auto* ready = std::get_if<prepared_http1_client_request>(&request);
        ASSERT_NE(ready, nullptr);
        EXPECT_NE(ready->head().find(std::string(name) + ": \r\n"), std::string_view::npos);
        for (const auto& [first, second] : {std::pair{"", value}, std::pair{value, ""}, std::pair{"", ""}}) {
            const http_header_view fields[] = {{"Connection", "TE"}, {name, first}, {name, second}};
            head.fill('X');
            const auto result = prepare_http1_client_request(origin, {.method_ = "POST", .headers_ = fields, .content_ = http_request_content_plan::streaming()}, head);
            EXPECT_EQ(std::get<http1_client_request_prepare_error>(result), http1_client_request_prepare_error::invalid_header) << name;
            EXPECT_TRUE(all_eq(head, 'X'));
        }
    }
    const http_header_view fields[] = {{"Connection", "TE"}, {"TE", "trailers"}, {"te", "gzip"}, {"Trailer", "Digest"}, {"trailer", "X-Sum"}};
    const auto request = prepare_http1_client_request(origin, {.method_ = "POST", .headers_ = fields, .content_ = http_request_content_plan::streaming()}, head);
    const auto* ready = std::get_if<prepared_http1_client_request>(&request);
    ASSERT_NE(ready, nullptr);
    EXPECT_NE(ready->head().find("TE: trailers\r\nte: gzip\r\nTrailer: Digest\r\ntrailer: X-Sum\r\n"), std::string_view::npos);
}

TEST(Ruvia, http1_streaming_request_known_length_and_continue_gate) {
    std::array<char, 4096> head{};
    const auto prepared = prepare_http1_client_request(http_origin_view(http_scheme::http, {.host_ = "example.com"}), {.method_ = "PUT", .content_ = http_request_content_plan::streaming(3), .expectation_ = ruvia::http_client_request_expectation::continue_}, head);
    const auto* req = std::get_if<prepared_http1_client_request>(&prepared);
    ASSERT_TRUE(req != nullptr && req->head().find("Content-Length: 3\r\n") != std::string_view::npos);
    ruvia::http1_request_content_writer writer(*req);
    const std::string payload = "abc";
    EXPECT_FALSE(writer.plan_chunk(payload).has_value());
    writer.release_content();
    EXPECT_FALSE(writer.plan_finish({}).has_value());
    const auto chunk = writer.plan_chunk(payload);
    ASSERT_TRUE(chunk.has_value() && chunk->prefix().empty() && chunk->suffix().empty());
    writer.commit_chunk();
    EXPECT_FALSE(writer.plan_chunk(payload).has_value());
    const auto finish = writer.plan_finish({});
    ASSERT_TRUE(finish.has_value() && finish->empty());
    writer.commit_finish();
    EXPECT_THROW(writer.commit_chunk(), std::exception);
    EXPECT_THROW(writer.commit_finish(), std::exception);
}

TEST(Ruvia, http1_streaming_request_finish_accepts_aliased_trailers) {
    using write_err = ruvia::http1_request_content_write_error;
    for (int kind = 0; kind < 5; ++kind) {
        auto writer = chunked_request_writer();
        std::array<char, 128> buf{};
        buf.fill('#');
        const auto copy = [&](std::size_t off, std::string_view text) {
            std::copy(text.begin(), text.end(), buf.begin() + static_cast<std::ptrdiff_t>(off));
            return std::string_view(buf.data() + off, text.size());
        };
        std::array<http_header_view, 2> fields{};
        std::size_t count = 1;
        std::string expected = "0\r\nDigest: value\r\n\r\n";
        if (kind == 0) {
            fields[0] = {copy(0, "Digest"), "value"};
        } else if (kind == 1) {
            fields[0] = {"Digest", copy(0, "value")};
        } else if (kind == 2) {
            fields[0] = {copy(0, "Digest"), copy(16, "value")};
        } else if (kind == 3) {
            const auto text = copy(0, "DigestValue");
            fields[0] = {text.substr(0, 6), text.substr(3)};
            expected = "0\r\nDigest: estValue\r\n\r\n";
        } else {
            fields[0] = {"X-First", copy(32, "first")};
            fields[1] = {copy(0, "Digest"), "second"};
            count = 2;
            expected = "0\r\nX-First: first\r\nDigest: second\r\n\r\n";
        }
        const auto trailers = std::span(fields).first(count);
        const auto original = buf;
        const auto small = writer.plan_finish(std::span(buf).first(expected.size() - 1), trailers);
        ASSERT_TRUE(!small.has_value() && small.error() == write_err::output_too_small && buf == original && !writer.finished());

        const auto planned = writer.plan_finish(buf, trailers);
        ASSERT_TRUE(planned.has_value() && *planned == expected);
        EXPECT_EQ(std::string_view(buf.data() + expected.size(), buf.size() - expected.size()), std::string_view(original.data() + expected.size(), original.size() - expected.size()));
        EXPECT_EQ(writer.plan_finish(buf, trailers), tl::unexpected(write_err::write_pending));
        writer.commit_finish();
        EXPECT_TRUE(writer.finished());
        EXPECT_EQ(writer.plan_finish(buf), tl::unexpected(write_err::stopped));
    }

    // Aliased trailer section at max_http_header_bytes (+1 rejected without mutation), full-buffer alias, and descriptors in output.
    for (const auto& [name, val_len, check_over] : {std::tuple<std::string_view, std::size_t, bool>{"X-End", max_http_header_bytes - std::string_view("X-End: \r\n\r\n").size(), true}, {"Digest", max_http_header_bytes - std::string_view("0\r\nDigest: \r\n\r\n").size(), false}}) {
        std::string buf(std::string_view("0\r\n: \r\n\r\n").size() + name.size() + val_len, 'v');
        auto writer = chunked_request_writer();
        if (check_over) {
            const http_header_view too_large[] = {{name, std::string_view(buf).substr(0, val_len + 1)}};
            const auto rej = writer.plan_finish(buf, too_large);
            ASSERT_TRUE(!rej.has_value() && rej.error() == write_err::header_too_large && buf.find_first_not_of('v') == std::string::npos);
        }
        const http_header_view exact[] = {{name, std::string_view(buf).substr(0, val_len)}};
        const auto ok = writer.plan_finish(buf, exact);
        ASSERT_TRUE(ok.has_value() && *ok == "0\r\n" + std::string(name) + ": " + std::string(val_len, 'v') + "\r\n\r\n");
        writer.commit_finish();
        EXPECT_TRUE(writer.finished());
    }
    auto desc_writer = chunked_request_writer();
    alignas(http_header_view) std::array<char, 256> desc_buf{};
    auto* const descs = ::new (static_cast<void*>(desc_buf.data())) http_header_view[2]{{"X-One", "first"}, {"X-Two", "second"}};
    const auto desc_ok = desc_writer.plan_finish(desc_buf, std::span<const http_header_view>(descs, 2));
    ASSERT_TRUE(desc_ok.has_value() && *desc_ok == "0\r\nX-One: first\r\nX-Two: second\r\n\r\n");
    desc_writer.commit_finish();
}

TEST(Ruvia, http_content_length_and_chunk_header_primitives) {
    http_request_head_view request{.method_ = "POST", .target_ = "/upload", .content_ = http_request_content_plan::streaming(3)};
    for (const auto invalid : {std::numeric_limits<std::int64_t>::min(), std::int64_t{-1}}) {
        EXPECT_FALSE(ruvia::http_content_length::try_from_value(invalid).has_value());
        EXPECT_THROW(request.content_ = http_request_content_plan::streaming(invalid), std::exception);
        EXPECT_THROW((void)http_request_content_plan::known_length(invalid), std::exception);
        EXPECT_THROW((void)http_request_content_plan::streaming(invalid), std::exception);
    }
    std::array<char, 256> head{};
    const auto prepared = prepare_http1_client_request(http_origin_view(http_scheme::http, {.host_ = "example.com"}), request, head);
    const auto* retained = std::get_if<prepared_http1_client_request>(&prepared);
    ASSERT_TRUE(retained != nullptr && retained->content().streaming_content() != nullptr && retained->content().streaming_content()->expected_length() == ruvia::http_content_length(3) && retained->head().find("Content-Length: 3\r\n") != std::string_view::npos);

    const auto maximum = std::numeric_limits<std::uint64_t>::max();
    const auto h2_known = http_request_content_plan::known_length(maximum);
    const auto h2_streaming = http_request_content_plan::streaming(maximum);
    EXPECT_TRUE(h2_known.known_length_content() && h2_known.known_length_content()->length() == maximum && h2_streaming.streaming_content() && h2_streaming.streaming_content()->expected_length() == maximum);

    const ruvia::http1_chunk_header header_value((std::numeric_limits<std::size_t>::max)());
    EXPECT_TRUE(header_value.view().size() == sizeof(std::size_t) * 2 + 2 && header_value.view().ends_with("\r\n"));
}

}  // namespace client_request_tests
