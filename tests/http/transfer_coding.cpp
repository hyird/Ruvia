#include <algorithm>
#include <array>
#include <cstddef>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>

#include <gtest/gtest.h>

#include "content_decoding_fixture.h"
#include "ruvia/http1_chunked_body.h"
#include "ruvia/http1_client_response.h"
#include "ruvia/http1_message_body.h"
#include "ruvia/http1_server_request.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_body_failure.h"
#include "ruvia/http_transfer_coding.h"

namespace transfer_coding_tests {

using namespace ruvia::test;

TEST(RuviaHttpPublicApi, transfer_codec_stages_share_request_native_budget_and_unwind_failed_construction) {
    std::size_t stage_bytes = 0;
    {
        ruvia::http_codec_memory measuring;
        http_transfer_coding_stack_decoder decoder(std::array{http_content_coding::gzip}, protocol_byte_limit::limited(1024), &measuring);
        stage_bytes = measuring.live_bytes();
    }
    ASSERT_GT(stage_bytes, 0U);
    ruvia::http_codec_memory memory(stage_bytes);
    EXPECT_THROW((void)http_transfer_coding_stack_decoder((std::array{http_content_coding::gzip, http_content_coding::gzip}), protocol_byte_limit::limited(1024), &memory), std::bad_alloc);
    EXPECT_EQ(memory.live_bytes(), 0U);
}

TEST(RuviaHttpPublicApi, transfer_decoder_enters_failed_state_on_native_allocation_failure) {
    constexpr std::array codings{http_content_coding::gzip};
    const auto limit = protocol_byte_limit::limited(32 * 1024);
    std::size_t initial_bytes = 0;
    {
        ruvia::http_codec_memory measuring;
        http_transfer_coding_stack_decoder decoder(codings, limit, &measuring);
        initial_bytes = measuring.live_bytes();
    }
    const auto wire = gzip_compress(std::string(16 * 1024, 'x'));
    ruvia::http_codec_memory memory(initial_bytes);
    http_transfer_coding_stack_decoder decoder(codings, limit, &memory);
    std::array<char, 1> scratch{};

    ASSERT_THROW((void)decoder.decode(wire, scratch), std::bad_alloc);
    EXPECT_EQ(decoder.state(), ruvia::codec_state::failed);
    const auto replayed = decoder.decode(wire, {});
    ASSERT_TRUE(replayed.holds<ruvia::http_transfer_coding_decode_failure>());
    EXPECT_EQ(replayed.consumed_bytes(), 0U);
    EXPECT_TRUE(decoder.finish_input().holds<ruvia::http_transfer_coding_decode_failure>());

    decoder.reset();
    std::string output;
    EXPECT_FALSE(append_transfer_decoded(decoder, gzip_compress("ok"), output).failed_);
    EXPECT_EQ(output, "ok");
    EXPECT_TRUE(decoder.finish_input().holds<ruvia::decode_complete>());
}

// Decoding a transfer-coded (chunked, then coded) request body.

TEST(Ruvia, transfer_coding_stack_decodes_reverse_order_with_tiny_scratch) {
    constexpr std::string_view plain = "stacked transfer coding payload";
    const std::string inner = gzip_compress(plain);
    const std::string wire = zlib_deflate_compress(inner);
    constexpr std::array codings{http_content_coding::gzip, http_content_coding::deflate};
    std::string decoded;
    std::array<char, 1> scratch{};
    {
        ruvia::http_transfer_coding_stack_decoder stack(codings, protocol_byte_limit::limited(1024));
        std::size_t cursor_value = 0;
        while (cursor_value < wire.size()) {
            const auto result_value = stack.decode(std::string_view(wire).substr(cursor_value, 1), scratch);
            cursor_value += result_value.consumed_bytes();
            if (const auto* output = result_value.get_if<ruvia::decode_output>()) {
                decoded.append(output->text());
            } else if (result_value.holds<ruvia::http_transfer_coding_decode_failure>()) {
                EXPECT_TRUE(false);
                return;
            }
        }
        for (;;) {
            const auto result_value = stack.decode({}, scratch);
            if (const auto* output = result_value.get_if<ruvia::decode_output>()) {
                decoded.append(output->text());
                continue;
            }
            if (result_value.holds<ruvia::decode_need_input>()) {
                break;
            }
            if (result_value.holds<ruvia::http_transfer_coding_decode_failure>()) {
                EXPECT_TRUE(false);
                return;
            }
        }
        const auto finish_value = stack.finish_input();
        EXPECT_TRUE(finish_value.holds<ruvia::decode_complete>());
    }
    EXPECT_EQ(std::string_view(decoded), plain);
}

TEST(Ruvia, transfer_coding_stack_drains_pending_members_before_eof_and_drops_them_on_reset) {
    constexpr std::array codings{http_content_coding::gzip, http_content_coding::deflate};
    const auto wire = zlib_deflate_compress(gzip_compress("A") + gzip_compress("B"));
    http_transfer_coding_stack_decoder decoder(codings, protocol_byte_limit::limited(1024));
    std::array<char, 1> scratch;
    for (const bool restart : {false, true}) {
        decoder.reset();
        const auto first = decoder.decode(wire, scratch);
        ASSERT_EQ(first.consumed_bytes(), wire.size());
        ASSERT_TRUE(first.holds<ruvia::decode_output>());
        EXPECT_EQ(first.get_if<ruvia::decode_output>()->text(), "A");
        EXPECT_TRUE(decoder.finish_input().holds<ruvia::decode_need_input>());
        EXPECT_EQ(decoder.state(), ruvia::codec_state::active);

        std::string rest;
        if (restart) {
            decoder.reset();
            EXPECT_FALSE(append_transfer_decoded(decoder, zlib_deflate_compress(gzip_compress("new")), rest).failed_);
            EXPECT_EQ(rest, "new");
        } else {
            EXPECT_FALSE(append_transfer_decoded(decoder, {}, rest).failed_);
            EXPECT_EQ(rest, "B");
        }
        EXPECT_TRUE(decoder.finish_input().holds<ruvia::decode_complete>());
    }
}

TEST(Ruvia, transfer_coding_stack_rejects_overlapping_buffers_without_consuming_input) {
    constexpr std::string_view plain = "stacked transfer coding payload";
    const auto gzip_wire = gzip_compress(plain);
    const auto stacked_wire = zlib_deflate_compress(gzip_wire);
    constexpr std::array codings{http_content_coding::gzip, http_content_coding::deflate};
    for (const std::size_t layers : {1U, 2U}) {
        SCOPED_TRACE(layers);
        const auto& wire = layers == 1 ? gzip_wire : stacked_wire;
        ruvia::http_transfer_coding_stack_decoder stack(std::span<const http_content_coding>(codings).first(layers), protocol_byte_limit::limited(1024));

        auto aliased = wire;
        EXPECT_THROW((void)stack.decode(aliased, std::span<char>(aliased).subspan(1)), std::invalid_argument);
        EXPECT_EQ(aliased, wire);
        ASSERT_EQ(stack.state(), ruvia::codec_state::active);

        std::array<char, 64> scratch{};
        const auto retried = stack.decode(wire, scratch);
        EXPECT_EQ(retried.consumed_bytes(), wire.size());
        const auto* output = retried.get_if<ruvia::decode_output>();
        ASSERT_NE(output, nullptr);
        EXPECT_EQ(output->text(), plain);
    }
}

TEST(Ruvia, transfer_coding_stack_rejects_truncated_inner_stream) {
    constexpr std::string_view plain = "truncated stacked transfer coding";
    auto inner = gzip_compress(plain);
    inner.resize(inner.size() - 4);
    const auto wire = zlib_deflate_compress(inner);
    constexpr std::array codings{http_content_coding::gzip, http_content_coding::deflate};
    ruvia::http_transfer_coding_stack_decoder stack(codings, protocol_byte_limit::limited(1024));
    std::array<char, 3> scratch{};
    std::size_t cursor_value = 0;
    for (std::size_t count = 0; count < 1024; ++count) {
        const auto result_value = stack.decode(std::string_view(wire).substr(cursor_value), scratch);
        cursor_value += result_value.consumed_bytes();
        if (result_value.holds<ruvia::http_transfer_coding_decode_failure>()) {
            EXPECT_TRUE(false);
            return;
        }
        if (result_value.holds<ruvia::decode_output>()) {
            continue;
        }
        if (result_value.holds<ruvia::decode_need_input>() && cursor_value == wire.size()) {
            break;
        }
        if (result_value.holds<ruvia::decode_complete>()) {
            break;
        }
    }
    const auto finish_value = stack.finish_input();
    EXPECT_TRUE(finish_value.holds<ruvia::http_transfer_coding_decode_failure>());
}

TEST(Ruvia, transfer_coding_stack_rejects_empty_inner_stream_after_non_empty_outer_wire) {
    const auto wire = zlib_deflate_compress("");
    EXPECT_TRUE(!wire.empty());
    constexpr std::array codings{http_content_coding::gzip, http_content_coding::deflate};
    ruvia::http_transfer_coding_stack_decoder stack(codings, protocol_byte_limit::limited(1024));
    std::array<char, 64> scratch{};
    const auto decoded = stack.decode(wire, scratch);
    EXPECT_EQ(decoded.consumed_bytes(), wire.size());
    EXPECT_TRUE(decoded.holds<ruvia::decode_need_input>());
    const auto finish_value = stack.finish_input();
    EXPECT_TRUE(finish_value.holds<ruvia::http_transfer_coding_decode_failure>());
    if (const auto* failure = finish_value.get_if<ruvia::http_transfer_coding_decode_failure>()) {
        EXPECT_TRUE(failure->error() == http_content_decode_error::invalid_content);
    }
}

TEST(Ruvia, transfer_coding_stack_accepts_the_bounded_sequence_and_reclaims_all_stages) {
    constexpr std::string_view plain = "bounded sequence payload";
    std::array<http_content_coding, ruvia::max_content_codings> codings{};
    std::string wire(plain);
    for (std::size_t index = 0; index < codings.size(); ++index) {
        codings[index] = index % 2 == 0 ? http_content_coding::gzip : http_content_coding::deflate;
        wire = index % 2 == 0 ? gzip_compress(wire) : zlib_deflate_compress(wire);
    }
    {
        http_transfer_coding_stack_decoder decoder(codings, protocol_byte_limit::limited(4096));
        std::string output;
        EXPECT_TRUE(!append_transfer_decoded(decoder, wire, output).failed_);
        const auto finish_value = decoder.finish_input();
        EXPECT_TRUE(finish_value.holds<ruvia::decode_complete>());
        EXPECT_EQ(std::string_view(output), plain);
    }
}

TEST(Ruvia, transfer_coding_stack_rejects_invalid_lengths_before_constructing_stages) {
    const std::array<http_content_coding, ruvia::max_content_codings + 1> codings{};
    for (const auto sequence : {std::span<const http_content_coding>{}, std::span<const http_content_coding>(codings)}) {
        bool rejected = false;
        try {
            http_transfer_coding_stack_decoder decoder(sequence, protocol_byte_limit::unlimited());
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        EXPECT_TRUE(rejected);
    }
}

TEST(Ruvia, transfer_coding_stack_owns_sequence_and_decodes_one_deflate_stage) {
    auto codings = std::array{http_content_coding::deflate};
    http_transfer_coding_stack_decoder decoder(codings, protocol_byte_limit::limited(1024));
    codings[0] = http_content_coding::gzip;
    const auto wire = zlib_deflate_compress("one deflate stage");
    std::string output;
    EXPECT_TRUE(!append_transfer_decoded(decoder, wire, output).failed_);
    const auto finish_value = decoder.finish_input();
    EXPECT_TRUE(finish_value.holds<ruvia::decode_complete>());
    EXPECT_EQ(output, "one deflate stage");
    std::array<char, 1> scratch{};
    const auto replay = decoder.decode({}, scratch);
    EXPECT_TRUE(replay.holds<ruvia::decode_complete>());
}

TEST(Ruvia, transfer_coding_stack_reports_state_and_decodes_again_after_reset) {
    http_transfer_coding_stack_decoder decoder(std::array{http_content_coding::gzip, http_content_coding::deflate}, protocol_byte_limit::limited(1024));
    EXPECT_EQ(decoder.state(), ruvia::codec_state::active);
    for (const std::string_view plain : {std::string_view("first body"), std::string_view("second body")}) {
        std::string output;
        EXPECT_TRUE(!append_transfer_decoded(decoder, zlib_deflate_compress(gzip_compress(plain)), output).failed_);
        const auto finish_value = decoder.finish_input();
        EXPECT_TRUE(finish_value.holds<ruvia::decode_complete>());
        EXPECT_EQ(decoder.state(), ruvia::codec_state::finished);
        EXPECT_EQ(std::string_view(output), plain);
        decoder.reset();
        EXPECT_EQ(decoder.state(), ruvia::codec_state::active);
    }

    std::array<char, 64> scratch{};
    const auto invalid = decoder.decode("not-deflate", scratch);
    EXPECT_TRUE(invalid.holds<ruvia::http_transfer_coding_decode_failure>());
    EXPECT_EQ(decoder.state(), ruvia::codec_state::failed);
    decoder.reset();
    EXPECT_EQ(decoder.state(), ruvia::codec_state::active);
    EXPECT_TRUE(decoder.finish_input().holds<ruvia::decode_complete>());
    EXPECT_EQ(decoder.state(), ruvia::codec_state::finished);
}

TEST(Ruvia, transfer_coding_stack_finished_replays_its_end_without_consuming_input) {
    http_transfer_coding_stack_decoder decoder(std::array{http_content_coding::deflate}, protocol_byte_limit::limited(1024));
    std::string output;
    EXPECT_TRUE(!append_transfer_decoded(decoder, zlib_deflate_compress("done"), output).failed_);
    EXPECT_EQ(std::string_view(output), std::string_view("done"));
    EXPECT_EQ(decoder.state(), ruvia::codec_state::finished);

    std::array<char, 64> scratch{};
    const auto replay = decoder.decode("more", scratch);
    EXPECT_TRUE(replay.holds<ruvia::decode_complete>());
    EXPECT_EQ(replay.consumed_bytes(), std::size_t{0});
    EXPECT_EQ(decoder.state(), ruvia::codec_state::finished);
}

TEST(Ruvia, http1_body_decoder_replays_transfer_coded_terminal_results_without_scratch) {
    ruvia::http_content_codings codings;
    codings.push_back(http_content_coding::gzip);
    ruvia::http1_body_decoder decoder(ruvia::http1_message_framing::close_delimited(codings));
    std::array<char, 64> scratch{};

    EXPECT_THROW((void)decoder.decode("bad gzip", {}), std::invalid_argument);
    ASSERT_EQ(decoder.state(), ruvia::codec_state::active);
    const auto rejected = decoder.decode("bad gzip", scratch);
    ASSERT_TRUE(rejected.holds<ruvia::http1_body_decode_failure>());
    const auto replayed = decoder.finish_input("NEXT", {});
    const auto* failure = replayed.get_if<ruvia::http1_body_decode_failure>();
    ASSERT_NE(failure, nullptr);
    EXPECT_EQ(failure->error(), rejected.get_if<ruvia::http1_body_decode_failure>()->error());
    EXPECT_EQ(replayed.consumed_bytes(), 0U);

    decoder.reset();
    ASSERT_TRUE(decoder.finish_input({}, scratch).holds<ruvia::decode_complete>());
    const auto completed = decoder.decode("NEXT", {});
    EXPECT_TRUE(completed.holds<ruvia::decode_complete>());
    EXPECT_EQ(completed.consumed_bytes(), 0U);
}

TEST(Ruvia, http1_body_decoder_rejects_chunk_data_after_the_transfer_coding_ended) {
    const std::string coded = zlib_deflate_compress("done");
    const ruvia::http1_chunk_header size_line(coded.size());
    std::string wire(size_line.view());
    wire.append(coded);
    wire.append("\r\n");
    const auto first_chunk_bytes = wire.size();
    wire.append("1\r\nx\r\n0\r\n\r\n");

    ruvia::http_content_codings codings;
    codings.push_back(http_content_coding::deflate);
    ruvia::http1_body_decoder decoder(ruvia::http1_message_framing::chunked(codings));
    std::array<char, 64> scratch{};
    std::string output;
    std::size_t consumed = 0;
    bool failed = false;
    for (int step = 0; step < 16 && !failed; ++step) {
        const auto result_value = decoder.decode(std::string_view(wire).substr(consumed), scratch);
        consumed += result_value.consumed_bytes();
        if (const auto* decoded = result_value.get_if<ruvia::decode_output>()) {
            output.append(decoded->text());
        } else if (const auto* failure = result_value.get_if<ruvia::http1_body_decode_failure>()) {
            EXPECT_TRUE(failure->error() == ruvia::http1_body_decode_error::invalid_transfer_coding);
            failed = true;
        } else {
            EXPECT_TRUE(result_value.holds<ruvia::decode_need_input>());
        }
    }
    EXPECT_TRUE(failed);
    EXPECT_EQ(std::string_view(output), std::string_view("done"));
    // The second chunk's size line is consumed; its data is not.
    EXPECT_EQ(consumed, first_chunk_bytes + 3);
    EXPECT_EQ(decoder.state(), ruvia::codec_state::failed);
}

TEST(Ruvia, transfer_coding_stack_applies_decoded_limit_to_each_layer) {
    const std::string plain(4096, 'x');
    const auto wire = zlib_deflate_compress(gzip_compress(plain));
    constexpr std::array codings{http_content_coding::gzip, http_content_coding::deflate};
    ruvia::http_transfer_coding_stack_decoder stack(codings, protocol_byte_limit::limited(1024));
    std::array<char, 31> scratch{};
    bool exceeded = false;
    std::size_t cursor_value = 0;
    for (std::size_t count = 0; count < 1024 && !exceeded; ++count) {
        const auto input = std::string_view(wire).substr(cursor_value);
        const auto next_value = stack.decode(input, scratch);
        cursor_value += next_value.consumed_bytes();
        if (const auto* failure = next_value.get_if<ruvia::http_transfer_coding_decode_failure>()) {
            exceeded = failure->error() == http_content_decode_error::decoded_size_exceeded;
            break;
        }
        if (next_value.holds<ruvia::decode_need_input>() && cursor_value == wire.size()) {
            break;
        }
        if (next_value.holds<ruvia::decode_complete>()) {
            break;
        }
    }
    EXPECT_TRUE(exceeded);
}

TEST(Ruvia, transfer_coding_stack_rejects_intermediate_limit_when_final_layer_fits) {
    constexpr std::string_view plain = "small decoded body";
    auto inner = gzip_compress(plain);
    inner[3] = static_cast<char>(static_cast<unsigned char>(inner[3]) | 0x04U);
    std::string extra;
    extra.push_back('\0');
    extra.push_back('\x04');  // RFC 1952 XLEN: 1024 extra bytes.
    extra.append(1024, 'x');
    inner.insert(10, extra);
    EXPECT_TRUE(inner.size() > 1024);

    const auto wire = zlib_deflate_compress(inner);
    constexpr std::array codings{http_content_coding::gzip, http_content_coding::deflate};
    ruvia::http_transfer_coding_stack_decoder stack(codings, protocol_byte_limit::limited(1024));
    std::array<char, 31> scratch{};
    bool exceeded = false;
    std::size_t cursor_value = 0;
    for (std::size_t count = 0; count < 1024 && !exceeded; ++count) {
        const auto next_value = stack.decode(std::string_view(wire).substr(cursor_value), scratch);
        cursor_value += next_value.consumed_bytes();
        if (const auto* failure = next_value.get_if<ruvia::http_transfer_coding_decode_failure>()) {
            exceeded = failure->error() == http_content_decode_error::decoded_size_exceeded;
            break;
        }
        if (next_value.holds<ruvia::decode_complete>() || (next_value.holds<ruvia::decode_need_input>() && cursor_value == wire.size())) {
            break;
        }
    }
    EXPECT_TRUE(exceeded);
}

TEST(Ruvia, transfer_coding_decoder_gzip_decodes_every_rfc1952_member) {
    const std::string first = gzip_compress("first-");
    const std::string second = gzip_compress("second");
    EXPECT_TRUE(!first.empty());
    EXPECT_TRUE(!second.empty());

    http_transfer_coding_stack_decoder contiguous(std::array{http_content_coding::gzip}, protocol_byte_limit::limited(1024));
    std::string contiguous_output;
    EXPECT_TRUE(!append_transfer_decoded(contiguous, first + second, contiguous_output).failed_);
    const auto contiguous_finish = contiguous.finish_input();
    EXPECT_TRUE(contiguous_finish.holds<ruvia::decode_complete>());
    EXPECT_EQ(std::string_view(contiguous_output.data(), contiguous_output.size()), std::string_view("first-second"));

    http_transfer_coding_stack_decoder fragmented(std::array{http_content_coding::gzip}, protocol_byte_limit::limited(1024));
    std::string fragmented_output;
    EXPECT_TRUE(!append_transfer_decoded(fragmented, first, fragmented_output).failed_);
    EXPECT_TRUE(!append_transfer_decoded(fragmented, second, fragmented_output).failed_);
    const auto fragmented_finish = fragmented.finish_input();
    EXPECT_TRUE(fragmented_finish.holds<ruvia::decode_complete>());
    EXPECT_EQ(std::string_view(fragmented_output.data(), fragmented_output.size()), std::string_view("first-second"));
}

TEST(Ruvia, transfer_coded_chunked_request_decodes_across_fields_and_preserves_trailer_boundary) {
    constexpr std::string_view plain = "RFC 9112 transfer coding followed by final chunked framing";
    constexpr std::string_view digest = "sha-256=:LFoBw1nu5dwgLmxZJus1p9r+28sJ4hlRqjhGqwlv6MI=:";
    constexpr std::string_view next_request = "GET /next HTTP/1.1\r\nHost: x\r\n\r\n";
    const auto coded = zlib_deflate_compress(gzip_compress(plain));
    const std::string_view coded_bytes(coded);
    ASSERT_GT(coded_bytes.size(), 2U);

    for (const auto gzip_token : {"GzIp", "X-gZiP"}) {
        SCOPED_TRACE(gzip_token);
        std::string wire = "POST / HTTP/1.1\r\nHost: x\r\nTrailer: Content-Digest\r\nTransfer-Encoding: ";
        wire.append(gzip_token).append("\r\ntRaNsFeR-EnCoDiNg: DeFlAtE, ChUnKeD\r\n\r\n");
        const auto head_size = wire.size();
        // Split the outer zlib header and checksum across HTTP chunk boundaries.
        for (const auto chunk : {coded_bytes.substr(0, 1), coded_bytes.substr(1, coded_bytes.size() - 2), coded_bytes.substr(coded_bytes.size() - 1)}) {
            const ruvia::http1_chunk_header chunk_header(chunk.size());
            wire.append(chunk_header.view()).append(chunk).append("\r\n");
        }
        wire.append("0\r\nContent-Digest: ").append(digest).append("\r\n\r\n");
        const auto message_end = wire.size();
        wire.append(next_request);
        const std::string_view wire_bytes(wire);

        ruvia::http1_server_request_parser parser;
        const auto parsed = parser.parse(wire);
        ASSERT_TRUE(parsed.holds<ruvia::decode_complete>());
        ASSERT_EQ(parsed.consumed_bytes(), head_size);
        const auto& framing = parser.body_plan().framing();
        ASSERT_EQ(framing.kind(), ruvia::http1_framing_kind::chunked);

        for (const auto feed_size : {std::size_t{1}, wire.size() - head_size}) {
            SCOPED_TRACE(feed_size);
            ruvia::http1_body_decoder decoder(framing);
            std::array<char, 3> scratch{};
            std::string output;
            auto consumed = head_size;
            auto offered = head_size + feed_size;
            bool saw_trailers = false;
            for (std::size_t step = 0; step < message_end - head_size + plain.size(); ++step) {
                const auto input = wire_bytes.substr(consumed, offered - consumed);
                const auto result = decoder.decode(input, scratch);
                ASSERT_LE(result.consumed_bytes(), input.size());
                consumed += result.consumed_bytes();
                ASSERT_LE(consumed, message_end);
                if (const auto* bytes = result.get_if<ruvia::decode_output>()) {
                    output.append(bytes->text());
                } else if (const auto* trailers = result.get_if<ruvia::http1_body_trailers>()) {
                    EXPECT_EQ(output, plain);
                    EXPECT_EQ(consumed, message_end);
                    const auto& fields = trailers->fields();
                    ASSERT_EQ(fields.size(), 1U);
                    EXPECT_EQ(fields[0].name(), "content-digest");
                    EXPECT_EQ(fields[0].value(), digest);
                    saw_trailers = true;
                    break;
                } else {
                    ASSERT_TRUE(result.holds<ruvia::decode_need_input>());
                    ASSERT_LT(offered, message_end);
                    // Coalesce the next request with the trailer section's final LF.
                    offered = offered + 1 == message_end ? wire_bytes.size() : offered + 1;
                }
            }
            ASSERT_TRUE(saw_trailers);
            const auto pending = wire_bytes.substr(consumed);
            ASSERT_EQ(pending, next_request);
            const auto complete = decoder.decode(pending, scratch);
            EXPECT_TRUE(complete.holds<ruvia::decode_complete>());
            EXPECT_EQ(complete.consumed_bytes(), 0U);
            EXPECT_EQ(decoder.state(), ruvia::codec_state::finished);
            const auto replay = decoder.decode(pending, {});
            EXPECT_TRUE(replay.holds<ruvia::decode_complete>());
            EXPECT_EQ(replay.consumed_bytes(), 0U);
        }
    }
}

TEST(Ruvia, transfer_coded_chunked_request_preserves_content_encoding_across_fragments) {
    constexpr std::string_view payload{"\x00\xff\r\n", 4};
    const auto representation = gzip_compress(payload);
    constexpr std::size_t member_split = 5;
    ASSERT_GT(representation.size(), member_split);
    const std::string_view representation_bytes(representation);
    constexpr std::string_view next_request = "GET /next HTTP/1.1\r\nHost: x\r\n\r\n";

    for (const auto coding : {http_content_coding::gzip, http_content_coding::deflate}) {
        const auto token = ruvia::http_content_coding_token(coding);
        SCOPED_TRACE(token);
        std::string head = "POST / HTTP/1.1\r\nHost: x\r\nContent-Encoding: gzip\r\nTransfer-Encoding: ";
        head.append(token).append(", chunked\r\n\r\n");
        std::string coded;
        std::size_t first_cut;
        std::size_t second_cut;
        if (coding == http_content_coding::gzip) {
            // Split the first member's trailer across chunks and put the next
            // nonempty member at a chunk boundary after a lawful empty member.
            coded = gzip_compress(representation_bytes.substr(0, member_split));
            const auto empty_member = gzip_compress({});
            ASSERT_GT(coded.size(), 1U);
            ASSERT_FALSE(empty_member.empty());
            first_cut = coded.size() - 1;
            coded.append(empty_member);
            second_cut = coded.size();
            coded.append(gzip_compress(representation_bytes.substr(member_split)));
        } else {
            coded = zlib_deflate_compress(representation_bytes);
            ASSERT_GT(coded.size(), 2U);
            first_cut = 1;
            second_cut = coded.size() - 1;
        }
        ASSERT_LT(second_cut, coded.size());

        const std::string_view coded_bytes(coded);
        std::string wire;
        for (const auto chunk : {coded_bytes.substr(0, first_cut), coded_bytes.substr(first_cut, second_cut - first_cut), coded_bytes.substr(second_cut)}) {
            const ruvia::http1_chunk_header chunk_header(chunk.size());
            wire.append(chunk_header.view()).append(chunk).append("\r\n");
        }
        wire.append("0\r\n\r\n");
        const auto message_end = wire.size();
        wire.append(next_request);

        ruvia::http1_server_request_parser parser;
        ASSERT_TRUE(parser.parse(head).holds<ruvia::decode_complete>());
        EXPECT_EQ(parser.request().header("content-encoding"), "gzip");
        ruvia::http1_body_decoder decoder(parser.body_plan().framing());
        std::array<char, 1> scratch{};
        std::string output;
        const std::string_view wire_bytes(wire);
        std::size_t consumed = 0;
        std::size_t offered = 0;
        bool saw_trailers = false;
        for (std::size_t step = 0; step < message_end + representation.size() + 2; ++step) {
            // Start with no input; then extend only on need-input, keeping
            // any unconsumed prefix of a fragmented framing line.
            const auto input = wire_bytes.substr(consumed, offered - consumed);
            const auto result = decoder.decode(input, scratch);
            ASSERT_LE(result.consumed_bytes(), input.size());
            consumed += result.consumed_bytes();
            if (const auto* bytes = result.get_if<ruvia::decode_output>()) {
                output.append(bytes->text());
            } else if (result.holds<ruvia::http1_body_trailers>()) {
                ASSERT_FALSE(saw_trailers);
                saw_trailers = true;
            } else if (result.holds<ruvia::decode_need_input>()) {
                ASSERT_LT(offered, message_end);
                offered = offered + 1 == message_end ? wire.size() : offered + 1;
            } else {
                ASSERT_TRUE(result.holds<ruvia::decode_complete>());
                EXPECT_TRUE(saw_trailers);
                EXPECT_EQ(output, representation);
                EXPECT_EQ(wire_bytes.substr(consumed), next_request);
                break;
            }
        }
        EXPECT_EQ(decoder.state(), ruvia::codec_state::finished);
    }
}

TEST(Ruvia, transfer_coded_close_delimited_response_plan_preserves_all_stages) {
    constexpr std::string_view head =
        "HTTP/1.1 200 OK\r\n"
        "Transfer-Encoding: DeFlAtE\r\n"
        "Transfer-Encoding: X-gZiP\r\n\r\n";
    constexpr std::string_view plain = "close-delimited response with two transfer compression stages";
    std::string wire(head);
    wire.append(gzip_compress(zlib_deflate_compress(plain)));

    const auto parsed = parse_wire("GET", wire);
    const auto* response = parsed.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_NE(response, nullptr);
    ASSERT_EQ(parsed.consumed_bytes(), head.size());
    const auto& framing = require_close_delimited(response->plan());
    EXPECT_EQ(response->plan().close_policy(), ruvia::http1_close_policy::close_after_response);
    const auto& codings = framing.transfer_codings();
    ASSERT_EQ(codings.size(), 2U);
    EXPECT_EQ(codings[0], http_content_coding::deflate);
    EXPECT_EQ(codings[1], http_content_coding::gzip);

    ruvia::http1_body_decoder decoder(framing, {.obs_fold_ = ruvia::http1_trailer_obs_fold::accept, .trailer_message_ = ruvia::http1_trailer_message::response});
    std::array<char, 7> scratch{};
    std::string output;
    auto pending = std::string_view(wire).substr(parsed.consumed_bytes());
    for (std::size_t step = 0; step <= plain.size(); ++step) {
        const auto result = decoder.decode(pending, scratch);
        ASSERT_LE(result.consumed_bytes(), pending.size());
        pending.remove_prefix(result.consumed_bytes());
        if (const auto* bytes = result.get_if<ruvia::decode_output>()) {
            output.append(bytes->text());
            continue;
        }
        ASSERT_TRUE(result.holds<ruvia::decode_need_input>());
        ASSERT_TRUE(pending.empty());
        EXPECT_EQ(output, plain);
        EXPECT_TRUE(decoder.finish_input({}, scratch).holds<ruvia::decode_complete>());
        return;
    }
    FAIL() << "close-delimited response body did not reach EOF";
}

TEST(Ruvia, transfer_coded_chunked_response_preserves_content_coded_representation) {
    constexpr ruvia::http_header_view request_headers[]{
        {"Connection", "TE"},
        {"TE", "deflate, gzip"},
        {"Accept-Encoding", "gzip"},
    };
    constexpr std::string_view head =
        "HTTP/1.1 200 OK\r\n"
        "cOnTeNt-EnCoDiNg: gZiP\r\n"
        "tRaNsFeR-EnCoDiNg: DeFlAtE, GzIp, ChUnKeD\r\n\r\n";
    constexpr std::string_view plain = "a small gzip representation";
    const auto representation = gzip_compress(plain);
    const auto wire = std::string(head) + chunked(gzip_compress(zlib_deflate_compress(representation)));

    const auto parsed = parse_wire("GET", wire, ruvia::http1_close_policy::allow_reuse, request_headers);
    const auto* response = parsed.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_NE(response, nullptr);
    ASSERT_EQ(parsed.consumed_bytes(), head.size());
    EXPECT_EQ(response->head().header("Content-Encoding"), "gZiP");
    EXPECT_EQ(response->head().header("Transfer-Encoding"), "DeFlAtE, GzIp, ChUnKeD");

    const auto& framing = require_chunked(response->plan());
    const auto& transfer_codings = framing.transfer_codings();
    ASSERT_EQ(transfer_codings.size(), 2U);
    EXPECT_EQ(transfer_codings[0], http_content_coding::deflate);
    EXPECT_EQ(transfer_codings[1], http_content_coding::gzip);

    ruvia::http1_body_decoder decoder(framing);
    std::array<char, 64> scratch{};
    std::string content;
    auto pending = std::string_view(wire).substr(parsed.consumed_bytes());
    for (std::size_t step = 0; step < representation.size() + 2; ++step) {
        const auto result = decoder.decode(pending, scratch);
        ASSERT_LE(result.consumed_bytes(), pending.size());
        pending.remove_prefix(result.consumed_bytes());
        if (const auto* bytes = result.get_if<ruvia::decode_output>()) {
            content.append(bytes->text());
        } else if (!result.holds<ruvia::http1_body_trailers>()) {
            ASSERT_TRUE(result.holds<ruvia::decode_complete>());
            break;
        }
    }
    ASSERT_EQ(decoder.state(), ruvia::codec_state::finished);
    EXPECT_TRUE(pending.empty());
    ASSERT_EQ(content, representation);

    const auto content_coding = ruvia::parse_http_content_coding_headers(response->head().headers());
    const auto decoded = decode_http_content(content_coding.codings(), content, {.max_decoded_bytes_ = plain.size()});
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(*decoded, plain);
}

TEST(Ruvia, transfer_coding_extensions_are_unsupported_not_malformed) {
    // RFC 9112 section 7.2 defines compress and x-compress, but this recipient
    // implements only gzip and deflate. Unknown extensions can have parameters.
    for (const std::string_view coding : {R"(sample-coding; profile="a,b;c\"d\\e"; mode=fast)", "CoMpReSs", "X-CoMpReSs"}) {
        SCOPED_TRACE(coding);
        std::string fields = "Transfer-Encoding: ";
        fields.append(coding);
        fields.append(", DeFlAtE\r\nTransfer-Encoding: ChUnKeD\r\n\r\n");

        ruvia::http1_server_request_parser parser;
        const std::string request = "POST / HTTP/1.1\r\nHost: x\r\n" + fields;
        const auto parsed_request = parser.parse(request);
        const auto* request_failure = parsed_request.get_if<ruvia::http1_server_request_parse_failure>();
        ASSERT_NE(request_failure, nullptr);
        EXPECT_EQ(request_failure->error(), ruvia::http_parse_error::unsupported_transfer_encoding);
        EXPECT_EQ(ruvia::make_http_protocol_error(request_failure->error()).status(), ruvia::http_status::not_implemented);

        const auto parsed_response = parse_wire("GET", "HTTP/1.1 200 OK\r\n" + fields);
        const auto* response_failure = parsed_response.get_if<ruvia::http1_client_response_parse_failure>();
        ASSERT_NE(response_failure, nullptr);
        EXPECT_EQ(response_failure->error(), ruvia::http1_client_response_parse_error::unsupported_transfer_encoding);
    }
}

TEST(Ruvia, transfer_coded_chunked_request_accepts_empty_coded_body) {
    constexpr std::string_view wire_body = "0\r\n\r\n";
    const std::string raw_request = std::string(
                                        "POST / HTTP/1.1\r\nHost: x\r\n"
                                        "Transfer-Encoding: gzip, chunked\r\n\r\n") +
        std::string(wire_body);
    const auto parsed_value = parse_http1_request_message(raw_request);
    EXPECT_TRUE(parsed_value.complete());
    const auto& framing = parsed_value.state_.body_plan().framing();
    EXPECT_TRUE(framing.kind() == ruvia::http1_framing_kind::chunked);
    if (framing.kind() != ruvia::http1_framing_kind::chunked) {
        return;
    }
    http1_chunked_body_decoder chunks({.body_limit_ = protocol_byte_limit::limited(1024)});
    const auto terminal = chunks.decode(wire_body);
    EXPECT_TRUE(terminal.holds<ruvia::http1_chunk_decode_complete>());
    EXPECT_EQ(terminal.consumed_bytes(), wire_body.size());

    http_transfer_coding_stack_decoder transfer(framing.transfer_codings(), protocol_byte_limit::limited(1024));
    const auto finish_result = transfer.finish_input();
    EXPECT_TRUE(finish_result.holds<ruvia::decode_complete>());

    // Every layer of a stacked coding treats absent coded bytes as empty.
    constexpr std::array codings{http_content_coding::gzip, http_content_coding::deflate};
    http_transfer_coding_stack_decoder stacked(codings, protocol_byte_limit::limited(1024));
    std::array<char, 16> scratch{};
    const auto drained = stacked.decode({}, scratch);
    EXPECT_TRUE(drained.holds<ruvia::decode_need_input>());
    const auto stacked_finish = stacked.finish_input();
    EXPECT_TRUE(stacked_finish.holds<ruvia::decode_complete>());
}

TEST(Ruvia, transfer_coding_decoder_rejects_bomb) {
    // A 1 MiB body compresses to a tiny gzip; the decoder must abort the
    // expansion once it passes the small cap, not stage the whole megabyte.
    http_transfer_coding_stack_decoder decoder(std::array{http_content_coding::gzip}, protocol_byte_limit::limited(1024));

    const std::string big(1u << 20, 'a');
    const std::string gz = gzip_compress(big);
    std::string output;
    const auto error = append_transfer_decoded(decoder, gz, output);
    EXPECT_TRUE(error.failed_);
    EXPECT_TRUE(error.protocol_error_.has_value());
    EXPECT_EQ(error.protocol_error_->status(), ruvia::http_status::content_too_large);
    const auto finish_value = decoder.finish_input();
    EXPECT_TRUE(finish_value.holds<ruvia::http_transfer_coding_decode_failure>());
    if (const auto* failure = finish_value.get_if<ruvia::http_transfer_coding_decode_failure>()) {
        EXPECT_TRUE(failure->error() == http_content_decode_error::decoded_size_exceeded);
        EXPECT_TRUE(ruvia::make_http_protocol_error(failure->error(), ruvia::http_coding_field::transfer_encoding).status() == ruvia::http_status::content_too_large);
    }
}

TEST(Ruvia, transfer_coding_decoder_rebinds_caller_storage_between_steps) {
    const std::string plain(4096, 'a');
    std::string input = gzip_compress(plain);
    http_transfer_coding_stack_decoder decoder(std::array{http_content_coding::gzip}, protocol_byte_limit::limited(plain.size()));
    std::array<std::array<char, 7>, 2> windows{};
    std::string decoded;
    bool drained = false;
    for (std::size_t turn = 0; turn < 2048; ++turn) {
        auto& window = windows[turn % windows.size()];
        const auto result_value = decoder.decode(input, window);
        EXPECT_TRUE(!result_value.holds<ruvia::http_transfer_coding_decode_failure>());
        if (const auto* output = result_value.get_if<ruvia::decode_output>()) {
            decoded.append(output->text());
        }
        // Replace the old input allocation and poison output immediately after
        // consuming its view. The inflater must only retain its own dictionary.
        std::string next_value(input.substr(result_value.consumed_bytes()));
        input.swap(next_value);
        std::fill(window.begin(), window.end(), '#');
        if (result_value.holds<ruvia::decode_need_input>() || result_value.holds<ruvia::decode_complete>()) {
            drained = true;
            break;
        }
        if (result_value.holds<ruvia::http_transfer_coding_decode_failure>()) {
            break;
        }
    }
    EXPECT_TRUE(drained);
    EXPECT_TRUE(input.empty());
    const auto finish_value = decoder.finish_input();
    EXPECT_TRUE(finish_value.holds<ruvia::decode_complete>());
    EXPECT_EQ(decoded, plain);
}

// The transfer decoder only implements gzip and deflate.
TEST(Ruvia, transfer_coding_decoder_rejects_non_transfer_codings) {
    for (const auto coding : {http_content_coding::identity, http_content_coding::brotli, http_content_coding::zstd, static_cast<http_content_coding>(255)}) {
        EXPECT_THROW(http_transfer_coding_stack_decoder(std::array{coding}, protocol_byte_limit::unlimited()), std::invalid_argument);
    }
}

TEST(Ruvia, transfer_coding_decoder_reports_typed_wire_failures) {
    std::array<char, std::size_t{8} * 1024> window{};

    http_transfer_coding_stack_decoder invalid(std::array{http_content_coding::gzip}, protocol_byte_limit::limited(1024));
    const auto invalid_result = invalid.decode("not-gzip", window);
    ASSERT_TRUE(invalid_result.holds<ruvia::http_transfer_coding_decode_failure>());
    EXPECT_TRUE(invalid_result.get_if<ruvia::http_transfer_coding_decode_failure>()->error() == http_content_decode_error::invalid_content);
    EXPECT_TRUE(ruvia::make_http_protocol_error(invalid_result.get_if<ruvia::http_transfer_coding_decode_failure>()->error(), ruvia::http_coding_field::transfer_encoding).status() == ruvia::http_status::bad_request);

    std::string truncated = gzip_compress("truncated");
    truncated.resize(truncated.size() - 4);
    http_transfer_coding_stack_decoder incomplete(std::array{http_content_coding::gzip}, protocol_byte_limit::limited(1024));
    std::string ignored;
    EXPECT_TRUE(!append_transfer_decoded(incomplete, truncated, ignored).failed_);
    const auto incomplete_finish = incomplete.finish_input();
    EXPECT_TRUE(incomplete_finish.holds<ruvia::http_transfer_coding_decode_failure>());
    if (const auto* failure = incomplete_finish.get_if<ruvia::http_transfer_coding_decode_failure>()) {
        EXPECT_TRUE(failure->error() == http_content_decode_error::invalid_content);
        EXPECT_TRUE(ruvia::make_http_protocol_error(failure->error(), ruvia::http_coding_field::transfer_encoding).status() == ruvia::http_status::bad_request);
    }
    const auto repeated_finish = incomplete.finish_input();
    EXPECT_TRUE(repeated_finish.holds<ruvia::http_transfer_coding_decode_failure>());
    if (const auto* failure = repeated_finish.get_if<ruvia::http_transfer_coding_decode_failure>()) {
        EXPECT_TRUE(failure->error() == http_content_decode_error::invalid_content);
    }

    http_transfer_coding_stack_decoder no_output(std::array{http_content_coding::gzip}, protocol_byte_limit::limited(1024));
    EXPECT_THROW((void)no_output.decode("input", {}), std::invalid_argument);

    std::string trailing = gzip_compress("complete");
    trailing.push_back('x');
    http_transfer_coding_stack_decoder extra(std::array{http_content_coding::gzip}, protocol_byte_limit::limited(1024));
    const auto trailing_error = append_transfer_decoded(extra, trailing, ignored);
    // A short prefix of another member can remain ambiguous until framing EOF.
    // It must not make the first valid member terminal, but EOF must reject it.
    EXPECT_TRUE(!trailing_error.failed_);
    const auto trailing_finish = extra.finish_input();
    EXPECT_TRUE(trailing_finish.holds<ruvia::http_transfer_coding_decode_failure>());
    if (const auto* failure = trailing_finish.get_if<ruvia::http_transfer_coding_decode_failure>()) {
        EXPECT_TRUE(failure->error() == http_content_decode_error::invalid_content);
    }
}

}  // namespace transfer_coding_tests
