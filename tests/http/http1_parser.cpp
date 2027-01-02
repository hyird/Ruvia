#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "content_decoding_fixture.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http1_chunked_body.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_connect_udp.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"

namespace {

using ruvia::http1_chunk_decode_error;
using ruvia::http1_close_policy;
using ruvia::http1_framing_kind;
using ruvia::http1_server_request_parser;
using ruvia::http_known_method;
using ruvia::http_parse_error;
using ruvia::http_protocol_version;
using ruvia::http_request_target_form;
using ruvia::http_unsupported_expectation_policy;
using ruvia::test::parse_http1_request_message;

const ruvia::http1_message_framing& require_framing(const ruvia::http1_request_body_plan& plan, http1_framing_kind kind) {
    if (plan.framing().kind() != kind) {
        throw std::runtime_error("unexpected request framing kind");
    }
    return plan.framing();
}

[[nodiscard]] bool is_failure(std::optional<http_parse_error> actual_error, http_parse_error error) noexcept {
    if (!actual_error) {
        return false;
    }
    const auto actual = ruvia::make_http_protocol_error(*actual_error);
    const auto expected = ruvia::make_http_protocol_error(error);
    return actual.status() == expected.status() && std::string_view(actual.what()) == expected.what();
}

[[nodiscard]] bool is_failure(const ruvia::test::http1_request_message& msg, http_parse_error error) noexcept {
    return is_failure(msg.head_error_, error);
}

[[nodiscard]] bool is_failure(const ruvia::http1_server_request_parse_result& head, http_parse_error error) noexcept {
    const auto* failure = head.get_if<ruvia::http1_server_request_parse_failure>();
    return failure != nullptr && is_failure(failure->error(), error);
}

[[nodiscard]] constexpr bool is_request_line_error(http_parse_error error) noexcept {
    return error == http_parse_error::invalid_request_line || error == http_parse_error::unsupported_http_version;
}

void expect_host(const ruvia::http_request& req, std::string_view expected) {
    EXPECT_EQ(req.header("Host"), expected);
    for (const auto& header : req.headers()) {
        if (header.name() == "Host") {
            EXPECT_EQ(header.value(), expected);
        }
    }
}

void expect_next_pipelined_get(std::string_view remaining, std::string_view expected_wire, std::string_view expected_host = "example.test") {
    EXPECT_EQ(remaining, expected_wire);
    const auto next = parse_http1_request_message(remaining);
    ASSERT_TRUE(next.complete());
    EXPECT_EQ(next.state_.request().path(), "/next");
    EXPECT_EQ(next.state_.request().header("Host"), expected_host);
    EXPECT_EQ(next.message_bytes_, expected_wire.size());
}

void expect_failures(std::initializer_list<std::pair<std::string_view, http_parse_error>> cases, bool check_close = false) {
    for (const auto& [wire, err] : cases) {
        const auto failure = parse_http1_request_message(wire);
        EXPECT_TRUE(is_failure(failure, err)) << wire;
        if (check_close) {
            EXPECT_EQ(failure.state_.connection_plan().close_policy(), http1_close_policy::close_after_response) << wire;
        }
    }
}

}  // namespace

TEST(Ruvia, http1_request_trailer_declaration_metadata_preserves_body_and_pipeline) {
    constexpr std::string_view next_wire = "GET /next HTTP/1.1\r\nHost: example.test\r\n\r\n";
    for (const std::string_view declaration : {"Content-Length", "Host", "bad field", "\"x-name\"", ",", "X-One,,X-Two"}) {
        for (const bool chunked : {false, true}) {
            SCOPED_TRACE(declaration);
            const std::string head = "POST /first HTTP/1.1\r\nHost: example.test\r\nTrailer: \t" + std::string(declaration) + " \t\r\n" + (chunked ? "Transfer-Encoding: chunked\r\n\r\n" : "Content-Length: 3\r\n\r\n");
            const std::string message = head + (chunked ? "3\r\nabc\r\n0\r\n\r\n" : "abc");
            const std::string wire = message + std::string(next_wire);
            EXPECT_TRUE(parse_http1_request_message(head).need_body());
            const auto parsed = parse_http1_request_message(wire);
            ASSERT_TRUE(parsed.complete() && parsed.message_bytes_ == message.size());
            EXPECT_EQ(parsed.state_.request().header("Trailer"), declaration);
            EXPECT_EQ(parsed.state_.request().header("Host"), "example.test");
            EXPECT_EQ(parsed.head_bytes_, head.size());
            EXPECT_EQ(parsed.body_, "abc");
            if (chunked) {
                EXPECT_EQ(parsed.state_.body_plan().framing().kind(), http1_framing_kind::chunked);
            } else {
                EXPECT_EQ(require_framing(parsed.state_.body_plan(), http1_framing_kind::known_length).content_length(), 3U);
            }
            expect_next_pipelined_get(std::string_view(wire).substr(*parsed.message_bytes_), next_wire);
        }
    }
}

TEST(Ruvia, http1_parse_trailer_advertisement_does_not_establish_framing) {
    constexpr std::array cases{
        std::tuple<std::string_view, http1_framing_kind, std::size_t>{"POST / HTTP/1.1\r\nHost: x\r\nTrailer: X-Checksum\r\n\r\n", http1_framing_kind::no_content, 0},
        std::tuple<std::string_view, http1_framing_kind, std::size_t>{"POST / HTTP/1.1\r\nHost: x\r\nTrailer: X-Checksum\r\nContent-Length: 0\r\n\r\n", http1_framing_kind::known_length, 0},
        std::tuple<std::string_view, http1_framing_kind, std::size_t>{"POST / HTTP/1.1\r\nHost: x\r\nTrailer: X-Checksum\r\nContent-Length: 3\r\n\r\nabc", http1_framing_kind::known_length, 3},
        std::tuple<std::string_view, http1_framing_kind, std::size_t>{"POST / HTTP/1.1\r\nHost: x\r\nTrailer: ,\r\n\r\n", http1_framing_kind::no_content, 0},
        std::tuple<std::string_view, http1_framing_kind, std::size_t>{"POST / HTTP/1.1\r\nHost: x\r\nTrailer: X-Checksum\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n", http1_framing_kind::chunked, 0},
    };
    for (const auto& [wire, kind, len] : cases) {
        const auto result = parse_http1_request_message(wire);
        ASSERT_TRUE(result.complete()) << wire;
        EXPECT_EQ(result.state_.body_plan().framing().kind(), kind);
        if (kind == http1_framing_kind::known_length) {
            EXPECT_EQ(require_framing(result.state_.body_plan(), kind).content_length(), len);
        }
        EXPECT_EQ(result.body_.size(), len);
        EXPECT_EQ(result.state_.connection_plan().close_policy(), http1_close_policy::allow_reuse);
    }
}

TEST(Ruvia, http1_request_connection_plan_outcome_and_body_plan) {
    const auto http10 = ruvia::plan_http1_request_connection(http_protocol_version::http10, {.close_ = false, .keep_alive_ = true});
    EXPECT_TRUE(http10.protocol_version() == http_protocol_version::http10 && http10.close_policy() == http1_close_policy::allow_reuse);
    EXPECT_EQ(http10.require_close().close_policy(), http1_close_policy::close_after_response);

    const auto http11 = ruvia::plan_http1_request_connection(http_protocol_version::http11, {.close_ = false, .keep_alive_ = false});
    EXPECT_TRUE(http11.protocol_version() == http_protocol_version::http11 && http11.close_policy() == http1_close_policy::allow_reuse);
    EXPECT_EQ(ruvia::apply_request_body_consumption(http11, ruvia::http1_request_body_consumption::incomplete).close_policy(), http1_close_policy::close_after_response);
    EXPECT_EQ(ruvia::apply_request_body_consumption(http11, ruvia::http1_request_body_consumption::complete).close_policy(), http1_close_policy::allow_reuse);

    const auto need_input = parse_http1_request_message("GET / HTTP/1.1\r\nHost: example.com\r\n");
    EXPECT_TRUE(need_input.need_head() && !need_input.head_ready() && !need_input.need_body() && !need_input.complete() && !need_input.head_error_);
    const auto missing_host = parse_http1_request_message("GET / HTTP/1.1\r\n\r\n");
    EXPECT_TRUE(!missing_host.need_head() && !missing_host.head_ready() && !missing_host.need_body() && !missing_host.complete());
    ASSERT_TRUE(missing_host.head_error_.has_value());
    const auto err = ruvia::make_http_protocol_error(*missing_host.head_error_);
    EXPECT_TRUE(err.status() == ruvia::http_status::bad_request && std::string_view(err.what()) == "missing Host header");

    // Head-ready vs message-ready boundary.
    constexpr std::string_view post_wire = "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\nhello";
    http1_server_request_parser head_parser;
    const auto head = head_parser.parse(post_wire);
    ASSERT_TRUE(head.holds<ruvia::decode_complete>());
    EXPECT_TRUE(head.consumed_bytes() == post_wire.size() - 5 && head_parser.request().known_method() == http_known_method::post);
    const auto full = parse_http1_request_message(post_wire);
    ASSERT_TRUE(full.complete() && full.message_bytes_ == post_wire.size() && full.body_ == "hello");
    const auto pending = parse_http1_request_message(post_wire.substr(0, post_wire.size() - 1));
    ASSERT_TRUE(pending.need_body() && pending.head_ready() && !pending.complete());
    EXPECT_EQ(pending.head_bytes_ + require_framing(pending.state_.body_plan(), http1_framing_kind::known_length).content_length(), post_wire.size());

    // Single framing truth & 100-continue semantics across HTTP/1.1 and HTTP/1.0.
    using expect_plan = ruvia::http_server_expectation_plan;
    constexpr std::array body_cases{
        std::tuple<std::string_view, http1_framing_kind, bool, bool, expect_plan>{"GET / HTTP/1.1\r\nHost: x\r\n\r\n", http1_framing_kind::no_content, false, false, expect_plan::no_action},
        std::tuple<std::string_view, http1_framing_kind, bool, bool, expect_plan>{"POST / HTTP/1.1\r\nHost: x\r\nExpect: 100-continue\r\nContent-Length: 0\r\n\r\n", http1_framing_kind::known_length, false, true, expect_plan::no_action},
        std::tuple<std::string_view, http1_framing_kind, bool, bool, expect_plan>{"POST / HTTP/1.1\r\nHost: x\r\nExpect: 100-continue\r\nTransfer-Encoding: gzip, chunked\r\n\r\n0\r\n\r\n", http1_framing_kind::chunked, true, true, expect_plan::send_continue},
        std::tuple<std::string_view, http1_framing_kind, bool, bool, expect_plan>{"POST / HTTP/1.0\r\nHost: x\r\nExpect: 100-Continue\r\nContent-Length: 4\r\n\r\nbody", http1_framing_kind::known_length, true, false, expect_plan::no_action},
    };
    for (const auto& [wire, kind, consumes, has_cont, plan_action] : body_cases) {
        const auto parsed = parse_http1_request_message(wire);
        ASSERT_TRUE(parsed.complete()) << wire;
        const auto& body = parsed.state_.body_plan();
        EXPECT_EQ(body.framing().kind(), kind);
        EXPECT_EQ(body.framing().requires_consumption(), consumes);
        EXPECT_EQ(body.expectations().has_continue(), has_cont);
        EXPECT_EQ(body.expectation_plan(http_unsupported_expectation_policy::reject), plan_action);
        if (kind == http1_framing_kind::chunked) {
            EXPECT_EQ(body.framing().transfer_codings().size(), 1U);
        }
    }
}

TEST(Ruvia, http1_parse_message_handles_deterministic_arbitrary_bytes) {
    std::uint64_t state = 0xD1CE'B00C'5EED'1234ULL;
    const auto next = [&state] {
        state ^= state << 7;
        state ^= state >> 9;
        return state;
    };
    for (std::size_t sample = 0; sample < 4096; ++sample) {
        std::string input(static_cast<std::size_t>(next() % 1025), '\0');
        for (auto& byte : input) {
            byte = static_cast<char>(next());
        }
        const auto result = parse_http1_request_message(input);
        EXPECT_EQ(static_cast<unsigned>(result.need_head()) + static_cast<unsigned>(result.head_ready()) + static_cast<unsigned>(result.head_error_.has_value()), 1U);
        if (result.head_ready()) {
            EXPECT_EQ(static_cast<unsigned>(result.complete()) + static_cast<unsigned>(result.need_body()) + static_cast<unsigned>(result.chunk_error_.has_value()), 1U);
        }
    }
}

TEST(Ruvia, http1_parse_message_maps_random_valid_heads_to_stable_request_plans) {
    std::uint64_t state = 0x851f'2b7c'609d'e413ULL;
    constexpr std::string_view chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~";
    const auto next = [&state] {
        state ^= state << 13U;
        state ^= state >> 7U;
        state ^= state << 17U;
        return state;
    };
    for (std::size_t sample = 0; sample < 1024; ++sample) {
        const bool http11 = (next() & 1U) != 0;
        const auto conn_case = static_cast<unsigned>(next() % 3U);
        const auto body_case = static_cast<unsigned>(next() % (http11 ? 3U : 2U));
        const auto body_size = body_case == 2U ? static_cast<std::size_t>((next() % 9U) + 1U) : static_cast<std::size_t>(next() % 17U);
        std::string fuzz_val;
        for (std::size_t i = 0, n = static_cast<std::size_t>(next() % 33U); i < n; ++i) {
            fuzz_val.push_back(chars[static_cast<std::size_t>(next()) % chars.size()]);
        }
        const std::string path = "/stable-" + std::to_string(sample);
        std::string body;
        std::string msg = "POST " + path + (http11 ? " HTTP/1.1\r\n" : " HTTP/1.0\r\n") + "Host: example.test\r\n" + (conn_case == 1U ? "Connection: close\r\n" : (conn_case == 2U ? "Connection: keep-alive\r\n" : "")) + "X-Fuzz: " + fuzz_val + "\r\n";
        if (body_case != 0U) {
            for (std::size_t i = 0; i < body_size; ++i) {
                body.push_back(static_cast<char>((body_case == 1U ? 'a' : 'A') + (next() % 26U)));
            }
            msg += body_case == 1U ? ("Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body) : ("Transfer-Encoding: chunked\r\n\r\n" + std::to_string(body.size()) + "\r\n" + body + "\r\n0\r\n\r\n");
        } else {
            msg += "\r\n";
        }
        const auto framed_bytes = msg.size();
        const std::string pipelined = msg + "GET /next HTTP/1.1\r\nHost: example.test\r\n\r\n";
        const auto result = parse_http1_request_message(pipelined);
        ASSERT_TRUE(result.complete() && !result.head_error_);
        const auto ver = http11 ? http_protocol_version::http11 : http_protocol_version::http10;
        const auto& req = result.state_.request();
        EXPECT_TRUE(req.method() == "POST" && req.path() == path && req.header("Host") == "example.test" && req.header("X-Fuzz") == fuzz_val);
        EXPECT_TRUE(req.protocol_version() == ver && result.state_.connection_plan().protocol_version() == ver);
        EXPECT_EQ(result.state_.connection_plan().close_policy(), (!http11 && conn_case != 2U) || conn_case == 1U ? http1_close_policy::close_after_response : http1_close_policy::allow_reuse);
        EXPECT_TRUE(result.message_bytes_ == framed_bytes && result.body_ == body);
        const auto kind = body_case == 1U ? http1_framing_kind::known_length : (body_case == 2U ? http1_framing_kind::chunked : http1_framing_kind::no_content);
        EXPECT_EQ(result.state_.body_plan().framing().kind(), kind);
        if (body_case == 1U) {
            EXPECT_EQ(require_framing(result.state_.body_plan(), kind).content_length(), body.size());
        }
    }
}

TEST(Ruvia, http1_parse_request_line_versions_methods_and_targets) {
    const auto origin = parse_http1_request_message("GET /path?q=1 HTTP/1.1\r\nHost: example.com\r\n\r\n");
    ASSERT_TRUE(origin.complete());
    const auto& req = origin.state_.request();
    EXPECT_TRUE(req.method() == "GET" && req.known_method() == http_known_method::get && req.path() == "/path" && req.raw_query() == "q=1");
    EXPECT_TRUE(req.scheme().empty() && req.authority().empty() && req.target_form() == http_request_target_form::origin);
    EXPECT_TRUE(req.header("host") == "example.com" && req.protocol_version() == http_protocol_version::http11);

    // RFC 9110 §6.2: higher HTTP/1.x minor versions are processed as HTTP/1.1.
    const auto h10 = parse_http1_request_message("GET / HTTP/1.0\r\n\r\n");
    const auto h19 = parse_http1_request_message("GET / HTTP/1.9\r\nHost: example.com\r\n\r\n");
    ASSERT_TRUE(h10.complete() && h19.complete());
    EXPECT_EQ(h10.state_.request().protocol_version(), http_protocol_version::http10);
    EXPECT_EQ(h19.state_.request().protocol_version(), http_protocol_version::http11);
    for (const std::string_view line : {"GET / http/1.1\r\n", "GET / HTTP/1.10\r\n", "GET / HTTP/1.x\r\n", "GET / HTTP/2.0\r\n"}) {
        const auto expected = line == "GET / HTTP/2.0\r\n" ? http_parse_error::unsupported_http_version : http_parse_error::invalid_request_line;
        http1_server_request_parser parser;
        EXPECT_TRUE(is_failure(parser.parse(line), expected)) << line;
    }

    // Extension methods preserve case-sensitive tokens.
    for (const auto& [wire, method, path] : {std::tuple<std::string_view, std::string_view, std::string_view>{"PROPFIND /dav HTTP/1.1\r\nHost: x\r\n\r\n", "PROPFIND", "/dav"}, {"get /case-sensitive HTTP/1.1\r\nHost: x\r\n\r\n", "get", "/case-sensitive"}}) {
        const auto parsed = parse_http1_request_message(wire);
        ASSERT_TRUE(parsed.complete());
        EXPECT_TRUE(parsed.state_.request().method() == method && parsed.state_.request().known_method() == http_known_method::unknown && parsed.state_.request().path() == path);
    }

    expect_failures({{"GET / HTTP/2.0\r\nHost: x\r\n\r\n", http_parse_error::unsupported_http_version}, {"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n", http_parse_error::unsupported_http_version}, {"BAD(METHOD / HTTP/1.1\r\nHost: x\r\n\r\n", http_parse_error::invalid_request_line}, {"GET foobar HTTP/1.1\r\nHost: x\r\n\r\n", http_parse_error::invalid_request_target}});
}

TEST(Ruvia, http1_parse_expect_header_semantics_and_syntax) {
    const auto mixed = parse_http1_request_message("POST /extensions HTTP/1.1\r\nHost: example.com\r\nExpect: , 100-Continue, custom-feature,\r\nContent-Length: 1\r\n\r\nx");
    ASSERT_TRUE(mixed.complete());
    EXPECT_EQ(mixed.state_.body_plan().expectation_plan(http_unsupported_expectation_policy::reject), ruvia::http_server_expectation_plan::reject_unsupported);
    EXPECT_TRUE(mixed.state_.body_plan().expectations().has_continue() && mixed.state_.body_plan().expectations().has_unsupported());

    // RFC 9110 §5.6.6 permits empty parameter slots; '=' forbids OWS around it.
    for (const std::string_view valid : {"custom=value;, other=\"x\"; ; a=b", "custom=value \t; \ta=b", "custom=\"a b\"; a=\" b \"", "custom=value; ; a=b;", "custom=\"a=b\"; a=\"x=y\"", "custom=\"a;b\"; a=\"x;y\""}) {
        const auto result = parse_http1_request_message("POST / HTTP/1.1\r\nHost: example.test\r\nExpect: " + std::string(valid) + "\r\nContent-Length: 1\r\n\r\nx");
        ASSERT_TRUE(result.complete() && result.body_ == "x") << valid;
        EXPECT_TRUE(!result.state_.body_plan().expectations().has_continue() && result.state_.body_plan().expectations().has_unsupported());
    }
    for (const std::string_view invalid : {"bad value", "custom =value", "custom= value", "custom\t=value", "custom=\tvalue", "custom=value; a =b", "custom=value; a= b", "custom=value; a\t=b", "custom=value; a=\tb", "custom=value; a= \"b\"", "custom=value; a=\"b\"extra"}) {
        EXPECT_TRUE(is_failure(parse_http1_request_message("POST / HTTP/1.1\r\nHost: example.test\r\nExpect: " + std::string(invalid) + "\r\nContent-Length: 1\r\n\r\nx"), http_parse_error::invalid_header)) << invalid;
    }
}

TEST(Ruvia, http1_expect_and_te_combine_quoted_members_before_interpretation) {
    // The implicit comma after the backslash is quoted; the two open
    // strings belong to different fields and close independently.
    constexpr std::string_view prefix =
        "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 1\r\nConnection: TE\r\n"
        "Expect: feature=on; note=\"a\\\r\nTE: sample; mode=\"x\r\n"
        "expect: 100-continue\r\ntE: y\";q=0.5, trailers\r\n";
    for (const bool send_continue : {false, true}) {
        const auto wire = std::string(prefix) + (send_continue ? "Expect: b\", 100-Continue\r\n\r\nx" : "Expect: b\"\r\n\r\nx");
        http1_server_request_parser parser;
        const auto parsed = parser.parse(wire);
        ASSERT_TRUE(parsed.holds<ruvia::decode_complete>());
        EXPECT_EQ(std::string_view(wire).substr(parsed.consumed_bytes()), "x");
        const auto& plan = parser.body_plan();
        EXPECT_TRUE(plan.expectations().has_unsupported());
        EXPECT_EQ(plan.expectation_plan(http_unsupported_expectation_policy::ignore), send_continue ? ruvia::http_server_expectation_plan::send_continue : ruvia::http_server_expectation_plan::no_action);
    }

    for (const auto fields : {"Expect: ext=\"unfinished", "TE: ext;a=\"unfinished", "Expect: ext=\"a\r\nExpect: b\"tail", "TE: ext;a=\"a\r\nTE: b\"tail", "TE: ext;q=1;a=\"a\r\nTE: b\";q=0"}) {
        const auto wire = std::string("GET / HTTP/1.1\r\nHost: x\r\n") + fields + "\r\n\r\n";
        http1_server_request_parser parser;
        EXPECT_TRUE(is_failure(parser.parse(wire), http_parse_error::invalid_header)) << fields;
    }
}

TEST(Ruvia, http1_parse_header_smuggling_and_duplicate_fields) {
    for (const auto prefix : {15U, 16U, 31U, 32U}) {
        const std::string before(prefix, 'v');
        const auto wire = "GET / HTTP/1.1\r\nHost: x\r\nX-Text: " + before;
        const auto message = wire + "\t\x80\xffz\r\n\r\n";
        const auto good = parse_http1_request_message(message);
        ASSERT_TRUE(good.complete());
        EXPECT_EQ(good.state_.request().header("x-text"), before + "\t\x80\xffz");
        for (const char invalid : {'\0', '\x1f', '\x7f'}) {
            EXPECT_TRUE(is_failure(parse_http1_request_message(wire + invalid + "z\r\n\r\n"), http_parse_error::invalid_header));
        }
    }
    // obs-fold (SP/HTAB), whitespace before colon, bare LF/CR inside values, and duplicate singletons.
    for (const std::string_view bad : {"GET / HTTP/1.1\r\nHost: x\r\nX-Foo: bar\r\n baz\r\n\r\n", "GET / HTTP/1.1\r\nHost: x\r\nX-Foo: bar\r\n\tbaz\r\n\r\n", "GET / HTTP/1.1\r\nHost: x\r\nX-Foo : bar\r\n\r\n", "GET / HTTP/1.1\r\nHost: x\r\nX-Foo: a\nb\r\n\r\n", "GET / HTTP/1.1\r\nHost: x\r\nX-Foo: a\rb\r\n\r\n", "POST / HTTP/1.1\r\nHost: x\r\nContent-Type: text/plain\r\nContent-Type: application/json\r\nContent-Length: 2\r\n\r\n{}", "GET /file HTTP/1.1\r\nHost: x\r\nRange: bytes=0-99\r\nRange: bytes=200-299\r\n\r\n", "GET / HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer first\r\nAuthorization: Bearer second\r\n\r\n", "GET / HTTP/1.1\r\nHost: x\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Key: MDEyMzQ1Njc4OWFiY2RlZg==\r\n\r\n", "GET / HTTP/1.1\r\nHost: x\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Version: 13\r\n\r\n"}) {
        EXPECT_TRUE(is_failure(parse_http1_request_message(bad), http_parse_error::invalid_header)) << bad;
    }
    EXPECT_TRUE(parse_http1_request_message("GET /file HTTP/1.1\r\nHost: x\r\nIf-None-Match: \"old\"\r\nIf-None-Match: \"new\"\r\n\r\n").complete());
    const auto dup_ua = parse_http1_request_message("GET / HTTP/1.1\r\nHost: x\r\nUser-Agent: first/1\r\nUser-Agent: second/2\r\n\r\n");
    ASSERT_TRUE(dup_ua.complete() && dup_ua.state_.request().headers().size() == 3U);
}

TEST(Ruvia, http1_parse_connection_upgrade_and_te_headers) {
    // Upgrade advertisement without Connection: Upgrade; HTTP/1.0 ignores Upgrade field semantics.
    for (const auto& [wire, expected_upgrade, ver] : {std::tuple<std::string_view, std::string_view, http_protocol_version>{"GET / HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\n\r\n", "websocket", http_protocol_version::http11}, {"GET / HTTP/1.1\r\nHost: x\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n\r\n", "websocket", http_protocol_version::http11}, {"GET / HTTP/1.0\r\nUpgrade: websocket\r\n\r\n", "websocket", http_protocol_version::http10}, {"GET / HTTP/1.0\r\nConnection: Upgrade\r\nUpgrade: websocket/\r\n\r\n", "websocket/", http_protocol_version::http10}}) {
        const auto parsed = parse_http1_request_message(wire);
        ASSERT_TRUE(parsed.complete()) << wire;
        EXPECT_TRUE(parsed.state_.request().protocol_version() == ver && parsed.state_.request().header("Upgrade") == expected_upgrade);
    }

    // TE without/with Connection option, empty list members, and transfer-parameters.
    for (const std::string_view wire : {"GET / HTTP/1.1\r\nHost: x\r\nTE: trailers\r\nConnection: close\r\n\r\n", "GET / HTTP/1.1\r\nHost: x\r\nConnection: TE\r\nTE: trailers\r\n\r\n", "GET / HTTP/1.1\r\nHost: x\r\nConnection: keep-alive\r\nConnection: TE\r\nTE:\r\n\r\n"}) {
        const auto parsed = parse_http1_request_message(wire);
        ASSERT_TRUE(parsed.complete() && parsed.state_.request().header("TE").has_value()) << wire;
    }
    for (const std::string_view value : {",trailers", "trailers,", ", trailers,,", ",,", ",gzip;q=0.5,,trailers,", ",chunked,", "gzip;level=1", "deflate; window=\"15\", trailers", "x-custom;a=b;q=0.5", "chunked;x=1", "X-gzip; Q = \".5\", deflate;q=0.125000", R"(gzip;q="0\.\5")", "sample;a=b;q = 0"}) {
        const std::string wire = "GET / HTTP/1.1\r\nHost: x\r\nConnection: TE\r\nTE: " + std::string(value) + "\r\n\r\n";
        const auto parsed = parse_http1_request_message(wire);
        ASSERT_TRUE(parsed.complete() && parsed.state_.request().header("TE") == value) << value;
    }
    for (const std::string_view bad_te : {",trailers;q=0.5,", ",gzip;q=2,", "gzip;level", "gzip;q=0.5;q=0.5", "gzip;level=1;q=7", "gzip;q=0.0001", "gzip;q=\".5\";Q = 0", "deflate;q=\"0,1\""}) {
        EXPECT_TRUE(is_failure(parse_http1_request_message("GET / HTTP/1.1\r\nHost: x\r\nConnection: TE\r\nTE: " + std::string(bad_te) + "\r\n\r\n"), http_parse_error::invalid_header)) << bad_te;
    }

    // RFC 9110 §7.6.1: only framing/Host Connection options fail closed on receipt.
    for (const std::string_view option : {"Accept", "User-Agent", "Date", "Cache-Control", "Range", "Authorization", "Cookie", "Origin"}) {
        const std::string wire = "GET / HTTP/1.1\r\nHost: x\r\nConnection: " + std::string(option) + "\r\nAuthorization: Bearer tok\r\nCookie: sid=1\r\nOrigin: https://app.example\r\nUser-Agent: probe\r\n\r\n";
        const auto parsed = parse_http1_request_message(wire);
        ASSERT_TRUE(parsed.complete() && parsed.state_.connection_plan().close_policy() == http1_close_policy::allow_reuse) << option;
        const auto& req = parsed.state_.request();
        EXPECT_TRUE(req.header("User-Agent") == "probe" && req.header("Authorization") == "Bearer tok" && req.header("Cookie") == "sid=1" && req.header("Origin") == "https://app.example");
    }
    for (const std::string_view protected_opt : {"Content-Length", "Transfer-Encoding", "Host"}) {
        EXPECT_TRUE(is_failure(parse_http1_request_message("GET / HTTP/1.1\r\nHost: x\r\nConnection: " + std::string(protected_opt) + "\r\n\r\n"), http_parse_error::invalid_connection)) << protected_opt;
    }
}

TEST(Ruvia, http1_parse_content_length_and_chunked_framing) {
    constexpr std::string_view next_wire = "GET /next HTTP/1.1\r\nHost: example.com\r\n\r\n";
    for (const auto& [msg, path, wire_body, body, chunked] : {std::tuple<std::string_view, std::string_view, std::string_view, std::string_view, bool>{"POST /fixed HTTP/1.1\r\nHost: example.com\r\nContent-Length: 5\r\n\r\nhello", "/fixed", "hello", "hello", false}, {"POST /chunked HTTP/1.1\r\nHost: example.com\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n0\r\nX-Checksum: ok\r\n\r\n", "/chunked", "3\r\nabc\r\n0\r\nX-Checksum: ok\r\n\r\n", "abc", true}}) {
        const auto wire = std::string(msg) + std::string(next_wire);
        const auto parsed = parse_http1_request_message(wire);
        ASSERT_TRUE(parsed.complete() && parsed.message_bytes_ == msg.size());
        EXPECT_TRUE(parsed.state_.request().path() == path && parsed.body_ == body);
        EXPECT_EQ(std::string_view(wire).substr(parsed.head_bytes_, *parsed.message_bytes_ - parsed.head_bytes_), wire_body);
        if (chunked) {
            EXPECT_TRUE(require_framing(parsed.state_.body_plan(), http1_framing_kind::chunked).transfer_codings().empty());
        } else {
            EXPECT_EQ(require_framing(parsed.state_.body_plan(), http1_framing_kind::known_length).content_length(), 5U);
        }
    }

    // Duplicate/combined Content-Length rules (RFC 9112 §6.3).
    for (const std::string_view ok_cl : {"Content-Length: 5, 5", "Content-Length: 5\r\nContent-Length: 5"}) {
        const auto parsed = parse_http1_request_message("POST / HTTP/1.1\r\nHost: x\r\n" + std::string(ok_cl) + "\r\n\r\nhello");
        ASSERT_TRUE(parsed.complete() && require_framing(parsed.state_.body_plan(), http1_framing_kind::known_length).content_length() == 5U) << ok_cl;
    }
    for (const std::string_view conflicting : {"Content-Length: 5\r\nContent-Length: 6", "Content-Length: 5, 6"}) {
        EXPECT_TRUE(is_failure(parse_http1_request_message("POST / HTTP/1.1\r\nHost: x\r\n" + std::string(conflicting) + "\r\n\r\n"), http_parse_error::conflicting_content_length));
    }
    for (const std::string_view invalid_cl : {"+5", "-5", "0x10", "5abc", "5,", ",5", "5, ,5", "5, 6x"}) {
        EXPECT_TRUE(is_failure(parse_http1_request_message("POST / HTTP/1.1\r\nHost: x\r\nContent-Length: " + std::string(invalid_cl) + "\r\n\r\n"), http_parse_error::invalid_content_length)) << invalid_cl;
    }

    // Chunked extensions, partial framing, pipeline boundary, and 2^64 chunk size overflow.
    constexpr std::string_view ext_head = "POST /first HTTP/1.1\r\nHost: example.test\r\nTransfer-Encoding: ChUnKeD\r\nTrailer: X-Trace\r\n\r\n";
    constexpr std::string_view ext_body = "0A;flag;tag=\"a;b\"\r\n0123456789\r\n00;done\r\nX-Trace: ok\r\n\r\n";
    constexpr std::string_view next_test = "GET /next HTTP/1.1\r\nHost: example.test\r\n\r\n";
    const std::string ext_wire = std::string(ext_head) + std::string(ext_body) + std::string(next_test);
    const auto ext_len = ext_head.size() + ext_body.size();
    EXPECT_TRUE(parse_http1_request_message(std::string_view(ext_wire).substr(0, ext_len - 1)).need_body());
    const auto ext = parse_http1_request_message(ext_wire);
    ASSERT_TRUE(ext.complete() && ext.message_bytes_ == ext_len && ext.body_ == "0123456789");
    expect_next_pipelined_get(std::string_view(ext_wire).substr(*ext.message_bytes_), next_test);

    const auto overflow = parse_http1_request_message("POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n10000000000000000\r\nx\r\n0\r\n\r\n");
    EXPECT_TRUE(overflow.head_ready() && !overflow.complete() && overflow.chunk_error_ == http1_chunk_decode_error::invalid_framing);
}

TEST(Ruvia, http1_parse_transfer_encoding_rules_and_reset) {
    for (const std::string_view coding : {"gzip", "x-gzip"}) {
        const auto parsed = parse_http1_request_message("POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: " + std::string(coding) + ", chunked\r\n\r\n3\r\nraw\r\n0\r\n\r\n");
        ASSERT_TRUE(parsed.complete()) << coding;
        const auto& codings = require_framing(parsed.state_.body_plan(), http1_framing_kind::chunked).transfer_codings();
        ASSERT_TRUE(codings.size() == 1U && codings[0] == ruvia::http_content_coding::gzip);
    }

    http1_server_request_parser state;
    ASSERT_TRUE(state.parse("POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: gzip, chunked\r\n\r\n").holds<ruvia::decode_complete>());
    EXPECT_EQ(require_framing(state.body_plan(), http1_framing_kind::chunked).transfer_codings().size(), 1U);
    (void)std::move(state).take_parsed_request();
    state.reset();
    ASSERT_TRUE(state.parse("GET / HTTP/1.1\r\nHost: x\r\n\r\n").holds<ruvia::decode_complete>());
    EXPECT_NE(state.body_plan().framing().kind(), http1_framing_kind::chunked);
    (void)std::move(state).take_parsed_request();

    for (const std::string_view fields : {"Transfer-Encoding: , , chunked, ,\r\n", "Transfer-Encoding: ,\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding:\r\n"}) {
        std::string wire = "POST / HTTP/1.1\r\nHost: x\r\n" + std::string(fields) + "\r\n5\r\nhello\r\n0\r\n\r\n";
        const auto msg_bytes = wire.size();
        const auto parsed = parse_http1_request_message(wire + "GET /next HTTP/1.1\r\nHost: x\r\n\r\n");
        ASSERT_TRUE(parsed.complete() && parsed.body_ == "hello" && parsed.message_bytes_ == msg_bytes && parsed.state_.body_plan().framing().kind() == http1_framing_kind::chunked) << fields;
    }

    expect_failures({{"POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked, gzip\r\n\r\n", http_parse_error::invalid_transfer_encoding}, {"POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: deflate\r\n\r\n", http_parse_error::invalid_transfer_encoding}}, true);
    expect_failures({{"POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: ,\r\n\r\n", http_parse_error::invalid_transfer_encoding}, {"POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: ,\r\nContent-Length: 0\r\n\r\n", http_parse_error::invalid_transfer_encoding}, {"POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: unknown\r\n\r\n", http_parse_error::invalid_transfer_encoding}, {"POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: unknown, chunked\r\n\r\n0\r\n\r\n", http_parse_error::unsupported_transfer_encoding}, {"POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: br, chunked\r\n\r\n0\r\n\r\n", http_parse_error::unsupported_transfer_encoding}, {"POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: zstd, chunked\r\n\r\n0\r\n\r\n", http_parse_error::unsupported_transfer_encoding}, {"POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: identity, chunked\r\n\r\n0\r\n\r\n", http_parse_error::unsupported_transfer_encoding}, {"POST / HTTP/1.0\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n", http_parse_error::invalid_transfer_encoding}}, true);
}

TEST(Ruvia, http1_parse_head_failures_preserve_http10_and_close_policy) {
    const std::string oversized_h10 = "GET / HTTP/1.0\r\nX-Pad: " + std::string(ruvia::max_http_header_bytes, 'a') + "\r\n\r\n";
    for (const std::string_view wire : {std::string_view("GET * HTTP/1.0\r\n\r\n"), std::string_view("POST / HTTP/1.0\r\nTransfer-Encoding: chunked\r\n\r\n"), std::string_view("POST / HTTP/1.0\r\nConnection: keep-alive\r\nTransfer-Encoding: chunked\r\n\r\n"), std::string_view("GET / HTTP/1.0\r\nX-Bad: a\n\r\n"), std::string_view("GET / HTTP/1.0\r\nBad Header: value\r\n\r\n"), std::string_view("POST / HTTP/1.0\r\nContent-Length: nope\r\n\r\n"), std::string_view(oversized_h10)}) {
        const auto failure = parse_http1_request_message(wire);
        EXPECT_TRUE(failure.head_error_.has_value() && failure.state_.connection_plan().protocol_version() == http_protocol_version::http10 && failure.state_.connection_plan().close_policy() == http1_close_policy::close_after_response) << wire;
    }
    for (const std::string_view wire : {"POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nTransfer-Encoding: chunked\r\n\r\n", "CONNECT a.example:443 HTTP/1.1\r\nHost: a.example:443\r\nContent-Length: 1\r\n\r\nx", "POST / HTTP/1.1\r\nContent-Length: 1\r\n\r\nx"}) {
        const auto failure = parse_http1_request_message(wire);
        EXPECT_TRUE(failure.head_error_.has_value() && failure.state_.connection_plan().close_policy() == http1_close_policy::close_after_response) << wire;
    }
}

TEST(Ruvia, http1_rejected_head_request_suppresses_error_response_content) {
    http1_server_request_parser parser;
    const auto expect_response = [&](bool send_body) {
        ruvia::http_response response;
        response.status(ruvia::http_status::bad_request);
        response.static_body(ruvia::static_text{"bad"});
        const auto connection = ruvia::commit_http1_final_response(response, parser.connection_plan());
        ASSERT_TRUE(connection);
        EXPECT_EQ(connection->close_policy(), http1_close_policy::close_after_response);
        const auto plan = ruvia::plan_http1_buffered_response_head(ruvia::plan_buffered_http_response_write(parser.request().known_method(), response), *connection);
        ruvia::http_response_head_buffer output;
        ASSERT_TRUE(ruvia::append_http1_response_head(response, output, plan));
        EXPECT_EQ(plan.send_body(), send_body);
        EXPECT_NE(output.view().find("\r\nContent-Length: 3\r\n"), std::string_view::npos);
    };

    ASSERT_TRUE(parser.parse("\r\nHEAD / HTTP/1.0\r\n").holds<ruvia::decode_need_input>());
    EXPECT_TRUE(parser.request().method().empty());
    std::string wire = "\r\nHEAD / HTTP/1.0\r\nX-Trace: value\r\nContent-Length: invalid\r\n\r\n";
    ASSERT_TRUE(is_failure(parser.parse(wire), http_parse_error::invalid_content_length));
    std::ranges::fill(wire, 'x');
    EXPECT_EQ(parser.request().method(), "HEAD");
    EXPECT_TRUE(parser.request().headers().empty());
    EXPECT_EQ(parser.connection_plan().request_method(), http_known_method::head);
    EXPECT_EQ(parser.connection_plan().protocol_version(), http_protocol_version::http10);
    expect_response(false);

    parser.reset();
    ASSERT_TRUE(is_failure(parser.parse("HEAD / HTTP/1.1\r\n\r\n"), http_parse_error::missing_host));
    expect_response(false);

    parser.reset();
    wire = "HEAD /";
    wire.append(ruvia::max_http_header_bytes, 'a');
    ASSERT_TRUE(parser.parse(std::string_view(wire).substr(0, 4)).holds<ruvia::decode_need_input>());
    ASSERT_TRUE(is_failure(parser.parse(wire), http_parse_error::uri_too_long));
    expect_response(false);

    for (const std::string_view other : {"head / HTTP/1.1\r\n\r\n", "HEADX / HTTP/1.1\r\n\r\n"}) {
        parser.reset();
        ASSERT_TRUE(is_failure(parser.parse(other), http_parse_error::missing_host));
        expect_response(true);
    }
}

TEST(Ruvia, http1_parse_absolute_uri_and_authority_normalization) {
    const auto abs = parse_http1_request_message("GET http://a.example/ HTTP/1.1\r\nHost: b.example\r\n\r\n");
    ASSERT_TRUE(abs.complete());
    const auto& req = abs.state_.request();
    EXPECT_TRUE(req.target() == "http://a.example/" && req.scheme() == "http" && req.authority() == "a.example" && req.target_form() == http_request_target_form::absolute && req.path() == "/");
    expect_host(req, "a.example");

    for (const std::string_view bad : {"GET ftp://archive.example/pub/file HTTP/1.1\r\nHost: x\r\n\r\n", "GET javascript:/features/safe HTTP/1.1\r\nHost: x\r\n\r\n", "GET x:/features/safe HTTP/1.1\r\nHost: x\r\n\r\n", "GET urn:example:animal:ferret:nose HTTP/1.1\r\nHost:\r\n\r\n", "GET file:///path HTTP/1.1\r\nHost:\r\n\r\n", "GET x:80 HTTP/1.1\r\nHost: x\r\n\r\n", "GET http:/path HTTP/1.1\r\nHost: x\r\n\r\n", "GET http:///path HTTP/1.1\r\nHost: x\r\n\r\n", "GET https://user@a.example/ HTTP/1.1\r\nHost: x\r\n\r\n"}) {
        EXPECT_TRUE(is_failure(parse_http1_request_message(bad), http_parse_error::invalid_request_target)) << bad;
    }
    for (const auto& [wire, path, query, host] : {std::tuple<std::string_view, std::string_view, std::string_view, std::string_view>{"GET HTTPS://a.example/p HTTP/1.1\r\nHost: x\r\n\r\n", "/p", "", "a.example"}, {"OPTIONS http://api.example HTTP/1.1\r\nHost: stale.example\r\n\r\n", "*", "", "api.example"}, {"OPTIONS http://api.example?debug=true HTTP/1.1\r\nHost: stale.example\r\n\r\n", "/", "debug=true", "api.example"}}) {
        const auto parsed = parse_http1_request_message(wire);
        ASSERT_TRUE(parsed.complete()) << wire;
        EXPECT_TRUE(parsed.state_.request().path() == path && parsed.state_.request().raw_query() == query && parsed.state_.request().header("Host") == host);
    }
    for (const std::string_view wire : {"GET http://EXAMPLE.com:/path HTTP/1.1\r\nHost: example.com\r\n\r\n", "GET http://exa%6Dple.com/path HTTP/1.1\r\nHost: example.com:\r\n\r\n", "GET http://[v1.future]/path HTTP/1.1\r\nHost: [V1.FUTURE]:\r\n\r\n"}) {
        EXPECT_TRUE(parse_http1_request_message(wire).complete()) << wire;
    }
}

TEST(Ruvia, http1_parse_connect_and_trace_framing) {
    const auto connect = parse_http1_request_message("CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n\r\n");
    ASSERT_TRUE(connect.complete());
    const auto& creq = connect.state_.request();
    EXPECT_TRUE(creq.known_method() == http_known_method::connect && creq.target_form() == http_request_target_form::authority && creq.target() == "example.com:443" && creq.authority() == "example.com:443" && creq.path() == "example.com:443" && creq.scheme().empty());

    const auto decoy = parse_http1_request_message("CONNECT tunnel.example:443 HTTP/1.1\r\nHost: decoy.example\r\n\r\n");
    ASSERT_TRUE(decoy.complete());
    expect_host(decoy.state_.request(), "tunnel.example:443");

    expect_failures({{"CONNECT / HTTP/1.1\r\nHost: example.com\r\n\r\n", http_parse_error::invalid_request_target}, {"CONNECT http://example.com:443 HTTP/1.1\r\nHost: example.com\r\n\r\n", http_parse_error::invalid_request_target}, {"CONNECT tunnel.example:443 HTTP/1.1\r\nHost: tunnel.example:443\r\nContent-Length: 1\r\n\r\nx", http_parse_error::invalid_content_length}, {"CONNECT tunnel.example:443 HTTP/1.1\r\nHost: tunnel.example:443\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n", http_parse_error::invalid_transfer_encoding}});

    for (const std::string_view wire : {"TRACE /diagnostic HTTP/1.1\r\nHost: example.test\r\nContent-Length: 0\r\n\r\n", "CONNECT tunnel.example:443 HTTP/1.1\r\nHost: tunnel.example:443\r\nContent-Length: 0\r\n\r\n"}) {
        const auto accepted = parse_http1_request_message(wire);
        ASSERT_TRUE(accepted.complete());
        EXPECT_TRUE(require_framing(accepted.state_.body_plan(), http1_framing_kind::known_length).content_length() == 0U && accepted.body_.empty() && !accepted.state_.body_plan().framing().requires_consumption());
        EXPECT_EQ(accepted.state_.connection_plan().close_policy(), http1_close_policy::allow_reuse);
        EXPECT_EQ(accepted.state_.connection_plan().tunnel_request(), accepted.state_.request().known_method() == http_known_method::connect);
        const auto boundary = parse_http1_request_message(std::string(wire) + "opaque");
        ASSERT_TRUE(boundary.complete() && boundary.message_bytes_ == wire.size() && boundary.head_bytes_ == wire.size());
    }

    const auto trace_cl = parse_http1_request_message("TRACE /diagnostic HTTP/1.1\r\nHost: example.test\r\nContent-Length: 4\r\n\r\nbody");
    ASSERT_TRUE(trace_cl.complete() && require_framing(trace_cl.state_.body_plan(), http1_framing_kind::known_length).content_length() == 4U && trace_cl.body_ == "body");
    const auto trace_chunked = parse_http1_request_message("TRACE /diagnostic HTTP/1.1\r\nHost: example.test\r\nTransfer-Encoding: chunked\r\n\r\n4\r\nbody\r\n0\r\n\r\n");
    ASSERT_TRUE(trace_chunked.complete() && trace_chunked.body_ == "body");

    constexpr std::string_view connect_head = "CONNECT tunnel.example:443 HTTP/1.1\r\nHost: tunnel.example:443\r\n\r\n";
    const auto early_tunnel = parse_http1_request_message(std::string(connect_head) + "opaque");
    ASSERT_TRUE(early_tunnel.complete() && early_tunnel.state_.body_plan().framing().kind() == http1_framing_kind::no_content && early_tunnel.head_bytes_ == connect_head.size() && early_tunnel.message_bytes_ == connect_head.size());
}

TEST(Ruvia, http1_capsule_switch_validates_both_heads_at_planning) {
    const auto indicated = parse_http1_request_message("GET / HTTP/1.1\r\nHost: proxy.test\r\nConnection: Upgrade\r\nUpgrade: echo, websocket\r\nCapsule-Protocol: ?1;ext\r\n\r\n");
    const auto framed = parse_http1_request_message("GET / HTTP/1.1\r\nHost: proxy.test\r\nConnection: Upgrade\r\nUpgrade: echo\r\nContent-Length: 0\r\n\r\n");
    ASSERT_TRUE(indicated.complete() && framed.complete());

    ruvia::http_response response;
    response.header("Content-Type", "text/plain");
    EXPECT_EQ(ruvia::prepare_http1_upgrade_response_head(response, indicated.state_.request()), tl::unexpected(ruvia::http_response_head_error::invalid_message));
    EXPECT_EQ(response.status(), ruvia::http_status::ok);
    EXPECT_FALSE(response.header("Upgrade"));
    response.remove_header("Content-Type");
    const auto head = ruvia::prepare_http1_upgrade_response_head(response, indicated.state_.request());
    ASSERT_TRUE(head);
    ruvia::http_response_head_buffer output;
    ASSERT_TRUE(ruvia::append_http1_response_head(*head, output));
    EXPECT_TRUE(output.view().starts_with("HTTP/1.1 101 Switching Protocols\r\n"));

    ruvia::http_response late;
    late.header("Upgrade", "echo");
    late.header("Capsule-Protocol", "?1");
    EXPECT_EQ(ruvia::prepare_http1_upgrade_response_head(late, framed.state_.request()), tl::unexpected(ruvia::http_response_head_error::invalid_message));
    EXPECT_FALSE(late.header("Connection"));
    late.remove_header("Capsule-Protocol");
    ASSERT_TRUE(ruvia::prepare_http1_upgrade_response_head(late, framed.state_.request()));
    late.header("Capsule-Protocol", "?0");
    const auto plain = ruvia::prepare_http1_upgrade_response_head(late, framed.state_.request());
    ASSERT_TRUE(plain);
    output.reset();
    EXPECT_TRUE(ruvia::append_http1_response_head(*plain, output));

    ruvia::http_response websocket;
    websocket.header("Upgrade", "websocket");
    websocket.header("Content-Type", "text/plain");
    EXPECT_TRUE(ruvia::prepare_http1_upgrade_response_head(websocket, indicated.state_.request()));
}

TEST(Ruvia, http1_masque_switch_validates_the_request_before_selecting) {
    for (const std::string_view wire : {"POST /udp HTTP/1.1\r\nHost: proxy.test\r\nConnection: Upgrade\r\nUpgrade: connect-udp\r\n\r\n", "GET /udp HTTP/1.1\r\nHost: proxy.test\r\nConnection: Upgrade\r\nUpgrade: Connect-UDP\r\nContent-Length: 0\r\n\r\n", "GET /ip HTTP/1.1\r\nHost: proxy.test\r\nConnection: Upgrade\r\nUpgrade: Connect-IP\r\nContent-Type: text/plain\r\n\r\n"}) {
        const auto request = parse_http1_request_message(wire);
        ASSERT_TRUE(request.complete());
        for (const bool explicit_selection : {false, true}) {
            ruvia::http_response response;
            response.header("Capsule-Protocol", "?1");
            if (explicit_selection) {
                response.header("Upgrade", *request.state_.request().header("Upgrade"));
            }
            EXPECT_EQ(ruvia::prepare_http1_upgrade_response_head(response, request.state_.request()), tl::unexpected(ruvia::http_response_head_error::invalid_message));
            EXPECT_EQ(response.status(), ruvia::http_status::ok);
            EXPECT_FALSE(response.header("Connection"));
        }
    }
}

TEST(Ruvia, http1_connect_udp_checks_persistence_fields_only_when_sending) {
    constexpr auto version = http_protocol_version::http11;
    for (const std::string_view name : {"Proxy-Connection", "Keep-Alive"}) {
        const ruvia::http_header_view fields[]{{"Host", "proxy.test"}, {"Connection", "Upgrade"}, {"Upgrade", "connect-udp"}, {"Capsule-Protocol", "?1"}, {name, "keep-alive"}};
        const ruvia::http_request_head_view request{.method_ = "GET", .authority_ = "proxy.test", .target_ = "/udp", .headers_ = fields};
        EXPECT_TRUE(ruvia::validate_http_connect_udp_request(version, request));
        EXPECT_EQ(ruvia::validate_http_connect_udp_request_to_send(version, request), tl::unexpected(ruvia::http_connect_udp_error::invalid_request));

        ruvia::http_response response;
        response.header(name, "keep-alive");
        const auto prepared = ruvia::prepare_http1_connect_udp_response(std::move(response));
        ASSERT_FALSE(prepared);
        EXPECT_EQ(prepared.error(), ruvia::http_connect_udp_error::invalid_response);
    }
}

TEST(Ruvia, http1_connect_udp_switch_validates_wire_fields_at_planning) {
    auto response = ruvia::prepare_http1_connect_udp_response(ruvia::http_response{});
    ASSERT_TRUE(response);
    ruvia::http_response_head_buffer output;
    ASSERT_TRUE(ruvia::append_http1_response_head(*response, output));
    EXPECT_TRUE(output.view().starts_with("HTTP/1.1 101 Switching Protocols\r\n"));
    EXPECT_NE(output.view().find("\r\nUpgrade: connect-udp\r\n"), std::string_view::npos);
    EXPECT_NE(output.view().find("\r\nCapsule-Protocol: ?1\r\n"), std::string_view::npos);

    const auto request = parse_http1_request_message("GET /udp HTTP/1.1\r\nHost: proxy.test\r\nConnection: Upgrade\r\nUpgrade: echo, Connect-UDP\r\n\r\n");
    ASSERT_TRUE(request.complete());
    ruvia::http_response generic;
    generic.header("Upgrade", "echo, Connect-UDP");
    generic.header("Capsule-Protocol", "?1");
    EXPECT_EQ(ruvia::prepare_http1_upgrade_response_head(generic, request.state_.request()), tl::unexpected(ruvia::http_response_head_error::invalid_message));
    EXPECT_EQ(generic.status(), ruvia::http_status::ok);
    EXPECT_FALSE(generic.header("Connection"));
    generic.header("Upgrade", "Connect-UDP");
    generic.header("Content-Type", "application/octet-stream");
    EXPECT_EQ(ruvia::prepare_http1_upgrade_response_head(generic, request.state_.request()), tl::unexpected(ruvia::http_response_head_error::invalid_message));
    generic.remove_header("Content-Type");
    const auto upgrade = ruvia::prepare_http1_upgrade_response_head(generic, request.state_.request());
    ASSERT_TRUE(upgrade);
    output.reset();
    ASSERT_TRUE(ruvia::append_http1_response_head(*upgrade, output));
    EXPECT_NE(output.view().find("\r\nUpgrade: Connect-UDP\r\n"), std::string_view::npos);

    const auto ip = parse_http1_request_message("GET /ip HTTP/1.1\r\nHost: proxy.test\r\nConnection: Upgrade\r\nUpgrade: Connect-IP, echo\r\n\r\n");
    ASSERT_TRUE(ip.complete());
    ruvia::http_response selected;
    const auto ip_head = ruvia::prepare_http1_upgrade_response_head(selected, ip.state_.request());
    ASSERT_TRUE(ip_head);
    EXPECT_EQ(ip_head->headers().header("Upgrade"), "Connect-IP");
    EXPECT_EQ(ip_head->headers().header("Capsule-Protocol"), "?1");
    output.reset();
    ASSERT_TRUE(ruvia::append_http1_response_head(*ip_head, output));
    EXPECT_NE(output.view().find("\r\nUpgrade: Connect-IP\r\n"), std::string_view::npos);
    selected.header("Capsule-Protocol", "?0");
    EXPECT_EQ(ruvia::prepare_http1_upgrade_response_head(selected, ip.state_.request()), tl::unexpected(ruvia::http_response_head_error::invalid_message));

    // A 426 advertises choices; it does not start the Capsule Protocol.
    ruvia::http_response advert;
    advert.status(ruvia::http_status::upgrade_required);
    advert.header("Upgrade", "echo, connect-udp");
    const auto committed = ruvia::commit_http1_final_response(advert, request.state_.connection_plan());
    ASSERT_TRUE(committed);
    output.reset();
    ASSERT_TRUE(ruvia::append_http1_response_head(advert, output, ruvia::plan_http1_buffered_response_head(ruvia::plan_buffered_http_response_write(http_known_method::get, advert), *committed)));
    EXPECT_NE(output.view().find("\r\nUpgrade: echo, connect-udp\r\n"), std::string_view::npos);
}

TEST(Ruvia, http1_connect_final_commit_cannot_return_a_tunnel_to_http) {
    for (const std::string_view wire : {"CONNECT example.test:443 HTTP/1.1\r\nHost: example.test:443\r\n\r\n", "CONNECT example.test:443 HTTP/1.0\r\nHost: example.test:443\r\nConnection: keep-alive\r\n\r\n"}) {
        const auto parsed = parse_http1_request_message(wire);
        ASSERT_TRUE(parsed.complete());
        const auto& connection = parsed.state_.connection_plan();
        ruvia::http_response response;
        const auto buffered = ruvia::commit_http1_final_response(response, connection);
        ASSERT_FALSE(buffered);
        EXPECT_EQ(buffered.error(), ruvia::http_response_head_error::invalid_message);
        EXPECT_FALSE(response.header("Connection"));

        const auto stream = ruvia::plan_http1_response_stream(parsed.state_, http1_close_policy::allow_reuse, ruvia::http1_request_body_consumption::complete);
        const auto prepared = ruvia::prepare_http1_response_stream_head(ruvia::http_response{}, stream);
        ASSERT_FALSE(prepared);
        EXPECT_EQ(prepared.error(), ruvia::http_response_head_error::invalid_message);

        response.status(ruvia::http_status::forbidden);
        const auto rejected = ruvia::commit_http1_final_response(response, connection);
        ASSERT_TRUE(rejected);
        EXPECT_EQ(rejected->close_policy(), http1_close_policy::close_after_response);
        EXPECT_EQ(response.header("Connection"), "close");
    }
}

TEST(Ruvia, http1_connect_handoff_distinguishes_request_and_response_close) {
    const auto parsed = parse_http1_request_message("CONNECT example.test:443 HTTP/1.1\r\nHost: example.test:443\r\nConnection: close\r\n\r\n");
    ASSERT_TRUE(parsed.complete());
    ASSERT_TRUE(parsed.state_.connection_plan().tunnel_request());
    EXPECT_EQ(parsed.state_.connection_plan().close_policy(), http1_close_policy::close_after_response);

    // RFC 9931 §8 permits the client to request close. The server's 2xx
    // instead hands the stream to the tunnel and must not promise shutdown.
    ruvia::http_response response;
    const auto plan = ruvia::prepare_http1_connect_response_head(response, parsed.state_.connection_plan().protocol_version());
    ASSERT_TRUE(plan);
    ruvia::http_response_head_buffer head;
    ASSERT_TRUE(ruvia::append_http1_response_head(response, head, *plan));
    EXPECT_EQ(head.view().find("Connection: close"), std::string_view::npos);

    response.header("Connection", "X-Hop");
    response.header("Connection", "ClOsE", ruvia::http_response_header_mode::append);
    head.reset();
    EXPECT_EQ(ruvia::prepare_http1_connect_response_head(response, http_protocol_version::http11), tl::unexpected(ruvia::http_response_head_error::invalid_message));
    EXPECT_EQ(ruvia::append_http1_response_head(response, head, *plan), tl::unexpected(ruvia::http_response_head_error::invalid_message));
    EXPECT_TRUE(head.view().empty());
}

TEST(Ruvia, http1_partial_response_distinguishes_empty_buffer_from_pending_stream) {
    const auto parsed = parse_http1_request_message("GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\nRange: bytes=0-0,2-2\r\n\r\n");
    ASSERT_TRUE(parsed.complete());
    const auto stream = ruvia::plan_http1_response_stream(parsed.state_, http1_close_policy::allow_reuse, ruvia::http1_request_body_consumption::complete);
    for (const auto& [name, value] : {std::pair{"Content-Range", "bytes 0-0/3"}, std::pair{"Content-Type", "multipart/byteranges; boundary=part"}}) {
        ruvia::http_response response;
        response.status(ruvia::http_status::partial_content);
        response.header(name, value);
        EXPECT_EQ(ruvia::commit_http1_final_response(response, parsed.state_.connection_plan()), tl::unexpected(ruvia::http_response_head_error::invalid_message));
        EXPECT_FALSE(response.header("Connection"));

        const auto prepared = ruvia::prepare_http1_response_stream_head(std::move(response), stream);
        ASSERT_TRUE(prepared);
        EXPECT_EQ(prepared->response_head_plan().framing().kind(), http1_framing_kind::chunked);
        EXPECT_EQ(prepared->response().header("Connection"), "close");
    }
}

TEST(Ruvia, http1_response_signals_planned_persistence_after_connection_field_changes) {
    for (const auto& [wire, option] : {
             std::pair{"GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n", "close"},
             std::pair{"GET / HTTP/1.0\r\nConnection: keep-alive\r\n\r\n", "keep-alive"}
         }) {
        http1_server_request_parser parser;
        ASSERT_TRUE(parser.parse(wire).holds<ruvia::decode_complete>());
        ruvia::http_response response;
        const auto connection = ruvia::commit_http1_final_response(response, parser.connection_plan());
        ASSERT_TRUE(connection);
        const auto plan = ruvia::plan_http1_buffered_response_head(ruvia::plan_buffered_http_response_write(http_known_method::get, response), *connection);
        response.header("Connection", "X-Hop");
        ruvia::http_response_head_buffer output;
        ASSERT_TRUE(ruvia::append_http1_response_head(response, output, plan));
        EXPECT_NE(output.view().find("\r\nConnection: X-Hop\r\n"), std::string_view::npos);
        EXPECT_NE(output.view().find(std::string("\r\nConnection: ") + option + "\r\n"), std::string_view::npos);
    }
}

TEST(Ruvia, http1_stream_commit_rejects_mixed_request_versions) {
    const auto http10 = parse_http1_request_message("GET / HTTP/1.0\r\n\r\n");
    const auto http11 = parse_http1_request_message("GET / HTTP/1.1\r\nHost: example.test\r\n\r\n");
    ASSERT_TRUE(http10.complete() && http11.complete());
    const auto prepare = [](const auto& request, const auto& connection, ruvia::http_response response) {
        const auto plan = ruvia::plan_http1_response_stream(request.state_.request(), connection.state_.connection_plan(), http1_close_policy::allow_reuse, ruvia::http1_request_body_consumption::complete);
        return ruvia::prepare_http1_response_stream_head(std::move(response), plan);
    };

    // A 1.0 plan cannot commit a chunked stream. Conversely a known
    // length must not let a 1.0 request inherit 1.1 default persistence.
    const auto chunked = prepare(http11, http10, {});
    ASSERT_FALSE(chunked);
    EXPECT_EQ(chunked.error(), ruvia::http_response_head_error::response_plan_mismatch);
    ruvia::http_response fixed;
    fixed.header("Content-Length", "3");
    const auto mismatched = prepare(http10, http11, std::move(fixed));
    ASSERT_FALSE(mismatched);
    EXPECT_EQ(mismatched.error(), ruvia::http_response_head_error::response_plan_mismatch);
}

TEST(Ruvia, http1_stream_independent_plan_cannot_relax_request_persistence) {
    for (const auto& [wire, expected] : {
             std::pair{"GET / HTTP/1.1\r\nHost: example.test\r\nConnection: keep-alive\r\nConnection: ClOsE\r\n\r\n", http1_close_policy::close_after_response},
             std::pair{"GET / HTTP/1.0\r\n\r\n", http1_close_policy::close_after_response},
             std::pair{"GET / HTTP/1.0\r\nConnection: keep-alive\r\n\r\n", http1_close_policy::allow_reuse}
         }) {
        const auto parsed = parse_http1_request_message(wire);
        ASSERT_TRUE(parsed.complete());
        const auto& request = parsed.state_.request();
        const auto independent = ruvia::plan_http1_request_connection(request.protocol_version(), {.keep_alive_ = true});
        const auto stream = ruvia::plan_http1_response_stream(request, independent, http1_close_policy::allow_reuse, ruvia::http1_request_body_consumption::complete);
        ruvia::http_response response;
        response.header("Content-Length", "3");
        const auto prepared = ruvia::prepare_http1_response_stream_head(std::move(response), stream);
        ASSERT_TRUE(prepared);
        EXPECT_EQ(prepared->connection_plan().close_policy(), expected);
        EXPECT_EQ(prepared->response().header("Connection"), expected == http1_close_policy::allow_reuse ? "keep-alive" : "close");
    }
}

TEST(Ruvia, http1_extension_method_preserves_response_framing_across_plans) {
    const auto parsed = parse_http1_request_message("head / HTTP/1.1\r\nHost: example.test\r\n\r\n");
    ASSERT_TRUE(parsed.complete());
    const auto& request = parsed.state_.request();
    ASSERT_EQ(request.known_method(), http_known_method::unknown);
    ruvia::http_response response;
    response.static_body(ruvia::static_text{"abc"});
    const auto committed = ruvia::commit_http1_final_response(response, parsed.state_.connection_plan().require_close());
    ASSERT_TRUE(committed);
    ruvia::http_response_head_buffer output;
    output.append("previous");
    for (const auto method : {http_known_method::head, http_known_method::connect, http_known_method::get}) {
        const auto buffered = ruvia::plan_http1_buffered_response_head(ruvia::plan_buffered_http_response_write(method, response), *committed);
        EXPECT_EQ(ruvia::append_http1_response_head(response, output, buffered), tl::unexpected(ruvia::http_response_head_error::response_plan_mismatch));
    }
    EXPECT_EQ(output.view(), "previous");
    output.reset();
    const auto correct = ruvia::plan_http1_buffered_response_head(ruvia::plan_buffered_http_response_write(request.known_method(), response), *committed);
    ASSERT_TRUE(ruvia::append_http1_response_head(response, output, correct));
    EXPECT_TRUE(correct.send_body());
    EXPECT_NE(output.view().find("\r\nContent-Length: 3\r\n"), std::string_view::npos);

    // An independent plan can acquire the request method once. A later
    // stream must not reinterpret that extension as HEAD or CONNECT.
    const auto independent = ruvia::plan_http1_request_connection(http_protocol_version::http11);
    const auto stream = ruvia::plan_http1_response_stream(request, independent, http1_close_policy::allow_reuse, ruvia::http1_request_body_consumption::complete);
    const auto prepared = ruvia::prepare_http1_response_stream_head(ruvia::http_response{}, stream);
    ASSERT_TRUE(prepared);
    output.reset();
    const auto wrong = ruvia::plan_http1_response_stream_head(ruvia::plan_http_response_body(http_known_method::head, prepared->response().status()), prepared->connection_plan(), ruvia::http1_message_framing::chunked());
    EXPECT_EQ(ruvia::append_http1_response_head(prepared->response(), output, wrong), tl::unexpected(ruvia::http_response_head_error::response_plan_mismatch));
    EXPECT_TRUE(output.view().empty());
    ASSERT_TRUE(ruvia::append_http1_response_head(prepared->response(), output, prepared->response_head_plan()));
    EXPECT_NE(output.view().find("\r\nTransfer-Encoding: chunked\r\n"), std::string_view::npos);

    const auto tunnel = parse_http1_request_message("CONNECT example.test:443 HTTP/1.1\r\nHost: example.test:443\r\n\r\n");
    ASSERT_TRUE(tunnel.complete());
    const auto mixed = ruvia::plan_http1_response_stream(tunnel.state_.request(), parsed.state_.connection_plan(), http1_close_policy::allow_reuse, ruvia::http1_request_body_consumption::complete);
    const auto rejected = ruvia::prepare_http1_response_stream_head(ruvia::http_response{}, mixed);
    ASSERT_FALSE(rejected);
    EXPECT_EQ(rejected.error(), ruvia::http_response_head_error::response_plan_mismatch);
}

TEST(Ruvia, http1_connect_independent_plans_preserve_the_tunnel_boundary) {
    const auto parsed = parse_http1_request_message("CONNECT example.test:443 HTTP/1.1\r\nHost: example.test:443\r\n\r\n");
    ASSERT_TRUE(parsed.complete());
    const auto connection = ruvia::plan_http1_request_connection(http_protocol_version::http11);
    const auto stream = ruvia::plan_http1_response_stream(parsed.state_.request(), connection, http1_close_policy::allow_reuse, ruvia::http1_request_body_consumption::complete);
    const auto success = ruvia::prepare_http1_response_stream_head(ruvia::http_response{}, stream);
    ASSERT_FALSE(success);
    EXPECT_EQ(success.error(), ruvia::http_response_head_error::invalid_message);

    ruvia::http_response response;
    ruvia::http_response_head_buffer output;
    const auto& tunnel = parsed.state_.connection_plan();
    const auto buffered = ruvia::plan_http1_buffered_response_head(ruvia::plan_buffered_http_response_write(http_known_method::get, response), tunnel);
    const auto chunked = ruvia::plan_http1_response_stream_head(ruvia::plan_http_response_body(http_known_method::get, response.status()), tunnel, ruvia::http1_message_framing::chunked());
    for (const auto& plan : {buffered, chunked}) {
        EXPECT_EQ(ruvia::append_http1_response_head(response, output, plan), tl::unexpected(ruvia::http_response_head_error::response_plan_mismatch));
    }

    response.status(ruvia::http_status::forbidden);
    const auto uncommitted = ruvia::plan_http1_buffered_response_head(ruvia::plan_buffered_http_response_write(http_known_method::connect, response), tunnel);
    EXPECT_EQ(ruvia::append_http1_response_head(response, output, uncommitted), tl::unexpected(ruvia::http_response_head_error::response_plan_mismatch));
    EXPECT_TRUE(output.view().empty());

    const auto rejected = ruvia::prepare_http1_response_stream_head(std::move(response), stream);
    ASSERT_TRUE(rejected);
    EXPECT_EQ(rejected->connection_plan().close_policy(), http1_close_policy::close_after_response);
    ASSERT_TRUE(ruvia::append_http1_response_head(rejected->response(), output, rejected->response_head_plan()));
    EXPECT_NE(output.view().find("\r\nConnection: close\r\n"), std::string_view::npos);
    EXPECT_NE(output.view().find("\r\nTransfer-Encoding: chunked\r\n"), std::string_view::npos);
}

TEST(Ruvia, http1_connect_rejection_cannot_use_head_only_framing) {
    const auto head_request = parse_http1_request_message("HEAD / HTTP/1.1\r\nHost: example.test\r\n\r\n");
    ASSERT_TRUE(head_request.complete());
    for (const std::string_view wire : {"CONNECT example.test:443 HTTP/1.1\r\nHost: example.test:443\r\n\r\n", "CONNECT example.test:443 HTTP/1.0\r\n\r\n"}) {
        const auto parsed = parse_http1_request_message(wire);
        ASSERT_TRUE(parsed.complete());
        ruvia::http_response response;
        response.status(ruvia::http_status::forbidden);
        response.header("Content-Length", "3");
        const auto connection = ruvia::commit_http1_final_response(response, parsed.state_.connection_plan());
        ASSERT_TRUE(connection);
        ASSERT_EQ(connection->close_policy(), http1_close_policy::close_after_response);
        ruvia::http_response_head_buffer output;
        const auto stream = ruvia::plan_http1_response_stream_head(ruvia::plan_http_response_body(http_known_method::head, response.status()), *connection, ruvia::http1_message_framing::known_length(3));
        EXPECT_EQ(ruvia::append_http1_response_head(response, output, stream), tl::unexpected(ruvia::http_response_head_error::response_plan_mismatch));

        response.static_body(ruvia::static_text{"bad"});
        const auto wrong = ruvia::plan_http1_buffered_response_head(ruvia::plan_buffered_http_response_write(http_known_method::head, response), *connection);
        EXPECT_EQ(ruvia::append_http1_response_head(response, output, wrong), tl::unexpected(ruvia::http_response_head_error::response_plan_mismatch));
        EXPECT_TRUE(output.view().empty());

        const auto rejection = ruvia::plan_http1_buffered_response_head(ruvia::plan_buffered_http_response_write(http_known_method::connect, response), *connection);
        ASSERT_TRUE(ruvia::append_http1_response_head(response, output, rejection));
        EXPECT_TRUE(rejection.send_body());
        EXPECT_NE(output.view().find("\r\nContent-Length: 3\r\n"), std::string_view::npos);
        EXPECT_NE(output.view().find("\r\nConnection: close\r\n"), std::string_view::npos);
    }

    const auto connection = head_request.state_.connection_plan().with_tunnel_request();
    const auto stream = ruvia::plan_http1_response_stream(head_request.state_.request(), connection, http1_close_policy::allow_reuse, ruvia::http1_request_body_consumption::complete);
    ruvia::http_response response;
    response.status(ruvia::http_status::forbidden);
    response.header("Content-Length", "3");
    const auto result = ruvia::prepare_http1_response_stream_head(std::move(response), stream);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), ruvia::http_response_head_error::response_plan_mismatch);
}

TEST(Ruvia, http1_parse_options_and_opaque_metadata_boundaries) {
    constexpr std::array opt_cases{
        std::tuple<std::string_view, http1_framing_kind, std::size_t>{"OPTIONS /diagnostics HTTP/1.1\r\nHost: example.com\r\nContent-Length: 0\r\n\r\n", http1_framing_kind::known_length, 0},
        std::tuple<std::string_view, http1_framing_kind, std::size_t>{"OPTIONS /diagnostics HTTP/1.1\r\nHost: example.com\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n", http1_framing_kind::chunked, 0},
        std::tuple<std::string_view, http1_framing_kind, std::size_t>{"OPTIONS /diagnostics HTTP/1.1\r\nHost: example.com\r\nContent-Length: 1\r\n\r\nx", http1_framing_kind::known_length, 1},
        std::tuple<std::string_view, http1_framing_kind, std::size_t>{"OPTIONS /diagnostics HTTP/1.1\r\nHost: example.com\r\nContent-Type: application/json; charset=utf-8\r\nContent-Length: 0\r\n\r\n", http1_framing_kind::known_length, 0},
        std::tuple<std::string_view, http1_framing_kind, std::size_t>{"OPTIONS /diagnostics HTTP/1.1\r\nHost: example.com\r\nContent-Type: application/octet-stream\r\nTransfer-Encoding: chunked\r\n\r\n1\r\nx\r\n0\r\n\r\n", http1_framing_kind::chunked, 1},
        std::tuple<std::string_view, http1_framing_kind, std::size_t>{"OPTIONS /diagnostics HTTP/1.1\r\nHost: example.com\r\n\r\n", http1_framing_kind::no_content, 0},
        std::tuple<std::string_view, http1_framing_kind, std::size_t>{"options /diagnostics HTTP/1.1\r\nHost: example.com\r\nContent-Length: 0\r\n\r\n", http1_framing_kind::known_length, 0},
    };
    for (const auto& [wire, kind, len] : opt_cases) {
        const auto parsed = parse_http1_request_message(wire);
        ASSERT_TRUE(parsed.complete() && parsed.state_.body_plan().framing().kind() == kind && parsed.body_.size() == len && parsed.state_.connection_plan().close_policy() == http1_close_policy::allow_reuse) << wire;
    }

    for (const bool chunked : {false, true}) {
        const std::string_view suffix = chunked ? "Transfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n0\r\n\r\nNEXT" : "Content-Length: 3\r\n\r\nabcNEXT";
        for (const std::string_view ct : {"", "not a media type", "text/plain; charset=\"unfinished"}) {
            const std::string wire = "POST /items HTTP/1.1\r\nHost: example.com\r\nContent-Type: " + std::string(ct) + "\r\nX-After: kept\r\n" + std::string(suffix);
            const auto parsed = parse_http1_request_message(wire);
            ASSERT_TRUE(parsed.complete() && parsed.body_ == "abc" && std::string_view(wire).substr(*parsed.message_bytes_) == "NEXT");
            EXPECT_TRUE(parsed.state_.request().header("Content-Type") == ct && parsed.state_.request().header("X-After") == "kept");
        }
        for (const std::string_view ce : {"gzip;level=9", "bad coding", "gzip/deflate", "future-coding"}) {
            const std::string wire = "POST /items HTTP/1.1\r\nHost: example.com\r\nContent-Encoding: " + std::string(ce) + "\r\nContent-Encoding: identity\r\n" + std::string(suffix);
            const auto parsed = parse_http1_request_message(wire);
            ASSERT_TRUE(parsed.complete() && parsed.body_ == "abc" && std::string_view(wire).substr(*parsed.message_bytes_) == "NEXT");
            const auto coding = ruvia::parse_http_request_content_coding(parsed.state_.request());
            const bool unsupported = ce == "future-coding";
            ASSERT_TRUE((coding.unsupported() != nullptr) == unsupported && (coding.invalid() != nullptr) == !unsupported);
            EXPECT_EQ(unsupported ? coding.unsupported()->status() : coding.invalid()->status(), unsupported ? ruvia::http_status::unsupported_media_type : ruvia::http_status::bad_request);
        }
    }

    const auto accept = parse_http1_request_message("GET / HTTP/1.1\r\nHost: x\r\nAccept-Encoding: identity;q=0, gzip;q=0.2\r\nAccept-Encoding: br;q=0.8\r\n\r\n");
    ASSERT_TRUE(accept.complete());
    const auto sel = ruvia::http_response_coding_selection_for(accept.state_.request());
    EXPECT_TRUE(sel.acceptable() && sel.coding() == ruvia::http_content_coding::brotli);

    constexpr std::string_view next_wire = "GET /next HTTP/1.1\r\nHost: x\r\n\r\n";
    for (const auto& [name, value] : {std::pair<std::string_view, std::string_view>{"Origin", "https://app.example/path"}, {"Access-Control-Request-Method", "POST GET"}, {"Access-Control-Request-Headers", "x good, bad name"}}) {
        std::string wire = "POST /first HTTP/1.1\r\nHost: x\r\nContent-Length: 3\r\n" + std::string(name) + ": " + std::string(value) + "\r\n\r\nabc";
        const auto msg_bytes = wire.size();
        wire.append(next_wire);
        const auto first = parse_http1_request_message(wire);
        ASSERT_TRUE(first.complete() && first.message_bytes_ == msg_bytes && first.body_ == "abc" && first.state_.request().header(name) == value);
        expect_next_pipelined_get(std::string_view(wire).substr(*first.message_bytes_), next_wire, "x");
    }
}

TEST(Ruvia, http1_parse_many_headers_and_relocated_prefix) {
    constexpr std::size_t repeat_count = 192;
    constexpr std::size_t host_index = 160;
    std::string head = "POST http://target.example:8080/first?part=one HTTP/1.1\r\n";
    for (std::size_t i = 0; i < repeat_count; ++i) {
        if (i == host_index) {
            head.append("Host: stale.example\r\n");
        }
        head.append("X-Repeat: value-").append(std::to_string(i)).append("\r\n");
    }
    head.append("Content-Length: 5\r\n\r\n");

    const auto verify_head = [&](const ruvia::test::http1_request_message& msg) {
        ASSERT_TRUE(msg.head_ready() && !msg.head_error_ && !msg.need_head() && msg.head_bytes_ == head.size());
        const auto& req = msg.state_.request();
        EXPECT_TRUE(req.known_method() == http_known_method::post && req.protocol_version() == http_protocol_version::http11 && req.target_form() == http_request_target_form::absolute);
        EXPECT_TRUE(req.target() == "http://target.example:8080/first?part=one" && req.scheme() == "http" && req.authority() == "target.example:8080" && req.path() == "/first" && req.raw_query() == "part=one");
        EXPECT_TRUE(req.header("Host") == "target.example:8080" && req.header("X-Repeat") == "value-0");
        ASSERT_EQ(req.headers().size(), repeat_count + 2);
        for (std::size_t i = 0; i < req.headers().size(); ++i) {
            const auto& h = req.headers()[i];
            const bool ok = i == host_index ? (h.name() == "Host" && h.value() == "target.example:8080") : (i == repeat_count + 1 ? (h.name() == "Content-Length" && h.value() == "5") : (h.name() == "X-Repeat" && h.value() == "value-" + std::to_string(i < host_index ? i : i - 1)));
            EXPECT_TRUE(ok) << i;
        }
        EXPECT_TRUE(require_framing(msg.state_.body_plan(), http1_framing_kind::known_length).content_length() == 5U && msg.state_.connection_plan().close_policy() == http1_close_policy::allow_reuse);
    };

    constexpr std::string_view next_wire = "GET /next HTTP/1.1\r\nHost: next.example\r\n\r\n";
    const std::string wire = head + "hello" + std::string(next_wire);
    const auto head_only = parse_http1_request_message(head);
    EXPECT_TRUE(head_only.need_body() && !head_only.complete());
    verify_head(head_only);
    const auto full = parse_http1_request_message(wire);
    ASSERT_TRUE(full.complete() && full.message_bytes_ == head.size() + 5 && full.body_ == "hello");
    verify_head(full);
    expect_next_pipelined_get(std::string_view(wire).substr(*full.message_bytes_), next_wire, "next.example");

    std::string prefix = "\r\nPROPFIND /dav HTTP/1.1\r\nCookie: first=one\r\n";
    for (std::size_t i = 0; i < 20; ++i) {
        prefix.append("X-Trace: hop\r\n");
    }
    prefix.append("Host: origin.test\r");
    const auto full_reloc = prefix + "\nCookie: last=two\r\n\r\n";
    http1_server_request_parser parser;
    ASSERT_TRUE(parser.parse(prefix).holds<ruvia::decode_need_input>() && parser.request().headers().empty());
    std::ranges::fill(prefix, 'x');
    ASSERT_TRUE(parser.parse(full_reloc).holds<ruvia::decode_complete>());
    EXPECT_TRUE(parser.request().method() == "PROPFIND" && parser.request().path() == "/dav" && parser.request().header("host") == "origin.test");
    EXPECT_TRUE(parser.request().unique_header("cookie").status_ == ruvia::unique_lookup_status::repeated && parser.request().cookie("first") == "one" && parser.request().cookie("last") == "two");

    parser.reset();
    ASSERT_TRUE(parser.parse("GET /next HTTP/1.0\r\nCookie: only=new\r\n\r\n").holds<ruvia::decode_complete>());
    EXPECT_TRUE(!parser.request().header("host") && parser.request().unique_header("cookie").status_ == ruvia::unique_lookup_status::found && parser.request().cookie("only") == "new");
}

TEST(Ruvia, http1_parse_head_byte_and_field_count_limits) {
    EXPECT_TRUE(is_failure(parse_http1_request_message("GET / HTTP/1.1\r\nX-Big: " + std::string(64 * 1024, 'a')), http_parse_error::header_too_large));
    EXPECT_TRUE(is_failure(parse_http1_request_message("\r\nGET /" + std::string(ruvia::max_http_header_bytes, 'a')), http_parse_error::uri_too_long));
    EXPECT_EQ(ruvia::make_http_protocol_error(http_parse_error::uri_too_long).status(), ruvia::http_status::uri_too_long);
    constexpr std::string_view suffix = " HTTP/1.1\r\n";
    for (const auto suffix_bytes : {std::size_t{1}, suffix.size() - 1, suffix.size()}) {
        std::string request = "GET /";
        request.append(ruvia::max_http_header_bytes - request.size() - suffix_bytes, 'a').append(suffix).append("Host: x\r\n\r\n");
        const auto expected = suffix_bytes == suffix.size() ? http_parse_error::header_too_large : http_parse_error::uri_too_long;
        http1_server_request_parser parser;
        ASSERT_TRUE(parser.parse(std::string_view(request).substr(0, ruvia::max_http_header_bytes - 1)).holds<ruvia::decode_need_input>());
        EXPECT_TRUE(is_failure(parser.parse(request), expected)) << suffix_bytes;
        EXPECT_EQ(parser.connection_plan().close_policy(), http1_close_policy::close_after_response);
    }
    std::string method(ruvia::max_http_header_bytes, 'G');
    const auto oversized = parse_http1_request_message(method);
    ASSERT_EQ(oversized.head_error_, http_parse_error::method_too_long);
    EXPECT_EQ(ruvia::make_http_protocol_error(*oversized.head_error_).status(), ruvia::http_status::not_implemented);
    method.replace(method.size() - 2, 2, " /");
    EXPECT_TRUE(is_failure(parse_http1_request_message(method), http_parse_error::method_too_long));
    method[3] = '\t';
    EXPECT_TRUE(is_failure(parse_http1_request_message(method), http_parse_error::invalid_request_line));
    EXPECT_TRUE(is_failure(parse_http1_request_message("GET / " + std::string(ruvia::max_http_header_bytes, 'H')), http_parse_error::header_too_large));

    for (const std::size_t excess : {std::size_t{0}, std::size_t{1}}) {
        const auto field_count = ruvia::max_http_header_fields + excess;
        std::string request = "GET / HTTP/1.1\r\n";
        std::vector<ruvia::http_header_view> fields;
        fields.reserve(field_count);
        for (std::size_t i = 1; i < field_count; ++i) {
            request.append("X:a\r\n");
            fields.emplace_back("X", "a");
        }
        request.append("Host: x\r\n\r\n");
        fields.emplace_back("Host", "x");
        const auto parsed = parse_http1_request_message(request);
        const auto constructed = ruvia::make_http_request("GET", "/", fields, {});
        if (excess == 0) {
            ASSERT_TRUE(parsed.complete() && constructed.has_value());
            EXPECT_TRUE(parsed.state_.request().headers().size() == field_count && parsed.state_.request().header("host") == "x");
            EXPECT_TRUE(constructed->headers().size() == field_count && constructed->header("host") == "x");
        } else {
            EXPECT_TRUE(is_failure(parsed, http_parse_error::header_too_large) && !constructed && constructed.error() == http_parse_error::header_too_large);
        }
    }

    std::string partial = "GET / HTTP/1.1\r\nHost: x\r\nX-Pad: ";
    partial.resize(ruvia::max_http_header_bytes - 4, 'p');
    for (const std::string_view suffix : {"p", "p\r", "p\r\n"}) {
        http1_server_request_parser incomplete;
        const auto wire = partial + std::string(suffix);
        EXPECT_TRUE(is_failure(incomplete.parse(wire), http_parse_error::header_too_large));
    }

    std::string at_limit = "GET http://origin.test/path HTTP/1.1\r\nX-Pad: ";
    constexpr std::string_view tail = "\r\nHost: proxy.test\r\nX-End: yes\r\n\r\n";
    const auto padding = ruvia::max_http_header_bytes - at_limit.size() - tail.size();
    at_limit.append(padding, 'p').append(tail).append("NEXT");
    http1_server_request_parser parser;
    ASSERT_TRUE(parser.parse(std::string_view(at_limit).substr(0, ruvia::max_http_header_bytes - 1)).holds<ruvia::decode_need_input>());
    const auto result = parser.parse(at_limit);
    ASSERT_TRUE(result.holds<ruvia::decode_complete>() && std::string_view(at_limit).substr(result.consumed_bytes()) == "NEXT");
    ASSERT_EQ(parser.request().headers().size(), 3U);
    EXPECT_TRUE(parser.request().headers()[0].value() == std::string(padding, 'p') && parser.request().headers()[1].value() == "origin.test" && parser.request().header("host") == "origin.test" && parser.request().header("x-end") == "yes");
}

TEST(Ruvia, http1_parse_leading_empty_lines_and_incremental_framing) {
    for (const std::string_view req : {"\r\nGET /a HTTP/1.1\r\nHost: x\r\n\r\n", "\r\n\r\nGET /a HTTP/1.1\r\nHost: x\r\n\r\n"}) {
        const auto parsed = parse_http1_request_message(req);
        ASSERT_TRUE(parsed.complete() && parsed.message_bytes_ == req.size() && parsed.state_.request().path() == "/a");
    }
    for (const std::string_view partial : {"\r\n", "\r\n\r", "\r\n\r\n", "\r\nGET / HTTP/1.1\r\n"}) {
        http1_server_request_parser head;
        EXPECT_TRUE(head.parse(partial).holds<ruvia::decode_need_input>());
    }
    EXPECT_TRUE(is_failure(parse_http1_request_message("\rGET / HTTP/1.1\r\nHost: x\r\n\r\n"), http_parse_error::invalid_request_line));
    std::string flood;
    while (flood.size() < ruvia::max_http_header_bytes) {
        flood.append("\r\n");
    }
    EXPECT_TRUE(is_failure(parse_http1_request_message(flood + "GET / HTTP/1.1\r\nHost: x\r\n\r\n"), http_parse_error::header_too_large));

    constexpr std::string_view first_msg = "POST /first HTTP/1.1\r\nHost: example.com\r\nContent-Length: 5\r\n\r\nhello";
    constexpr std::string_view second_msg = "\r\nGET /next HTTP/1.1\r\nHost: example.com\r\n\r\n";
    const std::string pipeline = std::string(first_msg) + std::string(second_msg);
    const auto first = parse_http1_request_message(pipeline);
    ASSERT_TRUE(first.complete() && first.message_bytes_ == first_msg.size() && std::string_view(pipeline).substr(first.head_bytes_, *first.message_bytes_ - first.head_bytes_) == "hello");
    expect_next_pipelined_get(std::string_view(pipeline).substr(*first.message_bytes_), second_msg, "example.com");

    constexpr std::string_view segmented = "\r\n\r\n\r\nGET /seg HTTP/1.1\r\nHost: x\r\n\r\n";
    for (const std::size_t step : {std::size_t{1}, std::size_t{2}, std::size_t{5}}) {
        http1_server_request_parser parser;
        std::size_t consumed = 0;
        for (std::size_t delivered = 0; delivered < segmented.size();) {
            delivered = (std::min)(segmented.size(), delivered + step);
            const auto head = parser.parse(segmented.substr(0, delivered));
            ASSERT_FALSE(head.holds<ruvia::http1_server_request_parse_failure>());
            if (delivered < segmented.size()) {
                EXPECT_TRUE(head.holds<ruvia::decode_need_input>());
            } else {
                consumed = head.consumed_bytes();
            }
        }
        EXPECT_TRUE(parser.state() == ruvia::codec_state::finished && consumed == segmented.size() && parser.request().path() == "/seg");
    }

    for (const auto& [wire, error] : {std::pair<std::string_view, http_parse_error>{"GET / HTTP/1.1\rX", http_parse_error::invalid_request_line}, {"GET / HTTP/1.1\r\nHost: x\rX", http_parse_error::invalid_header}}) {
        http1_server_request_parser parser;
        ASSERT_TRUE(parser.parse(wire.substr(0, wire.size() - 1)).holds<ruvia::decode_need_input>());
        EXPECT_TRUE(is_failure(parser.parse(wire), error));
    }

    // Bare LF before request-line and inside field section fail immediately on the LF byte.
    for (const auto& [wire, fail_len, err] : {std::tuple<std::string_view, std::size_t, http_parse_error>{"\nGET / HTTP/1.1\r\nHost: x\r\n\r\n", 1, http_parse_error::invalid_request_line}, {"\r\n\r\n\nGET / HTTP/1.1\r\nHost: x\r\n\r\n", 5, http_parse_error::invalid_request_line}, {"GET / HTTP/1.1\r\nHost: a\n\r\n", 24, http_parse_error::invalid_header}, {"GET / HTTP/1.1\r\nHost: a\r\nX: b\n", 30, http_parse_error::invalid_header}}) {
        http1_server_request_parser whole;
        const auto res = whole.parse(wire);
        EXPECT_TRUE(is_failure(res, err) && res.consumed_bytes() == 0U && whole.connection_plan().close_policy() == http1_close_policy::close_after_response) << wire;

        http1_server_request_parser inc;
        for (std::size_t size = 1; size < fail_len; ++size) {
            ASSERT_TRUE(inc.parse(wire.substr(0, size)).holds<ruvia::decode_need_input>()) << wire << " @" << size;
        }
        EXPECT_TRUE(is_failure(inc.parse(wire.substr(0, fail_len)), err)) << wire;
    }
}

TEST(Ruvia, http1_parse_cleartext_request_line_classification) {
    struct cleartext_case final {
        std::string_view wire_;
        http_parse_error error_;
        bool drop_;
        bool parse_immediately_;
    };
    constexpr std::array cases{
        cleartext_case{std::string_view("\x16\x03\x01\x00\xa5\x01", 6), http_parse_error::invalid_request_line, true, true},
        cleartext_case{"\r\rGET", http_parse_error::invalid_request_line, true, true},
        cleartext_case{"\nGET / NOT-HTTP\r\nHost: x\r\n", http_parse_error::invalid_request_line, true, true},
        cleartext_case{"\r\nGET / NOT-HTTP\r\nHost: x\r\n", http_parse_error::invalid_request_line, true, false},
        cleartext_case{"SSH-2.0-OpenSSH_9.6\r\n", http_parse_error::invalid_request_line, true, false},
        cleartext_case{"GET / HTTP/9.0\r\nHost: x\r\n", http_parse_error::unsupported_http_version, false, true},
        cleartext_case{"GET / HTTP/1.1 extra\r\n", http_parse_error::invalid_request_line, false, true},
        cleartext_case{"GET /\nHTTP/1.1\r\nHost: x\r\n\r\n", http_parse_error::invalid_request_line, false, false},
        cleartext_case{"GET /path\vHTTP/1.1\r\nHost: x\r\n\r\n", http_parse_error::invalid_request_line, false, true},
        cleartext_case{"GET /path\fHTTP/1.1\r\nHost: x\r\n\r\n", http_parse_error::invalid_request_line, false, true},
        cleartext_case{" GET /hello HTTP/1.1\r\nHost: x\r\n\r\n", http_parse_error::invalid_request_line, false, true},
        cleartext_case{"GET /hello http/1.1\r\nHost: x\r\n\r\n", http_parse_error::invalid_request_line, false, true},
        cleartext_case{"GET /hello FOO/1.1\r\nHost: x\r\n\r\n", http_parse_error::invalid_request_line, false, true},
        cleartext_case{" GET /hello HTTP/1.1", http_parse_error::invalid_request_line, false, true},
    };
    for (const auto& item : cases) {
        if (item.parse_immediately_) {
            http1_server_request_parser parser;
            const auto head = parser.parse(item.wire_);
            const auto* failure = head.get_if<ruvia::http1_server_request_parse_failure>();
            ASSERT_NE(failure, nullptr) << item.wire_;
            EXPECT_TRUE(is_request_line_error(failure->error()));
            if (item.error_ == http_parse_error::unsupported_http_version) {
                EXPECT_TRUE(is_failure(head, item.error_));
            }
        }
        EXPECT_EQ(ruvia::should_drop_invalid_cleartext_http1_input(item.wire_, item.error_), item.drop_) << item.wire_;
    }

    for (const std::string_view partial : {"G", "GET / HTTP/1.1", "GET / HTTP/1.1\r", "GET / HTTP/1.1\r\nHost: x\r\n", "\r\n\r"}) {
        http1_server_request_parser parser;
        EXPECT_TRUE(parser.parse(partial).holds<ruvia::decode_need_input>()) << partial;
    }

    constexpr std::string_view not_http = "GET / NOT-HTTP\r\n\r\n";
    const auto bad_line = parse_http1_request_message(not_http);
    ASSERT_TRUE(bad_line.head_error_.has_value());
    EXPECT_TRUE(is_request_line_error(*bad_line.head_error_) && ruvia::should_drop_invalid_cleartext_http1_input(not_http, *bad_line.head_error_));

    constexpr std::string_view bad_hdr_wire = "GET / HTTP/1.1\r\nBad Header\r\n\r\n";
    const auto bad_hdr = parse_http1_request_message(bad_hdr_wire);
    ASSERT_TRUE(bad_hdr.head_error_.has_value());
    EXPECT_FALSE(is_request_line_error(*bad_hdr.head_error_) || ruvia::should_drop_invalid_cleartext_http1_input(bad_hdr_wire, *bad_hdr.head_error_));
}

TEST(Ruvia, http_authority_host_and_ip_literal_validation) {
    EXPECT_TRUE(ruvia::parse_http_authority_host("[::1]:8080") == "[::1]" && ruvia::parse_http_authority_host("example.test:443") == "example.test");
    const auto empty_host = ruvia::parse_http_authority_host("");
    ASSERT_TRUE(empty_host.has_value() && empty_host->empty());
    EXPECT_FALSE(ruvia::parse_http_authority("") || ruvia::is_valid_http_connect_authority("") || ruvia::is_valid_http_connect_authority(":443"));
    for (const std::string_view invalid : {":", ":80", "user@example.test", " ", "[::1", "example.test:65536", "example.test:-1"}) {
        EXPECT_FALSE(ruvia::parse_http_authority_host(invalid)) << invalid;
    }
    for (const std::string_view valid : {"::", "1::", "::1", "1:2:3:4:5:6:7:8", "1:2:3:4:5:6:7::", "1::2:3:4:5:6:7", "::ffff:192.0.2.1", "1:2:3:4:5::192.0.2.1", "1:2:3:4:5:6:192.0.2.1"}) {
        EXPECT_TRUE(ruvia::is_valid_http_ipv6_literal(valid)) << valid;
    }
    for (const std::string_view invalid : {"", ":", ":::1", "1:::2", "1::2::3", "1:2:3:4:5:6:7", "1:2:3:4:5:6:7:8:9", "1:2:3:4:5:6:7:8::", "1:2:3:4:5:6::7:8", "1:2:3:4:5:6:7:192.0.2.1", "1:2:3:4:5::6:192.0.2.1", "::ffff:c0.0.2.1", "::ffff:0192.0.2.1", "::ffff:192.00.2.1", "::ffff:192.0.2.256", "::ffff:192.0.2.1:", "::ffff:192.0.2", "::ffff:192.0.2.1suffix", "12345::", "::1%zone", "[::1]"}) {
        EXPECT_FALSE(ruvia::is_valid_http_ipv6_literal(invalid)) << invalid;
    }
    for (const std::string_view invalid : {"", "1.2.3", "1.2.3.4.5", "01.2.3.4", "1.2.3.256", "1.2.3.4suffix"}) {
        EXPECT_FALSE(ruvia::is_valid_http_ipv4_literal(invalid)) << invalid;
    }
    EXPECT_TRUE(ruvia::is_valid_http_ipv4_literal("0.0.0.0") && ruvia::is_valid_http_ipv4_literal("255.255.255.255"));
}

TEST(Ruvia, http1_request_parser_honors_proxy_preserve_utf8_target_policy) {
    constexpr std::string_view utf8_target = "/\xE6\x96\x87\xE6\xA1\xA3/[v1]?k=\xE5\x80\xBC|2";
    constexpr auto proxy_policy = ruvia::http_request_target_policy::proxy_preserve_utf8;
    EXPECT_TRUE(!ruvia::is_valid_http_origin_form_target(utf8_target) && ruvia::is_valid_http_origin_form_target(utf8_target, proxy_policy));
    EXPECT_FALSE(ruvia::parse_http_request_target(http_known_method::get, utf8_target).has_value());
    const auto parsed_target = ruvia::parse_http_request_target(http_known_method::get, utf8_target, proxy_policy);
    ASSERT_TRUE(parsed_target.has_value() && parsed_target->path_ == "/\xE6\x96\x87\xE6\xA1\xA3/[v1]" && parsed_target->query_ == "k=\xE5\x80\xBC|2");

    const std::string origin_wire = "GET " + std::string(utf8_target) + " HTTP/1.1\r\nHost: example.test\r\n\r\n";
    const std::string absolute_wire = "GET https://example.test" + std::string(utf8_target) + " HTTP/1.1\r\nHost: example.test\r\n\r\n";

    http1_server_request_parser strict_parser;
    EXPECT_TRUE(is_failure(strict_parser.parse(origin_wire), http_parse_error::invalid_request_target));
    EXPECT_THROW((void)http1_server_request_parser({.request_target_policy_ = static_cast<ruvia::http_request_target_policy>(99)}), std::invalid_argument);

    http1_server_request_parser proxy_parser({.request_target_policy_ = proxy_policy});
    ASSERT_TRUE(proxy_parser.parse(origin_wire).holds<ruvia::decode_complete>());
    EXPECT_TRUE(proxy_parser.request().path() == "/\xE6\x96\x87\xE6\xA1\xA3/[v1]" && proxy_parser.request().raw_query() == "k=\xE5\x80\xBC|2");

    proxy_parser.reset();
    ASSERT_TRUE(proxy_parser.parse(absolute_wire).holds<ruvia::decode_complete>());
    EXPECT_TRUE(proxy_parser.request().target_form() == http_request_target_form::absolute && proxy_parser.request().path() == "/\xE6\x96\x87\xE6\xA1\xA3/[v1]" && proxy_parser.request().raw_query() == "k=\xE5\x80\xBC|2");

    for (const std::string_view bad_target : {"/a\\b", "/a#frag", "/%ZZ", "/%00", "/\x80", "/\xE2\x82"}) {
        proxy_parser.reset();
        const std::string wire = "GET " + std::string(bad_target) + " HTTP/1.1\r\nHost: example.test\r\n\r\n";
        EXPECT_TRUE(is_failure(proxy_parser.parse(wire), http_parse_error::invalid_request_target)) << bad_target;
    }

    const auto built = ruvia::make_http_request({.method_ = "GET", .target_ = utf8_target, .request_target_policy_ = proxy_policy});
    ASSERT_TRUE(built);
    EXPECT_TRUE(built->path() == "/\xE6\x96\x87\xE6\xA1\xA3/[v1]" && built->raw_query() == "k=\xE5\x80\xBC|2");
}
