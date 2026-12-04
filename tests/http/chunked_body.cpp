#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "ruvia/http1_chunked_body.h"
#include "ruvia/http_header.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"

namespace {

using ruvia::decode_need_input;
using ruvia::decode_output;
using ruvia::decoder_state;
using ruvia::http1_chunk_decode_complete;
using ruvia::http1_chunk_decode_failure;
using ruvia::http1_chunked_body_decoder;
using ruvia::protocol_byte_limit;

template <typename decoder_type>
concept chunk_decode_available = requires(decoder_type&& decoder) {
    std::forward<decoder_type>(decoder).decode(std::string_view{});
};

static_assert(chunk_decode_available<http1_chunked_body_decoder&>);
static_assert(!chunk_decode_available<http1_chunked_body_decoder>);

// Published trailer fields as "name=value;" in received order.
std::string rendered(std::span<const ruvia::http_header> fields) {
    std::string text;
    for (const auto& field : fields) {
        text.append(field.name()).append("=").append(field.value()).append(";");
    }
    return text;
}

}  // namespace

TEST(Ruvia, protocol_byte_limit_has_no_numeric_sentinel) {
    const auto unlimited = protocol_byte_limit::unlimited();
    EXPECT_TRUE(!unlimited.is_limited());
    EXPECT_TRUE(!unlimited.exceeds((std::numeric_limits<std::size_t>::max)()));
    EXPECT_TRUE(unlimited.addition_exceeds((std::numeric_limits<std::size_t>::max)(), 1));

    const auto limited = protocol_byte_limit::limited(8);
    EXPECT_TRUE(limited.is_limited());
    EXPECT_TRUE(!limited.exceeds(8));
    EXPECT_TRUE(limited.exceeds(9));
    EXPECT_TRUE(!limited.addition_exceeds(3, 5));
    EXPECT_TRUE(limited.addition_exceeds(3, 6));

    const auto maximum = (std::numeric_limits<std::size_t>::max)();
    const auto finite_maximum = protocol_byte_limit::limited(maximum);
    EXPECT_TRUE(finite_maximum.is_limited());
    EXPECT_TRUE(!finite_maximum.exceeds(maximum));
    EXPECT_TRUE(finite_maximum.addition_exceeds(maximum, 1));

    bool rejected_zero = false;
    try {
        (void)protocol_byte_limit::limited(0);
    } catch (const std::invalid_argument&) {
        rejected_zero = true;
    }
    EXPECT_TRUE(rejected_zero);
}

TEST(Ruvia, protocol_byte_limit_rejects_negative_sources_without_weakening_body_admission) {
    auto retained = protocol_byte_limit::limited(2);
    for (const auto source : std::array<std::int64_t, 2>{(std::numeric_limits<std::int64_t>::min)(), -1}) {
        bool rejected = false;
        try {
            retained = protocol_byte_limit::limited(source);
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        EXPECT_TRUE(rejected);
    }
    http1_chunked_body_decoder exact({.body_limit_ = retained});
    constexpr std::string_view wire = "2\r\nok\r\n0\r\n\r\n";
    const auto admitted = exact.decode(wire);
    EXPECT_TRUE(admitted.holds<decode_output>());
    if (const auto* chunk = admitted.get_if<decode_output>()) {
        EXPECT_EQ(chunk->bytes(), "ok");
        const auto terminal = exact.decode(wire.substr(admitted.consumed_bytes()));
        EXPECT_TRUE(terminal.holds<http1_chunk_decode_complete>());
    }
    http1_chunked_body_decoder excess({.body_limit_ = retained});
    const auto refused = excess.decode("3\r\nbad\r\n0\r\n\r\n");
    EXPECT_TRUE(refused.holds<http1_chunk_decode_failure>());
    if (const auto* failure = refused.get_if<http1_chunk_decode_failure>()) {
        EXPECT_TRUE(failure->error() == ruvia::http1_chunk_decode_error::body_limit_exceeded);
    }
}

TEST(Ruvia, chunked_body_decoder_reports_typed_size_and_limit_failures) {
    http1_chunked_body_decoder invalid({.body_limit_ = protocol_byte_limit::unlimited()});
    const auto invalid_result = invalid.decode("xyz\r\n");
    ASSERT_TRUE(invalid_result.holds<http1_chunk_decode_failure>());
    EXPECT_TRUE(invalid_result.get_if<http1_chunk_decode_failure>()->error() == ruvia::http1_chunk_decode_error::invalid_framing);
    EXPECT_EQ(ruvia::make_http_protocol_error(invalid_result.get_if<http1_chunk_decode_failure>()->error()).status(), ruvia::http_status::bad_request);
    const auto repeated_invalid = invalid.decode("0\r\n\r\n");
    ASSERT_TRUE(repeated_invalid.holds<http1_chunk_decode_failure>());
    EXPECT_TRUE(repeated_invalid.get_if<http1_chunk_decode_failure>()->error() == ruvia::http1_chunk_decode_error::invalid_framing);
    EXPECT_EQ(repeated_invalid.consumed_bytes(), std::size_t{0});

    http1_chunked_body_decoder single_limit({.body_limit_ = protocol_byte_limit::limited(10)});
    const auto single_limit_result = single_limit.decode("b\r\n");
    ASSERT_TRUE(single_limit_result.holds<http1_chunk_decode_failure>());
    EXPECT_TRUE(single_limit_result.get_if<http1_chunk_decode_failure>()->error() == ruvia::http1_chunk_decode_error::body_limit_exceeded);
    EXPECT_EQ(ruvia::make_http_protocol_error(single_limit_result.get_if<http1_chunk_decode_failure>()->error()).status(), ruvia::http_status::content_too_large);
    EXPECT_EQ(single_limit_result.consumed_bytes(), std::size_t{3});

    http1_chunked_body_decoder accumulated({.body_limit_ = protocol_byte_limit::limited(10)});
    const std::string_view wire = "8\r\n12345678\r\n5\r\nabcde\r\n0\r\n\r\n";
    const auto first = accumulated.decode(wire);
    EXPECT_TRUE(first.holds<decode_output>());
    const auto second = accumulated.decode(wire.substr(first.consumed_bytes()));
    ASSERT_TRUE(second.holds<http1_chunk_decode_failure>());
    EXPECT_TRUE(second.get_if<http1_chunk_decode_failure>()->error() == ruvia::http1_chunk_decode_error::body_limit_exceeded);
    EXPECT_EQ(ruvia::make_http_protocol_error(second.get_if<http1_chunk_decode_failure>()->error()).status(), ruvia::http_status::content_too_large);
}

TEST(Ruvia, chunked_body_decoder_separates_body_and_framing_limits) {
    http1_chunked_body_decoder tiny_body({.body_limit_ = protocol_byte_limit::limited(1)});
    constexpr std::string_view tiny_wire = "1\r\nx\r\n0\r\n\r\n";
    const auto body = tiny_body.decode(tiny_wire);
    EXPECT_TRUE(body.holds<decode_output>());
    if (const auto* chunk = body.get_if<decode_output>()) {
        EXPECT_EQ(chunk->bytes(), std::string_view("x"));
        const auto terminal = tiny_body.decode(tiny_wire.substr(body.consumed_bytes()));
        EXPECT_TRUE(terminal.holds<http1_chunk_decode_complete>());
    }

    // Size-line overhead has its own per-message budget, independent of the
    // body limit: three large lines that together stay within it all decode.
    std::string size_line = "1;x=";
    size_line.append(ruvia::max_http_header_bytes / 4 - size_line.size() - 2, 'a');
    size_line.append("\r\n");
    std::string wire;
    for (const char payload : std::string_view("xyz")) {
        wire.append(size_line);
        wire.push_back(payload);
        wire.append("\r\n");
    }
    wire.append("0\r\n\r\nNEXT");

    http1_chunked_body_decoder decoder({.body_limit_ = protocol_byte_limit::limited(3)});
    std::string decoded;
    std::string_view remaining = wire;
    for (std::size_t step = 0; step < 8; ++step) {
        const auto result_value = decoder.decode(remaining);
        remaining.remove_prefix(result_value.consumed_bytes());
        if (const auto* chunk = result_value.get_if<decode_output>()) {
            decoded.append(chunk->bytes());
            continue;
        }
        EXPECT_TRUE(result_value.holds<http1_chunk_decode_complete>());
        break;
    }
    EXPECT_EQ(decoded, "xyz");
    EXPECT_EQ(remaining, "NEXT");
}

TEST(Ruvia, chunked_body_decoder_accepts_unbounded_chunk_count) {
    constexpr std::size_t chunk_count = 20000;
    std::string wire;
    wire.reserve(chunk_count * 6 + 9);
    for (std::size_t index = 0; index < chunk_count; ++index) {
        wire.append("1\r\n");
        wire.push_back(static_cast<char>('a' + index % 26));
        wire.append("\r\n");
    }
    wire.append("0\r\n\r\nNEXT");

    http1_chunked_body_decoder decoder({.body_limit_ = protocol_byte_limit::limited(chunk_count)});
    std::size_t decoded_bytes = 0;
    bool ordered = true;
    std::string_view remaining = wire;
    for (;;) {
        const auto result_value = decoder.decode(remaining);
        remaining.remove_prefix(result_value.consumed_bytes());
        if (const auto* chunk = result_value.get_if<decode_output>()) {
            for (const char byte : chunk->bytes()) {
                ordered = ordered && byte == static_cast<char>('a' + decoded_bytes % 26);
                ++decoded_bytes;
            }
            continue;
        }
        EXPECT_TRUE(result_value.holds<http1_chunk_decode_complete>());
        break;
    }
    EXPECT_TRUE(ordered);
    EXPECT_EQ(decoded_bytes, chunk_count);
    EXPECT_EQ(remaining, "NEXT");
}

TEST(Ruvia, chunked_body_decoder_emits_zero_copy_chunks_and_preserves_pipeline) {
    http1_chunked_body_decoder decoder({.body_limit_ = protocol_byte_limit::limited(1024)});
    const std::string_view wire =
        "5\r\nhello\r\n"
        "6;ext=yes\r\n world\r\n"
        "0\r\nX-Trace: abc\r\n\r\nNEXT";

    std::size_t consumed = 0;
    std::string body;
    for (;;) {
        const auto result_value = decoder.decode(wire.substr(consumed));
        consumed += result_value.consumed_bytes();
        if (const auto* body_chunk = result_value.get_if<decode_output>()) {
            body.append(body_chunk->bytes());
            continue;
        }
        if (const auto* complete = result_value.get_if<http1_chunk_decode_complete>()) {
            EXPECT_EQ(rendered(complete->trailers()), "x-trace=abc;");
            break;
        }
        EXPECT_TRUE(!result_value.holds<decode_need_input>());
        break;
    }

    EXPECT_EQ(body, std::string("hello world"));
    EXPECT_EQ(wire.substr(consumed), std::string_view("NEXT"));
}

TEST(Ruvia, chunked_body_decoder_handles_single_byte_input_fragmentation) {
    http1_chunked_body_decoder decoder({.body_limit_ = protocol_byte_limit::limited(1024)});
    const std::string wire = "3\r\nabc\r\n2\r\nde\r\n0\r\n\r\n";
    std::string pending;
    std::string body;
    bool complete_value = false;

    for (const char byte : wire) {
        pending.push_back(byte);
        for (;;) {
            const auto result_value = decoder.decode(pending);
            if (const auto* body_chunk = result_value.get_if<decode_output>()) {
                body.append(body_chunk->bytes());
            }
            if (result_value.consumed_bytes() != 0) {
                pending.erase(0, result_value.consumed_bytes());
            }
            if (result_value.holds<http1_chunk_decode_complete>()) {
                complete_value = true;
                break;
            }
            if (result_value.holds<decode_need_input>()) {
                break;
            }
        }
    }

    EXPECT_TRUE(complete_value);
    EXPECT_EQ(body, std::string("abcde"));
    EXPECT_TRUE(pending.empty());
}

TEST(Ruvia, chunked_body_decoder_handles_chunk_extensions_at_every_split) {
    constexpr std::string_view wire =
        "A \t; Flag \t; Kind \t= \tToken\r\nabcdefghij\r\n"
        "b; note=\"semi; equals= quote\\\" slash\\\\ \xE9\";empty=\"\"\r\n01234567890\r\n"
        "000 \t; End=done\r\n"
        "X-Trace: \tfirst\r\nx-TRACE:\t second \t\r\nX-Empty:\r\n\r\nNEXT";
    constexpr auto message_size = wire.size() - std::string_view("NEXT").size();
    for (std::size_t split = 0; split <= message_size; ++split) {
        SCOPED_TRACE(split);
        http1_chunked_body_decoder decoder;
        std::size_t consumed = 0;
        std::string body;
        for (const auto end : {split, wire.size()}) {
            for (;;) {
                const auto step = decoder.decode(wire.substr(consumed, end - consumed), 3);
                consumed += step.consumed_bytes();
                ASSERT_LE(consumed, end);
                if (const auto* output = step.get_if<decode_output>()) {
                    ASSERT_GT(output->bytes().size(), 0U);
                    EXPECT_LE(output->bytes().size(), 3U);
                    body.append(output->bytes());
                    continue;
                }
                if (const auto* complete = step.get_if<http1_chunk_decode_complete>()) {
                    EXPECT_EQ(body, "abcdefghij01234567890");
                    EXPECT_EQ(rendered(complete->trailers()), "x-trace=first;x-trace=second;x-empty=;");
                    EXPECT_EQ(consumed, message_size);
                    EXPECT_EQ(wire.substr(consumed), "NEXT");
                    break;
                }
                ASSERT_TRUE(step.holds<decode_need_input>());
                ASSERT_LT(end, message_size);
                break;
            }
            if (decoder.state() == decoder_state::finished) {
                break;
            }
        }
        EXPECT_EQ(decoder.state(), decoder_state::finished);
    }
}

TEST(Ruvia, chunked_response_drains_bounded_output_before_split_trailer_terminator) {
    constexpr std::string_view first_chunk = "5;part=one\r\nhello\r";
    constexpr std::string_view second_chunk = "\n6;part=\"two; end\"\r\n world\r\n";
    constexpr std::string_view closing = "00;end\r\nX-Trace: alpha\r\nX-Check: done\r\n\r";
    constexpr std::string_view final_read = "\nHTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
    http1_chunked_body_decoder decoder({.trailer_message_ = ruvia::http1_trailer_message::response});
    std::string pending;
    std::string body;

    for (const auto fragment : {first_chunk, second_chunk, closing}) {
        pending.append(fragment);
        for (;;) {
            const auto step = decoder.decode(pending, 2);
            ASSERT_LE(step.consumed_bytes(), pending.size());
            if (const auto* output = step.get_if<decode_output>()) {
                ASSERT_FALSE(output->bytes().empty());
                ASSERT_LE(output->bytes().size(), 2U);
                ASSERT_GE(step.consumed_bytes(), output->bytes().size());
                body.append(output->bytes());
                pending.erase(0, step.consumed_bytes());
                continue;
            }
            ASSERT_TRUE(step.holds<decode_need_input>());
            pending.erase(0, step.consumed_bytes());
            break;
        }
        EXPECT_EQ(body, fragment == first_chunk ? "hello" : "hello world");
    }

    pending.append(final_read);
    const auto step = decoder.decode(pending, 2);
    const auto* complete = step.get_if<http1_chunk_decode_complete>();
    ASSERT_NE(complete, nullptr);
    EXPECT_EQ(rendered(complete->trailers()), "x-trace=alpha;x-check=done;");
    ASSERT_LE(step.consumed_bytes(), pending.size());
    EXPECT_EQ(std::string_view(pending).substr(step.consumed_bytes()), final_read.substr(1));
}

TEST(Ruvia, chunked_body_decoder_waits_for_empty_trailer_section_terminator) {
    constexpr std::string_view prefix = "000; End=\"\"\r\n\r";
    for (std::size_t split = 0; split <= prefix.size(); ++split) {
        SCOPED_TRACE(split);
        http1_chunked_body_decoder decoder;
        const auto first = decoder.decode(prefix.substr(0, split));
        ASSERT_TRUE(first.holds<decode_need_input>());
        ASSERT_LE(first.consumed_bytes(), split);
        const auto second = decoder.decode(prefix.substr(first.consumed_bytes()));
        ASSERT_TRUE(second.holds<decode_need_input>());
        EXPECT_EQ(first.consumed_bytes() + second.consumed_bytes(), prefix.size() - 1);
        const auto last = decoder.decode("\r\nNEXT");
        const auto* complete = last.get_if<http1_chunk_decode_complete>();
        ASSERT_NE(complete, nullptr);
        EXPECT_TRUE(complete->trailers().empty());
        EXPECT_EQ(last.consumed_bytes(), 2U);
    }
}

TEST(Ruvia, chunked_request_trailer_names_preserve_fragment_and_pipeline_boundaries) {
    for (const std::size_t length : {1U, 3U, 4U, 9U, 128U}) {
        const std::string name(length, 'X');
        const std::string trailers = name + ": \tfirst:second\t \r\nX-Next: done";
        const std::string message = "0\r\n" + trailers + "\r\n\r\n";
        const std::string wire = message + "NEXT";
        for (std::size_t split = 0; split < message.size(); ++split) {
            http1_chunked_body_decoder decoder;
            const auto first = decoder.decode(std::string_view(wire).substr(0, split));
            EXPECT_TRUE(first.holds<decode_need_input>());
            EXPECT_TRUE(first.consumed_bytes() <= split);
            const auto last = decoder.decode(std::string_view(wire).substr(first.consumed_bytes()));
            EXPECT_TRUE(last.holds<http1_chunk_decode_complete>());
            if (const auto* complete = last.get_if<http1_chunk_decode_complete>()) {
                EXPECT_EQ(rendered(complete->trailers()), std::string(length, 'x') + "=first:second;x-next=done;");
                const auto consumed = first.consumed_bytes() + last.consumed_bytes();
                EXPECT_EQ(consumed, message.size());
                EXPECT_EQ(std::string_view(wire).substr(consumed), std::string_view("NEXT"));
            }
        }
    }
}

TEST(Ruvia, chunked_body_decoder_handles_deterministic_arbitrary_fragmented_bytes) {
    std::uint64_t state_value = 0x4348'554E'4B45'4455ULL;
    const auto next_value = [&state_value]() {
        state_value ^= state_value << 7U;
        state_value ^= state_value >> 9U;
        return state_value;
    };

    for (std::size_t sample = 0; sample < 2048; ++sample) {
        std::string input(static_cast<std::size_t>(next_value() % 513U), '\0');
        for (auto& byte : input) {
            byte = static_cast<char>(next_value());
        }

        http1_chunked_body_decoder decoder({.body_limit_ = protocol_byte_limit::limited(1024)});
        std::string pending;
        bool terminal = false;
        for (const auto byte : input) {
            pending.push_back(byte);
            for (std::size_t step = 0; step <= pending.size(); ++step) {
                const auto result_value = decoder.decode(pending);
                const auto alternatives = static_cast<unsigned int>(result_value.holds<decode_need_input>()) + static_cast<unsigned int>(result_value.holds<decode_output>()) + static_cast<unsigned int>(result_value.holds<http1_chunk_decode_complete>()) + static_cast<unsigned int>(result_value.holds<http1_chunk_decode_failure>());
                EXPECT_EQ(alternatives, 1U);
                EXPECT_TRUE(result_value.consumed_bytes() <= pending.size());

                if (const auto* body = result_value.get_if<decode_output>()) {
                    EXPECT_TRUE(!body->bytes().empty());
                    EXPECT_TRUE(pending.find(body->bytes()) != std::string::npos);
                }
                if (result_value.consumed_bytes() != 0) {
                    pending.erase(0, result_value.consumed_bytes());
                }
                if (result_value.holds<http1_chunk_decode_complete>() || result_value.holds<http1_chunk_decode_failure>()) {
                    terminal = true;
                    break;
                }
                if (result_value.holds<decode_need_input>()) {
                    break;
                }
                EXPECT_TRUE(result_value.consumed_bytes() != 0);
            }
            if (terminal) {
                break;
            }
        }
    }
}

TEST(Ruvia, chunked_body_decoder_rejects_bad_delimiter_and_trailer) {
    http1_chunked_body_decoder delimiter({.body_limit_ = protocol_byte_limit::limited(1024)});
    const auto bad_delimiter = delimiter.decode("1\r\nxXY");
    ASSERT_TRUE(bad_delimiter.holds<http1_chunk_decode_failure>());
    EXPECT_TRUE(bad_delimiter.get_if<http1_chunk_decode_failure>()->error() == ruvia::http1_chunk_decode_error::invalid_framing);
    EXPECT_EQ(bad_delimiter.consumed_bytes(), std::size_t{4});

    http1_chunked_body_decoder trailer({.body_limit_ = protocol_byte_limit::limited(1024)});
    const auto bad_trailer = trailer.decode("0\r\nX-Trace abc\r\n\r\n");
    ASSERT_TRUE(bad_trailer.holds<http1_chunk_decode_failure>());
    EXPECT_TRUE(bad_trailer.get_if<http1_chunk_decode_failure>()->error() == ruvia::http1_chunk_decode_error::invalid_framing);
}

TEST(Ruvia, chunked_body_decoder_reports_state_and_is_reusable_after_reset) {
    http1_chunked_body_decoder decoder;
    EXPECT_EQ(decoder.state(), decoder_state::active);
    const auto finished = decoder.decode("0\r\n\r\n");
    EXPECT_TRUE(finished.holds<http1_chunk_decode_complete>());
    EXPECT_EQ(decoder.state(), decoder_state::finished);

    decoder.reset();
    EXPECT_EQ(decoder.state(), decoder_state::active);
    const auto failed = decoder.decode("xyz\r\n");
    EXPECT_TRUE(failed.holds<http1_chunk_decode_failure>());
    EXPECT_EQ(decoder.state(), decoder_state::failed);

    decoder.reset();
    EXPECT_EQ(decoder.state(), decoder_state::active);
    constexpr std::string_view wire = "2\r\nok\r\n0\r\n\r\n";
    const auto body = decoder.decode(wire);
    ASSERT_TRUE(body.holds<decode_output>());
    EXPECT_EQ(body.get_if<decode_output>()->bytes(), "ok");
    EXPECT_EQ(decoder.state(), decoder_state::active);
    const auto terminal = decoder.decode(wire.substr(body.consumed_bytes()));
    EXPECT_TRUE(terminal.holds<http1_chunk_decode_complete>());
    EXPECT_EQ(decoder.state(), decoder_state::finished);
}

// RFC 9110 section 6.5.1 forbids generating these trailers, but RFC 9112
// section 7.1.2 lets the recipient discard them: the framing stays valid and
// each message direction publishes only the fields its sender may generate.
TEST(Ruvia, chunked_body_decoder_discards_fields_not_permitted_as_trailers) {
    struct case_type final {
        std::string_view trailers_;
        std::string_view request_;
        std::string_view response_;
    };
    for (const auto& [trailers, request, response] : std::array{
             case_type{"Content-Length: 1", "", ""},
             case_type{"Accept-Ranges: bytes", "", "accept-ranges=bytes;"},
             case_type{"Date: Sun, 06 Nov 1994 08:49:37 GMT", "date=Sun, 06 Nov 1994 08:49:37 GMT;", ""},
             case_type{"Cache-Control: no-cache\r\nX-Trace: abc\r\nETag: \"v\"", "x-trace=abc;etag=\"v\";", "x-trace=abc;etag=\"v\";"},
         }) {
        const std::string wire = "0\r\n" + std::string(trailers) + "\r\n\r\nNEXT";
        for (const auto message : {ruvia::http1_trailer_message::request, ruvia::http1_trailer_message::response}) {
            http1_chunked_body_decoder decoder({.trailer_message_ = message});
            const auto result_value = decoder.decode(wire);
            EXPECT_TRUE(result_value.holds<http1_chunk_decode_complete>());
            if (const auto* complete = result_value.get_if<http1_chunk_decode_complete>()) {
                EXPECT_EQ(rendered(complete->trailers()), message == ruvia::http1_trailer_message::request ? request : response);
                EXPECT_EQ(result_value.consumed_bytes(), wire.size() - 4);
            }
        }
    }
}

// RFC 9112 section 5.2: a server may reject obs-fold (the request default),
// a user agent replaces it with SP, so the response policy validates and
// publishes the unfolding.
TEST(Ruvia, chunked_body_decoder_trailer_obs_fold_follows_the_configured_policy) {
    constexpr std::string_view folded = "0\r\nX-T: a\r\n \t b\r\n\t\r\n c\r\nX-U: d\r\n\r\nNEXT";
    http1_chunked_body_decoder request;
    const auto rejected = request.decode(folded);
    EXPECT_TRUE(rejected.holds<http1_chunk_decode_failure>());
    if (const auto* failure = rejected.get_if<http1_chunk_decode_failure>()) {
        EXPECT_TRUE(failure->error() == ruvia::http1_chunk_decode_error::invalid_framing);
    }

    http1_chunked_body_decoder response({.obs_fold_ = ruvia::http1_trailer_obs_fold::accept});
    const auto accepted = response.decode(folded);
    EXPECT_TRUE(accepted.holds<http1_chunk_decode_complete>());
    if (const auto* complete = accepted.get_if<http1_chunk_decode_complete>()) {
        EXPECT_EQ(rendered(complete->trailers()), "x-t=a b  c;x-u=d;");
        EXPECT_EQ(accepted.consumed_bytes(), folded.size() - 4);
    }

    // A fold is a continuation, never a field line of its own, and its bytes
    // are still field-value bytes.
    for (const std::string_view invalid : {std::string_view("0\r\n x: a\r\n\r\n"), std::string_view("0\r\nX-T: a\r\n b\x01\r\n\r\n"), std::string_view("0\r\nX-T: a\r\nbad\r\n\r\n")}) {
        http1_chunked_body_decoder decoder({.obs_fold_ = ruvia::http1_trailer_obs_fold::accept});
        const auto result_value = decoder.decode(invalid);
        EXPECT_TRUE(result_value.holds<http1_chunk_decode_failure>());
    }
}

// A fold continues its field rather than adding one, so the field-count rule
// counts folded fields once while the request policy still rejects them.
TEST(Ruvia, chunked_body_decoder_counts_each_folded_trailer_as_one_field) {
    const auto wire_with = [](std::size_t fields) {
        std::string wire = "0\r\n";
        for (std::size_t field = 0; field < fields; ++field) {
            wire.append("X: a\r\n b\r\n");
        }
        wire.append("\r\n");
        return wire;
    };
    const auto at_limit = wire_with(ruvia::max_http_header_fields);
    http1_chunked_body_decoder response({.obs_fold_ = ruvia::http1_trailer_obs_fold::accept});
    const auto accepted = response.decode(at_limit);
    EXPECT_TRUE(accepted.holds<http1_chunk_decode_complete>());
    EXPECT_EQ(accepted.consumed_bytes(), at_limit.size());
    http1_chunked_body_decoder request;
    const auto folded_request = request.decode(at_limit);
    EXPECT_TRUE(folded_request.holds<http1_chunk_decode_failure>());

    const auto over_limit = wire_with(ruvia::max_http_header_fields + 1);
    http1_chunked_body_decoder over({.obs_fold_ = ruvia::http1_trailer_obs_fold::accept});
    const auto rejected = over.decode(over_limit);
    EXPECT_TRUE(rejected.holds<http1_chunk_decode_failure>());
    if (const auto* failure = rejected.get_if<http1_chunk_decode_failure>()) {
        EXPECT_TRUE(failure->error() == ruvia::http1_chunk_decode_error::invalid_framing);
    }
}

TEST(Ruvia, chunked_body_decoder_validates_config_quota_and_neutral_errors) {
    http1_chunked_body_decoder decoder({.body_limit_ = protocol_byte_limit::unlimited()});
    constexpr std::string_view wire = "3\r\nabc\r\n0\r\n\r\n";
    bool rejected_quota = false;
    try {
        (void)decoder.decode(wire, 0);
    } catch (const std::invalid_argument&) {
        rejected_quota = true;
    }
    EXPECT_TRUE(rejected_quota);
    const auto decoded = decoder.decode(wire, 2);
    EXPECT_TRUE(decoded.holds<decode_output>());
    if (const auto* chunk = decoded.get_if<decode_output>()) {
        EXPECT_EQ(chunk->bytes(), std::string_view("ab"));
        EXPECT_EQ(decoded.consumed_bytes(), std::size_t{5});
        const auto remainder = decoder.decode(wire.substr(decoded.consumed_bytes()), 1);
        EXPECT_TRUE(remainder.holds<decode_output>());
        if (const auto* final_chunk = remainder.get_if<decode_output>()) {
            EXPECT_EQ(final_chunk->bytes(), std::string_view("c"));
            EXPECT_EQ(remainder.consumed_bytes(), std::size_t{3});
        }
    }

    EXPECT_EQ(ruvia::make_http_protocol_error(ruvia::http1_chunk_decode_error::framing_limit_exceeded).status(), ruvia::http_status::content_too_large);
}

TEST(Ruvia, chunked_body_decoder_replays_completion_without_retained_trailers) {
    for (const std::string_view wire : {std::string_view("1\r\nx\r\n0\r\n\r\n"), std::string_view("1\r\nx\r\n0\r\nContent-Length: 1\r\n\r\n")}) {
        http1_chunked_body_decoder decoder;
        const auto body = decoder.decode(wire);
        EXPECT_TRUE(body.holds<decode_output>());
        if (const auto* chunk = body.get_if<decode_output>()) {
            EXPECT_EQ(chunk->bytes(), std::string_view("x"));
            const auto terminal = decoder.decode(wire.substr(body.consumed_bytes()));
            EXPECT_TRUE(terminal.holds<http1_chunk_decode_complete>());
            if (const auto* complete = terminal.get_if<http1_chunk_decode_complete>()) {
                EXPECT_TRUE(complete->trailers().empty());
            }
        }
    }

    http1_chunked_body_decoder decoder;
    const auto terminal = decoder.decode("0\r\nX-Trace: ok\r\n\r\n");
    EXPECT_TRUE(terminal.holds<http1_chunk_decode_complete>());
    if (const auto* complete = terminal.get_if<http1_chunk_decode_complete>()) {
        EXPECT_EQ(rendered(complete->trailers()), "x-trace=ok;");
    }
    const auto replay = decoder.decode({});
    EXPECT_TRUE(replay.holds<http1_chunk_decode_complete>());
    if (const auto* complete = replay.get_if<http1_chunk_decode_complete>()) {
        EXPECT_TRUE(complete->trailers().empty());
    }
}

TEST(Ruvia, chunked_body_decoder_caps_each_size_line_at_exact_boundary) {
    for (const std::size_t excess : {std::size_t{0}, std::size_t{1}}) {
        std::string wire = "1;x=";
        // The size line including its CRLF is exactly max_http_header_bytes.
        wire.append(ruvia::max_http_header_bytes + excess - wire.size() - 2, 'a');
        wire.append("\r\nx\r\n0\r\n\r\nNEXT");
        http1_chunked_body_decoder decoder({.body_limit_ = protocol_byte_limit::limited(ruvia::default_max_buffered_body_bytes)});
        const auto body = decoder.decode(wire, 1);
        if (excess == 0) {
            EXPECT_TRUE(body.holds<decode_output>());
            if (!body.holds<decode_output>()) {
                continue;
            }
            EXPECT_EQ(body.get_if<decode_output>()->bytes(), "x");
            auto suffix = std::string_view(wire).substr(body.consumed_bytes());
            const auto terminal = decoder.decode(suffix, 1);
            EXPECT_TRUE(terminal.holds<http1_chunk_decode_complete>());
            suffix.remove_prefix(terminal.consumed_bytes());
            EXPECT_EQ(suffix, "NEXT");
            const auto replay = decoder.decode(suffix);
            EXPECT_TRUE(replay.holds<http1_chunk_decode_complete>());
            EXPECT_EQ(replay.consumed_bytes(), std::size_t{0});
        } else {
            EXPECT_TRUE(body.holds<http1_chunk_decode_failure>());
            EXPECT_EQ(body.consumed_bytes(), std::size_t{0});
            if (const auto* failure = body.get_if<http1_chunk_decode_failure>()) {
                EXPECT_TRUE(failure->error() == ruvia::http1_chunk_decode_error::framing_limit_exceeded);
            }
            const auto replay = decoder.decode(wire);
            EXPECT_TRUE(replay.holds<http1_chunk_decode_failure>());
            EXPECT_EQ(replay.consumed_bytes(), std::size_t{0});
            if (const auto* failure = replay.get_if<http1_chunk_decode_failure>()) {
                EXPECT_TRUE(failure->error() == ruvia::http1_chunk_decode_error::framing_limit_exceeded);
            }
        }
    }

    http1_chunked_body_decoder unterminated;
    std::string oversized = "1;x=";
    oversized.append(ruvia::max_http_header_bytes, 'a');
    const auto result_value = unterminated.decode(oversized);
    EXPECT_TRUE(result_value.holds<http1_chunk_decode_failure>());
    if (const auto* failure = result_value.get_if<http1_chunk_decode_failure>()) {
        EXPECT_TRUE(failure->error() == ruvia::http1_chunk_decode_error::framing_limit_exceeded);
    }
}

TEST(Ruvia, chunked_body_decoder_bounds_cumulative_size_line_overhead_per_message) {
    // Leading zeros and chunk-ext beyond the shortest hex size share one
    // max_http_header_bytes budget across all size lines of a message.
    for (const std::size_t excess : {std::size_t{0}, std::size_t{1}}) {
        constexpr auto leading_zeros = ruvia::max_http_header_bytes / 2;
        std::string wire(leading_zeros, '0');
        wire.append("1\r\nx\r\n");
        const auto second_line_offset = wire.size();
        wire.append("1;x=");
        // This line's overhead is ";x=" plus the extension value.
        wire.append(ruvia::max_http_header_bytes - leading_zeros - 3 + excess, 'a');
        wire.append("\r\ny\r\n0\r\n\r\nNEXT");

        http1_chunked_body_decoder decoder;
        std::string_view rest(wire);
        std::size_t consumed = 0;
        std::string body;
        for (;;) {
            const auto result = decoder.decode(rest);
            consumed += result.consumed_bytes();
            rest.remove_prefix(result.consumed_bytes());
            if (const auto* chunk = result.get_if<decode_output>()) {
                body.append(chunk->bytes());
                continue;
            }
            if (excess == 0) {
                EXPECT_TRUE(result.holds<http1_chunk_decode_complete>());
                EXPECT_EQ(body, "xy");
                EXPECT_EQ(rest, "NEXT");
            } else {
                EXPECT_TRUE(result.holds<http1_chunk_decode_failure>());
                if (const auto* failure = result.get_if<http1_chunk_decode_failure>()) {
                    EXPECT_TRUE(failure->error() == ruvia::http1_chunk_decode_error::framing_limit_exceeded);
                }
                EXPECT_EQ(consumed, second_line_offset);
                EXPECT_EQ(body, "x");
            }
            break;
        }
    }
}

TEST(Ruvia, chunked_body_decoder_preserves_incomplete_delimiter_consumption) {
    http1_chunked_body_decoder decoder;
    constexpr std::string_view wire = "1\r\nx\r";
    const auto body = decoder.decode(wire);
    EXPECT_TRUE(body.holds<decode_output>());
    EXPECT_EQ(body.consumed_bytes(), std::size_t{4});
    if (const auto* chunk = body.get_if<decode_output>()) {
        EXPECT_EQ(chunk->bytes().data(), wire.data() + 3);
    }
    const auto incomplete = decoder.decode(wire.substr(body.consumed_bytes()));
    EXPECT_TRUE(incomplete.holds<decode_need_input>());
    EXPECT_EQ(incomplete.consumed_bytes(), std::size_t{0});
    constexpr std::string_view suffix = "\r\n0\r\n\r\nNEXT";
    const auto complete_value = decoder.decode(suffix);
    EXPECT_TRUE(complete_value.holds<http1_chunk_decode_complete>());
    EXPECT_EQ(suffix.substr(complete_value.consumed_bytes()), "NEXT");
}

TEST(Ruvia, chunked_body_decoder_rejects_bare_lf_without_waiting_for_crlf) {
    for (const std::string_view wire : {std::string_view("5\nhello\n0\n\n"), std::string_view("5;a=b\n"), std::string_view("\n"), std::string_view("0\r\nX-Trace: ok\n\n"), std::string_view("0\r\n\n"), std::string_view("0\r\nX-Trace: ok\r\n\n")}) {
        http1_chunked_body_decoder decoder;
        const auto result_value = decoder.decode(wire);
        EXPECT_TRUE(result_value.holds<http1_chunk_decode_failure>());
        if (const auto* failure = result_value.get_if<http1_chunk_decode_failure>()) {
            EXPECT_TRUE(failure->error() == ruvia::http1_chunk_decode_error::invalid_framing);
        }
    }

    // A bare LF arriving in a later fragment of a partial size line is rejected too.
    http1_chunked_body_decoder fragmented;
    const auto partial = fragmented.decode("5;a=");
    EXPECT_TRUE(partial.holds<decode_need_input>());
    EXPECT_EQ(partial.consumed_bytes(), std::size_t{0});
    const auto rejected = fragmented.decode("5;a=b\nhello\r\n");
    EXPECT_TRUE(rejected.holds<http1_chunk_decode_failure>());
    if (const auto* failure = rejected.get_if<http1_chunk_decode_failure>()) {
        EXPECT_TRUE(failure->error() == ruvia::http1_chunk_decode_error::invalid_framing);
    }
}

TEST(Ruvia, chunked_body_decoder_rejects_a_bare_lf_after_chunk_data_immediately) {
    using ruvia::http1_chunk_decode_error;
    http1_chunked_body_decoder buffered;
    const auto failure_with_body = buffered.decode("1\r\nx\n");
    const auto* buffered_error = failure_with_body.get_if<http1_chunk_decode_failure>();
    ASSERT_NE(buffered_error, nullptr);
    EXPECT_EQ(buffered_error->error(), http1_chunk_decode_error::invalid_framing);
    EXPECT_EQ(failure_with_body.consumed_bytes(), 4U);

    http1_chunked_body_decoder fragmented;
    const auto body = fragmented.decode("1\r\nx");
    ASSERT_TRUE(body.holds<decode_output>());
    EXPECT_EQ(body.consumed_bytes(), 4U);
    const auto failure_after_body = fragmented.decode("\n");
    const auto* fragmented_error = failure_after_body.get_if<http1_chunk_decode_failure>();
    ASSERT_NE(fragmented_error, nullptr);
    EXPECT_EQ(fragmented_error->error(), http1_chunk_decode_error::invalid_framing);
    EXPECT_EQ(failure_after_body.consumed_bytes(), 0U);
    EXPECT_EQ(fragmented.state(), decoder_state::failed);
}

TEST(Ruvia, chunked_body_decoder_accepts_many_trailer_fields_within_byte_budget) {
    std::string fields_value = "0\r\n";
    for (std::size_t index = 0; index < 80; ++index) {
        fields_value.append("X-Trace: ok\r\n");
    }
    fields_value.append("\r\n");
    http1_chunked_body_decoder field_limit;
    const auto field_result = field_limit.decode(fields_value);
    EXPECT_TRUE(field_result.holds<http1_chunk_decode_complete>());
}

TEST(Ruvia, chunked_body_decoder_bounds_trailers_independently_of_input_segmentation) {
    for (const std::size_t excess : {std::size_t{0}, std::size_t{1}}) {
        std::string trailers = "X-Trace: ";
        trailers.append(ruvia::max_http_header_bytes + excess - trailers.size() - 5, ' ');
        trailers.append("x\r\n\r\n");
        const std::string wire = "0\r\n" + trailers + "NEXT";
        const auto message_end = 3 + trailers.size();
        for (const auto split : {wire.size(), message_end - 1}) {
            http1_chunked_body_decoder decoder;
            const auto first = decoder.decode(std::string_view(wire).substr(0, split));
            auto consumed = first.consumed_bytes();
            const bool resumed = first.holds<decode_need_input>();
            const auto result = resumed ? decoder.decode(std::string_view(wire).substr(consumed)) : first;
            if (resumed) {
                consumed += result.consumed_bytes();
            }
            if (excess == 0) {
                EXPECT_TRUE(result.holds<http1_chunk_decode_complete>());
                if (const auto* complete = result.get_if<http1_chunk_decode_complete>()) {
                    EXPECT_EQ(complete->trailers().size(), std::size_t{1});
                    EXPECT_EQ(rendered(complete->trailers()), "x-trace=x;");
                }
                EXPECT_EQ(consumed, message_end);
                EXPECT_EQ(std::string_view(wire).substr(consumed), "NEXT");
            } else {
                EXPECT_TRUE(result.holds<http1_chunk_decode_failure>());
                EXPECT_EQ(consumed, std::size_t{3});
                if (const auto* failure = result.get_if<http1_chunk_decode_failure>()) {
                    EXPECT_TRUE(failure->error() == ruvia::http1_chunk_decode_error::framing_limit_exceeded);
                }
                const auto replay = decoder.decode({});
                EXPECT_TRUE(replay.holds<http1_chunk_decode_failure>());
                EXPECT_EQ(replay.consumed_bytes(), std::size_t{0});
            }
        }
    }
}

TEST(Ruvia, chunked_body_decoder_reports_byte_cap_before_later_invalid_framing) {
    for (const bool trailer : {false, true}) {
        std::string wire = trailer ? "0\r\nX-Trace: " : "1;x=";
        wire.append(ruvia::max_http_header_bytes, 'a');
        wire.append("\n\r\n\r\n");
        http1_chunked_body_decoder decoder;
        const auto result = decoder.decode(wire);
        EXPECT_TRUE(result.holds<http1_chunk_decode_failure>());
        if (const auto* failure = result.get_if<http1_chunk_decode_failure>()) {
            EXPECT_TRUE(failure->error() == ruvia::http1_chunk_decode_error::framing_limit_exceeded);
        }
    }
}
