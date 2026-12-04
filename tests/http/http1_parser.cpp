#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "content_decoding_fixture.h"
#include "ruvia/http1_chunked_body.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_authority.h"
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

const ruvia::http1_message_framing& require_known_length(const ruvia::http1_request_body_plan& plan) {
    const auto& framing = plan.framing();
    if (framing.kind() != http1_framing_kind::known_length) {
        throw std::runtime_error("test expected known-length request framing");
    }
    return framing;
}

const ruvia::http1_message_framing& require_chunked(const ruvia::http1_request_body_plan& plan) {
    const auto& framing = plan.framing();
    if (framing.kind() != http1_framing_kind::chunked) {
        throw std::runtime_error("test expected chunked request framing");
    }
    return framing;
}

[[nodiscard]] bool is_failure(const std::optional<http_parse_error>& actual_error, http_parse_error error) noexcept {
    if (!actual_error) {
        return false;
    }
    const auto actual = ruvia::make_http_protocol_error(*actual_error);
    const auto expected = ruvia::make_http_protocol_error(error);
    return actual.status() == expected.status() && std::string_view(actual.what()) == expected.what();
}

[[nodiscard]] bool is_failure(const ruvia::test::http1_request_message& message, http_parse_error error) noexcept {
    return is_failure(message.head_error_, error);
}

[[nodiscard]] bool is_failure(const ruvia::http1_server_request_parse_result& head, http_parse_error error) noexcept {
    const auto* failure = head.get_if<ruvia::http1_server_request_parse_failure>();
    return failure != nullptr && is_failure(std::optional<http_parse_error>(failure->error()), error);
}

// The request-line rejections a cleartext listener may answer by dropping the input.
[[nodiscard]] constexpr bool is_request_line_error(http_parse_error error) noexcept {
    return error == http_parse_error::invalid_request_line || error == http_parse_error::unsupported_http_version;
}

constexpr std::size_t many_headers_repeat_count = 192;
constexpr std::size_t many_headers_host_index = 160;

[[nodiscard]] std::string make_many_headers_request_head() {
    std::string head = "POST http://target.example:8080/first?part=one HTTP/1.1\r\n";
    for (std::size_t index = 0; index < many_headers_repeat_count; ++index) {
        if (index == many_headers_host_index) {
            head.append("Host: stale.example\r\n");
        }
        head.append(std::string("X-Repeat: value-") + std::to_string(index).c_str() + "\r\n");
    }
    head.append("Content-Length: 5\r\n\r\n");
    return head;
}

void verify_many_headers_request_head(const ruvia::test::http1_request_message& message, std::size_t header_bytes) {
    const auto& state = message.state_;
    EXPECT_TRUE(!message.head_error_.has_value());
    EXPECT_TRUE(!message.need_head());
    EXPECT_TRUE(message.head_ready());
    if (!message.head_ready()) {
        return;
    }
    EXPECT_EQ(message.head_bytes_, header_bytes);
    EXPECT_EQ(state.request().method(), std::string_view("POST"));
    EXPECT_TRUE(state.request().known_method() == http_known_method::post);
    EXPECT_TRUE(state.request().protocol_version() == http_protocol_version::http11);
    EXPECT_TRUE(state.request().target_form() == http_request_target_form::absolute);
    EXPECT_EQ(state.request().target(), std::string_view("http://target.example:8080/first?part=one"));
    EXPECT_EQ(state.request().scheme(), std::string_view("http"));
    EXPECT_EQ(state.request().authority(), std::string_view("target.example:8080"));
    EXPECT_EQ(state.request().path(), std::string_view("/first"));
    EXPECT_EQ(state.request().query_string(), std::string_view("part=one"));
    EXPECT_EQ(state.request().header("Host").value_or("missing"), std::string_view("target.example:8080"));
    EXPECT_EQ(state.request().header("X-Repeat").value_or("missing"), std::string_view("value-0"));
    EXPECT_EQ(state.request().headers().size(), many_headers_repeat_count + 2);
    std::size_t index = 0;
    for (const auto& header : state.request().headers()) {
        if (index == many_headers_host_index) {
            EXPECT_EQ(header.name(), std::string_view("Host"));
            EXPECT_EQ(header.value(), std::string_view("target.example:8080"));
        } else if (index == many_headers_repeat_count + 1) {
            EXPECT_EQ(header.name(), std::string_view("Content-Length"));
            EXPECT_EQ(header.value(), std::string_view("5"));
        } else {
            const auto repeat_index = index < many_headers_host_index ? index : index - 1;
            EXPECT_EQ(header.name(), std::string_view("X-Repeat"));
            EXPECT_EQ(header.value(), std::string("value-") + std::to_string(repeat_index).c_str());
        }
        ++index;
    }
    EXPECT_EQ(require_known_length(state.body_plan()).content_length(), std::size_t{5});
    EXPECT_TRUE(state.connection_plan().close_policy() == http1_close_policy::allow_reuse);
}

}  // namespace

TEST(Ruvia, http1_request_trailer_declaration_metadata_preserves_body_and_pipeline) {
    constexpr std::string_view next_wire = "GET /next HTTP/1.1\r\nHost: example.test\r\n\r\n";
    for (const std::string_view declaration : {"Content-Length", "Host", "bad field", "\"x-name\"", ",", "X-One,,X-Two"}) {
        for (const bool chunked : {false, true}) {
            std::string head = "POST /first HTTP/1.1\r\nHost: example.test\r\nTrailer: \t";
            head.append(declaration);
            head.append(" \t\r\n");
            head.append(chunked ? "Transfer-Encoding: chunked\r\n\r\n" : "Content-Length: 3\r\n\r\n");
            const std::string message = head + (chunked ? "3\r\nabc\r\n0\r\n\r\n" : "abc");
            const std::string wire = message + std::string(next_wire);
            const auto incomplete = parse_http1_request_message(head);
            EXPECT_TRUE(incomplete.need_body());
            const auto parsed = parse_http1_request_message(wire);
            EXPECT_TRUE(parsed.complete());
            if (!parsed.complete()) {
                continue;
            }
            EXPECT_EQ(parsed.state_.request().header("Trailer").value_or("missing"), declaration);
            EXPECT_EQ(parsed.state_.request().header("Host").value_or("missing"), "example.test");
            EXPECT_EQ(parsed.head_bytes_, head.size());
            if (chunked) {
                EXPECT_TRUE(parsed.state_.body_plan().framing().kind() == http1_framing_kind::chunked);
            } else {
                EXPECT_EQ(require_known_length(parsed.state_.body_plan()).content_length(), std::size_t{3});
            }
            EXPECT_EQ(parsed.body_, "abc");
            EXPECT_EQ(*parsed.message_bytes_, message.size());
            const auto remaining = std::string_view(wire).substr(*parsed.message_bytes_);
            EXPECT_EQ(remaining, next_wire);
            const auto next = parse_http1_request_message(remaining);
            EXPECT_TRUE(next.complete());
            EXPECT_EQ(next.state_.request().path(), "/next");
            EXPECT_EQ(next.message_bytes_.value_or(0), next_wire.size());
        }
    }
}

TEST(Ruvia, http1_public_request_connection_plan_only_tightens_reuse) {
    const auto http10 = ruvia::plan_http1_request_connection(ruvia::http_protocol_version::http10, false, true);
    EXPECT_EQ(http10.protocol_version(), http_protocol_version::http10);
    EXPECT_EQ(http10.close_policy(), http1_close_policy::allow_reuse);
    EXPECT_EQ(http10.require_close().close_policy(), http1_close_policy::close_after_response);

    const auto http11 = ruvia::plan_http1_request_connection(ruvia::http_protocol_version::http11, false, false);
    EXPECT_EQ(http11.protocol_version(), http_protocol_version::http11);
    EXPECT_EQ(http11.close_policy(), http1_close_policy::allow_reuse);
    EXPECT_EQ(ruvia::apply_request_body_consumption(http11, ruvia::http1_request_body_consumption::incomplete).close_policy(), http1_close_policy::close_after_response);
    EXPECT_EQ(ruvia::apply_request_body_consumption(http11, ruvia::http1_request_body_consumption::complete).close_policy(), http1_close_policy::allow_reuse);
}

TEST(Ruvia, http1_parse_message_outcome_exposes_only_its_active_alternative) {
    const auto need_input = parse_http1_request_message("GET / HTTP/1.1\r\nHost: example.com\r\n");
    EXPECT_TRUE(need_input.need_head());
    EXPECT_TRUE(!need_input.head_ready());
    EXPECT_TRUE(!need_input.need_body());
    EXPECT_TRUE(!need_input.complete());
    EXPECT_TRUE(!need_input.head_error_.has_value());

    const auto failure = parse_http1_request_message("GET / HTTP/1.1\r\n\r\n");
    EXPECT_TRUE(!failure.need_head());
    EXPECT_TRUE(!failure.head_ready());
    EXPECT_TRUE(!failure.need_body());
    EXPECT_TRUE(!failure.complete());
    EXPECT_TRUE(failure.head_error_.has_value());
    if (failure.head_error_) {
        const auto error = ruvia::make_http_protocol_error(*failure.head_error_);
        EXPECT_EQ(error.status(), ruvia::http_status::bad_request);
        EXPECT_EQ(std::string_view(error.what()), std::string_view("missing Host header"));
    }
}

TEST(Ruvia, http1_parse_message_handles_deterministic_arbitrary_bytes) {
    std::uint64_t state_value = 0xD1CE'B00C'5EED'1234ULL;
    const auto next_value = [&state_value] {
        state_value ^= state_value << 7;
        state_value ^= state_value >> 9;
        return state_value;
    };

    for (std::size_t sample = 0; sample < 4096; ++sample) {
        std::string input(static_cast<std::size_t>(next_value() % 1025), '\0');
        for (auto& byte : input) {
            byte = static_cast<char>(next_value());
        }

        const auto result_value = parse_http1_request_message(input);
        const auto active_alternatives = static_cast<unsigned>(result_value.need_head()) + static_cast<unsigned>(result_value.head_ready()) + static_cast<unsigned>(result_value.head_error_.has_value());
        EXPECT_EQ(active_alternatives, 1U);
        if (result_value.head_ready()) {
            const auto active_outcomes = static_cast<unsigned>(result_value.complete()) + static_cast<unsigned>(result_value.need_body()) + static_cast<unsigned>(result_value.chunk_error_.has_value());
            EXPECT_EQ(active_outcomes, 1U);
        }
    }
}

TEST(Ruvia, http1_parse_message_maps_random_valid_heads_to_stable_request_plans) {
    std::uint64_t state_value = 0x851f'2b7c'609d'e413ULL;
    constexpr std::string_view value_chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~";
    const auto next_value = [&state_value] {
        state_value ^= state_value << 13U;
        state_value ^= state_value >> 7U;
        state_value ^= state_value << 17U;
        return state_value;
    };

    for (std::size_t sample = 0; sample < 1024; ++sample) {
        const bool http11 = (next_value() & 1U) != 0;
        const auto connection_case = static_cast<unsigned>(next_value() % 3U);
        const auto body_case = static_cast<unsigned>(next_value() % (http11 ? 3U : 2U));
        const auto body_size = body_case == 2U ? static_cast<std::size_t>((next_value() % 9U) + 1U) : static_cast<std::size_t>(next_value() % 17U);

        std::string fuzz_value;
        const auto fuzz_size = static_cast<std::size_t>(next_value() % 33U);
        for (std::size_t i = 0; i < fuzz_size; ++i) {
            fuzz_value.push_back(value_chars[static_cast<std::size_t>(next_value()) % value_chars.size()]);
        }

        std::string path = std::string("/stable-") + std::to_string(sample).c_str();
        std::string body;
        std::string message = "POST " + path + (http11 ? " HTTP/1.1\r\n" : " HTTP/1.0\r\n");
        message += "Host: example.test\r\n";
        if (connection_case == 1U) {
            message += "Connection: close\r\n";
        } else if (connection_case == 2U) {
            message += "Connection: keep-alive\r\n";
        }
        message += "X-Fuzz: " + fuzz_value + "\r\n";

        if (body_case == 1U) {
            for (std::size_t i = 0; i < body_size; ++i) {
                body.push_back(static_cast<char>('a' + (next_value() % 26U)));
            }
            message += std::string("Content-Length: ") + std::to_string(body.size()).c_str() + "\r\n\r\n";
            message += body;
        } else if (body_case == 2U) {
            for (std::size_t i = 0; i < body_size; ++i) {
                body.push_back(static_cast<char>('A' + (next_value() % 26U)));
            }
            message += "Transfer-Encoding: chunked\r\n\r\n";
            message += std::to_string(body.size());
            message += "\r\n";
            message += body;
            message += "\r\n0\r\n\r\n";
        } else {
            message += "\r\n";
        }
        const auto framed_bytes = message.size();
        message += "GET /next HTTP/1.1\r\nHost: example.test\r\n\r\n";

        const auto result_value = parse_http1_request_message(message);
        EXPECT_TRUE(result_value.complete());
        EXPECT_TRUE(!result_value.head_error_.has_value());
        if (!result_value.complete() || result_value.head_error_.has_value()) {
            continue;
        }
        EXPECT_EQ(result_value.state_.request().method(), std::string_view("POST"));
        EXPECT_EQ(result_value.state_.request().path(), std::string_view(path));
        EXPECT_EQ(result_value.state_.request().header("Host").value_or(std::string_view{}), std::string_view("example.test"));
        EXPECT_EQ(result_value.state_.request().header("X-Fuzz").value_or(std::string_view{}), std::string_view(fuzz_value));
        EXPECT_TRUE(result_value.state_.request().protocol_version() == (http11 ? http_protocol_version::http11 : http_protocol_version::http10));

        const auto expected_close_policy = (!http11 && connection_case != 2U) || connection_case == 1U ? http1_close_policy::close_after_response : http1_close_policy::allow_reuse;
        EXPECT_TRUE(result_value.state_.connection_plan().close_policy() == expected_close_policy);
        EXPECT_TRUE(result_value.state_.connection_plan().protocol_version() == (http11 ? http_protocol_version::http11 : http_protocol_version::http10));

        EXPECT_EQ(*result_value.message_bytes_, framed_bytes);
        EXPECT_EQ(result_value.body_, body);
        if (body_case == 1U) {
            EXPECT_EQ(require_known_length(result_value.state_.body_plan()).content_length(), body.size());
        } else if (body_case == 2U) {
            EXPECT_TRUE(result_value.state_.body_plan().framing().kind() == http1_framing_kind::chunked);
        } else {
            EXPECT_TRUE(result_value.state_.body_plan().framing().kind() == http1_framing_kind::no_content);
        }
    }
}

TEST(Ruvia, http1_parse_failure_classifies_only_request_line_failures) {
    const auto request_line_failure = parse_http1_request_message("GET / HTTP/9.0\r\nHost: example.com\r\n\r\n");
    EXPECT_TRUE(request_line_failure.head_error_.has_value());
    if (request_line_failure.head_error_) {
        EXPECT_TRUE(is_request_line_error(*request_line_failure.head_error_));
    }

    const auto message_failure = parse_http1_request_message("GET / HTTP/1.1\r\n\r\n");
    EXPECT_TRUE(message_failure.head_error_.has_value());
    if (message_failure.head_error_) {
        EXPECT_TRUE(!is_request_line_error(*message_failure.head_error_));
    }
}

TEST(Ruvia, http1_parse_message_need_body_separates_required_size_from_consumption) {
    constexpr std::string_view partial =
        "POST / HTTP/1.1\r\nHost: example.com\r\n"
        "Content-Length: 5\r\n\r\nhe";
    const auto result_value = parse_http1_request_message(partial);
    EXPECT_TRUE(result_value.need_body());
    const auto& framing = result_value.state_.body_plan().framing();
    const bool known_length = framing.kind() == http1_framing_kind::known_length;
    EXPECT_TRUE(result_value.head_ready());
    EXPECT_TRUE(known_length);
    if (result_value.head_ready() && known_length) {
        EXPECT_EQ(result_value.head_bytes_, partial.size() - std::size_t{2});
        EXPECT_EQ(result_value.head_bytes_ + framing.content_length(), partial.size() + std::size_t{3});
    }
}

TEST(Ruvia, http1_parse_message_success_frames_the_exact_wire_body) {
    constexpr std::string_view content_length_message =
        "POST /fixed HTTP/1.1\r\nHost: example.com\r\n"
        "Content-Length: 5\r\n\r\nhello";
    const std::string content_length_pipeline = std::string(content_length_message) + "GET /next HTTP/1.1\r\nHost: example.com\r\n\r\n";
    const auto fixed_result = parse_http1_request_message(content_length_pipeline);
    EXPECT_TRUE(fixed_result.complete());
    if (fixed_result.complete()) {
        EXPECT_EQ(fixed_result.state_.request().path(), std::string_view("/fixed"));
        EXPECT_EQ(require_known_length(fixed_result.state_.body_plan()).content_length(), std::size_t{5});
        const auto header_bytes = fixed_result.head_bytes_;
        EXPECT_EQ(std::string_view(content_length_pipeline).substr(header_bytes, *fixed_result.message_bytes_ - header_bytes), std::string_view("hello"));
        EXPECT_EQ(*fixed_result.message_bytes_, content_length_message.size());
        EXPECT_EQ(fixed_result.body_, std::string_view("hello"));
    }

    constexpr std::string_view chunked_message =
        "POST /chunked HTTP/1.1\r\nHost: example.com\r\n"
        "Transfer-Encoding: chunked\r\n\r\n"
        "3\r\nabc\r\n0\r\nX-Checksum: ok\r\n\r\n";
    const std::string chunked_pipeline = std::string(chunked_message) + "GET /next HTTP/1.1\r\nHost: example.com\r\n\r\n";
    const auto chunked_result = parse_http1_request_message(chunked_pipeline);
    EXPECT_TRUE(chunked_result.complete());
    if (chunked_result.complete()) {
        EXPECT_TRUE(chunked_result.state_.body_plan().framing().kind() == http1_framing_kind::chunked);
        const auto header_bytes = chunked_result.head_bytes_;
        EXPECT_EQ(std::string_view(chunked_pipeline).substr(header_bytes, *chunked_result.message_bytes_ - header_bytes), std::string_view("3\r\nabc\r\n0\r\nX-Checksum: ok\r\n\r\n"));
        EXPECT_EQ(*chunked_result.message_bytes_, chunked_message.size());
        EXPECT_EQ(chunked_result.body_, std::string_view("abc"));
    }
}

TEST(Ruvia, http1_parse_message_preserves_expect_extensions_as_semantics) {
    const auto result_value = parse_http1_request_message(
        "POST /extensions HTTP/1.1\r\n"
        "Host: example.com\r\n"
        "Expect: , 100-Continue, custom-feature,\r\n"
        "Content-Length: 1\r\n\r\nx");

    EXPECT_TRUE(result_value.complete());
    EXPECT_TRUE(!result_value.head_error_.has_value());
    if (result_value.complete()) {
        const auto plan = result_value.state_.body_plan().expectation_plan(http_unsupported_expectation_policy::reject);
        EXPECT_TRUE(plan == ruvia::http_server_expectation_plan::reject_unsupported);
        EXPECT_TRUE(result_value.state_.body_plan().expectations().has_continue());
        EXPECT_TRUE(result_value.state_.body_plan().expectations().has_unsupported());
    }
}

TEST(Ruvia, http1_parse_accepts_empty_expect_parameter_slots) {
    // RFC 9110 section 5.6.6 permits empty parameter slots after an expectation value.
    const auto result_value = parse_http1_request_message(
        "POST /extensions HTTP/1.1\r\n"
        "Host: example.com\r\n"
        "Expect: custom=value;, other=\"x\"; ; a=b\r\n"
        "Content-Length: 1\r\n\r\nx");

    EXPECT_TRUE(result_value.complete());
    EXPECT_TRUE(!result_value.head_error_.has_value());
    if (result_value.complete()) {
        EXPECT_TRUE(!result_value.state_.body_plan().expectations().has_continue());
        EXPECT_TRUE(result_value.state_.body_plan().expectations().has_unsupported());
    }
}

TEST(Ruvia, http1_parse_rejects_malformed_expect_field) {
    const auto result_value = parse_http1_request_message(
        "POST /extensions HTTP/1.1\r\n"
        "Host: example.com\r\n"
        "Expect: bad value\r\n"
        "Content-Length: 1\r\n\r\nx");

    EXPECT_TRUE(!result_value.complete());
    EXPECT_TRUE(result_value.head_error_.has_value());
    if (result_value.head_error_) {
        const auto protocol_error = ruvia::make_http_protocol_error(*result_value.head_error_);
        const auto expected = ruvia::make_http_protocol_error(http_parse_error::invalid_header);
        EXPECT_EQ(protocol_error.status(), expected.status());
        EXPECT_EQ(std::string_view(protocol_error.what()), std::string_view(expected.what()));
    }
}

TEST(Ruvia, http1_parse_expect_equals_whitespace_is_not_parameter_whitespace) {
    constexpr std::string_view invalid[]{"custom =value", "custom= value", "custom\t=value", "custom=\tvalue", "custom=value; a =b", "custom=value; a= b", "custom=value; a\t=b", "custom=value; a=\tb", "custom=value; a= \"b\"", "custom=value; a=\"b\"extra"};
    for (const auto field : invalid) {
        const auto wire = std::string("POST / HTTP/1.1\r\nHost: example.test\r\nExpect: ") + std::string(field) + "\r\nContent-Length: 1\r\n\r\nx";
        const auto result = parse_http1_request_message(wire);
        EXPECT_TRUE(is_failure(result, http_parse_error::invalid_header));
    }

    constexpr std::string_view valid[]{"custom=value \t; \ta=b", "custom=\"a b\"; a=\" b \"", "custom=value; ; a=b;", "custom=\"a=b\"; a=\"x=y\""};
    for (const auto field : valid) {
        const auto wire = std::string("POST / HTTP/1.1\r\nHost: example.test\r\nExpect: ") + std::string(field) + "\r\nContent-Length: 1\r\n\r\nx";
        const auto result = parse_http1_request_message(wire);
        EXPECT_TRUE(result.complete());
        EXPECT_EQ(result.body_, std::string_view("x"));
        EXPECT_TRUE(result.state_.body_plan().expectations().has_unsupported());
    }
}

TEST(Ruvia, http1_parse_valid_request) {
    const auto result_value = parse_http1_request_message("GET /path?q=1 HTTP/1.1\r\nHost: example.com\r\n\r\n");
    EXPECT_TRUE(result_value.complete());
    EXPECT_EQ(result_value.state_.request().method(), std::string_view("GET"));
    EXPECT_TRUE(result_value.state_.request().known_method() == http_known_method::get);
    EXPECT_EQ(result_value.state_.request().path(), std::string_view("/path"));
    EXPECT_EQ(result_value.state_.request().query_string(), std::string_view("q=1"));
    EXPECT_TRUE(result_value.state_.request().scheme().empty());
    EXPECT_TRUE(result_value.state_.request().authority().empty());
    EXPECT_TRUE(result_value.state_.request().target_form() == http_request_target_form::origin);
    EXPECT_EQ(result_value.state_.request().header("host"), std::string_view("example.com"));
    EXPECT_TRUE(result_value.state_.request().protocol_version() == http_protocol_version::http11);
}

TEST(Ruvia, http1_parser_maps_wire_versions_to_typed_control_data) {
    const auto http11 = parse_http1_request_message("GET / HTTP/1.1\r\nHost: example.com\r\n\r\n");
    const auto http10 = parse_http1_request_message("GET / HTTP/1.0\r\n\r\n");
    // RFC 9110 6.2: a higher minor version is processed as HTTP/1.1.
    const auto http19 = parse_http1_request_message("GET / HTTP/1.9\r\nHost: example.com\r\n\r\n");

    EXPECT_TRUE(http11.complete());
    EXPECT_TRUE(http10.complete());
    EXPECT_TRUE(http19.complete());
    EXPECT_TRUE(http11.state_.request().protocol_version() == http_protocol_version::http11);
    EXPECT_TRUE(http10.state_.request().protocol_version() == http_protocol_version::http10);
    EXPECT_TRUE(http19.state_.request().protocol_version() == http_protocol_version::http11);
}

TEST(Ruvia, http1_parse_incomplete_head) {
    // No terminating blank line yet -> incomplete, keep reading.
    const auto result_value = parse_http1_request_message("GET / HTTP/1.1\r\nHost: example.com\r\n");
    EXPECT_TRUE(result_value.need_head());
}

TEST(Ruvia, http1_parse_missing_host_rejected) {
    const auto result_value = parse_http1_request_message("GET / HTTP/1.1\r\n\r\n");
    EXPECT_TRUE(is_failure(result_value, http_parse_error::missing_host));
}

TEST(Ruvia, http1_parse_rejects_header_smuggling_vectors) {
    const auto rejected = [](std::string_view request) {
        const auto result_value = parse_http1_request_message(request);
        return result_value.head_error_.has_value();
    };

    // obs-fold: a continuation line (leading SP or HTAB) must be rejected, not
    // folded into the previous value -- a classic request-smuggling vector
    // (RFC 9112 5.2 deprecates obs-fold in requests).
    EXPECT_TRUE(rejected("GET / HTTP/1.1\r\nHost: x\r\nX-Foo: bar\r\n baz\r\n\r\n"));
    EXPECT_TRUE(rejected("GET / HTTP/1.1\r\nHost: x\r\nX-Foo: bar\r\n\tbaz\r\n\r\n"));

    // Whitespace between the field name and the colon is rejected (it causes a
    // parsing differential across proxies that enables smuggling).
    EXPECT_TRUE(rejected("GET / HTTP/1.1\r\nHost: x\r\nX-Foo : bar\r\n\r\n"));

    // A bare LF or bare CR inside a field value cannot smuggle a second header
    // line: the value stops at the control byte and the required CRLF is absent.
    EXPECT_TRUE(rejected("GET / HTTP/1.1\r\nHost: x\r\nX-Foo: a\nb\r\n\r\n"));
    EXPECT_TRUE(rejected("GET / HTTP/1.1\r\nHost: x\r\nX-Foo: a\rb\r\n\r\n"));
}

TEST(Ruvia, http1_parse_invalid_request_line_rejected) {
    const auto result_value = parse_http1_request_message("!!!garbage!!!\r\n\r\n");
    EXPECT_TRUE(result_value.head_error_.has_value());
}

TEST(Ruvia, http1_parse_content_length_body) {
    const auto result_value = parse_http1_request_message("POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\nhello");
    EXPECT_TRUE(result_value.complete());
    EXPECT_EQ(result_value.state_.request().method(), std::string_view("POST"));
    EXPECT_TRUE(result_value.state_.request().known_method() == http_known_method::post);
    EXPECT_EQ(require_known_length(result_value.state_.body_plan()).content_length(), std::size_t{5});
}

TEST(Ruvia, http1_parse_conflicting_content_length_rejected) {
    const auto result_value = parse_http1_request_message("POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nContent-Length: 6\r\n\r\n");
    EXPECT_TRUE(is_failure(result_value, http_parse_error::conflicting_content_length));
}

TEST(Ruvia, http1_parse_content_length_combined_equal_values) {
    // RFC 9112 section 6.3 explicitly permits a comma-combined field when every
    // decimal value is valid and identical. The shared parser must consume the
    // whole list rather than selecting one attacker-controlled member.
    const auto result_value = parse_http1_request_message(
        "POST / HTTP/1.1\r\nHost: x\r\n"
        "Content-Length: 5, 5\r\n\r\nhello");
    EXPECT_TRUE(result_value.complete());
    EXPECT_EQ(require_known_length(result_value.state_.body_plan()).content_length(), std::size_t{5});

    const auto conflict = parse_http1_request_message(
        "POST / HTTP/1.1\r\nHost: x\r\n"
        "Content-Length: 5, 6\r\n\r\n");
    EXPECT_TRUE(is_failure(conflict, http_parse_error::conflicting_content_length));
}

TEST(Ruvia, http1_parse_invalid_content_length_forms_rejected) {
    // Signs, non-decimal notation, trailing junk, and empty combined members are
    // invalid; none can degrade into prefix parsing.
    for (const auto* value : {"+5", "-5", "0x10", "5abc", "5,", ",5"}) {
        const std::string raw = std::string("POST / HTTP/1.1\r\nHost: x\r\nContent-Length: ") + value + "\r\n\r\n";
        const auto result_value = parse_http1_request_message(raw);
        EXPECT_TRUE(is_failure(result_value, http_parse_error::invalid_content_length));
    }
}

TEST(Ruvia, http1_parse_identical_duplicate_content_length_accepted) {
    // RFC 9112 section 6.3: multiple Content-Length fields carrying the SAME value are not
    // a conflict -- only differing values are (rejected above). Pin the accept side
    // so a refactor can neither start rejecting all duplicates (breaking clients that
    // legitimately repeat the header) nor, worse, start accepting differing ones
    // (which would reopen the CL-vs-CL smuggling hole).
    const auto result_value = parse_http1_request_message("POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nContent-Length: 5\r\n\r\nhello");
    EXPECT_TRUE(result_value.complete());
    EXPECT_EQ(require_known_length(result_value.state_.body_plan()).content_length(), std::size_t{5});
}

TEST(Ruvia, http1_parse_content_length_with_transfer_encoding_rejected) {
    // TE + CL together is a request-smuggling vector and must be rejected
    // (RFC 9112 section 6.3).
    const auto result_value = parse_http1_request_message("POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nTransfer-Encoding: chunked\r\n\r\n");
    EXPECT_TRUE(result_value.head_error_.has_value());
}

TEST(Ruvia, http1_parse_duplicate_content_type_rejected) {
    const auto result_value = parse_http1_request_message(
        "POST / HTTP/1.1\r\nHost: x\r\n"
        "Content-Type: text/plain\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: 2\r\n\r\n{}");
    EXPECT_TRUE(is_failure(result_value, http_parse_error::invalid_header));
}

TEST(Ruvia, http1_parse_duplicate_range_rejected) {
    const auto result_value = parse_http1_request_message(
        "GET /file HTTP/1.1\r\nHost: x\r\n"
        "Range: bytes=0-99\r\n"
        "Range: bytes=200-299\r\n\r\n");
    EXPECT_TRUE(is_failure(result_value, http_parse_error::invalid_header));
}

TEST(Ruvia, http1_parse_repeated_etag_list_fields_accepted) {
    const auto result_value = parse_http1_request_message(
        "GET /file HTTP/1.1\r\nHost: x\r\n"
        "If-None-Match: \"old\"\r\n"
        "If-None-Match: \"new\"\r\n\r\n");
    EXPECT_TRUE(result_value.complete());
}

TEST(Ruvia, http1_parse_upgrade_advertisement_does_not_require_connection_option) {
    {
        const auto result_value = parse_http1_request_message("GET / HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\n\r\n");
        EXPECT_TRUE(result_value.complete());
        EXPECT_TRUE(result_value.state_.body_plan().framing().kind() == http1_framing_kind::no_content);
        EXPECT_TRUE(result_value.state_.connection_plan().close_policy() == http1_close_policy::allow_reuse);
        EXPECT_EQ(result_value.state_.request().header("Upgrade").value_or(std::string_view{}), std::string_view("websocket"));
    }
    {
        const auto result_value = parse_http1_request_message(
            "GET / HTTP/1.1\r\nHost: x\r\n"
            "Connection: Upgrade\r\n"
            "Upgrade: websocket\r\n\r\n");
        EXPECT_TRUE(result_value.complete());
        EXPECT_EQ(result_value.state_.request().header("Upgrade").value_or(std::string_view{}), std::string_view("websocket"));
    }
    {
        const auto result_value = parse_http1_request_message("GET / HTTP/1.0\r\nUpgrade: websocket\r\n\r\n");
        EXPECT_TRUE(result_value.complete());
        EXPECT_TRUE(result_value.state_.request().header("Upgrade").has_value());
    }
}

TEST(Ruvia, http1_parse_te_without_connection_option_is_ignored) {
    {
        const auto result_value = parse_http1_request_message("GET / HTTP/1.1\r\nHost: x\r\nTE: trailers\r\nConnection: close\r\n\r\n");
        EXPECT_TRUE(result_value.complete());
    }
    {
        const auto result_value = parse_http1_request_message(
            "GET / HTTP/1.1\r\nHost: x\r\n"
            "Connection: TE\r\n"
            "TE: trailers\r\n\r\n");
        EXPECT_TRUE(result_value.complete());
        EXPECT_EQ(result_value.state_.request().header("TE").value_or(std::string_view{}), std::string_view("trailers"));
    }
    {
        const auto result_value = parse_http1_request_message(
            "GET / HTTP/1.1\r\nHost: x\r\n"
            "Connection: keep-alive\r\n"
            "Connection: TE\r\n"
            "TE:\r\n\r\n");
        EXPECT_TRUE(result_value.complete());
        EXPECT_TRUE(result_value.state_.request().header("TE").has_value());
    }
}

TEST(Ruvia, http1_parse_te_ignores_empty_received_list_members) {
    for (const auto value : {",trailers", "trailers,", ", trailers,,", ",,", ",gzip;q=0.5,,trailers,", ",chunked,"}) {
        std::string wire = "GET / HTTP/1.1\r\nHost: x\r\nConnection: TE\r\nTE: ";
        wire.append(value);
        wire.append("\r\n\r\n");
        const auto result_value = parse_http1_request_message(wire);
        EXPECT_TRUE(result_value.complete());
        EXPECT_EQ(result_value.state_.request().header("TE").value_or("missing"), std::string_view(value));
    }
    for (const auto value : {",trailers;q=0.5,", ",gzip;q=2,"}) {
        std::string wire = "GET / HTTP/1.1\r\nHost: x\r\nConnection: TE\r\nTE: ";
        wire.append(value);
        wire.append("\r\n\r\n");
        EXPECT_TRUE(is_failure(parse_http1_request_message(wire), http_parse_error::invalid_header));
    }
}

TEST(Ruvia, http1_parse_te_chunked_is_a_sender_rule_only) {
    // RFC 9112 section 7.4 forbids the client from listing chunked; the
    // recipient still accepts the request because chunked is always acceptable.
    const auto result_value = parse_http1_request_message(
        "GET / HTTP/1.1\r\nHost: x\r\n"
        "Connection: TE\r\n"
        "TE: chunked\r\n\r\n");
    EXPECT_TRUE(result_value.complete());
    EXPECT_EQ(result_value.state_.request().header("TE").value_or("missing"), std::string_view("chunked"));
}

TEST(Ruvia, http1_parse_te_accepts_any_received_transfer_parameter) {
    // RFC 9110 section 10.1.4: t-codings carry transfer-parameters; the server
    // never applies a TE coding, so only the weight is checked.
    for (const auto value : {"gzip;level=1", "deflate; window=\"15\", trailers", "x-custom;a=b;q=0.5", "chunked;x=1"}) {
        std::string wire = "GET / HTTP/1.1\r\nHost: x\r\nConnection: TE\r\nTE: ";
        wire.append(value);
        wire.append("\r\n\r\n");
        const auto result_value = parse_http1_request_message(wire);
        EXPECT_TRUE(result_value.complete());
    }
    for (const auto value : {"gzip;level", "gzip;q=0.5;q=0.5", "gzip;level=1;q=7"}) {
        std::string wire = "GET / HTTP/1.1\r\nHost: x\r\nConnection: TE\r\nTE: ";
        wire.append(value);
        wire.append("\r\n\r\n");
        EXPECT_TRUE(is_failure(parse_http1_request_message(wire), http_parse_error::invalid_header));
    }
}

TEST(Ruvia, http1_parse_connection_options_reject_only_protected_fields) {
    // RFC 9110 section 7.6.1 binds the sender; on receipt, end-to-end options
    // (including Authorization, Cookie, and Origin) are accepted without 400.
    for (const auto option : {"Accept", "User-Agent", "Date", "Cache-Control", "Range", "Authorization", "Cookie", "Origin"}) {
        std::string wire = "GET / HTTP/1.1\r\nHost: x\r\nConnection: ";
        wire.append(option);
        wire.append(
            "\r\nAuthorization: Bearer tok\r\nCookie: sid=1\r\nOrigin: https://app.example"
            "\r\nUser-Agent: probe\r\n\r\n");
        const auto result_value = parse_http1_request_message(wire);
        EXPECT_TRUE(result_value.complete());
        EXPECT_TRUE(result_value.state_.connection_plan().close_policy() == http1_close_policy::allow_reuse);
        EXPECT_EQ(result_value.state_.request().header("User-Agent").value_or(""), "probe");
        EXPECT_EQ(result_value.state_.request().header("Authorization").value_or(""), "Bearer tok");
        EXPECT_EQ(result_value.state_.request().header("Cookie").value_or(""), "sid=1");
        EXPECT_EQ(result_value.state_.request().header("Origin").value_or(""), "https://app.example");
    }
    // Only framing and Host options fail closed on receipt.
    for (const auto option : {"Content-Length", "Transfer-Encoding", "Host"}) {
        std::string wire = "GET / HTTP/1.1\r\nHost: x\r\nConnection: ";
        wire.append(option);
        wire.append("\r\n\r\n");
        EXPECT_TRUE(is_failure(parse_http1_request_message(wire), http_parse_error::invalid_connection));
    }
}

TEST(Ruvia, http1_parse_duplicate_authorization_rejected) {
    const auto result_value = parse_http1_request_message(
        "GET / HTTP/1.1\r\nHost: x\r\n"
        "Authorization: Bearer first\r\n"
        "Authorization: Bearer second\r\n\r\n");
    EXPECT_TRUE(is_failure(result_value, http_parse_error::invalid_header));
}

TEST(Ruvia, http1_parse_duplicate_websocket_identity_rejected) {
    const std::string_view messages[] = {
        "GET / HTTP/1.1\r\nHost: x\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Key: MDEyMzQ1Njc4OWFiY2RlZg==\r\n\r\n",
        "GET / HTTP/1.1\r\nHost: x\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n",
    };
    for (const auto message : messages) {
        const auto result_value = parse_http1_request_message(message);
        EXPECT_TRUE(is_failure(result_value, http_parse_error::invalid_header));
    }
}

// RFC 9110 section 5.3 forbids only generating repeated singleton lines.
TEST(Ruvia, http1_parse_duplicate_user_agent_accepted) {
    const auto result_value = parse_http1_request_message(
        "GET / HTTP/1.1\r\nHost: x\r\n"
        "User-Agent: first/1\r\n"
        "User-Agent: second/2\r\n\r\n");
    EXPECT_TRUE(result_value.complete());
    if (result_value.complete()) {
        EXPECT_EQ(result_value.state_.request().headers().size(), std::size_t{3});
    }
}

TEST(Ruvia, http1_parse_chunked_body) {
    const auto result_value = parse_http1_request_message("POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n");
    EXPECT_TRUE(result_value.complete());
    EXPECT_TRUE(require_chunked(result_value.state_.body_plan()).transfer_codings().empty());
}

TEST(Ruvia, http1_parse_chunked_extensions_preserve_body_and_next_request) {
    constexpr std::string_view head =
        "POST /first HTTP/1.1\r\nHost: example.test\r\n"
        "Transfer-Encoding: ChUnKeD\r\nTrailer: X-Trace\r\n\r\n";
    constexpr std::string_view framed_body =
        "0A;flag;tag=\"a;b\"\r\n0123456789\r\n00;done\r\nX-Trace: ok\r\n\r\n";
    constexpr std::string_view next = "GET /next HTTP/1.1\r\nHost: example.test\r\n\r\n";
    std::string wire(head);
    wire.append(framed_body).append(next);
    const auto message_bytes = head.size() + framed_body.size();
    const auto partial = parse_http1_request_message(std::string_view(wire).substr(0, message_bytes - 1));
    ASSERT_TRUE(partial.need_body());
    const auto result_value = parse_http1_request_message(wire);
    ASSERT_TRUE(result_value.complete());
    EXPECT_EQ(result_value.body_, "0123456789");
    ASSERT_EQ(result_value.message_bytes_, message_bytes);
    const auto pipelined = parse_http1_request_message(std::string_view(wire).substr(*result_value.message_bytes_));
    ASSERT_TRUE(pipelined.complete());
    EXPECT_EQ(pipelined.state_.request().path(), "/next");
}

TEST(Ruvia, http1_parse_chunked_body_accepts_many_small_chunks) {
    // RFC 9112 has no chunk-count limit; only the buffered message size bounds
    // the framing of a whole-message parse.
    std::string request = "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n";
    const auto header_size = request.size();
    for (std::size_t index = 0; index < 20000; ++index) {
        request.append("1\r\nx\r\n");
    }
    request.append("0\r\n\r\n");
    const auto result_value = parse_http1_request_message(request);
    EXPECT_TRUE(result_value.complete());
    if (result_value.complete()) {
        EXPECT_EQ(result_value.head_bytes_, header_size);
        EXPECT_EQ(*result_value.message_bytes_, request.size());
        EXPECT_EQ(result_value.body_.size(), std::size_t{20000});
    }
}

TEST(Ruvia, http1_parse_trailer_advertisement_does_not_establish_framing) {
    {
        const auto result_value = parse_http1_request_message("POST / HTTP/1.1\r\nHost: x\r\nTrailer: X-Checksum\r\n\r\n");
        EXPECT_TRUE(result_value.complete());
        EXPECT_TRUE(result_value.state_.body_plan().framing().kind() == http1_framing_kind::no_content);
        EXPECT_TRUE(result_value.state_.connection_plan().close_policy() == http1_close_policy::allow_reuse);
    }
    {
        const auto result_value = parse_http1_request_message("POST / HTTP/1.1\r\nHost: x\r\nTrailer: X-Checksum\r\nContent-Length: 0\r\n\r\n");
        EXPECT_TRUE(result_value.complete());
        EXPECT_EQ(require_known_length(result_value.state_.body_plan()).content_length(), std::size_t{0});
        EXPECT_TRUE(result_value.state_.connection_plan().close_policy() == http1_close_policy::allow_reuse);
    }
    {
        const auto result_value = parse_http1_request_message("POST / HTTP/1.1\r\nHost: x\r\nTrailer: X-Checksum\r\nContent-Length: 3\r\n\r\nabc");
        EXPECT_TRUE(result_value.complete());
        EXPECT_EQ(require_known_length(result_value.state_.body_plan()).content_length(), std::size_t{3});
        EXPECT_EQ(result_value.body_.size(), std::size_t{3});
        EXPECT_TRUE(result_value.state_.connection_plan().close_policy() == http1_close_policy::allow_reuse);
    }
    {
        const auto result_value = parse_http1_request_message("POST / HTTP/1.1\r\nHost: x\r\nTrailer: ,\r\n\r\n");
        EXPECT_TRUE(result_value.complete());
    }
    {
        const auto result_value = parse_http1_request_message(
            "POST / HTTP/1.1\r\nHost: x\r\nTrailer: X-Checksum\r\nTransfer-Encoding: "
            "chunked\r\n\r\n0\r\n\r\n");
        EXPECT_TRUE(result_value.complete());
        EXPECT_TRUE(result_value.state_.body_plan().framing().kind() == http1_framing_kind::chunked);
    }
}

TEST(Ruvia, http1_parse_transfer_coding_before_final_chunked) {
    const auto result_value = parse_http1_request_message(
        "POST / HTTP/1.1\r\nHost: x\r\n"
        "Transfer-Encoding: gzip, chunked\r\n\r\n"
        "3\r\nraw\r\n0\r\n\r\n");
    EXPECT_TRUE(result_value.complete());
    const auto& chunked = require_chunked(result_value.state_.body_plan());
    EXPECT_EQ(chunked.transfer_codings().size(), std::size_t{1});
    EXPECT_TRUE(chunked.transfer_codings()[0] == ruvia::http_content_coding::gzip);
}

TEST(Ruvia, http1_parse_transfer_encoding_ignores_empty_members_without_losing_framing) {
    for (const std::string_view fields : {"Transfer-Encoding: , , chunked, ,\r\n", "Transfer-Encoding: ,\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding:\r\n"}) {
        std::string wire = "POST / HTTP/1.1\r\nHost: x\r\n";
        wire.append(fields);
        wire.append("\r\n5\r\nhello\r\n0\r\n\r\n");
        const auto message_bytes = wire.size();
        wire.append("GET /next HTTP/1.1\r\nHost: x\r\n\r\n");
        const auto parsed = parse_http1_request_message(wire);
        EXPECT_TRUE(parsed.complete());
        if (parsed.complete()) {
            EXPECT_EQ(parsed.body_, std::string("hello"));
            EXPECT_EQ(*parsed.message_bytes_, message_bytes);
            EXPECT_TRUE(parsed.state_.body_plan().framing().kind() == http1_framing_kind::chunked);
        }
    }
    const auto unframed = parse_http1_request_message("POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: ,\r\n\r\n");
    EXPECT_TRUE(is_failure(unframed, http_parse_error::invalid_transfer_encoding));
    EXPECT_TRUE(unframed.state_.connection_plan().close_policy() == http1_close_policy::close_after_response);

    const auto conflict = parse_http1_request_message("POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: ,\r\nContent-Length: 0\r\n\r\n");
    EXPECT_TRUE(is_failure(conflict, http_parse_error::invalid_transfer_encoding));
    EXPECT_TRUE(conflict.state_.connection_plan().close_policy() == http1_close_policy::close_after_response);
}

TEST(Ruvia, http1_parse_transfer_codings_reset_across_requests) {
    http1_server_request_parser state;
    EXPECT_TRUE(state.parse("POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: gzip, chunked\r\n\r\n").holds<ruvia::decode_complete>());
    const auto& chunked = require_chunked(state.body_plan());
    EXPECT_EQ(chunked.transfer_codings().size(), std::size_t{1});
    (void)std::move(state).take_request();

    state.reset();
    EXPECT_TRUE(state.parse("GET / HTTP/1.1\r\nHost: x\r\n\r\n").holds<ruvia::decode_complete>());
    EXPECT_TRUE(state.body_plan().framing().kind() != http1_framing_kind::chunked);
    (void)std::move(state).take_request();
}

TEST(Ruvia, http1_parse_unsupported_version_rejected) {
    for (const auto wire : {"GET / HTTP/2.0\r\nHost: x\r\n\r\n", "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"}) {
        const auto result_value = parse_http1_request_message(wire);
        EXPECT_TRUE(is_failure(result_value, http_parse_error::unsupported_http_version));
    }
}

TEST(Ruvia, http1_parse_extension_method_preserves_case_sensitive_token) {
    const auto extension = parse_http1_request_message("PROPFIND /dav HTTP/1.1\r\nHost: x\r\n\r\n");
    EXPECT_TRUE(extension.complete());
    EXPECT_EQ(extension.state_.request().method(), std::string_view("PROPFIND"));
    EXPECT_TRUE(extension.state_.request().known_method() == http_known_method::unknown);
    EXPECT_EQ(extension.state_.request().path(), std::string_view("/dav"));

    const auto lowercase = parse_http1_request_message("get /case-sensitive HTTP/1.1\r\nHost: x\r\n\r\n");
    EXPECT_TRUE(lowercase.complete());
    EXPECT_EQ(lowercase.state_.request().method(), std::string_view("get"));
    EXPECT_TRUE(lowercase.state_.request().known_method() == http_known_method::unknown);
}

TEST(Ruvia, http1_parse_invalid_method_token_rejected) {
    const auto result_value = parse_http1_request_message("BAD(METHOD / HTTP/1.1\r\nHost: x\r\n\r\n");
    EXPECT_TRUE(is_failure(result_value, http_parse_error::invalid_request_line));
}

TEST(Ruvia, http1_parse_transfer_encoding_not_chunked_rejected) {
    // A non-chunked Transfer-Encoding leaves message framing undetermined.
    const auto result_value = parse_http1_request_message("POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: gzip\r\n\r\n");
    EXPECT_TRUE(is_failure(result_value, http_parse_error::invalid_transfer_encoding));
}

TEST(Ruvia, http1_request_unknown_transfer_coding_obeys_final_framing_precedence) {
    const auto unframed = parse_http1_request_message("POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: unknown\r\n\r\n");
    EXPECT_TRUE(is_failure(unframed, http_parse_error::invalid_transfer_encoding));
    EXPECT_TRUE(unframed.state_.connection_plan().close_policy() == http1_close_policy::close_after_response);

    const auto framed = parse_http1_request_message(
        "POST / HTTP/1.1\r\nHost: x\r\n"
        "Transfer-Encoding: unknown, chunked\r\n\r\n0\r\n\r\n");
    EXPECT_TRUE(is_failure(framed, http_parse_error::unsupported_transfer_encoding));
    EXPECT_TRUE(framed.state_.connection_plan().close_policy() == http1_close_policy::close_after_response);
}

// RFC 9112 section 7.2: content-only codings are not transfer codings.
TEST(Ruvia, http1_request_content_only_codings_are_unsupported_transfer_codings) {
    for (const std::string_view coding : {"br", "zstd", "identity"}) {
        std::string wire = "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: ";
        wire.append(coding);
        wire.append(", chunked\r\n\r\n0\r\n\r\n");
        EXPECT_TRUE(is_failure(parse_http1_request_message(wire), http_parse_error::unsupported_transfer_encoding));
    }
    const auto alias = parse_http1_request_message("POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: x-gzip, chunked\r\n\r\n3\r\nraw\r\n0\r\n\r\n");
    EXPECT_TRUE(alias.complete());
    EXPECT_TRUE(require_chunked(alias.state_.body_plan()).transfer_codings()[0] == ruvia::http_content_coding::gzip);
}

TEST(Ruvia, http1_parse_transfer_encoding_in_http10_rejected) {
    // Transfer-Encoding in HTTP/1.0 is faulty framing (RFC 9112 6.1).
    const auto result_value = parse_http1_request_message("POST / HTTP/1.0\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n");
    EXPECT_TRUE(is_failure(result_value, http_parse_error::invalid_transfer_encoding));
}

TEST(Ruvia, http1_parse_failure_preserves_accepted_http10_version) {
    // The request line is valid HTTP/1.0, but the target grammar is rejected
    // afterwards. The error response must retain HTTP/1.0 as its wire version.
    const auto invalid_target = parse_http1_request_message("GET * HTTP/1.0\r\n\r\n");
    EXPECT_TRUE(invalid_target.head_error_.has_value());
    EXPECT_TRUE(invalid_target.state_.connection_plan().protocol_version() == http_protocol_version::http10);
    EXPECT_TRUE(invalid_target.state_.connection_plan().close_policy() == http1_close_policy::close_after_response);

    // The same invariant applies to a framing rule checked after the version
    // line has already been accepted.
    const auto invalid_framing = parse_http1_request_message("POST / HTTP/1.0\r\nTransfer-Encoding: chunked\r\n\r\n");
    EXPECT_TRUE(invalid_framing.head_error_.has_value());
    EXPECT_TRUE(invalid_framing.state_.connection_plan().protocol_version() == http_protocol_version::http10);
    EXPECT_TRUE(invalid_framing.state_.connection_plan().close_policy() == http1_close_policy::close_after_response);
}

TEST(Ruvia, http1_parse_head_failures_close_persistent_connections) {
    // Each request would otherwise be reusable; the rejected head leaves its
    // message boundary unknown.
    for (const auto wire : {
             "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nTransfer-Encoding: chunked\r\n\r\n",
             "CONNECT a.example:443 HTTP/1.1\r\nHost: a.example:443\r\nContent-Length: 1\r\n\r\nx",
             "POST / HTTP/1.0\r\nConnection: keep-alive\r\nTransfer-Encoding: chunked\r\n\r\n",
             "POST / HTTP/1.1\r\nContent-Length: 1\r\n\r\nx",
         }) {
        const auto result_value = parse_http1_request_message(wire);
        EXPECT_TRUE(result_value.head_error_.has_value());
        EXPECT_TRUE(result_value.state_.connection_plan().close_policy() == http1_close_policy::close_after_response);
    }
    const auto http10 = parse_http1_request_message("POST / HTTP/1.0\r\nConnection: keep-alive\r\nTransfer-Encoding: chunked\r\n\r\n");
    EXPECT_TRUE(http10.state_.connection_plan().protocol_version() == http_protocol_version::http10);
}

TEST(Ruvia, http1_parse_absolute_uri_uses_target_authority) {
    // RFC 9112 section 3.2.2 requires an origin server to accept absolute-form,
    // ignore Host, and use the request-target authority. The parsed request must
    // expose one effective authority rather than preserve the conflicting field.
    const auto result_value = parse_http1_request_message("GET http://a.example/ HTTP/1.1\r\nHost: b.example\r\n\r\n");
    EXPECT_TRUE(result_value.complete());
    EXPECT_EQ(result_value.state_.request().target(), std::string_view("http://a.example/"));
    EXPECT_EQ(result_value.state_.request().scheme(), std::string_view("http"));
    EXPECT_EQ(result_value.state_.request().authority(), std::string_view("a.example"));
    EXPECT_TRUE(result_value.state_.request().target_form() == http_request_target_form::absolute);
    EXPECT_EQ(result_value.state_.request().path(), std::string_view("/"));
    EXPECT_EQ(result_value.state_.request().header("Host").value_or(std::string_view{}), std::string_view("a.example"));
    for (const auto& header : result_value.state_.request().headers()) {
        if (header.name() == "Host") {
            EXPECT_EQ(header.value(), std::string_view("a.example"));
        }
    }
}

TEST(Ruvia, http1_parse_absolute_uri_rejects_non_http_schemes_and_empty_authority) {
    // An origin server routes only http(s) resources. Any other scheme, or an
    // http(s) URI without a non-empty authority, is a 400 and never rewrites
    // Host to an empty value.
    for (const std::string_view message : {"GET ftp://archive.example/pub/file HTTP/1.1\r\nHost: x\r\n\r\n", "GET javascript:/features/safe HTTP/1.1\r\nHost: x\r\n\r\n", "GET x:/features/safe HTTP/1.1\r\nHost: x\r\n\r\n", "GET urn:example:animal:ferret:nose HTTP/1.1\r\nHost:\r\n\r\n", "GET file:///path HTTP/1.1\r\nHost:\r\n\r\n", "GET x:80 HTTP/1.1\r\nHost: x\r\n\r\n", "GET http:/path HTTP/1.1\r\nHost: x\r\n\r\n", "GET http:///path HTTP/1.1\r\nHost: x\r\n\r\n", "GET https://user@a.example/ HTTP/1.1\r\nHost: x\r\n\r\n"}) {
        EXPECT_TRUE(is_failure(parse_http1_request_message(message), http_parse_error::invalid_request_target));
    }

    const auto upper_case = parse_http1_request_message("GET HTTPS://a.example/p HTTP/1.1\r\nHost: x\r\n\r\n");
    EXPECT_TRUE(upper_case.complete());
    EXPECT_EQ(upper_case.state_.request().path(), std::string_view("/p"));
    EXPECT_EQ(upper_case.state_.request().header("Host").value_or(std::string_view{}), std::string_view("a.example"));
}

TEST(Ruvia, http1_parse_absolute_options_empty_path_is_server_wide) {
    const auto result_value = parse_http1_request_message(
        "OPTIONS http://api.example HTTP/1.1\r\n"
        "Host: stale.example\r\n\r\n");
    EXPECT_TRUE(result_value.complete());
    EXPECT_EQ(result_value.state_.request().path(), std::string_view("*"));
    EXPECT_TRUE(result_value.state_.request().query_string().empty());
    EXPECT_EQ(result_value.state_.request().header("Host").value_or(std::string_view{}), std::string_view("api.example"));
}

TEST(Ruvia, http1_parse_absolute_options_empty_path_with_query_normalizes_to_slash) {
    const auto result_value = parse_http1_request_message(
        "OPTIONS http://api.example?debug=true HTTP/1.1\r\n"
        "Host: stale.example\r\n\r\n");
    EXPECT_TRUE(result_value.complete());
    EXPECT_EQ(result_value.state_.request().path(), std::string_view("/"));
    EXPECT_EQ(result_value.state_.request().query_string(), std::string_view("debug=true"));
    EXPECT_EQ(result_value.state_.request().header("Host").value_or(std::string_view{}), std::string_view("api.example"));
}

TEST(Ruvia, http1_parse_options_content_type_presence_is_sender_obligation) {
    const auto missing_for_empty_content = parse_http1_request_message(
        "OPTIONS /diagnostics HTTP/1.1\r\n"
        "Host: example.com\r\n"
        "Content-Length: 0\r\n\r\n");
    EXPECT_TRUE(missing_for_empty_content.complete());
    EXPECT_EQ(require_known_length(missing_for_empty_content.state_.body_plan()).content_length(), std::size_t{0});
    EXPECT_TRUE(missing_for_empty_content.state_.connection_plan().close_policy() == http1_close_policy::allow_reuse);

    const auto missing_for_chunked_content = parse_http1_request_message(
        "OPTIONS /diagnostics HTTP/1.1\r\n"
        "Host: example.com\r\n"
        "Transfer-Encoding: chunked\r\n\r\n"
        "0\r\n\r\n");
    EXPECT_TRUE(missing_for_chunked_content.complete());
    EXPECT_TRUE(missing_for_chunked_content.state_.body_plan().framing().kind() == http1_framing_kind::chunked);
    EXPECT_TRUE(missing_for_chunked_content.state_.connection_plan().close_policy() == http1_close_policy::allow_reuse);

    const auto missing_for_nonempty_content = parse_http1_request_message(
        "OPTIONS /diagnostics HTTP/1.1\r\n"
        "Host: example.com\r\n"
        "Content-Length: 1\r\n\r\nx");
    EXPECT_TRUE(missing_for_nonempty_content.complete());
    EXPECT_EQ(require_known_length(missing_for_nonempty_content.state_.body_plan()).content_length(), std::size_t{1});
    EXPECT_EQ(missing_for_nonempty_content.body_.size(), std::size_t{1});

    const auto valid = parse_http1_request_message(
        "OPTIONS /diagnostics HTTP/1.1\r\n"
        "Host: example.com\r\n"
        "Content-Type: application/json; charset=utf-8\r\n"
        "Content-Length: 0\r\n\r\n");
    EXPECT_TRUE(valid.complete());

    const auto valid_chunked = parse_http1_request_message(
        "OPTIONS /diagnostics HTTP/1.1\r\n"
        "Host: example.com\r\n"
        "Content-Type: application/octet-stream\r\n"
        "Transfer-Encoding: chunked\r\n\r\n"
        "1\r\nx\r\n0\r\n\r\n");
    EXPECT_TRUE(valid_chunked.complete());

    const auto no_content = parse_http1_request_message(
        "OPTIONS /diagnostics HTTP/1.1\r\n"
        "Host: example.com\r\n\r\n");
    EXPECT_TRUE(no_content.complete());

    const auto extension_method = parse_http1_request_message(
        "options /diagnostics HTTP/1.1\r\n"
        "Host: example.com\r\n"
        "Content-Length: 0\r\n\r\n");
    EXPECT_TRUE(extension_method.complete());
}

TEST(Ruvia, http1_parse_opaque_content_type_preserves_body_and_pipeline_boundaries) {
    for (const std::string_view value : {"", "not a media type", "text/plain; charset=\"unfinished"}) {
        for (const bool chunked : {false, true}) {
            std::string wire = "POST /items HTTP/1.1\r\nHost: example.com\r\nContent-Type: ";
            wire.append(value);
            wire.append("\r\nX-After: kept\r\n");
            wire.append(chunked ? "Transfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n0\r\n\r\nNEXT" : "Content-Length: 3\r\n\r\nabcNEXT");
            const auto parsed = parse_http1_request_message(wire);
            EXPECT_TRUE(parsed.complete());
            if (!parsed.complete()) {
                continue;
            }
            const auto content_type = parsed.state_.request().header("Content-Type");
            EXPECT_TRUE(content_type.has_value());
            if (content_type) {
                EXPECT_EQ(*content_type, value);
            }
            EXPECT_TRUE(parsed.state_.request().header("X-After") == std::string_view("kept"));
            EXPECT_EQ(parsed.body_, "abc");
            EXPECT_EQ(std::string_view(wire).substr(*parsed.message_bytes_), "NEXT");
        }
    }
}

TEST(Ruvia, http1_parse_content_encoding_accepts_empty_list_members) {
    const auto accepted = parse_http1_request_message(
        "POST /items HTTP/1.1\r\n"
        "Host: example.com\r\n"
        "Content-Encoding: , gzip,,\r\n"
        "Content-Length: 0\r\n\r\n");
    EXPECT_TRUE(accepted.complete());
}

TEST(Ruvia, http1_parse_coding_metadata_preserves_body_and_rejects_decoder_fallback) {
    for (const std::string_view value : {"gzip;level=9", "bad coding", "gzip/deflate", "future-coding"}) {
        for (const bool chunked : {false, true}) {
            std::string wire = "POST /items HTTP/1.1\r\nHost: example.com\r\nContent-Encoding: ";
            wire.append(value);
            wire.append("\r\nContent-Encoding: identity\r\n");
            wire.append(chunked ? "Transfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n0\r\n\r\nNEXT" : "Content-Length: 3\r\n\r\nabcNEXT");
            const auto parsed = parse_http1_request_message(wire);
            EXPECT_TRUE(parsed.complete());
            if (!parsed.complete()) {
                continue;
            }
            EXPECT_EQ(parsed.body_, "abc");
            EXPECT_EQ(std::string_view(wire).substr(*parsed.message_bytes_), "NEXT");
            const auto coding = ruvia::parse_http_request_content_coding(parsed.state_.request());
            const bool unsupported = value == "future-coding";
            EXPECT_TRUE((coding.unsupported() != nullptr) == unsupported);
            EXPECT_TRUE((coding.invalid() != nullptr) == !unsupported);
            if (const auto* error = coding.invalid()) {
                EXPECT_TRUE(error->status() == ruvia::http_status::bad_request);
            }
            if (const auto* error = coding.unsupported()) {
                EXPECT_TRUE(error->status() == ruvia::http_status::unsupported_media_type);
            }
        }
    }
}

TEST(Ruvia, http1_parse_authority_uses_shared_uri_normalization) {
    // RFC 9110 section 4.2.3: an empty port is the scheme default, host is
    // case-insensitive, and percent-encoded unreserved octets normalize.
    const auto empty_port = parse_http1_request_message(
        "GET http://EXAMPLE.com:/path HTTP/1.1\r\n"
        "Host: example.com\r\n\r\n");
    EXPECT_TRUE(empty_port.complete());

    const auto encoded_host = parse_http1_request_message(
        "GET http://exa%6Dple.com/path HTTP/1.1\r\n"
        "Host: example.com:\r\n\r\n");
    EXPECT_TRUE(encoded_host.complete());

    const auto future_literal = parse_http1_request_message(
        "GET http://[v1.future]/path HTTP/1.1\r\n"
        "Host: [V1.FUTURE]:\r\n\r\n");
    EXPECT_TRUE(future_literal.complete());
}

TEST(Ruvia, http1_parse_connect_requires_authority_form) {
    {
        const auto result_value = parse_http1_request_message("CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n\r\n");
        EXPECT_TRUE(result_value.complete());
        EXPECT_EQ(result_value.state_.request().method(), std::string_view("CONNECT"));
        EXPECT_TRUE(result_value.state_.request().known_method() == http_known_method::connect);
        EXPECT_EQ(result_value.state_.request().target(), std::string_view("example.com:443"));
        EXPECT_TRUE(result_value.state_.request().scheme().empty());
        EXPECT_EQ(result_value.state_.request().authority(), std::string_view("example.com:443"));
        EXPECT_TRUE(result_value.state_.request().target_form() == http_request_target_form::authority);
        EXPECT_EQ(result_value.state_.request().path(), std::string_view("example.com:443"));
    }
    {
        const auto result_value = parse_http1_request_message("CONNECT / HTTP/1.1\r\nHost: example.com\r\n\r\n");
        EXPECT_TRUE(is_failure(result_value, http_parse_error::invalid_request_target));
    }
    {
        const auto result_value = parse_http1_request_message("CONNECT http://example.com:443 HTTP/1.1\r\nHost: example.com\r\n\r\n");
        EXPECT_TRUE(is_failure(result_value, http_parse_error::invalid_request_target));
    }
}

TEST(Ruvia, http1_parse_connect_uses_target_authority) {
    const auto result_value = parse_http1_request_message(
        "CONNECT tunnel.example:443 HTTP/1.1\r\n"
        "Host: decoy.example\r\n\r\n");

    EXPECT_TRUE(result_value.complete());
    EXPECT_EQ(result_value.state_.request().header("Host").value_or(std::string_view{}), std::string_view("tunnel.example:443"));
    for (const auto& header : result_value.state_.request().headers()) {
        if (header.name() == "Host") {
            EXPECT_EQ(header.value(), std::string_view("tunnel.example:443"));
        }
    }
}

TEST(Ruvia, http1_parse_connect_accepts_zero_length_only_and_trace_frames_content) {
    const auto rejects = [&](std::string_view request, http_parse_error error) {
        const auto result_value = parse_http1_request_message(request);
        EXPECT_TRUE(is_failure(result_value, error));
    };

    // RFC 9110 section 9.3.6 leaves CONNECT content without meaning, so any
    // nonzero or unknown-length CONNECT framing is ambiguous and rejected.
    for (const auto wire : {
             "TRACE /diagnostic HTTP/1.1\r\nHost: example.test\r\nContent-Length: 0\r\n\r\n",
             "CONNECT tunnel.example:443 HTTP/1.1\r\nHost: tunnel.example:443\r\nContent-Length: 0\r\n\r\n",
         }) {
        const auto accepted = parse_http1_request_message(wire);
        EXPECT_TRUE(accepted.complete());
        EXPECT_EQ(require_known_length(accepted.state_.body_plan()).content_length(), std::size_t{0});
        EXPECT_TRUE(accepted.body_.empty());
        EXPECT_TRUE(!accepted.state_.body_plan().framing().requires_consumption());
        EXPECT_TRUE(accepted.state_.connection_plan().close_policy() == http1_close_policy::allow_reuse);
        EXPECT_EQ(accepted.state_.connection_plan().tunnel_request(), accepted.state_.request().known_method() == http_known_method::connect);
        std::string with_following_bytes(wire);
        with_following_bytes.append("opaque");
        const auto boundary = parse_http1_request_message(with_following_bytes);
        EXPECT_TRUE(boundary.complete());
        if (boundary.complete()) {
            EXPECT_EQ(*boundary.message_bytes_, std::string_view(wire).size());
            EXPECT_EQ(boundary.head_bytes_, std::string_view(wire).size());
        }
    }
    rejects(
        "CONNECT tunnel.example:443 HTTP/1.1\r\n"
        "Host: tunnel.example:443\r\nContent-Length: 1\r\n\r\nx",
        http_parse_error::invalid_content_length);
    rejects(
        "CONNECT tunnel.example:443 HTTP/1.1\r\n"
        "Host: tunnel.example:443\r\nTransfer-Encoding: chunked\r\n\r\n"
        "0\r\n\r\n",
        http_parse_error::invalid_transfer_encoding);

    // RFC 9110 section 9.3.8 forbids only sending TRACE content; its framing is
    // unambiguous, so the content is framed and consumed like any other.
    const auto trace_length = parse_http1_request_message(
        "TRACE /diagnostic HTTP/1.1\r\n"
        "Host: example.test\r\nContent-Length: 4\r\n\r\nbody");
    EXPECT_TRUE(trace_length.complete());
    EXPECT_EQ(require_known_length(trace_length.state_.body_plan()).content_length(), std::size_t{4});
    EXPECT_EQ(trace_length.body_, "body");
    const auto trace_chunked = parse_http1_request_message(
        "TRACE /diagnostic HTTP/1.1\r\n"
        "Host: example.test\r\nTransfer-Encoding: chunked\r\n\r\n"
        "4\r\nbody\r\n0\r\n\r\n");
    EXPECT_TRUE(trace_chunked.complete());
    EXPECT_EQ(trace_chunked.body_, "body");

    // Unframed bytes following a CONNECT head are not request content. The
    // whole-message parser returns the exact head boundary so a tunnel owner
    // can retain those bytes for its post-response state transition.
    constexpr std::string_view connect_head =
        "CONNECT tunnel.example:443 HTTP/1.1\r\n"
        "Host: tunnel.example:443\r\n\r\n";
    std::string early_tunnel_bytes(connect_head);
    early_tunnel_bytes += "opaque";
    const auto parsed_value = parse_http1_request_message(early_tunnel_bytes);
    EXPECT_TRUE(parsed_value.complete());
    if (parsed_value.complete()) {
        EXPECT_TRUE(parsed_value.state_.body_plan().framing().kind() == http1_framing_kind::no_content);
        EXPECT_EQ(parsed_value.head_bytes_, connect_head.size());
        EXPECT_EQ(*parsed_value.message_bytes_, connect_head.size());
    }
}

TEST(Ruvia, http1_parse_http10_without_host_allowed) {
    // HTTP/1.0 does not require a Host header.
    const auto result_value = parse_http1_request_message("GET / HTTP/1.0\r\n\r\n");
    EXPECT_TRUE(result_value.complete());
    EXPECT_EQ(result_value.state_.request().method(), std::string_view("GET"));
    EXPECT_TRUE(result_value.state_.request().known_method() == http_known_method::get);
    EXPECT_TRUE(result_value.state_.request().protocol_version() == http_protocol_version::http10);
}

TEST(Ruvia, http1_parse_http10_ignores_upgrade_field_semantics) {
    const auto result_value = parse_http1_request_message(
        "GET / HTTP/1.0\r\n"
        "Connection: Upgrade\r\n"
        "Upgrade: websocket/\r\n\r\n");

    EXPECT_TRUE(result_value.complete());
    EXPECT_TRUE(result_value.state_.request().protocol_version() == http_protocol_version::http10);
    EXPECT_EQ(result_value.state_.request().header("Upgrade"), std::optional<std::string_view>("websocket/"));
}

TEST(Ruvia, http1_parse_non_numeric_content_length_rejected) {
    const auto result_value = parse_http1_request_message("POST / HTTP/1.1\r\nHost: x\r\nContent-Length: abc\r\n\r\n");
    EXPECT_TRUE(is_failure(result_value, http_parse_error::invalid_content_length));
}

TEST(Ruvia, http1_parse_many_headers_within_byte_budget_accepted) {
    constexpr std::string_view next_wire = "GET /next HTTP/1.1\r\nHost: next.example\r\n\r\n";
    const auto head = make_many_headers_request_head();
    const std::string wire = head + "hello" + std::string(next_wire);
    const auto head_only = parse_http1_request_message(head);
    EXPECT_TRUE(head_only.need_body());
    EXPECT_TRUE(!head_only.complete());
    verify_many_headers_request_head(head_only, head.size());

    const auto result_value = parse_http1_request_message(wire);
    EXPECT_TRUE(result_value.complete());
    verify_many_headers_request_head(result_value, head.size());
    if (!result_value.complete()) {
        return;
    }
    EXPECT_EQ(result_value.body_, std::string_view("hello"));
    EXPECT_EQ(*result_value.message_bytes_, head.size() + 5);
    const auto remaining = std::string_view(wire).substr(*result_value.message_bytes_);
    EXPECT_EQ(remaining, next_wire);
    const auto next = parse_http1_request_message(remaining);
    EXPECT_TRUE(next.complete());
    EXPECT_EQ(next.state_.request().path(), std::string_view("/next"));
    EXPECT_EQ(next.state_.request().header("Host").value_or("missing"), std::string_view("next.example"));
    EXPECT_EQ(next.message_bytes_.value_or(0), next_wire.size());
}

TEST(Ruvia, http1_parse_chunk_size_overflow_rejected) {
    const auto result_value = parse_http1_request_message(
        "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n"
        "10000000000000000\r\nx\r\n0\r\n\r\n");  // 2^64 chunk size overflows
    EXPECT_TRUE(result_value.head_ready());
    EXPECT_TRUE(!result_value.complete());
    EXPECT_TRUE(result_value.chunk_error_ == http1_chunk_decode_error::invalid_framing);
}

TEST(Ruvia, http1_parse_invalid_chunk_size_rejected) {
    const auto result_value = parse_http1_request_message("POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\nZZ\r\nx\r\n0\r\n\r\n");
    EXPECT_TRUE(result_value.head_ready());
    EXPECT_TRUE(!result_value.complete());
    EXPECT_TRUE(result_value.chunk_error_ == http1_chunk_decode_error::invalid_framing);
}

TEST(Ruvia, http1_server_head_ready_is_distinct_from_message_ready) {
    http1_server_request_parser head;
    constexpr std::string_view request = "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\nhello";

    const auto request_head = head.parse(request);
    EXPECT_TRUE(request_head.holds<ruvia::decode_complete>());
    if (request_head.holds<ruvia::decode_complete>()) {
        EXPECT_EQ(request_head.consumed_bytes(), request.size() - std::string_view("hello").size());
    }
    EXPECT_EQ(head.request().method(), std::string_view("POST"));
    EXPECT_TRUE(head.request().known_method() == http_known_method::post);

    const auto message = parse_http1_request_message(request);
    EXPECT_TRUE(message.complete());
    if (message.complete()) {
        EXPECT_EQ(*message.message_bytes_, request.size());
        EXPECT_EQ(message.body_, std::string_view("hello"));
    }

    const auto body_pending = parse_http1_request_message(request.substr(0, request.size() - 1));
    EXPECT_TRUE(body_pending.need_body());
    EXPECT_TRUE(!body_pending.complete());
    const auto& pending_framing = body_pending.state_.body_plan().framing();
    const bool pending_length = pending_framing.kind() == http1_framing_kind::known_length;
    EXPECT_TRUE(body_pending.head_ready());
    EXPECT_TRUE(pending_length);
    if (body_pending.head_ready() && pending_length) {
        EXPECT_EQ(body_pending.head_bytes_ + pending_framing.content_length(), request.size());
    }
}

TEST(Ruvia, http1_parse_ignores_bounded_empty_lines_before_request_line) {
    // RFC 9112 section 2.2: a server SHOULD ignore at least one empty line
    // received before the request-line.
    for (const std::string_view request : {
             std::string_view("\r\nGET /a HTTP/1.1\r\nHost: x\r\n\r\n"),
             std::string_view("\r\n\r\nGET /a HTTP/1.1\r\nHost: x\r\n\r\n"),
         }) {
        const auto result_value = parse_http1_request_message(request);
        EXPECT_TRUE(result_value.complete());
        if (result_value.complete()) {
            EXPECT_EQ(*result_value.message_bytes_, request.size());
        }
        EXPECT_EQ(result_value.state_.request().method(), std::string_view("GET"));
        EXPECT_EQ(result_value.state_.request().path(), std::string_view("/a"));
    }

    for (const std::string_view partial : {std::string_view("\r\n"), std::string_view("\r\n\r"), std::string_view("\r\n\r\n"), std::string_view("\r\nGET / HTTP/1.1\r\n")}) {
        http1_server_request_parser head;
        EXPECT_TRUE(head.parse(partial).holds<ruvia::decode_need_input>());
    }

    // A bare CR is not an empty line.
    EXPECT_TRUE(is_failure(parse_http1_request_message("\rGET / HTTP/1.1\r\nHost: x\r\n\r\n"), http_parse_error::invalid_request_line));

    // Ignored lines count toward the head limit.
    std::string flood;
    while (flood.size() < ruvia::max_http_header_bytes) {
        flood.append("\r\n");
    }
    flood.append("GET / HTTP/1.1\r\nHost: x\r\n\r\n");
    EXPECT_TRUE(is_failure(parse_http1_request_message(flood), http_parse_error::header_too_large));
}

TEST(Ruvia, http1_parse_message_ignores_empty_line_after_pipelined_body) {
    constexpr std::string_view first_message =
        "POST /first HTTP/1.1\r\nHost: example.com\r\n"
        "Content-Length: 5\r\n\r\nhello";
    constexpr std::string_view second_message = "\r\nGET /next HTTP/1.1\r\nHost: example.com\r\n\r\n";
    const std::string pipeline = std::string(first_message) + std::string(second_message);

    const auto first_result = parse_http1_request_message(pipeline);
    EXPECT_TRUE(first_result.complete());
    if (!first_result.complete()) {
        return;
    }
    const auto first_header_bytes = first_result.head_bytes_;
    const auto first_message_bytes = *first_result.message_bytes_;
    EXPECT_EQ(std::string_view(pipeline).substr(first_header_bytes, first_message_bytes - first_header_bytes), std::string_view("hello"));
    EXPECT_EQ(first_message_bytes, first_message.size());

    const auto second_result = parse_http1_request_message(std::string_view(pipeline).substr(first_message_bytes));
    EXPECT_TRUE(second_result.complete());
    if (second_result.complete()) {
        EXPECT_EQ(second_result.state_.request().path(), std::string_view("/next"));
        EXPECT_EQ(*second_result.message_bytes_, second_message.size());
    }
}

TEST(Ruvia, http1_response_coding_folds_all_accept_encoding_field_lines) {
    const auto parsed_value = parse_http1_request_message(
        "GET / HTTP/1.1\r\nHost: x\r\n"
        "Accept-Encoding: identity;q=0, gzip;q=0.2\r\n"
        "Accept-Encoding: br;q=0.8\r\n\r\n");
    EXPECT_TRUE(parsed_value.complete());
    const auto response_coding = ruvia::http_response_coding_selection_for(parsed_value.state_.request());
    EXPECT_TRUE(response_coding.acceptable());
    EXPECT_TRUE(response_coding.coding() == ruvia::http_content_coding::brotli);
}

TEST(Ruvia, http1_response_coding_rejects_when_every_coding_is_forbidden) {
    const auto parsed_value = parse_http1_request_message(
        "GET / HTTP/1.1\r\nHost: x\r\n"
        "Accept-Encoding: identity;q=0, gzip;q=0, br;q=0, zstd;q=0\r\n\r\n");
    EXPECT_TRUE(parsed_value.complete());
    const auto response_coding = ruvia::http_response_coding_selection_for(parsed_value.state_.request());
    EXPECT_TRUE(!response_coding.acceptable());
}

TEST(Ruvia, http1_parse_header_block_too_large_rejected) {
    // A header section that reaches the byte cap without terminating is a DoS
    // guard (max_http_header_bytes is 64 KiB).
    std::string request = "GET / HTTP/1.1\r\nX-Big: ";
    request += std::string(64 * 1024, 'a');  // pushes past the cap, no blank line
    const auto result_value = parse_http1_request_message(request);
    EXPECT_TRUE(is_failure(result_value, http_parse_error::header_too_large));
}

TEST(Ruvia, http1_parse_caps_header_field_count) {
    // max_http_header_fields bounds a head far below the byte cap's ~16 K
    // smallest field lines; both the wire parser and make_http_request
    // answer one field past it with 431.
    for (const std::size_t excess : {std::size_t{0}, std::size_t{1}}) {
        const auto field_count = ruvia::max_http_header_fields + excess;
        std::string request = "GET / HTTP/1.1\r\nHost: x\r\n";
        std::vector<ruvia::http_header_view> fields{{"Host", "x"}};
        for (std::size_t index = 1; index < field_count; ++index) {
            request.append("X:a\r\n");
            fields.emplace_back("X", "a");
        }
        request.append("\r\n");
        const auto result_value = parse_http1_request_message(request);
        bool constructed_rejected = false;
        try {
            const auto constructed = ruvia::make_http_request("GET", "/", fields, {});
            EXPECT_EQ(constructed.headers().size(), field_count);
        } catch (const ruvia::http_protocol_error& error) {
            constructed_rejected = error.status() == ruvia::http_status::request_header_fields_too_large;
        }
        if (excess == 0) {
            EXPECT_TRUE(result_value.complete());
            EXPECT_EQ(result_value.state_.request().headers().size(), field_count);
            EXPECT_TRUE(!constructed_rejected);
        } else {
            EXPECT_TRUE(is_failure(result_value, http_parse_error::header_too_large));
            EXPECT_TRUE(constructed_rejected);
        }
    }
}

TEST(Ruvia, http1_parse_request_target_reaching_head_cap_is_uri_too_long) {
    // The cap hit inside the request-target is 414, not 431 (RFC 9112 section 3).
    std::string request = "\r\nGET /";
    request += std::string(ruvia::max_http_header_bytes, 'a');
    EXPECT_TRUE(is_failure(parse_http1_request_message(request), http_parse_error::uri_too_long));
    EXPECT_EQ(make_http_protocol_error(http_parse_error::uri_too_long).status(), ruvia::http_status::uri_too_long);

    // A long method token or a capped request-line version stays a head-size failure.
    EXPECT_TRUE(is_failure(parse_http1_request_message(std::string(ruvia::max_http_header_bytes, 'G')), http_parse_error::header_too_large));
    EXPECT_TRUE(is_failure(parse_http1_request_message("GET / " + std::string(ruvia::max_http_header_bytes, 'H')), http_parse_error::header_too_large));
}

TEST(Ruvia, http1_parse_invalid_request_target_rejected) {
    // An origin-form target must begin with '/'; a bare word is not a valid
    // request target for GET.
    const auto result_value = parse_http1_request_message("GET foobar HTTP/1.1\r\nHost: x\r\n\r\n");
    EXPECT_TRUE(is_failure(result_value, http_parse_error::invalid_request_target));
}

TEST(Ruvia, http1_parse_te_trailers_tolerates_ows) {
    for (const std::string_view value : {"   trailers  ", "trailers , TRAILERS"}) {
        std::string wire = "GET / HTTP/1.1\r\nHost: x\r\nConnection: TE\r\nTE:";
        wire.append(value);
        wire.append("\r\n\r\n");
        const auto parsed = parse_http1_request_message(wire);
        EXPECT_TRUE(parsed.complete());
    }
}

TEST(Ruvia, http1_parse_cors_metadata_preserves_body_and_pipeline_boundary) {
    for (const auto& [name, value] : {std::pair<std::string_view, std::string_view>{"Origin", "https://app.example/path"}, {"Access-Control-Request-Method", "POST GET"}, {"Access-Control-Request-Headers", "x good, bad name"}}) {
        std::string wire = "POST /first HTTP/1.1\r\nHost: x\r\nContent-Length: 3\r\n";
        wire.append(name).append(": ").append(value).append("\r\n\r\nabc");
        const auto message_bytes = wire.size();
        wire.append("GET /next HTTP/1.1\r\nHost: x\r\n\r\n");
        const auto first = parse_http1_request_message(wire);
        EXPECT_TRUE(first.complete());
        if (!first.complete()) {
            continue;
        }
        EXPECT_EQ(first.state_.request().header(name).value_or(""), value);
        EXPECT_EQ(first.body_, "abc");
        EXPECT_EQ(*first.message_bytes_, message_bytes);
        const auto next = parse_http1_request_message(std::string_view(wire).substr(*first.message_bytes_));
        EXPECT_TRUE(next.complete());
        EXPECT_EQ(next.state_.request().path(), "/next");
    }
}

TEST(Ruvia, http1_parse_head_resumes_leading_empty_lines_and_request_line_across_segments) {
    constexpr std::string_view request = "\r\n\r\n\r\nGET /seg HTTP/1.1\r\nHost: x\r\n\r\n";
    for (const std::size_t segment : {std::size_t{1}, std::size_t{2}, std::size_t{5}}) {
        http1_server_request_parser state;
        std::size_t delivered = 0;
        std::size_t header_bytes = 0;
        while (delivered < request.size()) {
            delivered = std::min(request.size(), delivered + segment);
            const auto head = state.parse(request.substr(0, delivered));
            EXPECT_TRUE(!head.holds<ruvia::http1_server_request_parse_failure>());
            if (delivered < request.size()) {
                EXPECT_TRUE(head.holds<ruvia::decode_need_input>());
            }
            if (!head.holds<ruvia::decode_need_input>()) {
                header_bytes = head.consumed_bytes();
                break;
            }
        }
        EXPECT_TRUE(state.state() == ruvia::decoder_state::finished);
        if (state.state() == ruvia::decoder_state::finished) {
            EXPECT_EQ(header_bytes, request.size());
        }
        EXPECT_EQ(state.request().path(), std::string_view("/seg"));
    }
}

TEST(Ruvia, http1_parse_head_rejects_bare_lf_before_request_line) {
    for (const std::string_view prefix : {std::string_view{}, std::string_view("\r\n\r\n")}) {
        std::string wire(prefix);
        wire.append("\nGET / HTTP/1.1\r\nHost: x\r\n\r\n");
        http1_server_request_parser whole;
        const auto head = whole.parse(wire);
        EXPECT_TRUE(is_failure(head, http_parse_error::invalid_request_line));
        EXPECT_EQ(head.consumed_bytes(), 0U);
        EXPECT_EQ(whole.connection_plan().close_policy(), http1_close_policy::close_after_response);

        http1_server_request_parser incremental;
        for (std::size_t size = 1; size <= prefix.size(); ++size) {
            ASSERT_TRUE(incremental.parse(std::string_view(wire).substr(0, size)).holds<ruvia::decode_need_input>());
        }
        EXPECT_TRUE(is_failure(incremental.parse(std::string_view(wire).substr(0, prefix.size() + 1)), http_parse_error::invalid_request_line));
    }
}

TEST(Ruvia, http1_parse_head_classifies_request_line_before_the_head_completes) {
    // TLS ClientHello prefix and other non-token first bytes fail at once.
    for (const std::string_view wire : {std::string_view("\x16\x03\x01\x00\xa5\x01", 6), std::string_view("\r\rGET"), std::string_view("\nGET / NOT-HTTP\r\nHost: x\r\n"), std::string_view("GET / HTTP/1.1 extra\r\n")}) {
        http1_server_request_parser state;
        const auto head = state.parse(wire);
        const auto* failure = head.get_if<ruvia::http1_server_request_parse_failure>();
        EXPECT_TRUE(failure != nullptr);
        if (failure != nullptr) {
            EXPECT_TRUE(is_request_line_error(failure->error()));
        }
    }
    EXPECT_TRUE(ruvia::should_drop_invalid_cleartext_http1_input(std::string_view("\x16\x03\x01\x00\xa5\x01", 6), http_parse_error::invalid_request_line));
    EXPECT_TRUE(ruvia::should_drop_invalid_cleartext_http1_input("\r\nGET / NOT-HTTP\r\nHost: x\r\n", http_parse_error::invalid_request_line));
    EXPECT_TRUE(!ruvia::should_drop_invalid_cleartext_http1_input("GET / HTTP/9.0\r\n", http_parse_error::unsupported_http_version));
    // A line naming an HTTP/ version anywhere is HTTP and gets a 400; a line
    // without one, separator or not, is not.
    EXPECT_TRUE(!ruvia::should_drop_invalid_cleartext_http1_input("GET / HTTP/1.1 extra\r\n", http_parse_error::invalid_request_line));
    EXPECT_TRUE(ruvia::should_drop_invalid_cleartext_http1_input("SSH-2.0-OpenSSH_9.6\r\n", http_parse_error::invalid_request_line));
    // A bare LF inside the request-line is invalid, but the HTTP/ version after
    // it still identifies an HTTP peer.
    EXPECT_TRUE(!ruvia::should_drop_invalid_cleartext_http1_input("GET /\nHTTP/1.1\r\nHost: x\r\n\r\n", http_parse_error::invalid_request_line));
    // RFC 9112 sections 2.2 and 3: an invalid request-line that still names an
    // HTTP version earns a 400, whatever its first byte or version case.
    for (const std::string_view http_like : {" GET /hello HTTP/1.1\r\nHost: x\r\n\r\n", "GET /hello http/1.1\r\nHost: x\r\n\r\n", "GET /hello FOO/1.1\r\nHost: x\r\n\r\n", " GET /hello HTTP/1.1"}) {
        http1_server_request_parser state;
        const auto head = state.parse(http_like);
        const auto* failure = head.get_if<ruvia::http1_server_request_parse_failure>();
        EXPECT_TRUE(failure != nullptr);
        if (failure != nullptr) {
            EXPECT_TRUE(is_request_line_error(failure->error()));
        }
        EXPECT_TRUE(!ruvia::should_drop_invalid_cleartext_http1_input(http_like, http_parse_error::invalid_request_line));
    }

    {
        http1_server_request_parser state;
        EXPECT_TRUE(is_failure(state.parse("GET / HTTP/9.0\r\nHost: x\r\n"), http_parse_error::unsupported_http_version));
    }
    // A valid request-line waits for the rest of the head; an incomplete line
    // is not classified yet.
    for (const std::string_view partial : {std::string_view("G"), std::string_view("GET / HTTP/1.1"), std::string_view("GET / HTTP/1.1\r"), std::string_view("GET / HTTP/1.1\r\nHost: x\r\n"), std::string_view("\r\n\r")}) {
        http1_server_request_parser state;
        EXPECT_TRUE(state.parse(partial).holds<ruvia::decode_need_input>());
    }
}

TEST(Ruvia, http1_parse_head_rejects_bare_lf_in_field_section_before_the_head_completes) {
    // RFC 9112 section 2.2: a bare LF that is not recognized as a line
    // terminator makes the head invalid; it can never be completed by CRLFCRLF.
    for (const std::string_view wire : {std::string_view("GET / HTTP/1.1\r\nHost: a\n\r\n"), std::string_view("GET / HTTP/1.1\r\nHost: a\r\nX: b\n")}) {
        http1_server_request_parser whole;
        EXPECT_TRUE(is_failure(whole.parse(wire), http_parse_error::invalid_header));

        std::size_t bare_line_feed = 0;
        for (std::size_t index = 1; index < wire.size(); ++index) {
            if (wire[index] == '\n' && wire[index - 1] != '\r') {
                bare_line_feed = index;
                break;
            }
        }
        http1_server_request_parser incremental;
        std::optional<http_parse_error> incremental_error;
        for (std::size_t size = 1; size <= wire.size(); ++size) {
            const auto head = incremental.parse(wire.substr(0, size));
            if (const auto* failure = head.get_if<ruvia::http1_server_request_parse_failure>()) {
                incremental_error = failure->error();
                EXPECT_EQ(size, bare_line_feed + 1);
                break;
            }
            if (!head.holds<ruvia::decode_need_input>()) {
                break;
            }
        }
        EXPECT_TRUE(is_failure(incremental_error, http_parse_error::invalid_header));
    }
}

TEST(Ruvia, http1_parse_message_classifies_cleartext_request_line_failures) {
    constexpr std::string_view invalid_request_line = "GET / NOT-HTTP\r\n\r\n";
    const auto parsed_line = parse_http1_request_message(invalid_request_line);
    const auto& line_failure = parsed_line.head_error_;
    EXPECT_TRUE(line_failure.has_value());
    if (line_failure) {
        EXPECT_TRUE(is_request_line_error(*line_failure));
        EXPECT_TRUE(ruvia::should_drop_invalid_cleartext_http1_input(invalid_request_line, *line_failure));
    }

    const auto malformed_header = parse_http1_request_message("GET / HTTP/1.1\r\nBad Header\r\n\r\n");
    const auto& message_failure = malformed_header.head_error_;
    EXPECT_TRUE(message_failure.has_value());
    if (message_failure) {
        EXPECT_TRUE(!is_request_line_error(*message_failure));
        EXPECT_TRUE(!ruvia::should_drop_invalid_cleartext_http1_input("GET / HTTP/1.1\r\nBad Header\r\n\r\n", *message_failure));
    }
}

TEST(Ruvia, http1_request_body_plan_has_one_framing_truth) {
    const auto none_message = parse_http1_request_message("GET / HTTP/1.1\r\nHost: x\r\n\r\n");
    const auto& none = none_message.state_.body_plan();
    EXPECT_TRUE(none.framing().kind() == http1_framing_kind::no_content);
    EXPECT_TRUE(!none.framing().requires_consumption());

    const auto empty_length_message = parse_http1_request_message(
        "POST / HTTP/1.1\r\nHost: x\r\n"
        "Expect: 100-continue\r\nContent-Length: 0\r\n\r\n");
    const auto& empty_length = empty_length_message.state_.body_plan();
    EXPECT_TRUE(empty_length.framing().kind() == http1_framing_kind::known_length);
    EXPECT_EQ(empty_length.framing().content_length(), std::size_t{0});
    EXPECT_TRUE(!empty_length.framing().requires_consumption());
    EXPECT_TRUE(empty_length.expectations().has_continue());
    const auto empty_expectation_plan = empty_length.expectation_plan(http_unsupported_expectation_policy::reject);
    EXPECT_TRUE(empty_expectation_plan == ruvia::http_server_expectation_plan::no_action);

    const auto compressed_chunked_message = parse_http1_request_message(
        "POST / HTTP/1.1\r\nHost: x\r\n"
        "Expect: 100-continue\r\n"
        "Transfer-Encoding: gzip, chunked\r\n\r\n0\r\n\r\n");
    const auto& compressed_chunked = compressed_chunked_message.state_.body_plan();
    EXPECT_TRUE(compressed_chunked.framing().kind() == http1_framing_kind::chunked);
    EXPECT_TRUE(compressed_chunked.framing().requires_consumption());
    const auto compressed_expectation_plan = compressed_chunked.expectation_plan(http_unsupported_expectation_policy::reject);
    EXPECT_TRUE(compressed_expectation_plan == ruvia::http_server_expectation_plan::send_continue);
    EXPECT_EQ(compressed_chunked.framing().transfer_codings().size(), std::size_t{1});
}

TEST(Ruvia, http10_ignores_continue_without_changing_request_body_framing) {
    const auto message = parse_http1_request_message(
        "POST / HTTP/1.0\r\nHost: x\r\n"
        "Expect: 100-Continue\r\nContent-Length: 4\r\n\r\nbody");
    const auto& body = message.state_.body_plan();
    EXPECT_EQ(body.framing().kind(), http1_framing_kind::known_length);
    EXPECT_EQ(body.framing().content_length(), 4U);
    EXPECT_FALSE(body.expectations().has_continue());
    EXPECT_EQ(body.expectation_plan(http_unsupported_expectation_policy::reject), ruvia::http_server_expectation_plan::no_action);
}

TEST(Ruvia, http_authority_host_public_parse_preserves_ip_literal_brackets) {
    EXPECT_EQ(ruvia::parse_http_authority_host("[::1]:8080").value(), std::string_view("[::1]"));
    EXPECT_EQ(ruvia::parse_http_authority_host("example.test:443").value(), std::string_view("example.test"));
    EXPECT_TRUE(!ruvia::parse_http_authority_host("user@example.test"));
    EXPECT_TRUE(ruvia::is_valid_http_ipv4_literal("127.0.0.1"));
    EXPECT_TRUE(!ruvia::is_valid_http_ipv4_literal("999.0.0.1"));
    EXPECT_TRUE(ruvia::is_valid_http_ipv6_literal("::1"));
    EXPECT_TRUE(!ruvia::is_valid_http_ipv6_literal("not-an-ip"));
}

TEST(Ruvia, http_authority_host_public_parse_distinguishes_empty_host_from_invalid_authority) {
    const auto empty_host = ruvia::parse_http_authority_host("");
    EXPECT_TRUE(empty_host.has_value());
    if (empty_host) {
        EXPECT_TRUE(empty_host->empty());
    }

    EXPECT_TRUE(!ruvia::parse_http_authority(""));
    EXPECT_TRUE(!ruvia::is_valid_http_connect_authority(""));
    EXPECT_TRUE(!ruvia::is_valid_http_connect_authority(":443"));
    for (const std::string_view invalid : {":", ":80", "user@example.test", " ", "[::1", "example.test:65536", "example.test:-1"}) {
        EXPECT_TRUE(!ruvia::parse_http_authority_host(invalid));
    }
}

TEST(Ruvia, http_ip_literal_validation_preserves_compression_and_tail_bounds) {
    for (const auto valid : {"::", "1::", "::1", "1:2:3:4:5:6:7:8", "1:2:3:4:5:6:7::", "1::2:3:4:5:6:7", "::ffff:192.0.2.1", "1:2:3:4:5:6:192.0.2.1"}) {
        EXPECT_TRUE(ruvia::is_valid_http_ipv6_literal(valid));
    }
    for (const auto invalid : {"", ":", ":::1", "1:::2", "1::2::3", "1:2:3:4:5:6:7", "1:2:3:4:5:6:7:8:9", "1:2:3:4:5:6:7:8::", "1:2:3:4:5:6::7:8", "1:2:3:4:5:6:7:192.0.2.1", "1:2:3:4:5::6:192.0.2.1", "::ffff:192.00.2.1", "::ffff:192.0.2.256", "::ffff:192.0.2.1:", "::ffff:192.0.2", "::ffff:192.0.2.1suffix", "12345::", "::1%zone", "[::1]"}) {
        EXPECT_TRUE(!ruvia::is_valid_http_ipv6_literal(invalid));
    }
    for (const auto invalid : {"", "1.2.3", "1.2.3.4.5", "01.2.3.4", "1.2.3.256", "1.2.3.4suffix"}) {
        EXPECT_TRUE(!ruvia::is_valid_http_ipv4_literal(invalid));
    }
    EXPECT_TRUE(ruvia::is_valid_http_ipv4_literal("0.0.0.0"));
    EXPECT_TRUE(ruvia::is_valid_http_ipv4_literal("255.255.255.255"));
}

TEST(Ruvia, http1_request_parser_honors_proxy_preserve_utf8_target_policy) {
    constexpr std::string_view utf8_target = "/\xE6\x96\x87\xE6\xA1\xA3/[v1]?k=\xE5\x80\xBC|2";
    EXPECT_FALSE(ruvia::is_valid_http_origin_form_target(utf8_target));
    EXPECT_TRUE(ruvia::is_valid_http_origin_form_target(utf8_target, ruvia::http_request_target_policy::proxy_preserve_utf8));
    EXPECT_FALSE(ruvia::parse_http_request_target(http_known_method::get, utf8_target).has_value());
    const auto parsed_target = ruvia::parse_http_request_target(http_known_method::get, utf8_target, ruvia::http_request_target_policy::proxy_preserve_utf8);
    ASSERT_TRUE(parsed_target.has_value());
    EXPECT_EQ(parsed_target->path_, "/\xE6\x96\x87\xE6\xA1\xA3/[v1]");
    EXPECT_EQ(parsed_target->query_, "k=\xE5\x80\xBC|2");

    const std::string origin_wire = std::string("GET ") + std::string(utf8_target) + " HTTP/1.1\r\nHost: example.test\r\n\r\n";
    const std::string absolute_wire = std::string("GET https://example.test") + std::string(utf8_target) + " HTTP/1.1\r\nHost: example.test\r\n\r\n";

    http1_server_request_parser strict_parser;
    EXPECT_TRUE(is_failure(strict_parser.parse(origin_wire), http_parse_error::invalid_request_target));

    EXPECT_THROW((void)http1_server_request_parser({.request_target_policy_ = static_cast<ruvia::http_request_target_policy>(99)}), std::invalid_argument);

    http1_server_request_parser proxy_parser({.request_target_policy_ = ruvia::http_request_target_policy::proxy_preserve_utf8});
    ASSERT_TRUE(proxy_parser.parse(origin_wire).holds<ruvia::decode_complete>());
    EXPECT_EQ(proxy_parser.request().path(), "/\xE6\x96\x87\xE6\xA1\xA3/[v1]");
    EXPECT_EQ(proxy_parser.request().query_string(), "k=\xE5\x80\xBC|2");

    // reset() preserves the configured target policy across keep-alive requests.
    proxy_parser.reset();
    ASSERT_TRUE(proxy_parser.parse(absolute_wire).holds<ruvia::decode_complete>());
    EXPECT_EQ(proxy_parser.request().target_form(), http_request_target_form::absolute);
    EXPECT_EQ(proxy_parser.request().path(), "/\xE6\x96\x87\xE6\xA1\xA3/[v1]");
    EXPECT_EQ(proxy_parser.request().query_string(), "k=\xE5\x80\xBC|2");

    for (const std::string_view bad_target : {"/a\\b", "/a#frag", "/%ZZ", "/%00", "/\x80", "/\xE2\x82"}) {
        proxy_parser.reset();
        const std::string wire = std::string("GET ") + std::string(bad_target) + " HTTP/1.1\r\nHost: example.test\r\n\r\n";
        EXPECT_TRUE(is_failure(proxy_parser.parse(wire), http_parse_error::invalid_request_target)) << bad_target;
    }

    const auto built = ruvia::make_http_request({.method_ = "GET", .target_ = utf8_target, .request_target_policy_ = ruvia::http_request_target_policy::proxy_preserve_utf8});
    EXPECT_EQ(built.path(), "/\xE6\x96\x87\xE6\xA1\xA3/[v1]");
    EXPECT_EQ(built.query_string(), "k=\xE5\x80\xBC|2");
}
