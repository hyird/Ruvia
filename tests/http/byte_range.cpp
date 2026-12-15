#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include <gtest/gtest.h>

#include "content_decoding_fixture.h"
#include "ruvia/http1_client_response.h"
#include "ruvia/http1_message_body.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_range.h"
#include "ruvia/http_representation.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"

TEST(RuviaHttpPublicApi, strict_byte_ranges_content_range_and_streaming_slicer) {
    // Strict ascending non-overlapping mode rejects out-of-order and overlapping ranges.
    const auto strict_ok = ruvia::resolve_http_byte_range_set("bytes=0-4, 5-9, 20-29", 100, {.max_ranges_ = 32, .order_policy_ = ruvia::http_byte_range_order_policy::strict_ascending_disjoint});
    EXPECT_FALSE(strict_ok.ignored());
    ASSERT_EQ(strict_ok.size(), 3U);
    EXPECT_EQ(strict_ok[0].offset(), 0U);
    EXPECT_EQ(strict_ok[0].length(), 5U);
    EXPECT_EQ(strict_ok[1].offset(), 5U);
    EXPECT_EQ(strict_ok[1].length(), 5U);

    const auto strict_out_of_order = ruvia::resolve_http_byte_range_set("bytes=20-29, 0-4", 100, {.max_ranges_ = 32, .order_policy_ = ruvia::http_byte_range_order_policy::strict_ascending_disjoint});
    EXPECT_TRUE(strict_out_of_order.ignored());

    const auto strict_overlapping = ruvia::resolve_http_byte_range_set("bytes=0-10, 10-20", 100, {.max_ranges_ = 32, .order_policy_ = ruvia::http_byte_range_order_policy::strict_ascending_disjoint});
    EXPECT_TRUE(strict_overlapping.ignored());

    // Configurable max_ranges > 16 works.
    std::string twenty_ranges = "bytes=";
    for (std::size_t i = 0; i < 20; ++i) {
        if (i != 0) {
            twenty_ranges.push_back(',');
        }
        twenty_ranges += std::to_string(i * 2) + "-" + std::to_string(i * 2);
    }
    const auto many = ruvia::resolve_http_byte_range_set(twenty_ranges, 100, {.max_ranges_ = 24, .order_policy_ = ruvia::http_byte_range_order_policy::strict_ascending_disjoint});
    EXPECT_FALSE(many.ignored());
    EXPECT_EQ(many.size(), 20U);

    // Content-Range parser.
    const auto parsed_cr = ruvia::parse_http_content_range("bytes 10-19/100");
    ASSERT_TRUE(parsed_cr.has_value());
    EXPECT_EQ(parsed_cr->first(), 10U);
    EXPECT_EQ(parsed_cr->last(), 19U);
    EXPECT_EQ(parsed_cr->total(), 100U);
    EXPECT_EQ(parsed_cr->length(), 10U);
    EXPECT_FALSE(ruvia::parse_http_content_range("bytes 20-10/100").has_value());
    EXPECT_FALSE(ruvia::parse_http_content_range("bytes 0-100/100").has_value());
    EXPECT_FALSE(ruvia::parse_http_content_range("bytes */100").has_value());
    for (const auto invalid : {"bytes\t0-1/2", "bytes  0-1/2", " bytes 0-1/2", "bytes 0-1/2 ", "bytes 0-1/2\t", "bytes 0--1/2", "bytes 0-1/2/3", "bytes 0-1/000+2", "bytes 0-1/18446744073709551616"}) {
        EXPECT_FALSE(ruvia::parse_http_content_range(invalid).has_value()) << invalid;
    }
    const auto largest_total = ruvia::parse_http_content_range("BYTES 0000-18446744073709551614/00018446744073709551615");
    ASSERT_TRUE(largest_total.has_value());
    EXPECT_EQ(largest_total->length(), (std::numeric_limits<std::uint64_t>::max)());

    // Streaming slicer for multipart/byteranges (including offset-based feeding).
    constexpr std::string_view payload = "0123456789abcdefghijklmnopqrstuvwxyz";
    const auto ranges = ruvia::resolve_http_byte_range_set("bytes=2-5, 10-14, 30-35", payload.size());
    const auto plan = ruvia::make_http_multipart_byte_range_plan(ranges, payload.size(), "text/plain", "slice boundary");
    std::string expected;
    for (const auto& seg : plan.segments()) {
        if (seg.kind_ == ruvia::http_multipart_byte_range_plan::segment_kind::metadata) {
            expected.append(plan.metadata().substr(seg.metadata_offset_, seg.metadata_length_));
        } else {
            expected.append(payload.substr(static_cast<std::size_t>(seg.file_offset_), static_cast<std::size_t>(seg.file_length_)));
        }
    }

    ruvia::http_byte_range_slicer slicer(ranges, payload.size(), "text/plain", "slice boundary");
    EXPECT_TRUE(slicer.multipart());
    EXPECT_EQ(slicer.content_type(), "multipart/byteranges; boundary=\"slice boundary\"");
    EXPECT_EQ(ruvia::compute_http_byte_range_content_length(ranges, payload.size(), "text/plain", "slice boundary"), expected.size());
    EXPECT_EQ(slicer.content_length(), expected.size());

    std::string sliced;
    // Feed starting from offset 2 in two partial segments, skipping the gap 15..29!
    slicer.write(2, payload.substr(2, 13), sliced);
    EXPECT_FALSE(slicer.complete());
    EXPECT_THROW(slicer.finish(), std::logic_error);
    slicer.write(30, payload.substr(30, 6), sliced);
    EXPECT_TRUE(slicer.complete());
    slicer.finish();
    EXPECT_EQ(sliced, expected);
}

TEST(RuviaHttpPublicApi, multipart_range_slicer_preserves_aliased_chunk_bytes) {
    const auto ranges = ruvia::resolve_http_byte_range_set("bytes=1-1,3-3", 4);
    using namespace std::string_view_literals;
    constexpr auto framed = "--parts\r\nContent-Type: text/plain\r\nContent-Range: bytes 1-1/4\r\n\r\n\0\r\n--parts\r\nContent-Type: text/plain\r\nContent-Range: bytes 3-3/4\r\n\r\nc\r\n--parts--\r\n"sv;
    for (const bool reserve_spare : {false, true}) {
        SCOPED_TRACE(reserve_spare);
        ruvia::http_byte_range_slicer slicer(ranges, 4, "text/plain", "parts");
        std::string output = "a";
        if (reserve_spare) {
            output.reserve(output.size() + static_cast<std::size_t>(slicer.content_length()));
        } else {
            output.resize(output.capacity(), 'a');
        }
        const std::string original = output;

        // The aliased chunk includes the terminator even when the part header
        // reallocates the output instead of overwriting it in place.
        slicer.write(std::string_view(output.c_str() + output.size() - 1, 2), output);
        slicer.write("bc", output);

        EXPECT_TRUE(slicer.complete());
        EXPECT_EQ(output, original + std::string(framed));
    }
}

TEST(RuviaHttpPublicApi, single_range_slicer_preserves_aliased_terminator) {
    for (const bool reserve_spare : {false, true}) {
        SCOPED_TRACE(reserve_spare);
        std::string output = "prefix: payload";
        if (reserve_spare) {
            output.reserve(2 * output.size() + 1);
        } else {
            output.resize(output.capacity(), '#');
        }
        const std::string_view chunk(output.data(), output.size() + 1);
        const auto ranges = ruvia::resolve_http_byte_range_set("bytes=8-", chunk.size());
        ruvia::http_byte_range_slicer slicer(ranges, chunk.size());
        const auto expected = output + std::string(chunk.substr(8));
        slicer.write(chunk, output);
        EXPECT_EQ(output, expected);
        EXPECT_TRUE(slicer.complete());
    }
}

TEST(RuviaHttpPublicApi, moved_range_slicer_cannot_write_or_finish_until_reassigned) {
    const auto ranges = ruvia::resolve_http_byte_range_set("bytes=1-2", 4);
    ruvia::http_byte_range_slicer source(ranges, 4);
    std::string output;
    source.write("abcd", output);
    ASSERT_TRUE(source.complete());

    ruvia::http_byte_range_slicer destination(std::move(source));
    EXPECT_TRUE(destination.complete());
    EXPECT_EQ(destination.current_offset(), 4U);
    EXPECT_FALSE(source.complete());
    EXPECT_THROW(source.finish(), std::logic_error);
    EXPECT_THROW(source.write("", output), std::logic_error);
    EXPECT_EQ(output, "bc");

    source = ruvia::http_byte_range_slicer(ranges, 4);
    source.write("ab", output);
    destination = std::move(source);
    source.reset();
    EXPECT_THROW(source.write("abcd", output), std::logic_error);
    EXPECT_EQ(output, "bcb");
    destination.write("cd", output);
    EXPECT_TRUE(destination.complete());
    EXPECT_EQ(output, "bcbc");
}

TEST(RuviaHttpPublicApi, byte_range_limit_counts_retained_ranges_after_coalescing) {
    constexpr ruvia::http_byte_range_options options{.max_ranges_ = 2};
    const auto ranges = ruvia::resolve_http_byte_range_set("bytes=20-24, 0-4, 5-19, 30-34", 100, options);
    ASSERT_FALSE(ranges.ignored());
    ASSERT_EQ(ranges.size(), 2U);
    EXPECT_EQ(ranges[0].offset(), 0U);
    EXPECT_EQ(ranges[0].length(), 25U);
    EXPECT_EQ(ranges[1].offset(), 30U);
    EXPECT_EQ(ranges[1].length(), 5U);

    EXPECT_TRUE(ruvia::resolve_http_byte_range_set("bytes=20-24, 0-4, 30-34", 100, options).ignored());
    EXPECT_TRUE(ruvia::resolve_http_byte_range_set("bytes=0-4, 5-9, 10-14", 100, {.max_ranges_ = 2, .order_policy_ = ruvia::http_byte_range_order_policy::strict_ascending_disjoint}).ignored());
}

TEST(RuviaHttpPublicApi, byte_range_coalesces_against_earlier_out_of_order_ranges) {
    constexpr ruvia::http_byte_range_options options{.max_ranges_ = 2};
    const auto ranges = ruvia::resolve_http_byte_range_set("bytes=20-24, 0-4, 19-21, 25-29", 100, options);
    ASSERT_FALSE(ranges.ignored());
    ASSERT_EQ(ranges.size(), 2U);
    EXPECT_EQ(ranges[0].offset(), 19U);
    EXPECT_EQ(ranges[0].length(), 11U);
    EXPECT_EQ(ranges[1].offset(), 0U);
    EXPECT_EQ(ranges[1].length(), 5U);
}

TEST(RuviaHttpPublicApi, suffix_and_open_ended_ranges_emit_single_range_wire_metadata) {
    constexpr std::string_view payload = "0123456789";
    for (const auto field : {"bytes=-3", "bytes=7-", "bytes=7-99", "bytes=7-7,8-9"}) {
        SCOPED_TRACE(field);
        const auto ranges = ruvia::resolve_http_byte_range_set(field, payload.size());
        ASSERT_EQ(ranges.size(), 1U);
        ruvia::http_byte_range_slicer slicer(ranges, payload.size(), "text/plain");
        std::string body;
        slicer.write(payload.substr(0, 8), body);
        slicer.write(payload.substr(8), body);
        slicer.finish();

        EXPECT_EQ(body, "789");
        EXPECT_EQ(slicer.content_length(), body.size());
        EXPECT_EQ(slicer.content_range(), "bytes 7-9/10");
        EXPECT_EQ(slicer.content_type(), "text/plain");
    }

    const auto whole = ruvia::resolve_http_byte_range_set("bytes=-999", payload.size());
    ASSERT_EQ(whole.size(), 1U);
    EXPECT_EQ(whole[0].offset(), 0U);
    EXPECT_EQ(whole[0].length(), payload.size());
}

TEST(RuviaHttpPublicApi, open_ended_and_suffix_ranges_keep_partial_response_metadata_when_covering_the_entire_representation) {
    constexpr std::string_view payload = "0123456789";
    constexpr std::string_view media_type = "text/plain; charset=utf-8";
    constexpr std::string_view etag = R"("digits")";
    constexpr std::string_view last_modified = "Sun, 06 Nov 1994 08:49:37 GMT";
    const auto connection = ruvia::plan_http1_request_connection(ruvia::http_protocol_version::http11, {.close_ = false, .keep_alive_ = false});

    for (const auto field : {"bytes=0-", "bytes=-10"}) {
        SCOPED_TRACE(field);
        const ruvia::http_header_view headers[]{{"Range", field}};
        const auto request = ruvia::make_http_request("GET", "/", headers, {}).value();
        const auto plan = ruvia::plan_http_representation_response(request, {.length_ = payload.size()}, {.range_policy_ = ruvia::http_range_request_policy::honor_byte_ranges});
        ASSERT_EQ(plan.status(), ruvia::http_status::partial_content);
        const auto* range = plan.partial();
        ASSERT_NE(range, nullptr);

        ruvia::http_byte_range_slicer slicer({range, 1}, payload.size(), media_type);
        std::string body;
        slicer.write(payload, body);
        slicer.finish();
        EXPECT_EQ(slicer.content_length(), payload.size());

        ruvia::http_response response;
        response.status(plan.status());
        response.header("Date", "Mon, 07 Nov 1994 08:49:37 GMT");
        response.header("Content-Type", slicer.content_type());
        response.header("Content-Range", slicer.content_range());
        response.header("ETag", etag);
        response.header("Last-Modified", last_modified);
        response.body(std::move(body));
        const auto write_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
        const auto head_plan = ruvia::plan_http1_buffered_response_head(write_plan, connection);
        ruvia::http_response_head_buffer head;
        ASSERT_TRUE(ruvia::append_http1_response_head(response, head, head_plan).has_value());
        std::string wire(head.view());
        wire.append(response.body());

        const auto result = ruvia::test::parse_wire("GET", wire, ruvia::http1_close_policy::allow_reuse, headers);
        const auto* parsed = result.get_if<ruvia::http1_parsed_client_response_head>();
        ASSERT_NE(parsed, nullptr);
        EXPECT_EQ(parsed->head().status(), ruvia::http_status::partial_content);
        EXPECT_EQ(parsed->head().header("Content-Type"), media_type);
        EXPECT_EQ(parsed->head().header("Content-Range"), "bytes 0-9/10");
        EXPECT_EQ(parsed->head().header("Content-Length"), "10");
        EXPECT_EQ(parsed->head().header("ETag"), etag);
        EXPECT_EQ(parsed->head().header("Last-Modified"), last_modified);
        const auto* framing = parsed->plan().framing();
        ASSERT_NE(framing, nullptr);
        ruvia::http1_body_decoder decoder(*framing);
        const auto decoded = decoder.decode(std::string_view(wire).substr(result.consumed_bytes()), {});
        const auto* output = decoded.get_if<ruvia::decode_output>();
        ASSERT_NE(output, nullptr);
        EXPECT_EQ(output->text(), payload);
        EXPECT_EQ(result.consumed_bytes() + decoded.consumed_bytes(), wire.size());
        EXPECT_TRUE(decoder.decode({}, {}).holds<ruvia::decode_complete>());
    }
}

TEST(RuviaHttpPublicApi, oversized_suffix_uses_the_entire_maximum_length_representation) {
    constexpr auto length = (std::numeric_limits<std::uint64_t>::max)();
    const auto ranges = ruvia::resolve_http_byte_range_set("bytes=-18446744073709551616", length);
    ASSERT_EQ(ranges.size(), 1U);
    EXPECT_EQ(ranges[0].offset(), 0U);
    EXPECT_EQ(ranges[0].length(), length);
    EXPECT_EQ(ruvia::compute_http_byte_range_content_length(ranges, length), length);

    const ruvia::http_byte_range_slicer slicer(ranges, length);
    EXPECT_EQ(slicer.content_length(), length);
    EXPECT_EQ(slicer.content_range(), "bytes 0-18446744073709551614/18446744073709551615");
}

TEST(RuviaHttpPublicApi, oversized_closed_range_end_clamps_before_slicing_at_the_maximum_offset) {
    constexpr auto length = (std::numeric_limits<std::uint64_t>::max)();
    const auto ranges = ruvia::resolve_http_byte_range_set("bytes=18446744073709551612-184467440737095516160", length);
    ASSERT_EQ(ranges.size(), 1U);
    EXPECT_EQ(ranges[0].offset(), length - 3);
    EXPECT_EQ(ranges[0].length(), 3U);

    ruvia::http_byte_range_slicer slicer(ranges, length);
    std::string body;
    slicer.write(length - 3, "xy", body);
    slicer.write("z", body);
    slicer.finish();
    EXPECT_EQ(slicer.current_offset(), length);
    EXPECT_EQ(slicer.content_length(), body.size());
    EXPECT_EQ(slicer.content_range(), "bytes 18446744073709551612-18446744073709551614/18446744073709551615");
    EXPECT_EQ(body, "xyz");
}

TEST(RuviaHttpPublicApi, ordered_closed_ranges_beyond_the_maximum_offset_are_unsatisfiable_not_invalid) {
    constexpr auto length = (std::numeric_limits<std::uint64_t>::max)();
    constexpr ruvia::http_byte_range_options options{.max_ranges_ = 1};
    for (const auto spec : {"18446744073709551615-18446744073709551616", "00018446744073709551616-18446744073709551617", "18446744073709551616-00018446744073709551616"}) {
        SCOPED_TRACE(spec);
        const auto field = std::string("bytes=") + spec;
        const auto beyond_end = ruvia::resolve_http_byte_range_set(field, length, options);
        EXPECT_TRUE(beyond_end.unsatisfiable());

        const auto mixed = ruvia::resolve_http_byte_range_set(field + ",-1", length, options);
        ASSERT_EQ(mixed.size(), 1U);
        EXPECT_EQ(mixed[0].offset(), length - 1);
        EXPECT_EQ(mixed[0].length(), 1U);
    }
}

TEST(RuviaHttpPublicApi, range_plans_reject_slices_outside_the_representation) {
    constexpr auto length = (std::numeric_limits<std::uint64_t>::max)();
    constexpr std::array wrapped{ruvia::http_byte_range{.offset_ = length - 2, .length_ = 4}};
    EXPECT_FALSE(ruvia::compute_http_byte_range_content_length(wrapped, length).has_value());
    EXPECT_THROW((void)ruvia::http_byte_range_slicer(wrapped, length), std::invalid_argument);

    const auto ranges = ruvia::resolve_http_byte_range_set("bytes=0-0,18446744073709551614-", length);
    ASSERT_EQ(ranges.size(), 2U);
    EXPECT_THROW((void)ruvia::make_http_multipart_byte_range_plan(ranges, length - 1, "text/plain", "parts"), std::invalid_argument);
}

TEST(Ruvia, multipart_range_plan_rejects_invalid_media_type) {
    const auto ranges = ruvia::resolve_http_byte_range_set("bytes=0-1,8-9", 10);
    bool threw = false;
    try {
        static_cast<void>(ruvia::make_http_multipart_byte_range_plan(ranges, 10, "text/plain\r\nX-Evil: yes", "valid_boundary"));
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    EXPECT_TRUE(threw);
}

TEST(Ruvia, multipart_range_plan_rejects_content_length_overflow) {
    constexpr auto length = (std::numeric_limits<std::uint64_t>::max)();
    const auto ranges = ruvia::resolve_http_byte_range_set("bytes=0-9223372036854775806,9223372036854775808-18446744073709551614", length);
    ASSERT_EQ(ranges.size(), std::size_t{2});
    EXPECT_FALSE(ruvia::compute_http_byte_range_content_length(ranges, length, "application/octet-stream", "overflow_check").has_value());
    EXPECT_THROW((void)ruvia::http_byte_range_slicer(ranges, length, "application/octet-stream", "overflow_check"), std::length_error);
    bool threw = false;
    try {
        static_cast<void>(ruvia::make_http_multipart_byte_range_plan(ranges, length, "application/octet-stream", "overflow_check"));
    } catch (const std::length_error&) {
        threw = true;
    }
    EXPECT_TRUE(threw);
}

namespace {

std::string materialize_multipart(const ruvia::http_multipart_byte_range_plan& plan, std::string_view payload_value) {
    std::string body;
    for (const auto& segment : plan.segments()) {
        if (segment.kind_ == ruvia::http_multipart_byte_range_plan::segment_kind::metadata) {
            const auto metadata = plan.metadata();
            if (segment.metadata_offset_ > metadata.size() || segment.metadata_length_ > metadata.size() - segment.metadata_offset_) {
                throw std::logic_error("multipart metadata segment is out of bounds");
            }
            body.append(metadata.substr(segment.metadata_offset_, segment.metadata_length_));
        } else {
            if (segment.file_offset_ > payload_value.size() || segment.file_length_ > payload_value.size() - segment.file_offset_) {
                throw std::logic_error("multipart file segment is out of bounds");
            }
            body.append(payload_value.substr(static_cast<std::size_t>(segment.file_offset_), static_cast<std::size_t>(segment.file_length_)));
        }
    }
    return body;
}

}  // namespace

TEST(RuviaHttpPublicApi, mixed_suffix_and_open_ranges_coalesce_in_request_order) {
    constexpr std::string_view payload = "0123456789abcdef";
    constexpr ruvia::http_byte_range_options options{.max_ranges_ = 3};
    const auto ranges = ruvia::resolve_http_byte_range_set("bytes=12-,2-3,8-8,-5,9-10,16-,-0", payload.size(), options);
    ASSERT_FALSE(ranges.ignored());
    ASSERT_EQ(ranges.size(), 2U);
    const auto plan = ruvia::make_http_multipart_byte_range_plan(ranges, payload.size(), "text/plain", "sample");
    constexpr std::string_view expected =
        "--sample\r\nContent-Type: text/plain\r\nContent-Range: bytes 8-15/16\r\n\r\n89abcdef\r\n"
        "--sample\r\nContent-Type: text/plain\r\nContent-Range: bytes 2-3/16\r\n\r\n23\r\n"
        "--sample--\r\n";

    EXPECT_EQ(materialize_multipart(plan, payload), expected);
    EXPECT_EQ(plan.content_length(), expected.size());
    EXPECT_EQ(ruvia::compute_http_byte_range_content_length(ranges, payload.size(), "text/plain", "sample"), expected.size());
}

TEST(RuviaHttpPublicApi, multipart_response_keeps_satisfiable_parts_in_request_order) {
    std::string payload(512, '.');
    payload.replace(400, 3, "end");
    payload.replace(4, 5, "start");

    // The client needs the later part first (RFC 9110 §14.2). The two
    // satisfiable ranges are too far apart for optional small-gap coalescing.
    const ruvia::http_header_view headers[]{{"Range", "bytes=400-402, 600-602, 4-8"}};
    const auto request = ruvia::make_http_request("GET", "/", headers, {}).value();
    const auto response = ruvia::plan_http_representation_response(request, {.length_ = payload.size()},
        {.range_policy_ = ruvia::http_range_request_policy::honor_byte_ranges});
    ASSERT_EQ(response.status(), ruvia::http_status::partial_content);
    const auto* ranges = response.multipart_ranges();
    ASSERT_NE(ranges, nullptr);

    // RFC 9110 §15.3.7.2 recommends request order for the emitted parts,
    // skipping unsatisfiable ranges.
    const auto plan = ruvia::make_http_multipart_byte_range_plan(*ranges, payload.size(), "text/plain", "ordered");
    constexpr std::string_view expected =
        "--ordered\r\nContent-Type: text/plain\r\nContent-Range: bytes 400-402/512\r\n\r\nend\r\n"
        "--ordered\r\nContent-Type: text/plain\r\nContent-Range: bytes 4-8/512\r\n\r\nstart\r\n"
        "--ordered--\r\n";
    EXPECT_EQ(materialize_multipart(plan, payload), expected);
    EXPECT_EQ(plan.content_length(), expected.size());
}

TEST(Ruvia, multipart_range_plan_serializes_owned_inputs_and_every_segment_exactly) {
    const auto ranges = ruvia::resolve_http_byte_range_set("bytes=8-9,0-1", 10);
    std::string media_type = "text/plain; charset=utf-8";
    std::string boundary = "range boundary";
    const auto plan = ruvia::make_http_multipart_byte_range_plan(ranges, 10, media_type, boundary).clone();
    media_type.assign(media_type.size(), 'x');
    boundary.assign(boundary.size(), 'x');
    const std::string_view expected =
        "--range boundary\r\nContent-Type: text/plain; charset=utf-8\r\n"
        "Content-Range: bytes 8-9/10\r\n\r\n89\r\n"
        "--range boundary\r\nContent-Type: text/plain; charset=utf-8\r\n"
        "Content-Range: bytes 0-1/10\r\n\r\n01\r\n"
        "--range boundary--\r\n";
    EXPECT_EQ(plan.content_type(), "multipart/byteranges; boundary=\"range boundary\"");
    EXPECT_EQ(materialize_multipart(plan, "0123456789"), expected);
    EXPECT_EQ(plan.content_length(), expected.size());
}

TEST(Ruvia, multipart_range_type_quotes_a_maximum_length_boundary) {
    const auto ranges = ruvia::resolve_http_byte_range_set("bytes=0-0,2-2", 3);
    // RFC 2046 §5.1.1 permits 70 bytes. The space requires both quotes.
    const auto boundary = std::string(68, 'b') + " b";
    const auto plan = ruvia::make_http_multipart_byte_range_plan(ranges, 3, {}, boundary);
    EXPECT_EQ(plan.content_type(), "multipart/byteranges; boundary=\"" + boundary + "\"");
    EXPECT_THROW((void)ruvia::make_http_multipart_byte_range_plan(ranges, 3, {}, boundary + "b"), std::invalid_argument);
}

TEST(Ruvia, multipart_ranges_preserve_framing_without_a_representation_content_type) {
    constexpr std::string_view payload = "0123456789";
    // Verified RFC 9110 erratum 7306 allows OWS after '='.
    const auto ranges = ruvia::resolve_http_byte_range_set("bytes=\t0-0, 1-1, -2", payload.size());
    ASSERT_EQ(ranges.size(), 2U);
    constexpr std::string_view expected =
        "--parts\r\nContent-Range: bytes 0-1/10\r\n\r\n01\r\n"
        "--parts\r\nContent-Range: bytes 8-9/10\r\n\r\n89\r\n"
        "--parts--\r\n";

    // RFC 9110 §15.3.7.2 only recommends a part Content-Type if the 200
    // representation would have had one; Content-Range is still required.
    const auto plan = ruvia::make_http_multipart_byte_range_plan(ranges, payload.size(), {}, "parts");
    EXPECT_EQ(plan.content_type(), "multipart/byteranges; boundary=parts");
    EXPECT_EQ(materialize_multipart(plan, payload), expected);
    EXPECT_EQ(plan.content_length(), expected.size());
    EXPECT_EQ(ruvia::compute_http_byte_range_content_length(ranges, payload.size(), {}, "parts"), expected.size());

    ruvia::http_byte_range_slicer slicer(ranges, payload.size(), {}, "parts");
    std::string body;
    slicer.write(payload, body);
    slicer.finish();
    EXPECT_EQ(slicer.content_type(), "multipart/byteranges; boundary=parts");
    EXPECT_TRUE(slicer.content_range().empty());
    EXPECT_EQ(body, expected);
    EXPECT_EQ(slicer.content_length(), expected.size());
}

TEST(Ruvia, multipart_range_writes_full_width_decimal_bounds_and_measures_the_same_bytes) {
    constexpr auto length = (std::numeric_limits<std::uint64_t>::max)();
    const auto ranges = ruvia::resolve_http_byte_range_set("bytes=0-0,18446744073709551614-", length);
    ASSERT_EQ(ranges.size(), 2U);
    constexpr std::string_view expected =
        "--parts\r\nContent-Range: bytes 0-0/18446744073709551615\r\n\r\na\r\n"
        "--parts\r\nContent-Range: bytes 18446744073709551614-18446744073709551614/18446744073709551615\r\n\r\nz\r\n"
        "--parts--\r\n";
    ruvia::http_byte_range_slicer slicer(ranges, length, {}, "parts");
    std::string body;
    slicer.write(0, "a", body);
    slicer.write(length - 1, "z", body);
    slicer.finish();
    EXPECT_EQ(body, expected);
    EXPECT_EQ(slicer.content_length(), expected.size());

    const auto plan = ruvia::make_http_multipart_byte_range_plan(ranges, length, {}, "parts");
    EXPECT_EQ(plan.content_length(), expected.size());
}

TEST(Ruvia, multipart_range_plan_preserves_all_ranges_at_and_above_inline_capacity) {
    const std::string payload_value = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789abcdefgh";
    for (const std::size_t count : {ruvia::http_byte_range_set::capacity, ruvia::http_byte_range_set::capacity + 1, payload_value.size() / 2}) {
        SCOPED_TRACE(count);
        std::string field = "bytes=";
        std::string expected;
        for (std::size_t index = 0; index < count; ++index) {
            const auto offset = std::to_string(index * 2);
            if (index != 0) {
                field.push_back(',');
            }
            field.append(offset).append("-").append(offset);
            expected.append("--all_ranges\r\nContent-Type: application/octet-stream\r\nContent-Range: bytes ");
            expected.append(offset).append("-").append(offset).append("/").append(std::to_string(payload_value.size())).append("\r\n\r\n");
            expected.push_back(payload_value[index * 2]);
            expected.append("\r\n");
        }
        expected.append("--all_ranges--\r\n");

        auto clone = [&] {
            const auto plan = [&] {
                auto ranges = ruvia::resolve_http_byte_range_set(field, payload_value.size(), {.max_ranges_ = count});
                EXPECT_EQ(ranges.size(), count);
                auto moved = std::move(ranges);
                return ruvia::make_http_multipart_byte_range_plan(moved, payload_value.size(), "application/octet-stream", "all_ranges");
            }();
            EXPECT_EQ(materialize_multipart(plan, payload_value), expected);
            return plan.clone();
        }();
        const auto moved = std::move(clone);
        EXPECT_TRUE(clone.segments().empty());
        EXPECT_EQ(materialize_multipart(moved, payload_value), expected);
        EXPECT_EQ(moved.content_length(), expected.size());
    }
}

TEST(RuviaHttpPublicApi, spilled_byte_range_set_can_be_moved_copied_and_reassigned) {
    constexpr std::size_t count = ruvia::http_byte_range_set::capacity + 1;
    std::string field = "bytes=0-0";
    for (std::size_t index = 1; index < count; ++index) {
        const auto offset = std::to_string(index * 2);
        field.append(",").append(offset).append("-").append(offset);
    }
    constexpr auto length = count * 2;
    EXPECT_TRUE(ruvia::resolve_http_byte_range_set(field, length, {.max_ranges_ = count - 1}).ignored());
    auto source = ruvia::resolve_http_byte_range_set(field, length, {.max_ranges_ = count});
    ASSERT_EQ(source.size(), count);
    auto copy = source;
    auto moved = std::move(source);
    auto& alias = moved;
    moved = std::move(alias);

    EXPECT_TRUE(source.ignored());
    EXPECT_FALSE(source.unsatisfiable());
    EXPECT_EQ(source.size(), 0U);
    EXPECT_TRUE(source.ranges().empty());
    EXPECT_EQ(source.begin(), source.end());
    EXPECT_THROW((void)source[0], std::out_of_range);

    source = std::move(moved);
    EXPECT_TRUE(moved.ignored());
    EXPECT_TRUE(moved.ranges().empty());
    ASSERT_EQ(source.ranges().size(), count);
    ASSERT_EQ(copy.ranges().size(), count);
    std::size_t index = 0;
    for (const auto& range : source) {
        EXPECT_EQ(range.offset(), index * 2);
        EXPECT_EQ(range.length(), 1U);
        EXPECT_EQ(copy[index].offset(), range.offset());
        EXPECT_EQ(copy[index].length(), range.length());
        ++index;
    }
    EXPECT_THROW((void)source[count], std::out_of_range);

    source = ruvia::resolve_http_byte_range_set("bytes=1-2", length);
    ASSERT_EQ(source.ranges().size(), 1U);
    EXPECT_EQ(source[0].offset(), 1U);
    EXPECT_EQ(source[0].length(), 2U);
    moved = copy;
    ASSERT_EQ(moved.size(), count);
    EXPECT_EQ(moved[count - 1].offset(), length - 2);
}

TEST(Ruvia, multipart_file_body_checks_the_furthest_slice_in_request_order) {
    const auto ranges = ruvia::resolve_http_byte_range_set("bytes=8-9,0-1", 12);
    const auto plan = ruvia::make_http_multipart_byte_range_plan(ranges, 12, "text/plain", "parts");
    const ruvia::http_native_path_string path(1, static_cast<ruvia::http_native_path_char>('f'));
    const auto identity = ruvia::http_response_file_identity::unchecked();
    ruvia::http_response response;
    response.body("previous");

    EXPECT_THROW(response.multipart_file_body(path, 9, identity, plan.clone()), std::invalid_argument);
    EXPECT_EQ(response.body(), "previous");

    response.multipart_file_body(path, 10, identity, plan.clone());
    ASSERT_TRUE(response.has_multipart_file_body());
    EXPECT_EQ(ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response).content_length(), plan.content_length());
}

TEST(Ruvia, multipart_range_plan_moved_from_and_empty_file_path_are_rejected_cleanly) {
    const auto ranges = ruvia::resolve_http_byte_range_set("bytes=0-1,4-5", 10);
    auto plan = ruvia::make_http_multipart_byte_range_plan(ranges, 10, "text/plain", "b");
    auto moved = std::move(plan);
    EXPECT_TRUE(plan.content_type().empty());
    EXPECT_TRUE(plan.metadata().empty());
    EXPECT_TRUE(plan.segments().empty());
    EXPECT_EQ(plan.content_length(), std::uint64_t{0});

    ruvia::http_response response;
    bool empty_path_rejected = false;
    try {
        response.multipart_file_body({}, 10, ruvia::http_response_file_identity::unchecked(), std::move(moved));
    } catch (const std::invalid_argument&) {
        empty_path_rejected = true;
    }
    EXPECT_TRUE(empty_path_rejected);

    bool moved_plan_rejected = false;
    try {
        const ruvia::http_native_path_string non_empty(1, static_cast<ruvia::http_native_path_char>('a'));
        response.multipart_file_body(non_empty, 10, ruvia::http_response_file_identity::unchecked(), std::move(plan));
    } catch (const std::invalid_argument&) {
        moved_plan_rejected = true;
    }
    EXPECT_TRUE(moved_plan_rejected);
}

TEST(RuviaHttpPublicApi, empty_representations_still_validate_the_entire_range_syntax) {
    for (const auto value : {"bytes=0-", "bytes=0-0", "bytes=-0"}) {
        const auto parsed = ruvia::resolve_http_byte_range_set(value, 0);
        EXPECT_FALSE(parsed.ignored()) << value;
        EXPECT_TRUE(parsed.unsatisfiable()) << value;
    }
    for (const auto value : {"bytes=-1", "bytes=0-1, -2", "bytes=-18446744073709551616", "bytes=0-1, nonsense", "bytes=1-0", "bytes=0-0, -x", "bytes=, ,", "bytes=-", "bytes=0--1"}) {
        const auto parsed = ruvia::resolve_http_byte_range_set(value, 0);
        EXPECT_TRUE(parsed.ignored()) << value;
        EXPECT_FALSE(parsed.unsatisfiable()) << value;
    }
}

TEST(RuviaHttpPublicApi, representation_range_plan_slices_binary_octets_with_exact_wire_lengths) {
    using namespace std::string_view_literals;
    constexpr auto payload =
        "A\0\xff"
        "B\r\n\x80Z"sv;
    constexpr auto media_type = "application/octet-stream"sv;
    constexpr auto boundary = "binary-parts"sv;
    constexpr ruvia::http_selected_representation_metadata representation{.length_ = payload.size()};
    constexpr ruvia::http_representation_response_options options{.range_policy_ = ruvia::http_range_request_policy::honor_byte_ranges};

    const ruvia::http_header_view single_headers[]{{"Range", "bytes=1-2"}};
    const auto single_request = ruvia::make_http_request("GET", "/", single_headers, {}).value();
    const auto single_plan = ruvia::plan_http_representation_response(single_request, representation, options);
    ASSERT_EQ(single_plan.status(), ruvia::http_status::partial_content);
    ASSERT_NE(single_plan.partial(), nullptr);
    ruvia::http_byte_range_slicer single({single_plan.partial(), 1}, representation.length_, media_type);
    std::string single_body;
    single.write(payload.substr(0, 2), single_body);
    single.write(payload.substr(2), single_body);
    single.finish();
    EXPECT_EQ(single.content_type(), media_type);
    EXPECT_EQ(single.content_range(), "bytes 1-2/8");
    EXPECT_EQ(single_body, "\0\xff"sv);
    EXPECT_EQ(single.content_length(), single_body.size());

    const ruvia::http_header_view multipart_headers[]{{"Range", "bytes=1-2,5-6"}};
    const auto multipart_request = ruvia::make_http_request("GET", "/", multipart_headers, {}).value();
    const auto multipart_plan = ruvia::plan_http_representation_response(multipart_request, representation, options);
    ASSERT_EQ(multipart_plan.status(), ruvia::http_status::partial_content);
    ASSERT_NE(multipart_plan.multipart_ranges(), nullptr);
    const auto& ranges = *multipart_plan.multipart_ranges();
    constexpr auto expected =
        "--binary-parts\r\nContent-Type: application/octet-stream\r\nContent-Range: bytes 1-2/8\r\n\r\n\0\xff\r\n"
        "--binary-parts\r\nContent-Type: application/octet-stream\r\nContent-Range: bytes 5-6/8\r\n\r\n\n\x80\r\n"
        "--binary-parts--\r\n"sv;
    ruvia::http_byte_range_slicer multipart(ranges, representation.length_, media_type, boundary);
    std::string multipart_body;
    multipart.write(payload.substr(0, 2), multipart_body);
    multipart.write(payload.substr(2, 4), multipart_body);
    multipart.write(payload.substr(6), multipart_body);
    multipart.finish();
    EXPECT_EQ(multipart.content_type(), "multipart/byteranges; boundary=binary-parts");
    EXPECT_TRUE(multipart.content_range().empty());
    EXPECT_EQ(multipart_body, expected);
    EXPECT_EQ(multipart.content_length(), expected.size());
    EXPECT_EQ(ruvia::compute_http_byte_range_content_length(ranges, representation.length_, media_type, boundary), expected.size());

    // RFC 9110 §15.3.7.2: Content-Range belongs to the parts, not the HTTP head.
    ruvia::http_response response;
    response.status(multipart_plan.status());
    response.header("Date", "Sun, 06 Nov 1994 08:49:37 GMT");
    response.header("Content-Type", multipart.content_type());
    response.body(std::move(multipart_body));
    const auto write_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    const auto connection = ruvia::plan_http1_request_connection(ruvia::http_protocol_version::http11, {.close_ = false, .keep_alive_ = false});
    const auto head_plan = ruvia::plan_http1_buffered_response_head(write_plan, connection);
    ruvia::http_response_head_buffer head;
    ASSERT_TRUE(ruvia::append_http1_response_head(response, head, head_plan).has_value());
    std::string wire(head.view());
    wire.append(response.body());
    const auto result = ruvia::test::parse_wire("GET", wire, ruvia::http1_close_policy::allow_reuse, multipart_headers);
    const auto* parsed = result.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_NE(parsed, nullptr);
    EXPECT_EQ(parsed->head().status(), ruvia::http_status::partial_content);
    EXPECT_EQ(parsed->head().header("Content-Type"), "multipart/byteranges; boundary=binary-parts");
    EXPECT_FALSE(parsed->head().header("Content-Range").has_value());
    EXPECT_EQ(parsed->head().header("Content-Length"), std::to_string(expected.size()));
    const auto* framing = parsed->plan().framing();
    ASSERT_NE(framing, nullptr);
    ruvia::http1_body_decoder decoder(*framing);
    const auto decoded = decoder.decode(std::string_view(wire).substr(result.consumed_bytes()), {});
    const auto* output = decoded.get_if<ruvia::decode_output>();
    ASSERT_NE(output, nullptr);
    EXPECT_EQ(output->text(), expected);
    EXPECT_EQ(result.consumed_bytes() + decoded.consumed_bytes(), wire.size());
    EXPECT_TRUE(decoder.decode({}, {}).holds<ruvia::decode_complete>());
}

TEST(RuviaHttpPublicApi, http1_partial_response_preserves_unknown_complete_length) {
    constexpr ruvia::http_header_view request_headers[]{{"Range", "bytes=42-43"}};
    constexpr std::string_view wire =
        "HTTP/1.1 206 Partial Content\r\n"
        "Date: Sun, 06 Nov 1994 08:49:37 GMT\r\n"
        "Content-Range: bytes 42-43/*\r\n"
        "Content-Length: 2\r\n\r\n"
        "xy";

    // RFC 9110 §14.4 allows '*' here even though the numeric-total
    // parse_http_content_range utility does not represent it.
    const auto result = ruvia::test::parse_wire("GET", wire, ruvia::http1_close_policy::allow_reuse, request_headers);
    const auto* parsed = result.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_NE(parsed, nullptr);
    EXPECT_EQ(parsed->head().status(), ruvia::http_status::partial_content);
    EXPECT_EQ(parsed->head().header("Content-Range"), "bytes 42-43/*");
    const auto* framing = parsed->plan().framing();
    ASSERT_NE(framing, nullptr);
    ruvia::http1_body_decoder decoder(*framing);
    const auto body = decoder.decode(wire.substr(result.consumed_bytes()), {});
    const auto* output = body.get_if<ruvia::decode_output>();
    ASSERT_NE(output, nullptr);
    EXPECT_EQ(output->text(), "xy");
    EXPECT_EQ(result.consumed_bytes() + body.consumed_bytes(), wire.size());
    EXPECT_TRUE(decoder.decode({}, {}).holds<ruvia::decode_complete>());
}

TEST(RuviaHttpPublicApi, matching_range_serializes_final_octets_of_maximum_representation) {
    constexpr auto size = (std::numeric_limits<std::uint64_t>::max)();
    constexpr auto etag = R"("current")";
    // Only the list-valued If-Match is split across field lines (RFC 9110 §5.3).
    constexpr ruvia::http_header_view headers[]{
        {"If-Match", etag},
        {"If-Match", R"("previous")"},
        {"Range", "ByTeS=18446744073709551613-"},
        {"If-Range", etag},
    };
    const auto request = ruvia::make_http_request("GET", "/", headers, {}).value();
    const auto plan = ruvia::plan_http_representation_response(request, {.length_ = size, .etag_ = etag}, {.range_policy_ = ruvia::http_range_request_policy::honor_byte_ranges});
    ASSERT_EQ(plan.status(), ruvia::http_status::partial_content);
    ASSERT_NE(plan.partial(), nullptr);
    EXPECT_TRUE(plan.authorized_by_if_range());
    EXPECT_EQ(plan.partial()->offset(), size - 2);
    EXPECT_EQ(plan.partial()->length(), 2U);

    ruvia::http_byte_range_slicer slicer({plan.partial(), 1}, size);
    std::string body;
    slicer.write(size - 3, "wxy", body);
    slicer.finish();
    ASSERT_EQ(body, "xy");

    ruvia::http_response response;
    response.status(plan.status());
    response.header("Date", "Sun, 06 Nov 1994 08:49:37 GMT");
    response.header("ETag", etag);
    response.content_range({.offset_ = plan.partial()->offset(), .length_ = plan.partial()->length(), .total_ = size});
    response.body(std::move(body));
    const auto write_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    const auto connection = ruvia::plan_http1_request_connection(ruvia::http_protocol_version::http11, {.close_ = false, .keep_alive_ = false});
    const auto head_plan = ruvia::plan_http1_buffered_response_head(write_plan, connection);
    ruvia::http_response_head_buffer head;
    ASSERT_TRUE(ruvia::append_http1_response_head(response, head, head_plan).has_value());
    EXPECT_TRUE(head.view().starts_with("HTTP/1.1 206 "));
    EXPECT_NE(head.view().find("\r\nContent-Range: bytes 18446744073709551613-18446744073709551614/18446744073709551615\r\n"), std::string_view::npos);
    EXPECT_NE(head.view().find("\r\nContent-Length: 2\r\n"), std::string_view::npos);
}

TEST(RuviaHttpPublicApi, byte_range_order_policy_rejects_out_of_range_enum) {
    EXPECT_THROW((void)ruvia::resolve_http_byte_range_set("bytes=0-1", 10, {.max_ranges_ = 0}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::resolve_http_byte_range_set("bytes=0-1", 10, {.order_policy_ = static_cast<ruvia::http_byte_range_order_policy>(99)}), std::invalid_argument);
}
