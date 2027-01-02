#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "content_decoding_fixture.h"
#include "ruvia/http1_client_request.h"
#include "ruvia/http1_client_response.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http1_message_body.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request_head_view.h"

namespace client_response_tests {

using namespace ruvia::test;

namespace {

using ruvia::decode_complete;
using ruvia::decode_need_input;
using ruvia::decode_output;
using ruvia::http1_body_decode_error;
using ruvia::http1_body_decode_failure;
using ruvia::http1_body_trailers;
using ruvia::http1_client_response_parse_failure;
using ruvia::http1_framing_kind;
using ruvia::http_header_view;
using ruvia::http_origin_view;
using ruvia::http_request_content_plan;
using ruvia::http_request_head_view;

constexpr std::string_view following_get_response = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
constexpr std::string_view gzip_empty{"\x1f\x8b\x08\x00\x00\x00\x00\x00\x02\xff\x03\x00\x00\x00\x00\x00\x00\x00\x00\x00", 20};
constexpr std::string_view gzip_hello{"\x1f\x8b\x08\x00\x00\x00\x00\x00\x02\xff\xcb\x48\xcd\xc9\xc9\x07\x00\x86\xa6\x10\x36\x05\x00\x00\x00", 25};

std::string rendered(const ruvia::http_header_block& fields) {
    std::string text;
    for (const auto& field : fields) {
        text.append(field.name()).append("=").append(field.value()).append(";");
    }
    return text;
}

bool has_framing(const ruvia::http1_client_response_plan& plan, http1_framing_kind kind) {
    return plan.framing() != nullptr && plan.framing()->kind() == kind;
}

ruvia::http1_client_response_plan plan_of(std::string_view method, std::string_view head, http1_close_policy close_policy = http1_close_policy::allow_reuse, std::span<const http_header_view> request_headers = {}) {
    const auto parsed = parse_head(method, head, close_policy, request_headers);
    return parsed.plan();
}

http1_parsed_client_response_head parse_ok(http1_client_response_parser& parser, std::string_view wire, std::size_t* consumed = nullptr) {
    auto res = parser.parse(wire);
    if (consumed != nullptr) {
        *consumed = res.consumed_bytes();
    }
    auto* parsed = res.get_if<http1_parsed_client_response_head>();
    if (parsed == nullptr) {
        throw std::runtime_error("test expected parsed response head");
    }
    return std::move(*parsed);
}

ruvia::http1_client_response_plan parse_plan(http1_client_response_parser& parser, std::string_view wire, std::size_t* consumed = nullptr) {
    const auto parsed = parse_ok(parser, wire, consumed);
    return parsed.plan();
}

void expect_parse_err(const http1_client_response_parse_result& res, http1_client_response_parse_error expected) {
    const auto* fail = res.get_if<http1_client_response_parse_failure>();
    EXPECT_TRUE(fail != nullptr && fail->error() == expected);
}

class client_body_decoder final {
public:
    explicit client_body_decoder(const ruvia::http1_client_response_plan& plan) :
        decoder_(*plan.framing(), {.obs_fold_ = ruvia::http1_trailer_obs_fold::accept, .trailer_message_ = ruvia::http1_trailer_message::response}) {
        if (plan.discards_content()) {
            decoder_.discard_content();
        }
    }

    [[nodiscard]] ruvia::http1_body_decode_result decode(std::string_view available, std::span<char> scratch, std::size_t max_output_bytes = (std::numeric_limits<std::size_t>::max)()) {
        return decoder_.decode(available, scratch, max_output_bytes);
    }
    [[nodiscard]] ruvia::http1_body_decode_result finish_input(std::string_view available, std::span<char> scratch, std::size_t max_output_bytes = (std::numeric_limits<std::size_t>::max)()) {
        return decoder_.finish_input(available, scratch, max_output_bytes);
    }

private:
    ruvia::http1_body_decoder decoder_;
};

enum class drain_eof : std::uint8_t { none,
    once,
    always };

struct drained_body final {
    std::string output_;
    std::string remaining_;
    bool complete_{false};
    bool trailers_seen_{false};
    bool need_input_seen_{false};
    std::optional<http1_body_decode_error> error_;
};

drained_body drain_body(client_body_decoder& decoder, std::string_view wire, std::size_t scratch_size, drain_eof eof_mode, std::size_t max_steps = 64) {
    std::vector<char> scratch(scratch_size);
    drained_body out{};
    out.remaining_.assign(wire);
    for (std::size_t step = 0; step < max_steps; ++step) {
        const bool send_eof = eof_mode == drain_eof::always || (eof_mode == drain_eof::once && step == 0);
        const auto res = send_eof ? decoder.finish_input(out.remaining_, scratch, scratch.size()) : decoder.decode(out.remaining_, scratch, scratch.size());
        if (const auto* chunk = res.get_if<decode_output>()) {
            out.output_.append(chunk->text());
        }
        out.remaining_.erase(0, res.consumed_bytes());
        if (res.holds<decode_output>()) {
        } else if (res.holds<http1_body_trailers>()) {
            out.trailers_seen_ = true;
        } else if (res.holds<decode_need_input>()) {
            out.need_input_seen_ = true;
            if (eof_mode == drain_eof::none) {
                break;
            }
        } else if (const auto* fail = res.get_if<http1_body_decode_failure>()) {
            out.error_ = fail->error();
            break;
        } else if (res.holds<decode_complete>()) {
            out.complete_ = true;
            break;
        }
    }
    return out;
}

drained_body drain_plan(const ruvia::http1_client_response_plan& plan, std::string_view wire, std::size_t scratch_size, drain_eof eof_mode, std::size_t max_steps = 64) {
    client_body_decoder dec(plan);
    return drain_body(dec, wire, scratch_size, eof_mode, max_steps);
}

http1_parsed_client_response_head parse_with_prefix_splits(http1_client_response_parser& parser, std::string_view wire, std::size_t head_len, std::size_t* consumed = nullptr) {
    for (std::size_t size = 1; size < head_len; ++size) {
        EXPECT_TRUE(parser.parse(wire.substr(0, size)).holds<decode_need_input>()) << size;
    }
    return parse_ok(parser, wire, consumed);
}

void expect_following_get_response(std::string_view wire) {
    const auto next = parse_wire("GET", wire);
    const auto* parsed = next.get_if<http1_parsed_client_response_head>();
    ASSERT_NE(parsed, nullptr);
    client_body_decoder decoder(parsed->plan());
    std::array<char, 4> scratch{};
    const auto remaining = wire.substr(next.consumed_bytes());
    const auto body = decoder.decode(remaining, scratch);
    const auto* output = body.get_if<decode_output>();
    ASSERT_TRUE(output != nullptr && output->text() == "ok" && body.consumed_bytes() == remaining.size());
    EXPECT_TRUE(decoder.decode({}, scratch).holds<decode_complete>());
}

http1_client_response_parser https_parser(const http_request_head_view& req, http1_client_request_wire_policy pol = {}) {
    return exchange_parser(http_origin_view(ruvia::http_scheme::https, {.host_ = "example.test"}), req, pol);
}

constexpr std::size_t repeated_field_count = 160;

std::string repeated_response_wire(std::string_view status_line, std::string_view trailing_fields) {
    std::string wire(status_line);
    wire.append("\r\n");
    for (std::size_t i = 0; i < repeated_field_count; ++i) {
        wire.append("X-Repeat: value-").append(std::to_string(i)).append("\r\n");
    }
    return wire.append(trailing_fields).append("\r\n");
}

}  // namespace

TEST(Ruvia, http1_response_body_decoder_fixed_close_and_bodyless_boundaries) {
    std::array<char, 8> scratch{};
    // Fixed-length preserves tail & EOF; incomplete EOF after partial output fails and replays.
    client_body_decoder fixed(plan_of("GET", "HTTP/1.1 200 OK\r\nContent-Length: 3"));
    const auto f1 = fixed.decode("ab", scratch);
    ASSERT_TRUE(f1.holds<decode_output>() && f1.consumed_bytes() == 2U && f1.get_if<decode_output>()->text() == "ab");
    const auto f2 = fixed.finish_input("cNEXT", scratch);
    const auto f3 = fixed.finish_input("NEXT", scratch);
    EXPECT_TRUE(f2.holds<decode_output>() && f2.consumed_bytes() == 1U && f3.holds<decode_complete>() && f3.consumed_bytes() == 0U);

    client_body_decoder trunc(plan_of("GET", "HTTP/1.1 200 OK\r\nContent-Length: 2"));
    std::array<char, 1> one{};
    const auto t1 = trunc.finish_input("a", one);
    const auto t2 = trunc.decode({}, one);
    const auto t3 = trunc.finish_input("NEXT", one);
    EXPECT_TRUE(t1.holds<decode_output>() && t1.consumed_bytes() == 1U);
    ASSERT_TRUE(t2.holds<http1_body_decode_failure>() && t2.get_if<http1_body_decode_failure>()->error() == http1_body_decode_error::incomplete_body);
    EXPECT_TRUE(t3.holds<http1_body_decode_failure>() && t3.consumed_bytes() == 0U);

    // Bodyless responses complete immediately with 0 consumed.
    for (const auto& [method, status] : {std::pair{"HEAD", "200 OK"}, {"GET", "204 No Content"}, {"GET", "304 Not Modified"}}) {
        client_body_decoder dec(plan_of(method, "HTTP/1.1 " + std::string(status)));
        const auto res = dec.decode("TAIL", scratch);
        EXPECT_TRUE(res.holds<decode_complete>() && res.consumed_bytes() == 0U);
    }

    // Close-delimited respects max_output_bytes and completes only at EOF.
    client_body_decoder close_dec(plan_of("GET", "HTTP/1.1 200 OK"));
    std::array<char, 3> small{};
    const auto c1 = close_dec.decode("abcdef", small, small.size());
    const auto c2 = close_dec.finish_input("def", small, small.size());
    EXPECT_TRUE(c1.holds<decode_output>() && c1.consumed_bytes() == 3U && c1.get_if<decode_output>()->text() == "abc" && c2.holds<decode_output>() && c2.consumed_bytes() == 3U && close_dec.finish_input({}, small).holds<decode_complete>());

    // HTTP/1.0 close-delimited vs keep-alive + Content-Length boundaries.
    constexpr std::string_view next_h10 = "cHTTP/1.0 200 OK\r\nContent-Length: 2\r\n\r\nok";
    for (const bool keep_alive : {false, true}) {
        const auto plan = plan_of("GET", keep_alive ? "HTTP/1.0 200 OK\r\nConnection: keep-alive\r\nContent-Length: 3" : "HTTP/1.0 200 OK");
        ASSERT_TRUE(plan.close_policy() == (keep_alive ? http1_close_policy::allow_reuse : http1_close_policy::close_after_response) && has_framing(plan, keep_alive ? http1_framing_kind::known_length : http1_framing_kind::close_delimited));
        client_body_decoder dec(plan);
        const auto first = dec.decode("ab", scratch);
        ASSERT_TRUE(first.holds<decode_output>() && first.get_if<decode_output>()->text() == "ab" && first.consumed_bytes() == 2U && dec.decode({}, scratch).holds<decode_need_input>());
        const std::string_view last_read = keep_alive ? next_h10 : "c";
        const auto last = keep_alive ? dec.decode(last_read, scratch) : dec.finish_input(last_read, scratch);
        ASSERT_TRUE(last.holds<decode_output>() && last.get_if<decode_output>()->text() == "c" && last.consumed_bytes() == 1U);
        const auto rem = last_read.substr(last.consumed_bytes());
        const auto done = keep_alive ? dec.decode(rem, scratch) : dec.finish_input(rem, scratch);
        ASSERT_TRUE(done.holds<decode_complete>() && done.consumed_bytes() == 0U);
        if (keep_alive) {
            expect_following_get_response(rem);
        }
    }
}

TEST(Ruvia, http1_response_body_decoder_head_and_304_keep_representation_length) {
    constexpr http_header_view cond_hdrs[] = {{"If-None-Match", "\"artifact\""}};
    for (const auto& [method, head, len, req_hdrs] : {std::tuple<std::string_view, std::string_view, std::uint64_t, std::span<const http_header_view>>{"HEAD", "HTTP/1.1 200 OK\r\nContent-Length: 5368709120\r\n\r\n", 5368709120, {}}, {"HEAD", "HTTP/1.1 205 Reset Content\r\nContent-Length: 0\r\n\r\n", 0, {}}, {"GET", "HTTP/1.1 304 Not Modified\r\nETag: \"artifact\"\r\nContent-Length: 5368709120\r\n\r\n", 5368709120, cond_hdrs}}) {
        const std::string wire = std::string(head) + std::string(following_get_response);
        const auto res = parse_wire(method, wire, http1_close_policy::allow_reuse, req_hdrs);
        const auto* parsed = res.get_if<http1_parsed_client_response_head>();
        ASSERT_TRUE(parsed != nullptr && res.consumed_bytes() == head.size() && parsed->head().content_length() == len && has_framing(parsed->plan(), http1_framing_kind::no_content) && parsed->plan().close_policy() == http1_close_policy::allow_reuse);
        client_body_decoder dec(parsed->plan());
        std::array<char, 4> scratch{};
        const auto rem = std::string_view(wire).substr(res.consumed_bytes());
        const auto done = dec.decode(rem, scratch);
        ASSERT_TRUE(done.holds<decode_complete>() && done.consumed_bytes() == 0U);
        expect_following_get_response(rem);
    }
}

TEST(Ruvia, http1_response_body_decoder_205_framing_and_discard_semantics) {
    const auto zero_cl = plan_of("GET", "HTTP/1.1 205 Reset Content\r\nContent-Length: 0");
    const auto with_cl = plan_of("GET", "HTTP/1.1 205 Reset Content\r\nContent-Length: 3");
    const auto gzip_chk = plan_of("GET", "HTTP/1.1 205 Reset Content\r\nTransfer-Encoding: gzip, chunked");
    const auto gzip_close = plan_of("GET", "HTTP/1.1 205 Reset Content\r\nTransfer-Encoding: gzip");
    const auto conn_205 = plan_of("CONNECT", "HTTP/1.1 205 Reset Content\r\nContent-Length: invalid");
    EXPECT_TRUE(zero_cl.discards_content() && !require_known_length(zero_cl).requires_consumption() && zero_cl.close_policy() == http1_close_policy::allow_reuse);
    EXPECT_TRUE(with_cl.discards_content() && require_known_length(with_cl).content_length() == 3U && with_cl.close_policy() == http1_close_policy::allow_reuse);
    EXPECT_TRUE(gzip_chk.discards_content() && require_chunked(gzip_chk).transfer_codings().size() == 1U && require_chunked(gzip_chk).transfer_codings()[0] == http_content_coding::gzip);
    EXPECT_TRUE(gzip_close.discards_content() && require_close_delimited(gzip_close).transfer_codings().size() == 1U && require_close_delimited(gzip_close).transfer_codings()[0] == http_content_coding::gzip);
    EXPECT_TRUE(conn_205.connect_tunnel() && !conn_205.discards_content());

    // 205 CL:0 and chunked preserve following response (including partial last-chunk need_input).
    constexpr std::string_view last_chunk = "0\r\n\r\n";
    for (const bool is_chunked : {false, true}) {
        const std::string_view head = is_chunked ? "HTTP/1.1 205 Reset Content\r\nTransfer-Encoding: chunked\r\n\r\n" : "HTTP/1.1 205 Reset Content\r\nContent-Length: 0\r\n\r\n";
        const std::string wire = std::string(head) + (is_chunked ? std::string(last_chunk) : "") + std::string(following_get_response);
        const auto res = parse_wire("GET", wire);
        const auto* parsed = res.get_if<http1_parsed_client_response_head>();
        ASSERT_TRUE(parsed != nullptr && res.consumed_bytes() == head.size() && has_framing(parsed->plan(), is_chunked ? http1_framing_kind::chunked : http1_framing_kind::known_length) && parsed->plan().close_policy() == http1_close_policy::allow_reuse);
        client_body_decoder dec(parsed->plan());
        std::array<char, 4> scratch{};
        auto rem = std::string_view(wire).substr(res.consumed_bytes());
        if (is_chunked) {
            const auto partial = dec.decode(rem.substr(0, last_chunk.size() - 1), scratch);
            ASSERT_TRUE(partial.holds<decode_need_input>() && partial.consumed_bytes() < last_chunk.size());
            rem.remove_prefix(partial.consumed_bytes());
            const auto end = dec.decode(rem, scratch);
            ASSERT_TRUE(end.holds<http1_body_trailers>() && end.get_if<http1_body_trailers>()->fields().empty() && partial.consumed_bytes() + end.consumed_bytes() == last_chunk.size());
            rem.remove_prefix(end.consumed_bytes());
        }
        const auto done = dec.decode(rem, scratch);
        ASSERT_TRUE(done.holds<decode_complete>() && done.consumed_bytes() == 0U);
        expect_following_get_response(rem);
    }

    // 205 unframed close-delimited waits for EOF; gzip+chunked drains terminator; gzip & CL discard content.
    constexpr std::string_view close_wire = "HTTP/1.1 205 Reset Content\r\n\r\n";
    const auto close_res = parse_wire("GET", close_wire);
    const auto* close_parsed = close_res.get_if<http1_parsed_client_response_head>();
    ASSERT_TRUE(close_parsed != nullptr && close_res.consumed_bytes() == close_wire.size() && !close_parsed->head().content_length() && has_framing(close_parsed->plan(), http1_framing_kind::close_delimited) && close_parsed->plan().close_policy() == http1_close_policy::close_after_response && close_parsed->plan().discards_content());
    client_body_decoder close_dec(close_parsed->plan());
    std::array<char, 4> scratch{};
    const auto pending = close_dec.decode({}, scratch);
    const auto eof_done = close_dec.finish_input({}, scratch);
    EXPECT_TRUE(pending.holds<decode_need_input>() && pending.consumed_bytes() == 0U && eof_done.holds<decode_complete>() && eof_done.consumed_bytes() == 0U);

    const auto drained = drain_plan(gzip_chk, "14\r\n" + std::string(gzip_empty) + "\r\n0\r\n\r\nTAIL", 8, drain_eof::always, 16);
    EXPECT_TRUE(drained.complete_ && drained.trailers_seen_ && drained.remaining_ == "TAIL");
    EXPECT_TRUE(drain_plan(gzip_close, gzip_empty, 4, drain_eof::always, 8).complete_);
    client_body_decoder nonempty_dec(gzip_close);
    const auto discarded = nonempty_dec.finish_input(gzip_hello, scratch);
    EXPECT_TRUE(!discarded.holds<decode_output>() && discarded.holds<decode_complete>() && discarded.consumed_bytes() == gzip_hello.size());
    const auto fixed_plan = plan_of("GET", "HTTP/1.1 205 Reset Content\r\nContent-Length: 2");
    client_body_decoder fixed_dec(fixed_plan);
    const auto fixed_res = fixed_dec.decode("okNEXT", scratch);
    EXPECT_TRUE(fixed_plan.discards_content() && fixed_res.holds<decode_complete>() && fixed_res.consumed_bytes() == 2U && fixed_plan.close_policy() == http1_close_policy::allow_reuse);
}

TEST(Ruvia, http1_response_body_decoder_chunked_trailers_and_tail) {
    client_body_decoder decoder(plan_of("GET", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked"));
    std::array<char, 8> scratch{};
    const auto body = decoder.decode("3\r\nabc\r\n0\r\nX-Test: yes\r\n\r\nTAIL", scratch);
    ASSERT_TRUE(body.holds<decode_output>() && body.get_if<decode_output>()->text() == "abc");
    const auto trailer = decoder.decode("0\r\nX-Test: yes\r\n\r\nTAIL", scratch);
    ASSERT_TRUE(trailer.holds<http1_body_trailers>() && rendered(trailer.get_if<http1_body_trailers>()->fields()) == "x-test=yes;" && trailer.consumed_bytes() == 18U);
    const auto complete = decoder.decode("TAIL", scratch);
    EXPECT_TRUE(complete.holds<decode_complete>() && complete.consumed_bytes() == 0U);
}

TEST(Ruvia, http1_response_preserves_owned_trailer_metadata_and_reusable_boundary) {
    constexpr std::string_view head_wire = "HTTP/1.1 200 OK\r\ntRaNsFeR-EnCoDiNg:\t Chunked \t\r\nTrAiLeR:\t eTaG, Accept-Ranges \t\r\n\r\n";
    constexpr std::string_view body_wire = "3\r\nabc\r\n2\r\nde\r\n0\r\neTaG:\t \"generated-after-sending-the-body\" \t\r\nAcCePt-RaNgEs: \tbytes\t \r\n\r\n";
    const auto response_end = head_wire.size() + body_wire.size();
    for (std::size_t split = 1; split <= response_end + 1; ++split) {
        SCOPED_TRACE(split);
        std::string wire = std::string(head_wire) + std::string(body_wire) + std::string(following_get_response);
        const std::string_view input(wire);
        auto available = split > response_end ? input.size() : split;
        auto parser = https_parser({.method_ = "GET", .target_ = "/"});
        if (available < head_wire.size()) {
            const auto partial = parser.parse(input.substr(0, available));
            ASSERT_TRUE(partial.holds<decode_need_input>() && partial.consumed_bytes() == 0U);
            available = input.size();
        }
        std::size_t consumed = 0;
        const auto parsed = parse_ok(parser, input.substr(0, available), &consumed);
        ASSERT_TRUE(consumed == head_wire.size() && has_framing(parsed.plan(), http1_framing_kind::chunked) && parsed.plan().close_policy() == http1_close_policy::allow_reuse && !parsed.head().content_length());

        ruvia::http1_body_decoder decoder(*parsed.plan().framing(), {.trailer_message_ = ruvia::http1_trailer_message::response});
        std::string body;
        for (;;) {
            const auto decoded = decoder.decode(input.substr(consumed, available - consumed), {});
            ASSERT_LE(decoded.consumed_bytes(), available - consumed);
            consumed += decoded.consumed_bytes();
            if (const auto* output = decoded.get_if<decode_output>()) {
                ASSERT_FALSE(output->text().empty());
                body.append(output->text());
            } else if (decoded.holds<decode_need_input>()) {
                ASSERT_LT(available, input.size());
                available = input.size();
            } else {
                ASSERT_TRUE(decoded.holds<http1_body_trailers>());
                break;
            }
        }
        ASSERT_TRUE(body == "abcde" && consumed == response_end);
        const auto trailers = decoder.extract_trailers();
        const auto complete = decoder.decode(input.substr(consumed), {});
        ASSERT_TRUE(complete.holds<decode_complete>() && complete.consumed_bytes() == 0U);

        wire.replace(0, consumed, consumed, ' ');
        EXPECT_EQ(parsed.head().header("Trailer"), "eTaG, Accept-Ranges");
        EXPECT_EQ(rendered(trailers), "etag=\"generated-after-sending-the-body\";accept-ranges=bytes;");
        expect_following_get_response(std::string_view(wire).substr(consumed));
    }
}

TEST(Ruvia, http1_response_body_decoder_transfer_errors_and_terminal_replay) {
    constexpr std::string_view deflate_hello{"\x78\x9c\xcb\x48\xcd\xc9\xc9\x07\x00\x06\x2c\x02\x15", 13};
    const auto deflate_plan = plan_of("GET", "HTTP/1.1 200 OK\r\nTransfer-Encoding: deflate");
    client_body_decoder dec(deflate_plan);
    std::array<char, 16> scratch{};
    const auto out = dec.decode(deflate_hello, scratch);
    ASSERT_TRUE(out.holds<decode_output>() && out.get_if<decode_output>()->text() == "hello" && dec.decode({}, scratch).holds<decode_need_input>());
    const auto bad_tail = dec.decode("X", scratch);
    EXPECT_TRUE(bad_tail.holds<http1_body_decode_failure>() && bad_tail.get_if<http1_body_decode_failure>()->error() == http1_body_decode_error::invalid_transfer_coding && bad_tail.consumed_bytes() == 0U);
    EXPECT_TRUE(drain_plan(deflate_plan, deflate_hello, 16, drain_eof::always, 8).complete_);

    // Truncated gzip fails; empty transfer-coded chunked & close-delimited succeed.
    const auto gzip_plan = plan_of("GET", "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip");
    EXPECT_EQ(drain_plan(gzip_plan, std::string_view("\x1f\x8b\x08", 3), 8, drain_eof::always, 8).error_, http1_body_decode_error::incomplete_body);
    EXPECT_TRUE(drain_plan(gzip_plan, {}, 8, drain_eof::always, 8).complete_);
    const auto drained = drain_plan(plan_of("GET", "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip, chunked"), "0\r\n\r\nTAIL", 8, drain_eof::none, 8);
    EXPECT_TRUE(drained.complete_ && drained.output_.empty() && drained.remaining_ == "TAIL");

    // Terminal failure and terminal complete results replay stably with 0 consumed.
    std::array<char, 4> small{};
    client_body_decoder fail_dec(plan_of("GET", "HTTP/1.1 205 Reset Content\r\nTransfer-Encoding: chunked"));
    const auto fail = fail_dec.decode("1\r\nxXY0\r\n\r\nTAIL", small);
    ASSERT_TRUE(fail.holds<http1_body_decode_failure>() && fail.get_if<http1_body_decode_failure>()->error() == http1_body_decode_error::invalid_framing);
    for (const auto r : {fail_dec.decode("ignored", small), fail_dec.finish_input({}, small)}) {
        EXPECT_TRUE(r.holds<http1_body_decode_failure>() && r.get_if<http1_body_decode_failure>()->error() == http1_body_decode_error::invalid_framing && r.consumed_bytes() == 0U);
    }

    client_body_decoder ok_dec(plan_of("GET", "HTTP/1.1 204 No Content"));
    EXPECT_TRUE(ok_dec.decode("TAIL", small).holds<decode_complete>());
    for (const auto r : {ok_dec.decode("ignored", small), ok_dec.finish_input({}, small)}) {
        EXPECT_TRUE(r.holds<decode_complete>() && r.consumed_bytes() == 0U);
    }
}

TEST(Ruvia, http1_transfer_output_cannot_overwrite_unread_wire_bytes) {
    const auto plan = plan_of("GET", "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip, chunked");
    const auto wire = chunked(gzip_hello) + std::string(following_get_response);
    for (const auto offset : {wire.find(gzip_hello), wire.size() - following_get_response.size()}) {
        ASSERT_NE(offset, std::string::npos);
        auto input = wire;
        client_body_decoder decoder(plan);
        EXPECT_THROW((void)decoder.finish_input(input, std::span<char>(input).subspan(offset, 5)), std::invalid_argument);
        EXPECT_EQ(input, wire);
        const auto retried = drain_body(decoder, input, 5, drain_eof::none);
        EXPECT_TRUE(retried.complete_ && retried.trailers_seen_);
        EXPECT_EQ(retried.output_, "hello");
        EXPECT_EQ(retried.remaining_, following_get_response);
    }
}

TEST(Ruvia, http1_response_body_decoder_drains_buffered_transfer_output_and_range) {
    constexpr std::string_view deflate_aaaa{"\x78\x9c\x73\x04\x02\x00\x02\x8e\x01\x05", 10};
    for (const bool is_chunked : {false, true}) {
        client_body_decoder dec(plan_of("GET", is_chunked ? "HTTP/1.1 200 OK\r\nTransfer-Encoding: deflate, chunked" : "HTTP/1.1 200 OK\r\nTransfer-Encoding: deflate"));
        std::array<char, 1> scratch{};
        std::string input = is_chunked ? ("5\r\n" + std::string(deflate_aaaa.substr(0, 5)) + "\r\n") : std::string(deflate_aaaa.substr(0, 5));
        std::string content;
        const auto first = dec.decode(input, scratch);
        ASSERT_TRUE(first.holds<decode_output>());
        content.append(first.get_if<decode_output>()->text());
        input.erase(0, first.consumed_bytes());
        EXPECT_TRUE(input.empty());
        for (int i = 0; i < 3; ++i) {
            const auto pending = dec.decode(input, scratch);
            ASSERT_TRUE(pending.holds<decode_output>() && pending.consumed_bytes() == 0U);
            content.append(pending.get_if<decode_output>()->text());
        }
        EXPECT_TRUE(content == "AAAA" && dec.decode(input, scratch).holds<decode_need_input>());
        const std::string tail = is_chunked ? ("5\r\n" + std::string(deflate_aaaa.substr(5)) + "\r\n0\r\n\r\nTAIL") : std::string(deflate_aaaa.substr(5));
        const auto fin = drain_body(dec, tail, 1, drain_eof::always, 16);
        EXPECT_TRUE(fin.complete_ && !fin.error_ && !fin.need_input_seen_ && (content + fin.output_) == "AAAA" && fin.remaining_ == (is_chunked ? "TAIL" : ""));
    }

    // EOF supplied once continues draining across all 6 framing modes with 1-byte scratch.
    const std::string plain(128, 'a');
    for (const std::string_view framing : {"fixed", "chunked", "gzip", "deflate", "gzip, chunked", "deflate, chunked"}) {
        const bool fixed = framing == "fixed";
        const bool chunk_framed = framing.ends_with("chunked");
        const bool compressed = framing != "fixed" && framing != "chunked";
        client_body_decoder dec(plan_of("GET", fixed ? "HTTP/1.1 200 OK\r\nContent-Length: 128" : "HTTP/1.1 200 OK\r\nTransfer-Encoding: " + std::string(framing)));
        std::string pending = compressed ? (framing.starts_with("gzip") ? gzip_compress(plain) : zlib_deflate_compress(plain)) : plain;
        if (chunk_framed) {
            pending = chunked(pending);
        }
        if (fixed || chunk_framed) {
            pending.append("NEXT");
        }
        const auto drained = drain_body(dec, pending, 1, drain_eof::once, plain.size() * 2 + 16);
        ASSERT_TRUE(drained.complete_ && !drained.error_ && !drained.need_input_seen_ && drained.output_ == plain && drained.remaining_ == (fixed || chunk_framed ? "NEXT" : ""));
        std::array<char, 1> s{};
        const auto replay = dec.decode("NEXT", s);
        EXPECT_TRUE(replay.holds<decode_complete>() && replay.consumed_bytes() == 0U);
    }

    // RFC 9110 §§8.4, 14.1.2, 15.3.7: 206 Partial Content byte range preserves raw gzip bytes.
    const auto encoded = gzip_compress("A complete representation encoded with gzip.");
    ASSERT_GT(encoded.size(), 12U);
    const auto selection = std::string_view(encoded).substr(4, 8);
    const std::string content_range = "bytes 4-11/" + std::to_string(encoded.size());
    const http_header_view range_hdrs[] = {{"Range", "bytes=4-11"}, {"Accept-Encoding", "gzip"}};
    const std::string wire = "HTTP/1.1 206 Partial Content\r\nContent-Type: text/plain\r\nContent-Encoding: gzip\r\nContent-Length: 8\r\nContent-Range: " + content_range + "\r\n\r\n" + std::string(selection) + std::string(following_get_response);
    const auto res = parse_wire("GET", wire, http1_close_policy::allow_reuse, range_hdrs);
    const auto* parsed = res.get_if<http1_parsed_client_response_head>();
    ASSERT_NE(parsed, nullptr);
    EXPECT_TRUE(parsed->head().status() == ruvia::http_status::partial_content && parsed->head().header("Content-Encoding") == "gzip" && parsed->head().header("Content-Range") == content_range && parsed->head().content_length() == 8U && require_known_length(parsed->plan()).content_length() == 8U && parsed->plan().close_policy() == http1_close_policy::allow_reuse);
    client_body_decoder dec(parsed->plan());
    auto avail = std::string_view(wire).substr(res.consumed_bytes());
    std::array<char, 8> scratch{};
    const auto body = dec.decode(avail, scratch);
    ASSERT_TRUE(body.holds<decode_output>() && body.get_if<decode_output>()->text() == selection && body.consumed_bytes() == 8U);
    avail.remove_prefix(body.consumed_bytes());
    const auto done = dec.decode(avail, scratch);
    ASSERT_TRUE(done.holds<decode_complete>() && done.consumed_bytes() == 0U);
    expect_following_get_response(avail);
}

TEST(Ruvia, http1_client_status_line_version_syntax_and_support) {
    for (const auto& [wire, error] : {std::pair<std::string_view, http1_client_response_parse_error>{"HTTP/1.1 200 OK\rX", http1_client_response_parse_error::invalid_reason_phrase}, {"HTTP/1.1 200 OK\r\nX: y\rX", http1_client_response_parse_error::invalid_header}}) {
        auto parser = https_parser({.method_ = "GET"});
        ASSERT_TRUE(parser.parse(wire.substr(0, wire.size() - 1)).holds<ruvia::decode_need_input>());
        expect_parse_err(parser.parse(wire), error);
    }
    // Reject a malformed version at the first CRLF, not as a version
    // negotiation failure. An unsupported major still has valid syntax.
    for (const std::string_view line : {"http/1.1 200 OK\r\n", "HTTP/1.10 200 OK\r\n", "HTTP/1.x 200 OK\r\n", "HTTP/1.1\t200 OK\r\n"}) {
        expect_parse_err(parse_wire("GET", line), http1_client_response_parse_error::invalid_status_line);
    }
    expect_parse_err(parse_wire("GET", "HTTP/2.0 200 OK\r\n"), http1_client_response_parse_error::unsupported_http_version);
    for (const auto line : {"HTTP/1.1 20\r\n", "HTTP/1.1 2040\r\n", "HTTP/1.1 204OK\r\n", "HTTP/1.1 204\tOK\r\n"}) {
        expect_parse_err(parse_wire("GET", line), http1_client_response_parse_error::invalid_status_code);
    }
    for (const auto line : {"HTTP/1.0 204", "HTTP/1.1 204", "HTTP/1.1 204 "}) {
        EXPECT_TRUE(has_framing(plan_of("GET", line), http1_framing_kind::no_content));
    }
    EXPECT_EQ(require_known_length(plan_of("GET", "HTTP/1.1 200\r\nContent-Length: 1")).content_length(), 1U);
    EXPECT_EQ(require_known_length(plan_of("GET", "  HTTP/1.1   200 OK\r\nContent-Length: 7")).content_length(), 7U);
    expect_parse_err(parse_wire("GET", " HTTP/1.1   2000 OK\r\n"), http1_client_response_parse_error::invalid_status_code);
    expect_parse_err(parse_wire("GET", " \tHTTP/1.1 200 OK\r\n"), http1_client_response_parse_error::invalid_status_line);
    const auto newer = parse_head("GET", "HTTP/1.9 204 ");
    EXPECT_EQ(newer.head().protocol_version(), http_protocol_version::http11);
    EXPECT_TRUE(has_framing(newer.plan(), http1_framing_kind::no_content));
}

TEST(Ruvia, http_client_response_plan_alternatives_cl_and_persistence) {
    const http_header_view upgrade_hdrs[] = {{"Connection", "Upgrade"}, {"Upgrade", "websocket"}};
    const auto info = plan_of("GET", "HTTP/1.1 103 Early Hints");
    const auto none = plan_of("GET", "HTTP/1.1 204 No Content");
    const auto known = plan_of("GET", "HTTP/1.1 200 OK\r\nContent-Length: 1");
    const auto chk = plan_of("GET", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked");
    const auto close_del = plan_of("GET", "HTTP/1.1 200 OK");
    const auto tunnel = plan_of("CONNECT", "HTTP/1.1 200 Connection Established");
    const auto upgrade = plan_of("GET", "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: websocket", http1_close_policy::allow_reuse, upgrade_hdrs);

    for (const auto* plan : {&info, &none, &known, &chk, &close_del, &tunnel, &upgrade}) {
        EXPECT_EQ((plan->informational() ? 1U : 0U) + (plan->framing() != nullptr ? 1U : 0U) + (plan->connect_tunnel() ? 1U : 0U) + (plan->protocol_upgrade() ? 1U : 0U), 1U);
    }
    EXPECT_TRUE(info.informational() && has_framing(none, http1_framing_kind::no_content) && has_framing(known, http1_framing_kind::known_length) && has_framing(chk, http1_framing_kind::chunked) && has_framing(close_del, http1_framing_kind::close_delimited) && tunnel.connect_tunnel() && upgrade.protocol_upgrade());

    constexpr std::string_view cl5 = "HTTP/1.1 200 OK\r\nContent-Length: 5";
    const auto cl5_plan = plan_of("GET", cl5);
    EXPECT_TRUE(require_known_length(cl5_plan).content_length() == 5U && require_known_length(cl5_plan).requires_consumption() && cl5_plan.close_policy() == http1_close_policy::allow_reuse && parse_result("GET", cl5).consumed_bytes() == cl5.size() + 4);
    EXPECT_FALSE(require_known_length(plan_of("GET", "HTTP/1.1 200 OK\r\nContent-Length: 0")).requires_consumption());
    EXPECT_EQ(require_known_length(plan_of("GET", "HTTP/1.1 200 OK\r\nContent-Length: 5, 5")).content_length(), 5U);
    EXPECT_EQ(require_known_length(plan_of("GET", "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nContent-Length: 5")).content_length(), 5U);
    EXPECT_TRUE(parse_fails("GET", "HTTP/1.1 200 OK\r\nContent-Length: 5, 6") && parse_fails("GET", "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nContent-Length: 6"));

    const auto h10 = parse_head("GET", "HTTP/1.0 204 No Content");
    const auto h11 = parse_head("GET", "HTTP/1.1 204 No Content");
    EXPECT_TRUE(h10.head().protocol_version() == http_protocol_version::http10 && h11.head().protocol_version() == http_protocol_version::http11);
    for (const auto& [head_str, expect_close] : {std::pair{"HTTP/1.0 200 OK\r\nContent-Length: 3", http1_close_policy::close_after_response}, {"HTTP/1.0 200 OK\r\nConnection: keep-alive\r\nContent-Length: 3", http1_close_policy::allow_reuse}, {"HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 3", http1_close_policy::close_after_response}}) {
        EXPECT_EQ(plan_of("GET", head_str).close_policy(), expect_close);
    }
    EXPECT_EQ(plan_of("GET", "HTTP/1.1 200 OK\r\nContent-Length: 3", http1_close_policy::close_after_response).close_policy(), http1_close_policy::close_after_response);
    EXPECT_TRUE(has_framing(plan_of("HEAD", "HTTP/1.1 200 OK"), http1_framing_kind::no_content) && has_framing(plan_of("head", "HTTP/1.1 200 OK"), http1_framing_kind::close_delimited));
}

TEST(Ruvia, http_client_response_obs_fold_and_wire_limit) {
    auto parser = https_parser({.method_ = "GET"});
    std::string folded_wire = "HTTP/1.1 200 OK\r\nContent-Length: 0,\r\n \t0\r\nX-Trace: one \t\r\n\t two\r\n\r\n";
    std::size_t consumed = 0;
    const auto folded = parse_with_prefix_splits(parser, folded_wire, folded_wire.size(), &consumed);
    ASSERT_TRUE(consumed == folded_wire.size() && require_known_length(folded.plan()).content_length() == 0U);
    folded_wire.assign(folded_wire.size(), 'x');
    const auto hdrs = folded.head().headers();
    ASSERT_EQ(hdrs.size(), 2U);
    EXPECT_TRUE(hdrs[0].name() == "Content-Length" && hdrs[0].value() == "0, 0" && hdrs[1].name() == "X-Trace" && hdrs[1].value() == "one two");

    // Mixed folded/unfolded/empty fields at the exact max_http_header_bytes limit.
    std::string limit_wire = "HTTP/1.1 200 OK\r\nX-First: a \t\r\n \t\r\n b\r\nX-Pad: ";
    const std::string long_piece(512, 'c');
    const std::string tail = "\r\nX-Next:\r\n " + long_piece + "\r\n\td\r\nX-Empty:\t\r\n \r\nContent-Length: 2,\r\n 2\r\n\r\n";
    const auto padding = ruvia::max_http_header_bytes - limit_wire.size() - tail.size();
    limit_wire.append(padding, 'p').append(tail).append("okNEXT");
    auto split = https_parser({.method_ = "GET"});
    const auto prefix = std::string_view(limit_wire).substr(0, ruvia::max_http_header_bytes - 4);
    ASSERT_TRUE(split.parse(prefix).holds<ruvia::decode_need_input>());
    expect_parse_err(split.parse(std::string(prefix) + '0'), http1_client_response_parse_error::header_too_large);
    const auto res = parse_wire("GET", limit_wire);
    const auto* parsed = res.get_if<http1_parsed_client_response_head>();
    ASSERT_TRUE(parsed != nullptr && std::string_view(limit_wire).substr(res.consumed_bytes()) == "okNEXT" && require_known_length(parsed->plan()).content_length() == 2U);
    limit_wire.assign(limit_wire.size(), 'x');
    const auto& f = parsed->head().headers();
    ASSERT_EQ(f.size(), 5U);
    EXPECT_TRUE(f[0].value() == "a  b" && f[1].value() == std::string(padding, 'p') && f[2].value() == long_piece + " d" && f[3].name() == "X-Empty" && f[3].value().empty() && f[4].value() == "2, 2");

    const auto te = parse_head("GET", "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip,\r\n\tchunked");
    EXPECT_TRUE(require_chunked(te.plan()).transfer_codings().size() == 1U && require_chunked(te.plan()).transfer_codings()[0] == http_content_coding::gzip && te.head().headers().front().value() == "gzip, chunked");
    for (const auto& [fields, err] : {std::pair<std::string_view, http1_client_response_parse_error>{"Content-Length: 4\r\n 2", http1_client_response_parse_error::invalid_content_length}, {"Content-Length: 4,\r\n 2", http1_client_response_parse_error::conflicting_content_length}, {"Transfer-Encoding: chunked,\r\n gzip", http1_client_response_parse_error::unsupported_transfer_encoding}, {"Content-Length: 0\r\nTransfer-Encoding: gzip,\r\n chunked", http1_client_response_parse_error::content_length_and_transfer_encoding}, {" Content-Length: 0", http1_client_response_parse_error::invalid_header}, {"\tContent-Length: 0\r\nX-Trace: one\r\n two", http1_client_response_parse_error::invalid_header}}) {
        EXPECT_EQ(parse_failure_error("GET", "HTTP/1.1 200 OK\r\n" + std::string(fields)), err) << fields;
    }
}

TEST(Ruvia, http_client_transfer_encoding_stacking_empty_items_and_rejections) {
    const auto combined = plan_of("GET", "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip, chunked");
    EXPECT_TRUE(require_chunked(combined).transfer_codings().size() == 1U && require_chunked(combined).transfer_codings()[0] == http_content_coding::gzip && combined.close_policy() == http1_close_policy::allow_reuse);
    const auto split = plan_of("GET", "HTTP/1.1 200 OK\r\nTransfer-Encoding: deflate\r\nTransfer-Encoding: chunked");
    EXPECT_TRUE(require_chunked(split).transfer_codings().size() == 1U && require_chunked(split).transfer_codings()[0] == http_content_coding::deflate);
    for (const std::string_view stacked_wire : {"HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\nTransfer-Encoding: deflate, chunked", "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip, deflate, chunked"}) {
        const auto stacked = plan_of("GET", stacked_wire);
        const auto& codings = require_chunked(stacked).transfer_codings();
        ASSERT_TRUE(codings.size() == 2U && codings[0] == http_content_coding::gzip && codings[1] == http_content_coding::deflate);
    }

    for (const std::string_view fields : {"Transfer-Encoding: , chunked", "Transfer-Encoding: chunked,", "Transfer-Encoding: , , chunked, ,", "Transfer-Encoding: gzip, , chunked", "Transfer-Encoding: \r\nTransfer-Encoding: chunked", "Transfer-Encoding: chunked\r\nTransfer-Encoding: , ,", "Transfer-Encoding: ,\r\nTransfer-Encoding: gzip\r\nTransfer-Encoding: \r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: ,"}) {
        const std::string head = "HTTP/1.1 200 OK\r\n" + std::string(fields) + "\r\n\r\n";
        const std::string wire = head + "0\r\n\r\nHTTP/1.1 204 No Content\r\n\r\n";
        const auto res = parse_wire("GET", wire);
        const auto* parsed = res.get_if<http1_parsed_client_response_head>();
        ASSERT_TRUE(parsed != nullptr && res.consumed_bytes() == head.size() && parsed->plan().close_policy() == http1_close_policy::allow_reuse) << fields;
        const auto& codings = require_chunked(parsed->plan()).transfer_codings();
        const bool gzip = fields.find("gzip") != std::string_view::npos;
        EXPECT_TRUE(codings.size() == (gzip ? 1U : 0U) && (!gzip || codings[0] == http_content_coding::gzip) && std::string_view(wire).substr(res.consumed_bytes()) == "0\r\n\r\nHTTP/1.1 204 No Content\r\n\r\n");
    }

    const auto non_chunked = plan_of("GET", "HTTP/1.1 200 OK\r\nTransfer-Encoding: , gzip, ,\r\nTransfer-Encoding: ");
    EXPECT_TRUE(require_close_delimited(non_chunked).transfer_codings().size() == 1U && require_close_delimited(non_chunked).transfer_codings()[0] == http_content_coding::gzip);
    EXPECT_TRUE(require_close_delimited(plan_of("GET", "HTTP/1.1 200 OK\r\nTransfer-Encoding: , ,")).transfer_codings().empty());
    EXPECT_EQ(parse_failure_error("GET", "HTTP/1.1 200 OK\r\nTransfer-Encoding: , ,\r\nContent-Length: 0"), http1_client_response_parse_error::content_length_and_transfer_encoding);
    for (const std::string_view fields : {"Transfer-Encoding: custom, chunked\r\nContent-Length: 0", "Content-Length: 0\r\nTransfer-Encoding: custom, chunked"}) {
        EXPECT_EQ(parse_failure_error("GET", "HTTP/1.1 200 OK\r\n" + std::string(fields)), http1_client_response_parse_error::content_length_and_transfer_encoding);
    }
    EXPECT_EQ(parse_failure_error("GET", "HTTP/1.1 200 OK\r\nTransfer-Encoding: custom, chunked"), http1_client_response_parse_error::unsupported_transfer_encoding);

    for (const std::string_view codings : {"chunked, gzip", "chunked\r\nTransfer-Encoding: deflate", "compress, chunked", "compress\r\nTransfer-Encoding: deflate, chunked, gzip"}) {
        EXPECT_EQ(parse_failure_error("GET", "HTTP/1.1 200 OK\r\nTransfer-Encoding: " + std::string(codings)), http1_client_response_parse_error::unsupported_transfer_encoding) << codings;
    }
    for (const std::string_view codings : {"chunked;foo=bar", "chunked, gzip, chunked", "chunked\r\nTransfer-Encoding: gzip\r\nTransfer-Encoding: chunked", "chunked, gzip;foo=bar"}) {
        EXPECT_EQ(parse_failure_error("GET", "HTTP/1.1 200 OK\r\nTransfer-Encoding: " + std::string(codings)), http1_client_response_parse_error::invalid_transfer_encoding) << codings;
    }
    EXPECT_EQ(parse_failure_error("GET", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked, gzip\r\nContent-Length: 1"), http1_client_response_parse_error::content_length_and_transfer_encoding);
}

TEST(Ruvia, http_client_bodyless_responses_ignore_framing_and_preserve_boundaries) {
    const auto head_plan = plan_of("HEAD", "HTTP/1.1 200 OK\r\nContent-Length: 7\r\nTransfer-Encoding: custom-coding");
    EXPECT_TRUE(has_framing(head_plan, http1_framing_kind::no_content) && head_plan.close_policy() == http1_close_policy::allow_reuse);
    EXPECT_TRUE(has_framing(plan_of("GET", "HTTP/1.1 304 Not Modified\r\nContent-Length: 7\r\nTransfer-Encoding: custom-coding"), http1_framing_kind::no_content));
    EXPECT_TRUE(has_framing(plan_of("GET", "HTTP/1.1 204 No Content"), http1_framing_kind::no_content));

    for (const auto& [method, resp] : {std::pair{"HEAD", "HTTP/1.1 200 OK\r\nContent-Length: invalid"}, {"HEAD", "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nContent-Length: 6"}, {"HEAD", "HTTP/1.1 200 OK\r\nContent-Length: invalid\r\nContent-Length: 42"}, {"GET", "HTTP/1.1 304 Not Modified\r\nContent-Length: invalid"}, {"GET", "HTTP/1.1 304 Not Modified\r\nContent-Length: 5, 6"}}) {
        const auto parsed = parse_head(method, resp);
        EXPECT_TRUE(has_framing(parsed.plan(), http1_framing_kind::no_content) && !parsed.head().content_length());
    }
    const auto r304 = parse_head("GET", "HTTP/1.1 304 Not Modified\r\nContent-Length: 5\r\nContent-Length: 5");
    const auto rhead = parse_head("HEAD", "HTTP/1.1 200 OK\r\nContent-Length: 42");
    EXPECT_TRUE(has_framing(r304.plan(), http1_framing_kind::no_content) && r304.head().content_length() == 5U && rhead.head().content_length() == 42U);

    for (const std::string_view h204 : {"HTTP/1.1 204 No Content\r\nContent-Length: 0", "HTTP/1.1 204 No Content\r\nContent-Length: 5", "HTTP/1.1 204 No Content\r\nContent-Length: invalid", "HTTP/1.1 204 No Content\r\nTransfer-Encoding: chunked", "HTTP/1.1 204 No Content\r\nTransfer-Encoding: custom-coding"}) {
        const auto res = parse_result("GET", h204);
        const auto* parsed = res.get_if<http1_parsed_client_response_head>();
        ASSERT_TRUE(parsed != nullptr && has_framing(parsed->plan(), http1_framing_kind::no_content) && parsed->plan().close_policy() == http1_close_policy::allow_reuse && res.consumed_bytes() == h204.size() + 4);
    }

    constexpr std::string_view h204_head = "HTTP/1.1 204 No Content\r\nContent-Length: 5\r\nTransfer-Encoding: chunked\r\n\r\n";
    const std::string w204 = std::string(h204_head) + std::string(following_get_response);
    const auto r204 = parse_wire("GET", w204);
    ASSERT_TRUE(r204.holds<http1_parsed_client_response_head>() && has_framing(r204.get_if<http1_parsed_client_response_head>()->plan(), http1_framing_kind::no_content) && r204.consumed_bytes() == h204_head.size());
    expect_following_get_response(std::string_view(w204).substr(r204.consumed_bytes()));

    auto parser = https_parser({.method_ = "GET"});
    constexpr std::string_view h103_head = "HTTP/1.1 103 Early Hints\r\nContent-Length: 5\r\n\r\n";
    const std::string w103 = std::string(h103_head) + std::string(following_get_response);
    std::size_t consumed = 0;
    ASSERT_TRUE(parse_plan(parser, w103, &consumed).informational() && consumed == h103_head.size());
    EXPECT_EQ(require_known_length(parse_plan(parser, std::string_view(w103).substr(consumed))).content_length(), 2U);
}

TEST(Ruvia, http1_client_trailer_and_auxiliary_metadata_preserve_framing) {
    for (const std::string_view decl : {"Content-Length", "Host", "Bad Field", "\"x-name\"", ",", "X-One,,X-Two"}) {
        for (const bool is_chunked : {false, true}) {
            const std::string head = "HTTP/1.1 200 OK\r\nTrailer: \t" + std::string(decl) + " \t\r\n" + (is_chunked ? "Transfer-Encoding: chunked\r\n\r\n" : "Content-Length: 3\r\n\r\n");
            const std::string wire = head + (is_chunked ? "3\r\nabc\r\n0\r\n\r\n" : "abc") + std::string(following_get_response);
            const auto res = parse_wire("GET", wire);
            const auto* parsed = res.get_if<http1_parsed_client_response_head>();
            ASSERT_TRUE(parsed != nullptr && parsed->head().headers().front().value() == decl && res.consumed_bytes() == head.size());
            EXPECT_TRUE(is_chunked ? has_framing(parsed->plan(), http1_framing_kind::chunked) : require_known_length(parsed->plan()).content_length() == 3U);
            const auto drained = drain_plan(parsed->plan(), std::string_view(wire).substr(res.consumed_bytes()), 8, drain_eof::none, 8);
            ASSERT_TRUE(drained.complete_ && drained.output_ == "abc");
            expect_following_get_response(drained.remaining_);
        }
    }

    for (const auto& [method, status] : {std::pair<std::string_view, std::string_view>{"HEAD", "HTTP/1.1 200 OK"}, {"GET", "HTTP/1.1 304 Not Modified"}, {"GET", "HTTP/1.1 204 No Content"}}) {
        for (const bool te : {false, true}) {
            const std::string head = std::string(status) + "\r\n" + (te ? "Transfer-Encoding: chunked\r\n" : "") + "Trailer: Content-Length, Bad Field, \"x-name\"\r\n\r\n";
            const std::string wire = head + std::string(following_get_response);
            auto parser = https_parser({.method_ = method});
            std::size_t consumed = 0;
            const auto parsed = parse_with_prefix_splits(parser, wire, head.size(), &consumed);
            ASSERT_TRUE(has_framing(parsed.plan(), http1_framing_kind::no_content) && consumed == head.size() && parsed.head().headers().back().name() == "Trailer" && parsed.head().headers().back().value() == "Content-Length, Bad Field, \"x-name\"");
            expect_following_get_response(std::string_view(wire).substr(consumed));
        }
    }
    constexpr std::string_view tunnel_wire = "HTTP/1.1 200 Connection Established\r\nTrailer: Content-Length, Bad Field\r\n\r\ntunnel bytes";
    const auto tunnel = parse_wire("CONNECT", tunnel_wire);
    ASSERT_TRUE(tunnel.holds<http1_parsed_client_response_head>() && tunnel.get_if<http1_parsed_client_response_head>()->plan().connect_tunnel() && tunnel_wire.substr(tunnel.consumed_bytes()) == "tunnel bytes");
    const http_header_view up_hdrs[] = {{"Connection", "Upgrade"}, {"Upgrade", "websocket"}};
    constexpr std::string_view up_wire = "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nTrailer: X-Checksum\r\n\r\nprotocol bytes";
    const auto up = parse_wire("GET", up_wire, http1_close_policy::allow_reuse, up_hdrs);
    ASSERT_TRUE(up.holds<http1_parsed_client_response_head>() && up.get_if<http1_parsed_client_response_head>()->plan().protocol_upgrade() && up_wire.substr(up.consumed_bytes()) == "protocol bytes");

    constexpr std::string_view aux = "Upgrade: websocket\r\nTrailer: X-Checksum\r\nTE: trailers\r\n";
    for (const auto& [framing, expected_kind, reusable] : {std::tuple<std::string_view, http1_framing_kind, bool>{"Content-Length: 2\r\n", http1_framing_kind::known_length, true}, {"Transfer-Encoding: chunked\r\n", http1_framing_kind::chunked, true}, {"Transfer-Encoding: gzip\r\n", http1_framing_kind::close_delimited, false}, {"", http1_framing_kind::close_delimited, false}}) {
        const std::string head = "HTTP/1.1 200 OK\r\n" + std::string(aux) + std::string(framing) + "\r\n";
        const std::string wire = head + "body bytes";
        const auto res = parse_wire("GET", wire);
        const auto* parsed = res.get_if<http1_parsed_client_response_head>();
        ASSERT_TRUE(parsed != nullptr && res.consumed_bytes() == head.size() && std::string_view(wire).substr(res.consumed_bytes()) == "body bytes" && has_framing(parsed->plan(), expected_kind) && (!reusable || parsed->plan().close_policy() == http1_close_policy::allow_reuse));
    }
    for (const std::string_view bad : {"Content-Length: invalid\r\n", "Content-Length: 2\r\nTransfer-Encoding: chunked\r\n", "Transfer-Encoding: chunked, gzip\r\n", "Transfer-Encoding: custom-coding\r\n"}) {
        EXPECT_TRUE(parse_fails("GET", "HTTP/1.1 200 OK\r\n" + std::string(aux) + std::string(bad)));
    }

    for (const std::string_view status_line : {"HTTP/1.1 100 Continue\r\n", "HTTP/1.1 103 Early Hints\r\n"}) {
        const std::string head = std::string(status_line) + "Content-Length: ignored\r\nTransfer-Encoding: ignored\r\nTrailer: Content-Length, Bad Field\r\nTE: trailers\r\nUpgrade: websocket\r\nContent-Type: text/plain\r\nContent-Type: application/json\r\nServer: first\r\nServer: second\r\n\r\n";
        const std::string wire = head + std::string(following_get_response);
        auto parser = https_parser({});
        std::size_t consumed = 0;
        const auto interim = parse_with_prefix_splits(parser, wire, head.size(), &consumed);
        ASSERT_TRUE(interim.plan().informational() && interim.plan().close_policy() == http1_close_policy::allow_reuse && consumed == head.size() && interim.head().headers().size() == 9U);
        const auto fin = parse_ok(parser, std::string_view(wire).substr(consumed));
        EXPECT_TRUE(require_known_length(fin.plan()).content_length() == 2U && fin.plan().close_policy() == http1_close_policy::allow_reuse);
    }
}

TEST(Ruvia, http_client_out_of_range_status_http10_te_and_content_encoding) {
    for (const auto& [line, val] : {std::pair<std::string_view, int>{"HTTP/1.1 600 Odd", 600}, {"HTTP/1.1 999 ", 999}, {"HTTP/1.1 099 Low", 99}, {"HTTP/1.1 000 ", 0}}) {
        const auto head = parse_head("GET", std::string(line) + "\r\nContent-Length: 2");
        EXPECT_TRUE(head.head().status() == ruvia::http_status::internal_server_error && head.head().received_status().value() == val && require_known_length(head.plan()).content_length() == 2U);
    }
    for (const std::string_view bad : {"HTTP/1.1 -00 Signed", "HTTP/1.1 +99 Signed", "HTTP/1.1 0x1 Hex"}) {
        EXPECT_TRUE(parse_fails("GET", std::string(bad) + "\r\nContent-Length: 0"));
    }

    // Faulty HTTP/1.0 framing must not expose chunk delimiters or coded
    // bytes as close-delimited content, even when the peer offers keep-alive.
    for (const std::string_view wire : {"HTTP/1.0 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nok\r\n0\r\n\r\n", "HTTP/1.0 200 OK\r\nConnection: keep-alive\r\nTransfer-Encoding: gzip\r\n\r\n"}) {
        auto parser = https_parser({.method_ = "GET"});
        const auto result = parser.parse(wire);
        expect_parse_err(result, http1_client_response_parse_error::invalid_transfer_encoding);
        EXPECT_EQ(result.consumed_bytes(), 0U);
        EXPECT_EQ(parser.state(), ruvia::codec_state::failed);
    }
    EXPECT_EQ(parse_failure_error("GET", "HTTP/1.0 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Length: 5"), http1_client_response_parse_error::content_length_and_transfer_encoding);
    for (const auto& [method, resp] : {std::pair{"HEAD", "HTTP/1.0 200 OK\r\nTransfer-Encoding: gzip\r\nConnection: keep-alive"}, {"GET", "HTTP/1.0 304 Not Modified\r\nTransfer-Encoding: chunked\r\nConnection: keep-alive"}, {"GET", "HTTP/1.0 204 No Content\r\nTransfer-Encoding: chunked\r\nConnection: keep-alive"}}) {
        const auto p = plan_of(method, resp);
        EXPECT_TRUE(has_framing(p, http1_framing_kind::no_content) && p.close_policy() == http1_close_policy::close_after_response);
    }
    const auto h10_ka = plan_of("GET", "HTTP/1.0 304 Not Modified\r\nConnection: keep-alive");
    EXPECT_TRUE(has_framing(h10_ka, http1_framing_kind::no_content) && h10_ka.close_policy() == http1_close_policy::allow_reuse);

    const auto tolerant = parse_response("GET", "HTTP/1.1 200 OK\r\nContent-Encoding: , gzip,,\r\nContent-Length: 0");
    const auto ok_coding = ruvia::parse_http_content_coding_headers(tolerant.head_.headers());
    EXPECT_TRUE(ok_coding.unsupported() == nullptr && ok_coding.codings().size() == 1U && ok_coding.codings().front() == http_content_coding::gzip);
    for (const std::string_view ce : {"gzip;level=9", "bad coding", "gzip/deflate", "future-coding"}) {
        const std::string wire = "HTTP/1.1 200 OK\r\nContent-Encoding: " + std::string(ce) + "\r\nContent-Encoding: identity\r\nContent-Length: 3\r\n\r\nabcNEXT";
        const auto res = parse_wire("GET", wire);
        const auto* parsed = res.get_if<http1_parsed_client_response_head>();
        ASSERT_TRUE(parsed != nullptr && parsed->head().headers().front().value() == ce && require_known_length(parsed->plan()).content_length() == 3U && std::string_view(wire).substr(res.consumed_bytes(), 3) == "abc" && std::string_view(wire).substr(res.consumed_bytes() + 3) == "NEXT");
        const auto coding = ruvia::parse_http_content_coding_headers(parsed->head().headers());
        const bool unsupported = ce == "future-coding";
        EXPECT_TRUE((coding.unsupported() != nullptr) == unsupported && (coding.invalid() != nullptr) == !unsupported);
    }
}

TEST(Ruvia, http_client_informational_chains_and_closing_1xx_handling) {
    constexpr std::string_view p102 = "HTTP/1.1 102 Processing\r\n\r\n";
    constexpr std::string_view p103 = "HTTP/1.1 103 Early Hints\r\nLink: </style.css>; rel=preload; as=style\r\n\r\n";
    constexpr std::string_view fin_head = "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: 12\r\n\r\n";
    const std::string wire = std::string(p102) + std::string(p103) + std::string(fin_head) + std::string(following_get_response);
    std::string_view rem(wire);
    auto head_p = https_parser({.method_ = "HEAD"});
    std::size_t consumed = 0;
    const auto h1 = parse_ok(head_p, rem, &consumed);
    ASSERT_TRUE(h1.head().status() == ruvia::http_status::processing && h1.plan().informational() && consumed == p102.size());
    rem.remove_prefix(consumed);
    const auto h2 = parse_ok(head_p, rem, &consumed);
    ASSERT_TRUE(h2.head().status() == ruvia::http_status::early_hints && h2.plan().informational() && h2.head().header("Link") == "</style.css>; rel=preload; as=style" && consumed == p103.size());
    rem.remove_prefix(consumed);
    ASSERT_TRUE(head_p.parse(rem.substr(0, fin_head.size() - 1)).holds<decode_need_input>());
    const auto h3 = parse_ok(head_p, rem, &consumed);
    ASSERT_TRUE(h3.head().status() == ruvia::http_status::ok && h3.head().content_length() == 12U && h3.head().header("Content-Type") == "text/html; charset=utf-8" && !h3.head().header("Link") && has_framing(h3.plan(), http1_framing_kind::no_content) && consumed == fin_head.size());
    rem.remove_prefix(consumed);
    std::array<char, 4> scratch{};
    client_body_decoder dec(h3.plan());
    const auto body = dec.decode(rem, scratch);
    ASSERT_TRUE(body.holds<decode_complete>() && body.consumed_bytes() == 0U);
    expect_following_get_response(rem);

    // 300x 103 Early Hints -> 100 Continue -> final 200 preserves boundary & throws after terminal.
    const http_request_head_view expect_post{.method_ = "POST", .content_ = http_request_content_plan::bytes("payload"), .expectation_ = ruvia::http_client_request_expectation::continue_};
    auto long_p = https_parser(expect_post);
    constexpr std::string_view hints = "HTTP/1.1 103 Early Hints\r\nLink: </asset>; rel=preload\r\n\r\n";
    for (std::size_t i = 0; i < 300; ++i) {
        const auto interim = parse_plan(long_p, hints, &consumed);
        ASSERT_TRUE(interim.informational() && !interim.request_content_signal() && consumed == hints.size());
    }
    EXPECT_EQ(parse_plan(long_p, "HTTP/1.1 100 Continue\r\n\r\n").request_content_signal(), http_client_request_content_signal::continue_);
    EXPECT_EQ(long_p.complete_request_content(), http1_client_request_content_completion_status::completed);
    constexpr std::string_view final_wire = "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nabcNEXT";
    const auto fin = parse_ok(long_p, final_wire, &consumed);
    EXPECT_TRUE(fin.head().status().value() == 200U && require_known_length(fin.plan()).content_length() == 3U && final_wire.substr(consumed) == "abcNEXT" && !fin.plan().request_content_signal());
    EXPECT_THROW((void)long_p.parse({}), std::exception);

    // A closing interim head stops the exchange at its own boundary, even
    // when a 100 would otherwise release the pending request content.
    for (const std::string_view interim : {"HTTP/1.1 100 Continue\r\nConnection: close\r\n\r\n", "HTTP/1.1 103 Early Hints\r\nConnection: keep-alive\r\nConnection: ClOsE\r\n\r\n", "HTTP/1.0 100 Continue\r\nTransfer-Encoding: chunked\r\n\r\n", "HTTP/1.0 103 Early Hints\r\nConnection: keep-alive\r\nTransfer-Encoding: gzip\r\nContent-Length: 0\r\n\r\n"}) {
        auto parser = https_parser(expect_post);
        const auto closing = parse_plan(parser, std::string(interim) + std::string(fin_head), &consumed);
        EXPECT_TRUE(closing.informational() && consumed == interim.size() && closing.close_policy() == http1_close_policy::close_after_response);
        EXPECT_EQ(closing.request_content_signal(), http_client_request_content_signal::exchange_complete);
        EXPECT_EQ(parser.state(), ruvia::codec_state::finished);
        EXPECT_THROW((void)parser.parse(fin_head), std::logic_error);
    }

    // A nonpersistent HTTP/1.0 interim response still permits the final
    // response, but a later HTTP/1.1 head cannot restore connection reuse.
    for (const bool keep_alive : {false, true}) {
        auto parser = https_parser(expect_post);
        const auto interim = parse_plan(parser, keep_alive ? "HTTP/1.0 100 Continue\r\nConnection: keep-alive\r\n\r\n" : "HTTP/1.0 100 Continue\r\n\r\n");
        ASSERT_TRUE(interim.informational() && interim.close_policy() == http1_close_policy::allow_reuse);
        EXPECT_EQ(interim.request_content_signal(), http_client_request_content_signal::continue_);
        EXPECT_EQ(parser.complete_request_content(), http1_client_request_content_completion_status::completed);
        ASSERT_TRUE(parse_plan(parser, p103).informational());
        const auto final = parse_plan(parser, following_get_response);
        EXPECT_EQ(require_known_length(final).content_length(), 2U);
        EXPECT_EQ(final.close_policy(), keep_alive ? http1_close_policy::allow_reuse : http1_close_policy::close_after_response);
    }

    auto req_close_p = https_parser({.method_ = "GET"}, {.close_policy_ = http1_close_policy::close_after_response});
    EXPECT_EQ(parse_plan(req_close_p, "HTTP/1.1 103 Early Hints\r\n\r\n").close_policy(), http1_close_policy::allow_reuse);
    const auto rc204 = parse_plan(req_close_p, "HTTP/1.1 204 No Content\r\n\r\n");
    EXPECT_TRUE(has_framing(rc204, http1_framing_kind::no_content) && rc204.close_policy() == http1_close_policy::close_after_response);
}

TEST(Ruvia, http_client_expect_continue_signals_and_timeout_release) {
    const http_request_head_view post_req{.method_ = "POST", .content_ = http_request_content_plan::bytes("payload"), .expectation_ = ruvia::http_client_request_expectation::continue_};

    std::array<char, 512> buf{};
    auto prep = ruvia::prepare_http1_client_request(http_origin_view(ruvia::http_scheme::https, {.host_ = "example.test"}), post_req, buf);
    auto* prepared = std::get_if<ruvia::prepared_http1_client_request>(&prep);
    ASSERT_TRUE(prepared != nullptr && prepared->continue_gated());
    http1_client_response_parser lc(std::move(*prepared).take_exchange_state());
    const auto lc103 = parse_plan(lc, "HTTP/1.1 103 Early Hints\r\n\r\n");
    EXPECT_TRUE(lc103.informational() && !lc103.request_content_signal());
    EXPECT_EQ(parse_plan(lc, "HTTP/1.1 100 Continue\r\n\r\n").request_content_signal(), http_client_request_content_signal::continue_);
    EXPECT_FALSE(parse_plan(lc, "HTTP/1.1 100 Continue\r\n\r\n").request_content_signal());
    EXPECT_EQ(lc.complete_request_content(), http1_client_request_content_completion_status::completed);
    EXPECT_EQ(lc.complete_request_content(), http1_client_request_content_completion_status::already_complete);
    EXPECT_FALSE(parse_plan(lc, "HTTP/1.1 201 Created\r\nContent-Length: 0\r\n\r\n").request_content_signal());
    EXPECT_THROW((void)lc.parse("HTTP/1.1 204 No Content\r\n\r\n"), std::exception);
    EXPECT_EQ(lc.complete_request_content(), http1_client_request_content_completion_status::exchange_terminal);

    // Final after 100 Continue, early 417, and timeout-released streaming POST.
    for (const bool closing : {false, true}) {
        auto p = https_parser(post_req);
        (void)parse_plan(p, "HTTP/1.1 100 Continue\r\n\r\n");
        const auto fin = parse_plan(p, closing ? "HTTP/1.1 413 Content Too Large\r\nConnection: close\r\nContent-Length: 0\r\n\r\n" : "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
        EXPECT_TRUE(fin.close_policy() == (closing ? http1_close_policy::close_after_response : http1_close_policy::allow_reuse) && fin.request_content_signal() == (closing ? std::optional(http_client_request_content_signal::exchange_complete) : std::nullopt));
    }
    for (const bool completed : {false, true}) {
        auto p = https_parser(post_req);
        if (completed) {
            EXPECT_EQ(p.complete_request_content(), http1_client_request_content_completion_status::completed);
        }
        const auto fin = parse_plan(p, "HTTP/1.1 417 Expectation Failed\r\nContent-Length: 0\r\n\r\n");
        EXPECT_TRUE(fin.close_policy() == (completed ? http1_close_policy::allow_reuse : http1_close_policy::close_after_response) && fin.request_content_signal() == (completed ? std::nullopt : std::optional(http_client_request_content_signal::exchange_complete)));
    }
    const http_request_head_view stream_req{.method_ = "POST", .target_ = "/upload", .content_ = http_request_content_plan::streaming(6), .expectation_ = ruvia::http_client_request_expectation::continue_};
    for (const bool closing : {false, true}) {
        auto p = https_parser(stream_req);
        p.release_request_content();
        const auto fin = parse_plan(p, closing ? "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n" : "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
        EXPECT_TRUE(has_framing(fin, http1_framing_kind::known_length) && fin.close_policy() == (closing ? http1_close_policy::close_after_response : http1_close_policy::allow_reuse) && fin.request_content_signal() == (closing ? std::optional(http_client_request_content_signal::exchange_complete) : std::nullopt));
    }
}

TEST(Ruvia, http1_client_local_close_does_not_cancel_a_released_upload) {
    const auto close = http1_client_request_wire_policy{.close_policy_ = http1_close_policy::close_after_response};
    const http_request_head_view upload{.method_ = "POST", .content_ = http_request_content_plan::streaming(6), .expectation_ = ruvia::http_client_request_expectation::continue_};
    for (const bool continued : {false, true}) {
        auto parser = https_parser(upload, close);
        if (continued) {
            EXPECT_EQ(parse_plan(parser, "HTTP/1.1 100 Continue\r\n\r\n").request_content_signal(), http_client_request_content_signal::continue_);
        } else {
            parser.release_request_content();
        }
        const auto early = parse_plan(parser, "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\n");
        EXPECT_EQ(early.close_policy(), http1_close_policy::close_after_response);
        EXPECT_FALSE(early.request_content_signal());
    }

    auto gated = https_parser(upload, close);
    EXPECT_EQ(parse_plan(gated, "HTTP/1.1 417 Expectation Failed\r\nContent-Length: 0\r\n\r\n").request_content_signal(), http_client_request_content_signal::exchange_complete);
    auto released = https_parser(upload, close);
    released.release_request_content();
    EXPECT_EQ(parse_plan(released, "HTTP/1.1 413 Content Too Large\r\nConnection: close\r\nContent-Length: 0\r\n\r\n").request_content_signal(), http_client_request_content_signal::exchange_complete);
}

TEST(Ruvia, http1_client_connect_udp_validates_switch_and_closes_on_rejection) {
    constexpr http_header_view capsule[]{{"Capsule-Protocol", "?1"}};
    const http_request_head_view request{.protocol_ = "connect-udp", .target_ = "/udp", .headers_ = capsule};
    constexpr std::string_view hints = "HTTP/1.1 103 Early Hints\r\n\r\n";
    constexpr std::string_view switched = "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: ,\r\n Connect-UDP\r\nCapsule-Protocol: ?1\r\n\r\n";
    auto success = https_parser(request);
    ASSERT_TRUE(parse_plan(success, hints).informational());
    std::size_t consumed = 0;
    const auto wire = std::string(switched) + "capsule bytes";
    const auto parsed = parse_with_prefix_splits(success, wire, switched.size(), &consumed);
    EXPECT_TRUE(parsed.plan().protocol_upgrade());
    EXPECT_EQ(std::string_view(wire).substr(consumed), "capsule bytes");

    for (const std::string_view fields : {"Upgrade: connect-udp\r\nUpgrade: ,", "Upgrade: connect-udp, connect-udp", "Upgrade: connect-udp\r\nContent-Length: 0", "Upgrade: connect-udp\r\nContent-Type: application/octet-stream", "Upgrade: connect-udp\r\nTransfer-Encoding: chunked", "Upgrade: connect-ip", "Upgrade: other"}) {
        auto parser = https_parser(request);
        const auto result = parser.parse("HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\n" + std::string(fields) + "\r\n\r\n");
        expect_parse_err(result, http1_client_response_parse_error::invalid_protocol_switch);
        EXPECT_EQ(parser.state(), ruvia::codec_state::failed);
    }

    auto rejection = https_parser(request);
    ASSERT_TRUE(parse_plan(rejection, hints).informational());
    const auto refused = parse_plan(rejection, "HTTP/1.1 403 Forbidden\r\nContent-Length: 3\r\n\r\nno!");
    EXPECT_EQ(require_known_length(refused).content_length(), 3U);
    EXPECT_EQ(refused.close_policy(), http1_close_policy::close_after_response);
    const http_header_view offer[]{{"Connection", "Upgrade"}, {"Upgrade", "echo"}};
    auto ordinary = https_parser({.headers_ = offer});
    EXPECT_EQ(parse_plan(ordinary, following_get_response).close_policy(), http1_close_policy::allow_reuse);
}

TEST(Ruvia, http1_client_capsule_upgrade_checks_both_heads_only_on_switch) {
    constexpr http_header_view offer[]{{"Connection", "Upgrade"}, {"Upgrade", "echo/1, websocket"}};
    constexpr http_header_view indicated[]{offer[0], offer[1], {"Capsule-Protocol", "?1"}};
    constexpr std::string_view switched = "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: echo/1\r\n";
    for (const auto field : {"Content-Length: 0", "Transfer-Encoding: chunked", "Content-Type: text/plain"}) {
        auto from_request = https_parser({.headers_ = indicated});
        expect_parse_err(from_request.parse(std::string(switched) + field + "\r\n\r\n"), http1_client_response_parse_error::invalid_protocol_switch);
        auto from_response = https_parser({.headers_ = offer});
        expect_parse_err(from_response.parse(std::string(switched) + field + "\r\nCapsule-Protocol: ?1;ext\r\n\r\n"), http1_client_response_parse_error::invalid_protocol_switch);
    }

    const auto accepted = std::string(switched) + "Capsule-Protocol: ?1\r\n\r\n";
    auto with_length = https_parser({.headers_ = offer, .content_ = http_request_content_plan::bytes("")});
    expect_parse_err(with_length.parse(accepted), http1_client_response_parse_error::invalid_protocol_switch);
    auto clean = https_parser({.headers_ = offer});
    EXPECT_TRUE(parse_plan(clean, accepted).protocol_upgrade());
    for (const auto ignored : {"?0", "token", "?1\r\nCapsule-Protocol: ?1"}) {
        auto ordinary = https_parser({.headers_ = offer});
        EXPECT_TRUE(parse_plan(ordinary, std::string(switched) + "Content-Type: text/plain\r\nCapsule-Protocol: " + ignored + "\r\n\r\n").protocol_upgrade());
    }
    auto websocket = https_parser({.headers_ = indicated});
    EXPECT_TRUE(parse_plan(websocket, "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: WebSocket\r\nContent-Type: text/plain\r\n\r\n").protocol_upgrade());
    auto rejected = https_parser({.headers_ = indicated});
    const auto plan = parse_plan(rejected, "HTTP/1.1 403 Forbidden\r\nContent-Type: text/plain\r\nContent-Length: 3\r\n\r\nno!");
    EXPECT_EQ(require_known_length(plan).content_length(), 3U);
    EXPECT_EQ(plan.close_policy(), http1_close_policy::allow_reuse);
}

TEST(Ruvia, http1_client_explicit_masque_offer_checks_the_selected_protocol) {
    constexpr http_header_view offer[]{{"Connection", "Upgrade"}, {"Upgrade", "echo"}, {"Upgrade", "Connect-UDP, Connect-IP"}, {"Capsule-Protocol", "?1"}};
    const http_request_head_view request{.target_ = "/proxy", .headers_ = offer};
    for (const std::string_view selection : {"connect-udp, echo", "connect-udp\r\nContent-Length: 0", "echo\r\nUpgrade: connect-udp", "connect-ip, connect-udp", "connect-IP\r\nContent-Type: text/plain"}) {
        auto parser = https_parser(request);
        expect_parse_err(parser.parse("HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: " + std::string(selection) + "\r\n\r\n"), http1_client_response_parse_error::invalid_protocol_switch);
    }
    for (const std::string_view selection : {"connect-udp\r\nCapsule-Protocol: ?1", "CONNECT-IP", "echo", ",\r\n Connect-UDP\r\nX-Trace: first\r\n second folded field", "\r\n Connect-IP\r\nX-Trace: first\r\n second folded field"}) {
        auto parser = https_parser(request);
        const auto wire = "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: " + std::string(selection) + "\r\n\r\nstream";
        std::size_t consumed = 0;
        EXPECT_TRUE(parse_plan(parser, wire, &consumed).protocol_upgrade());
        EXPECT_EQ(std::string_view(wire).substr(consumed), "stream");
    }
    for (const auto protocol : {"connect-udp", "connect-ip"}) {
        const http_header_view fields[]{offer[0], {"Upgrade", protocol}};
        auto rejected = https_parser({.headers_ = fields});
        EXPECT_EQ(parse_plan(rejected, "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n\r\n").close_policy(), http1_close_policy::close_after_response);
    }
}

TEST(Ruvia, http_client_upgrade_content_completion_and_continue_interaction) {
    const http_header_view up_hdrs[] = {{"Connection", "Upgrade"}, {"Upgrade", "websocket"}};
    constexpr std::string_view sw101 = "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n\r\n";
    const http_request_head_view expect_up{.method_ = "POST", .headers_ = up_hdrs, .content_ = http_request_content_plan::bytes("payload"), .expectation_ = ruvia::http_client_request_expectation::continue_};

    auto p1 = https_parser(expect_up);
    expect_parse_err(p1.parse(sw101), http1_client_response_parse_error::invalid_protocol_switch);
    EXPECT_THROW((void)p1.parse(sw101), std::exception);

    auto p2 = https_parser(expect_up);
    (void)parse_plan(p2, "HTTP/1.1 100 Continue\r\n\r\n");
    expect_parse_err(p2.parse(sw101), http1_client_response_parse_error::invalid_protocol_switch);

    auto missing_continue = https_parser(expect_up);
    missing_continue.release_request_content();
    ASSERT_EQ(missing_continue.complete_request_content(), http1_client_request_content_completion_status::completed);
    expect_parse_err(missing_continue.parse(sw101), http1_client_response_parse_error::invalid_protocol_switch);

    for (const bool continue_first : {false, true}) {
        auto p = https_parser(expect_up);
        p.release_request_content();
        if (continue_first) {
            EXPECT_FALSE(parse_plan(p, "HTTP/1.1 100 Continue\r\n\r\n").request_content_signal());
        }
        ASSERT_EQ(p.complete_request_content(), http1_client_request_content_completion_status::completed);
        if (!continue_first) {
            EXPECT_FALSE(parse_plan(p, "HTTP/1.1 100 Continue\r\n\r\n").request_content_signal());
        }
        EXPECT_TRUE(parse_plan(p, sw101).protocol_upgrade());
    }

    const http_request_head_view post_up{.method_ = "POST", .headers_ = up_hdrs, .content_ = http_request_content_plan::bytes("payload")};
    auto inc = https_parser(post_up);
    expect_parse_err(inc.parse(sw101), http1_client_response_parse_error::invalid_protocol_switch);
    auto done = https_parser(post_up);
    EXPECT_EQ(done.complete_request_content(), http1_client_request_content_completion_status::completed);
    EXPECT_TRUE(parse_plan(done, sw101).protocol_upgrade());

    // RFC 9112 §6.1 closes at the faulty message, before any switch.
    auto ws_p = https_parser({.headers_ = up_hdrs});
    const auto faulty = parse_plan(ws_p, "HTTP/1.0 103 Early Hints\r\nTransfer-Encoding: chunked\r\n\r\n");
    EXPECT_EQ(faulty.close_policy(), http1_close_policy::close_after_response);
    EXPECT_THROW((void)ws_p.parse(sw101), std::logic_error);
}

TEST(Ruvia, http_client_switching_protocols_wire_agreement_and_many_fields) {
    const http_header_view multi_offer[] = {{"Connection", "keep-alive, Upgrade"}, {"Upgrade", "websocket, IRC/6.9"}};
    const http_header_view ws_offer[] = {{"Connection", "Upgrade"}, {"Upgrade", "websocket"}};
    const http_header_view closing_offer[] = {{"Connection", "close, Upgrade"}, {"Upgrade", "websocket"}};

    const auto ws = parse_head("GET", "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: WebSocket", http1_close_policy::allow_reuse, multi_offer);
    EXPECT_TRUE(ws.head().status() == ruvia::http_status::switching_protocols && ws.plan().protocol_upgrade() && !ws.plan().connect_tunnel());
    EXPECT_TRUE(plan_of("GET", "HTTP/1.1 101 Switching Protocols\r\nConnection: upgrade\r\nUpgrade: irc/6.9", http1_close_policy::allow_reuse, multi_offer).protocol_upgrade());
    EXPECT_TRUE(parse_fails("GET", "HTTP/1.1 101 Switching Protocols\r\nConnection: upgrade\r\nUpgrade: IRC/6.10", http1_close_policy::allow_reuse, multi_offer));

    const auto reusable = parse_head("GET", "HTTP/1.0 200 OK\r\nConnection: , keep-alive,\r\nContent-Length: 0");
    EXPECT_TRUE(has_framing(reusable.plan(), http1_framing_kind::known_length) && reusable.plan().close_policy() == http1_close_policy::allow_reuse && reusable.head().protocol_version() == http_protocol_version::http10);
    EXPECT_EQ(parse_failure_error("GET", "HTTP/1.1 200 OK\r\nConnection: close;invalid\r\nContent-Length: 0"), http1_client_response_parse_error::invalid_connection);
    EXPECT_EQ(parse_failure_error("GET", "HTTP/1.1 200 OK\r\nUpgrade: websocket/\r\nContent-Length: 0"), http1_client_response_parse_error::invalid_upgrade);
    const auto advertised = plan_of("GET", "HTTP/1.1 200 OK\r\nUpgrade: websocket\r\nContent-Length: 0");
    EXPECT_TRUE(require_known_length(advertised).content_length() == 0U && advertised.close_policy() == http1_close_policy::allow_reuse);
    EXPECT_TRUE(plan_of("GET", "HTTP/1.1 101 Switching Protocols\r\nConnection: , Upgrade,\r\nUpgrade: , websocket,", http1_close_policy::allow_reuse, ws_offer).protocol_upgrade());

    for (const std::string_view opt : {"Content-Length", "Transfer-Encoding"}) {
        EXPECT_EQ(parse_failure_error("GET", "HTTP/1.1 200 OK\r\nConnection: " + std::string(opt) + "\r\nContent-Length: 0"), http1_client_response_parse_error::invalid_connection);
    }
    for (const std::string_view opt : {"Set-Cookie", "X-Hop", "DATE", "Range", "Cache-Control", "Host", "Authorization", "Origin", "Cookie"}) {
        EXPECT_TRUE(has_framing(plan_of("GET", "HTTP/1.1 200 OK\r\nConnection: " + std::string(opt) + "\r\nSet-Cookie: sid=1\r\nX-Hop: local\r\nContent-Length: 0"), http1_framing_kind::known_length));
    }

    constexpr std::string_view valid_101 = "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: websocket";
    EXPECT_TRUE(parse_fails("GET", valid_101) && parse_fails("GET", valid_101, http1_close_policy::allow_reuse, closing_offer));
    for (const std::string_view bad : {"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket", "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade", "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: IRC", "HTTP/1.0 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: websocket"}) {
        EXPECT_TRUE(parse_fails("GET", bad, http1_close_policy::allow_reuse, ws_offer)) << bad;
    }
    for (const std::string_view framing : {"Content-Length: 0\r\n", "Content-Length: 5\r\n", "Transfer-Encoding: chunked\r\n"}) {
        const std::string head = std::string(valid_101) + "\r\n" + std::string(framing) + "\r\n";
        const auto switched = parse_wire("GET", head + "protocol_bytes", http1_close_policy::allow_reuse, ws_offer);
        ASSERT_TRUE(switched.holds<http1_parsed_client_response_head>() && switched.get_if<http1_parsed_client_response_head>()->plan().protocol_upgrade() && switched.consumed_bytes() == head.size());
    }

    // Upgrade after 160 repeated response fields validates offered protocol.
    const auto many_ok_wire = repeated_response_wire("HTTP/1.1 101 Switching Protocols", "Connection: Upgrade\r\nUpgrade: irc/6.9\r\n");
    const auto many_ok = parse_wire("GET", many_ok_wire, http1_close_policy::allow_reuse, multi_offer);
    const auto* parsed = many_ok.get_if<http1_parsed_client_response_head>();
    ASSERT_TRUE(parsed != nullptr && parsed->head().status() == ruvia::http_status::switching_protocols && many_ok.consumed_bytes() == many_ok_wire.size() && parsed->plan().protocol_upgrade());
    const auto fields = parsed->head().headers();
    ASSERT_EQ(fields.size(), repeated_field_count + 2);
    for (std::size_t i = 0; i < repeated_field_count; ++i) {
        EXPECT_TRUE(fields[i].name() == "X-Repeat" && fields[i].value() == "value-" + std::to_string(i));
    }
    EXPECT_TRUE(fields[repeated_field_count].name() == "Connection" && fields[repeated_field_count].value() == "Upgrade" && fields.back().name() == "Upgrade" && fields.back().value() == "irc/6.9");
    expect_parse_err(parse_wire("GET", repeated_response_wire("HTTP/1.1 101 Switching Protocols", "Connection: Upgrade\r\nUpgrade: IRC/6.10\r\n"), http1_close_policy::allow_reuse, multi_offer), http1_client_response_parse_error::invalid_protocol_switch);
    expect_parse_err(parse_wire("GET", many_ok_wire), http1_client_response_parse_error::invalid_protocol_switch);
}

TEST(Ruvia, http1_client_connect_handoff_requires_a_live_transport) {
    for (const std::string_view head : {"HTTP/1.1 200 OK\r\nConnection: X-Hop\r\ncOnNeCtIoN: keep-alive, ClOsE", "HTTP/1.1 204 No Content\r\nConnection: close", "HTTP/1.0 200 OK\r\nConnection: close"}) {
        const auto result = parse_result("CONNECT", head);
        expect_parse_err(result, http1_client_response_parse_error::invalid_connection);
        EXPECT_EQ(result.consumed_bytes(), 0U);
    }
    expect_parse_err(parse_result("CONNECT", "HTTP/1.0 200 OK\r\nConnection: keep-alive\r\nTransfer-Encoding: chunked"), http1_client_response_parse_error::invalid_transfer_encoding);

    // A request-side close does not preclude successful CONNECT. The first
    // octet after the empty line belongs to the tunnel, not HTTP framing.
    for (const std::string_view wire : {"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Length: 3\r\n\r\nxyz", "HTTP/1.1 206 Partial Content\r\n\r\nxyz", "HTTP/1.0 200 OK\r\n\r\nxyz"}) {
        const auto result = parse_wire("CONNECT", wire, http1_close_policy::close_after_response);
        const auto* head = result.get_if<http1_parsed_client_response_head>();
        ASSERT_NE(head, nullptr);
        EXPECT_TRUE(head->plan().connect_tunnel());
        EXPECT_EQ(wire.substr(result.consumed_bytes()), "xyz");
    }
}

TEST(Ruvia, http_client_connect_tunnel_exchange_ownership_and_prefix_guards) {
    for (const std::string_view ok : {"HTTP/1.1 200 Connection Established\r\nContent-Length: invalid\r\nTransfer-Encoding: chunked;invalid=parameter", "HTTP/1.1 200 Connection Established", "HTTP/1.1 205 Reset Content", "HTTP/1.1 299 Tunnel Established"}) {
        EXPECT_TRUE(plan_of("CONNECT", ok).connect_tunnel()) << ok;
    }
    EXPECT_TRUE(has_framing(plan_of("connect", "HTTP/1.1 200 OK"), http1_framing_kind::close_delimited));

    for (const auto& [resp, kind] : {std::pair<std::string_view, http1_framing_kind>{"HTTP/1.1 407 Proxy Authentication Required\r\nContent-Length: 0", http1_framing_kind::known_length}, {"HTTP/1.1 403 Forbidden\r\nContent-Length: 3", http1_framing_kind::known_length}, {"HTTP/1.0 407 Proxy Authentication Required\r\nConnection: keep-alive\r\nContent-Length: 0", http1_framing_kind::known_length}, {"HTTP/1.1 502 Bad Gateway\r\nTransfer-Encoding: chunked", http1_framing_kind::chunked}, {"HTTP/1.1 304 Not Modified", http1_framing_kind::no_content}}) {
        const auto rej = plan_of("CONNECT", resp);
        EXPECT_TRUE(has_framing(rej, kind) && rej.close_policy() == http1_close_policy::close_after_response) << resp;
    }
    const auto ordinary = plan_of("GET", "HTTP/1.1 407 Proxy Authentication Required\r\nContent-Length: 0");
    EXPECT_TRUE(has_framing(ordinary, http1_framing_kind::known_length) && ordinary.close_policy() == http1_close_policy::allow_reuse);

    // Exchange state owns HEAD method and Upgrade tokens after caller mutates source strings.
    std::array<char, 512> wire{};
    std::string method = "HEAD";
    auto prep_h = ruvia::prepare_http1_client_request(http_origin_view(ruvia::http_scheme::https, {.host_ = "example.test"}), {.method_ = method, .target_ = "/resource"}, wire);
    auto head_state = std::move(std::get<ruvia::prepared_http1_client_request>(prep_h)).take_exchange_state();
    method.assign("GET");
    http1_client_response_parser head_parser(std::move(head_state));
    EXPECT_TRUE(has_framing(parse_plan(head_parser, "HTTP/1.1 200 OK\r\nContent-Length: 7\r\n\r\n"), http1_framing_kind::no_content));

    std::string conn = "Upgrade";
    std::string proto = "websocket";
    const http_header_view hdrs[] = {{"Connection", conn}, {"Upgrade", proto}};
    auto prep_u = ruvia::prepare_http1_client_request(http_origin_view(ruvia::http_scheme::https, {.host_ = "example.test"}), {.method_ = "GET", .target_ = "/socket", .headers_ = hdrs}, wire);
    auto up_state = std::move(std::get<ruvia::prepared_http1_client_request>(prep_u)).take_exchange_state();
    conn.assign("close");
    proto.assign("not-websocket");
    http1_client_response_parser up_parser(std::move(up_state));
    EXPECT_TRUE(parse_plan(up_parser, "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n\r\n").protocol_upgrade());

    // Shrunk prefix rejected with std::logic_error; boundary \r / \n split completes cleanly.
    for (const auto& [first, shrunk] : {std::pair<std::string_view, std::string_view>{"HTTP/1.1 200", "HTT"}, {"HTTP/1.1 200 OK\r\nX-A: 1\r\n", "HTTP/1.1 200 OK\r\n"}}) {
        auto parser = https_parser({.method_ = "GET"});
        ASSERT_TRUE(parser.parse(first).holds<decode_need_input>());
        EXPECT_THROW((void)parser.parse(shrunk), std::logic_error);
    }
    auto crlf_parser = https_parser({.method_ = "GET"});
    ASSERT_TRUE(crlf_parser.parse("HTTP/1.1 200 OK\r\nX-A: 1\r\n\r").holds<decode_need_input>());
    const auto crlf_ok = parse_ok(crlf_parser, "HTTP/1.1 200 OK\r\nX-A: 1\r\n\r\n");
    EXPECT_EQ(crlf_ok.head().header("X-A"), "1");
}

}  // namespace client_response_tests
