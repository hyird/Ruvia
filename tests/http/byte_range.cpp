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
#include <vector>

#include <gtest/gtest.h>

#include "content_decoding_fixture.h"
#include "ruvia/http1_client_response.h"
#include "ruvia/http1_message_body.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_range.h"
#include "ruvia/http_representation.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"

namespace {

constexpr auto u64_max = (std::numeric_limits<std::uint64_t>::max)();
constexpr auto honor_ranges = ruvia::http_representation_response_options{.range_policy_ = ruvia::http_range_request_policy::honor_byte_ranges};

std::string materialize_multipart(const ruvia::http_multipart_byte_range_plan& plan, std::string_view payload) {
    std::string body;
    for (const auto& s : plan.segments()) {
        body.append(s.kind_ == ruvia::http_multipart_byte_range_plan::segment_kind::metadata ? plan.metadata().substr(s.metadata_offset_, s.metadata_length_) : payload.substr(static_cast<std::size_t>(s.file_offset_), static_cast<std::size_t>(s.file_length_)));
    }
    return body;
}

std::string disjoint_ranges(std::size_t count) {
    std::string f = "bytes=";
    for (std::size_t i = 0; i < count; ++i) {
        const auto off = std::to_string(i * 2);
        f.append(i == 0 ? "" : ",").append(off).append("-").append(off);
    }
    return f;
}

std::string serialize_http1(const ruvia::http_response& resp) {
    const auto wp = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, resp);
    const auto conn = ruvia::plan_http1_request_connection(ruvia::http_protocol_version::http11, {.close_ = false, .keep_alive_ = false});
    ruvia::http_response_head_buffer head;
    const auto result = ruvia::append_http1_response_head(resp, head, ruvia::plan_http1_buffered_response_head(wp, conn));
    if (!result) {
        ADD_FAILURE() << "HTTP/1 response head: " << static_cast<int>(result.error());
        return {};
    }
    std::string wire;
    wire.reserve(head.view().size() + resp.body().size());
    wire.append(head.view()).append(resp.body());
    return wire;
}

void expect_http1_206(std::string_view wire, std::span<const ruvia::http_header_view> req_h, std::string_view body, std::optional<std::string_view> ct = std::nullopt, std::optional<std::string_view> cr = std::nullopt, bool forbid_cr = false) {
    const auto res = ruvia::test::parse_wire("GET", wire, ruvia::http1_close_policy::allow_reuse, req_h);
    const auto* p = res.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(p->head().status(), ruvia::http_status::partial_content);
    EXPECT_EQ(p->head().header("Content-Length"), std::to_string(body.size()));
    if (ct) {
        EXPECT_EQ(p->head().header("Content-Type"), *ct);
    }
    if (cr) {
        EXPECT_EQ(p->head().header("Content-Range"), *cr);
    }
    if (forbid_cr) {
        EXPECT_FALSE(p->head().header("Content-Range").has_value());
    }
    ASSERT_NE(p->plan().framing(), nullptr);
    ruvia::http1_body_decoder dec(*p->plan().framing());
    const auto d = dec.decode(wire.substr(res.consumed_bytes()), {});
    ASSERT_TRUE(d.holds<ruvia::decode_output>() && d.get_if<ruvia::decode_output>()->text() == body && res.consumed_bytes() + d.consumed_bytes() == wire.size() && dec.decode({}, {}).holds<ruvia::decode_complete>());
}

std::string slice_all(ruvia::http_byte_range_slicer& s, std::initializer_list<std::string_view> chunks) {
    std::string out;
    for (const auto c : chunks) {
        s.write(c, out);
    }
    s.finish();
    return out;
}

void expect_multipart_plan(const ruvia::http_byte_range_set& ranges, std::string_view payload, std::string_view ct, std::string_view boundary, std::string_view expected_ct, std::string_view expected_body) {
    const auto plan = ruvia::make_http_multipart_byte_range_plan(ranges, payload.size(), ct, boundary);
    EXPECT_EQ(plan.content_type(), expected_ct);
    EXPECT_EQ(materialize_multipart(plan, payload), expected_body);
    EXPECT_EQ(plan.content_length(), expected_body.size());
    EXPECT_EQ(ruvia::compute_http_byte_range_content_length(ranges, payload.size(), ct, boundary), expected_body.size());
}

}  // namespace

TEST(RuviaHttpPublicApi, byte_range_and_content_range_parsing_policies_and_limits) {
    constexpr auto strict = ruvia::http_byte_range_order_policy::strict_ascending_disjoint;
    struct range_case final {
        std::string_view field_;
        std::uint64_t total_;
        ruvia::http_byte_range_options opts_;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> exp_;
    };
    for (const auto& tc : {
             range_case{"bytes=0-4, 5-9, 20-29", 100, {.max_ranges_ = 32, .order_policy_ = strict}, {{0, 5}, {5, 5}, {20, 10}}},
             range_case{"bytes=20-24, 0-4, 5-19, 30-34", 100, {.max_ranges_ = 2}, {{0, 25}, {30, 5}}},
             range_case{"bytes=20-24, 0-4, 19-21, 25-29", 100, {.max_ranges_ = 2}, {{19, 11}, {0, 5}}},
             range_case{"bytes=-999", 10, {}, {{0, 10}}},
         }) {
        const auto r = ruvia::resolve_http_byte_range_set(tc.field_, tc.total_, tc.opts_);
        ASSERT_TRUE(!r.ignored() && r.size() == tc.exp_.size()) << tc.field_;
        for (std::size_t i = 0; i < tc.exp_.size(); ++i) {
            EXPECT_TRUE(r[i].offset() == tc.exp_[i].first && r[i].length() == tc.exp_[i].second);
        }
    }
    struct ign_case final {
        std::string_view field_;
        ruvia::http_byte_range_options opts_;
    };
    for (const auto& [f, o] : {ign_case{"bytes=20-29, 0-4", {.max_ranges_ = 32, .order_policy_ = strict}}, ign_case{"bytes=0-10, 10-20", {.max_ranges_ = 32, .order_policy_ = strict}}, ign_case{"bytes=20-24, 0-4, 30-34", {.max_ranges_ = 2}}, ign_case{"bytes=0-4, 5-9, 10-14", {.max_ranges_ = 2, .order_policy_ = strict}}}) {
        EXPECT_TRUE(ruvia::resolve_http_byte_range_set(f, 100, o).ignored()) << f;
    }
    EXPECT_EQ(ruvia::resolve_http_byte_range_set(disjoint_ranges(20), 100, {.max_ranges_ = 24, .order_policy_ = strict}).size(), 20U);

    // Empty representation validates full syntax before reporting 416 vs ignored.
    for (const auto v : {"bytes=0-", "bytes=0-0", "bytes=-0"}) {
        const auto p = ruvia::resolve_http_byte_range_set(v, 0);
        EXPECT_TRUE(!p.ignored() && p.unsatisfiable()) << v;
    }
    for (const auto v : {"bytes=-1", "bytes=0-1, -2", "bytes=-18446744073709551616", "bytes=0-1, nonsense", "bytes=1-0", "bytes=0-0, -x", "bytes=, ,", "bytes=-", "bytes=0--1"}) {
        const auto p = ruvia::resolve_http_byte_range_set(v, 0);
        EXPECT_TRUE(p.ignored() && !p.unsatisfiable()) << v;
    }
    EXPECT_THROW((void)ruvia::resolve_http_byte_range_set("bytes=0-1", 10, {.max_ranges_ = 0}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::resolve_http_byte_range_set("bytes=0-1", 10, {.order_policy_ = static_cast<ruvia::http_byte_range_order_policy>(99)}), std::invalid_argument);

    // Content-Range syntax & bounds.
    const auto cr = ruvia::parse_http_content_range("bytes 10-19/100");
    ASSERT_TRUE(cr.has_value());
    EXPECT_TRUE(cr->first() == 10U && cr->last() == 19U && cr->total() == 100U && cr->length() == 10U);
    const auto largest = ruvia::parse_http_content_range("BYTES 0000-18446744073709551614/00018446744073709551615");
    ASSERT_TRUE(largest.has_value());
    EXPECT_EQ(largest->length(), u64_max);
    for (const auto value : {" bytes 10-19/100", "bytes 10-19/100\t", "\t BYTES 10-19/100 \t"}) {
        EXPECT_EQ(ruvia::parse_http_content_range(value), cr) << value;
        EXPECT_FALSE(ruvia::is_valid_http_response_field("Content-Range", value)) << value;
    }
    for (const auto value : {"bytes\t10-19/100", "BYTES  10-19/100", "bytes \t 10-19/100", "bytes 10 -19/100", "bytes 10- 19/100", "bytes 10-19 /100", "bytes 10-19/\t100"}) {
        EXPECT_FALSE(ruvia::parse_http_content_range(value)) << value;
        EXPECT_FALSE(ruvia::is_valid_http_response_field("Content-Range", value)) << value;
    }
    for (const auto bad : {"bytes 20-10/100", "bytes 0-100/100", "bytes */100", "bytes0-1/2", "bytes \t", "bytes\n0-1/2", "bytes -1/2", "bytes 0-/2", "bytes 0-1 / 1", "bytes 0-1 /\r2", "bytes 0-1 / 2 0", "bytes 0-1 0/20", "bytes 0 1-2/3", "\r bytes 0-1/2", "bytes 0-1/2\n", " \t ", "bytes 0--1/2", "bytes 0-1/2/3", "bytes 0-1/000+2", "bytes 0-1/18446744073709551616"}) {
        EXPECT_FALSE(ruvia::parse_http_content_range(bad).has_value()) << bad;
    }
}

TEST(RuviaHttpPublicApi, byte_range_slicer_streaming_aliasing_and_move_semantics) {
    // Gap-skipping offset-based streaming multipart slicer.
    constexpr std::string_view payload = "0123456789abcdefghijklmnopqrstuvwxyz";
    const auto ranges = ruvia::resolve_http_byte_range_set("bytes=2-5, 10-14, 30-35", payload.size());
    const auto expected = materialize_multipart(ruvia::make_http_multipart_byte_range_plan(ranges, payload.size(), "text/plain", "slice boundary"), payload);
    ruvia::http_byte_range_slicer slicer(ranges, payload.size(), "text/plain", "slice boundary");
    EXPECT_TRUE(slicer.multipart() && slicer.content_type() == "multipart/byteranges; boundary=\"slice boundary\"" && slicer.content_length() == expected.size() && ruvia::compute_http_byte_range_content_length(ranges, payload.size(), "text/plain", "slice boundary") == expected.size());
    std::string sliced;
    slicer.write(2, payload.substr(2, 13), sliced);
    EXPECT_FALSE(slicer.complete());
    EXPECT_THROW(slicer.finish(), std::logic_error);
    slicer.write(30, payload.substr(30, 6), sliced);
    slicer.finish();
    EXPECT_TRUE(slicer.complete() && sliced == expected);

    // Every pair of cuts, including empty chunks, gaps and partial part tails.
    for (std::size_t first = 0; first <= payload.size(); ++first) {
        for (auto second = first; second <= payload.size(); ++second) {
            slicer.reset();
            EXPECT_EQ(slice_all(slicer, {payload.substr(0, first), payload.substr(first, second - first), payload.substr(second)}), expected) << first << ", " << second;
        }
    }

    // Suffix, open-ended, clamped, and adjacent ranges emit identical single-range metadata.
    constexpr std::string_view digits = "0123456789";
    for (const auto field : {"bytes=-3", "bytes=7-", "bytes=7-99", "bytes=7-7,8-9"}) {
        const auto r = ruvia::resolve_http_byte_range_set(field, digits.size());
        ASSERT_EQ(r.size(), 1U);
        ruvia::http_byte_range_slicer s(r, digits.size(), "text/plain");
        EXPECT_EQ(slice_all(s, {digits.substr(0, 8), digits.substr(8)}), "789");
        EXPECT_TRUE(s.content_length() == 3U && s.content_range() == "bytes 7-9/10" && s.content_type() == "text/plain");
    }

    // Aliased input including NUL terminator preserved across reallocation and spare capacity.
    using namespace std::string_view_literals;
    const auto ar = ruvia::resolve_http_byte_range_set("bytes=1-1,3-3", 4);
    constexpr auto framed = "--parts\r\nContent-Type: text/plain\r\nContent-Range: bytes 1-1/4\r\n\r\n\0\r\n--parts\r\nContent-Type: text/plain\r\nContent-Range: bytes 3-3/4\r\n\r\nc\r\n--parts--\r\n"sv;
    for (const bool spare : {false, true}) {
        ruvia::http_byte_range_slicer mp(ar, 4, "text/plain", "parts");
        std::string mp_out = "a";
        spare ? mp_out.reserve(mp_out.size() + static_cast<std::size_t>(mp.content_length())) : mp_out.resize(mp_out.capacity(), 'a');
        const std::string mp_orig = mp_out;
        mp.write(std::string_view(mp_out.c_str() + mp_out.size() - 1, 2), mp_out);
        mp.write("bc", mp_out);
        EXPECT_TRUE(mp.complete() && mp_out == mp_orig + std::string(framed));

        std::string s_out = "prefix: payload";
        spare ? s_out.reserve(2 * s_out.size() + 1) : s_out.resize(s_out.capacity(), '#');
        const std::string_view chunk(s_out.data(), s_out.size() + 1);
        ruvia::http_byte_range_slicer single(ruvia::resolve_http_byte_range_set("bytes=8-", chunk.size()), chunk.size());
        const auto single_exp = s_out + std::string(chunk.substr(8));
        single.write(chunk, s_out);
        EXPECT_TRUE(single.complete() && s_out == single_exp);
    }

    // Moved-from slicer rejects write/finish even after reset() until reassigned.
    const auto small = ruvia::resolve_http_byte_range_set("bytes=1-2", 4);
    ruvia::http_byte_range_slicer src(small, 4);
    std::string out;
    src.write("abcd", out);
    ruvia::http_byte_range_slicer dst(std::move(src));
    EXPECT_TRUE(dst.complete() && dst.current_offset() == 4U && !src.complete());
    EXPECT_THROW(src.finish(), std::logic_error);
    EXPECT_THROW(src.write("", out), std::logic_error);
    src = ruvia::http_byte_range_slicer(small, 4);
    src.write("ab", out);
    dst = std::move(src);
    src.reset();
    EXPECT_THROW(src.write("abcd", out), std::logic_error);
    dst.write("cd", out);
    EXPECT_TRUE(dst.complete() && out == "bcbc");
}

TEST(RuviaHttpPublicApi, multipart_ranges_reserve_delimiter_prefixes_only_inside_selected_parts) {
    constexpr std::string_view payload = "a\r\n--part-more.b";
    const auto ranges = ruvia::resolve_http_byte_range_set("bytes=0-13,15-", payload.size());
    for (std::size_t split = 0; split < 9; ++split) {
        ruvia::http_byte_range_slicer source(ranges, payload.size(), {}, "part");
        std::string out;
        source.write(payload.substr(0, split), out);
        const auto before = out;
        auto slicer = std::move(source);
        EXPECT_THROW(slicer.write(payload.substr(split), out), std::invalid_argument);
        EXPECT_EQ(out, before);
        EXPECT_EQ(slicer.current_offset(), split);
        constexpr std::string_view safe = "a\r\n--parT-more.b";
        slicer.write(safe.substr(split), out);
        slicer.finish();
        EXPECT_EQ(out, materialize_multipart(ruvia::make_http_multipart_byte_range_plan(ranges, safe.size(), {}, "part"), safe));
    }

    ruvia::http_byte_range_slicer continued(ranges, payload.size(), {}, "part");
    std::string prefix;
    continued.write(payload.substr(0, 3), prefix);
    continued.write(payload.substr(3, 4), prefix);
    const auto saved = prefix;
    EXPECT_THROW(continued.write(payload.substr(7, 2), prefix), std::invalid_argument);
    EXPECT_EQ(prefix, saved);
    EXPECT_EQ(continued.current_offset(), 7U);

    const auto second = ruvia::resolve_http_byte_range_set("bytes=0-0,3-", payload.size());
    ruvia::http_byte_range_slicer slicer(second, payload.size(), {}, "part");
    std::string out;
    EXPECT_THROW(slicer.write(payload, out), std::invalid_argument);
    EXPECT_TRUE(out.empty());
    const auto skipped = ruvia::resolve_http_byte_range_set("bytes=0-0,10-", payload.size());
    slicer = ruvia::http_byte_range_slicer(skipped, payload.size(), {}, "part");
    slicer.write(payload, out);
    EXPECT_TRUE(slicer.complete());

    constexpr std::string_view nested = R"(multipart/mixed; boundary="par\t-inner")";
    EXPECT_FALSE(ruvia::compute_http_byte_range_content_length(ranges, payload.size(), nested, "part"));
    EXPECT_THROW((void)ruvia::make_http_multipart_byte_range_plan(ranges, payload.size(), nested, "part"), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http_byte_range_slicer(ranges, payload.size(), nested, "part"), std::invalid_argument);
    EXPECT_TRUE(ruvia::compute_http_byte_range_content_length(ranges, payload.size(), nested, "PART"));
}

TEST(RuviaHttpPublicApi, maximum_uint64_range_bounds_overflow_and_if_range) {
    // Oversized suffix clamps to u64_max; closed end clamps at u64_max; out-of-range specs are 416, not invalid.
    const auto full = ruvia::resolve_http_byte_range_set("bytes=-18446744073709551616", u64_max);
    ASSERT_TRUE(full.size() == 1U && full[0].offset() == 0U && full[0].length() == u64_max);
    EXPECT_EQ(ruvia::compute_http_byte_range_content_length(full, u64_max), u64_max);
    const ruvia::http_byte_range_slicer fs(full, u64_max);
    EXPECT_TRUE(fs.content_length() == u64_max && fs.content_range() == "bytes 0-18446744073709551614/18446744073709551615");

    const auto clamped = ruvia::resolve_http_byte_range_set("bytes=18446744073709551612-184467440737095516160", u64_max);
    ruvia::http_byte_range_slicer tail(clamped, u64_max);
    std::string tail_body;
    tail.write(u64_max - 3, "xy", tail_body);
    tail.write("z", tail_body);
    tail.finish();
    EXPECT_TRUE(tail.current_offset() == u64_max && tail_body == "xyz" && tail.content_range() == "bytes 18446744073709551612-18446744073709551614/18446744073709551615");

    for (const auto spec : {"18446744073709551615-18446744073709551616", "00018446744073709551616-18446744073709551617", "18446744073709551616-00018446744073709551616"}) {
        const auto f = std::string("bytes=") + spec;
        EXPECT_TRUE(ruvia::resolve_http_byte_range_set(f, u64_max, {.max_ranges_ = 1}).unsatisfiable());
        const auto m = ruvia::resolve_http_byte_range_set(f + ",-1", u64_max, {.max_ranges_ = 1});
        EXPECT_TRUE(m.size() == 1U && m[0].offset() == u64_max - 1 && m[0].length() == 1U);
    }

    // Out-of-bounds slices, full-width multipart decimal bounds, and Content-Length overflow.
    constexpr std::array wrapped{ruvia::http_byte_range{.offset_ = u64_max - 2, .length_ = 4}};
    EXPECT_FALSE(ruvia::compute_http_byte_range_content_length(wrapped, u64_max).has_value());
    EXPECT_THROW((void)ruvia::http_byte_range_slicer(wrapped, u64_max), std::invalid_argument);

    const auto fw = ruvia::resolve_http_byte_range_set("bytes=0-0,18446744073709551614-", u64_max);
    EXPECT_THROW((void)ruvia::make_http_multipart_byte_range_plan(fw, u64_max - 1, "text/plain", "parts"), std::invalid_argument);
    constexpr std::string_view fw_exp = "--parts\r\nContent-Range: bytes 0-0/18446744073709551615\r\n\r\na\r\n--parts\r\nContent-Range: bytes 18446744073709551614-18446744073709551614/18446744073709551615\r\n\r\nz\r\n--parts--\r\n";
    ruvia::http_byte_range_slicer fw_slicer(fw, u64_max, {}, "parts");
    std::string fw_body;
    fw_slicer.write(0, "a", fw_body);
    fw_slicer.write(u64_max - 1, "z", fw_body);
    fw_slicer.finish();
    EXPECT_TRUE(fw_body == fw_exp && fw_slicer.content_length() == fw_exp.size() && ruvia::make_http_multipart_byte_range_plan(fw, u64_max, {}, "parts").content_length() == fw_exp.size());

    const auto ovf = ruvia::resolve_http_byte_range_set("bytes=0-9223372036854775806,9223372036854775808-18446744073709551614", u64_max);
    EXPECT_FALSE(ruvia::compute_http_byte_range_content_length(ovf, u64_max, "application/octet-stream", "overflow_check").has_value());
    EXPECT_THROW((void)ruvia::http_byte_range_slicer(ovf, u64_max, "application/octet-stream", "overflow_check"), std::length_error);
    EXPECT_THROW((void)ruvia::make_http_multipart_byte_range_plan(ovf, u64_max, "application/octet-stream", "overflow_check"), std::length_error);

    // Multi-line If-Match + If-Range + case-insensitive ByTeS at u64_max end.
    constexpr auto etag = R"("current")";
    constexpr ruvia::http_header_view hdrs[]{{"If-Match", etag}, {"If-Match", R"("previous")"}, {"Range", "ByTeS=18446744073709551613-"}, {"If-Range", etag}};
    const auto request = ruvia::make_http_request("GET", "/", hdrs, {});
    ASSERT_TRUE(request);
    const auto plan = ruvia::plan_http_representation_response(*request, {.length_ = u64_max, .etag_ = etag}, honor_ranges);
    ASSERT_TRUE(plan.status() == ruvia::http_status::partial_content && plan.partial() != nullptr && plan.authorized_by_if_range());
    ruvia::http_byte_range_slicer is({plan.partial(), 1}, u64_max);
    std::string ib;
    is.write(u64_max - 3, "wxy", ib);
    is.finish();
    ruvia::http_response resp;
    resp.status(plan.status());
    resp.header("Date", "Sun, 06 Nov 1994 08:49:37 GMT");
    resp.header("ETag", etag);
    resp.content_range({.offset_ = plan.partial()->offset(), .length_ = plan.partial()->length(), .total_ = u64_max});
    resp.body(std::move(ib));
    expect_http1_206(serialize_http1(resp), hdrs, "xy", std::nullopt, "bytes 18446744073709551613-18446744073709551614/18446744073709551615");
}

TEST(RuviaHttpPublicApi, multipart_range_plans_ordering_cloning_spilling_and_external_body) {
    // Request-order coalescing, skipping unsatisfiable parts, owned clone, boundary quoting, and omitted Content-Type.
    expect_multipart_plan(ruvia::resolve_http_byte_range_set("bytes=12-,2-3,8-8,-5,9-10,16-,-0", 16, {.max_ranges_ = 3}), "0123456789abcdef", "text/plain", "sample", "multipart/byteranges; boundary=sample",
        "--sample\r\nContent-Type: text/plain\r\nContent-Range: bytes 8-15/16\r\n\r\n89abcdef\r\n--sample\r\nContent-Type: text/plain\r\nContent-Range: bytes 2-3/16\r\n\r\n23\r\n--sample--\r\n");

    std::string padded(512, '.');
    padded.replace(400, 3, "end").replace(4, 5, "start");
    const ruvia::http_header_view oh[]{{"Range", "bytes=400-402, 600-602, 4-8"}};
    const auto ordered = ruvia::make_http_request("GET", "/", oh, {});
    ASSERT_TRUE(ordered);
    const auto op = ruvia::plan_http_representation_response(*ordered, {.length_ = padded.size()}, honor_ranges);
    ASSERT_NE(op.multipart_ranges(), nullptr);
    expect_multipart_plan(*op.multipart_ranges(), padded, "text/plain", "ordered", "multipart/byteranges; boundary=ordered",
        "--ordered\r\nContent-Type: text/plain\r\nContent-Range: bytes 400-402/512\r\n\r\nend\r\n--ordered\r\nContent-Type: text/plain\r\nContent-Range: bytes 4-8/512\r\n\r\nstart\r\n--ordered--\r\n");

    const auto two = ruvia::resolve_http_byte_range_set("bytes=8-9,0-1", 10);
    std::string mt = "text/plain; charset=utf-8";
    std::string bd = "range boundary";
    const auto owned = ruvia::make_http_multipart_byte_range_plan(two, 10, mt, bd).clone();
    mt.assign(mt.size(), 'x');
    bd.assign(bd.size(), 'x');
    EXPECT_TRUE(owned.content_type() == "multipart/byteranges; boundary=\"range boundary\"" && materialize_multipart(owned, "0123456789") == "--range boundary\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Range: bytes 8-9/10\r\n\r\n89\r\n--range boundary\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Range: bytes 0-1/10\r\n\r\n01\r\n--range boundary--\r\n");
    for (const auto invalid : {"text/plain\r\nX-Evil: yes", " text/plain", "text/plain; charset=utf-8\t", "text/plain;delsp=yes", "text/plain;format=unknown"}) {
        EXPECT_THROW((void)ruvia::make_http_multipart_byte_range_plan(two, 10, invalid, "parts"), std::invalid_argument);
        EXPECT_FALSE(ruvia::compute_http_byte_range_content_length(two, 10, invalid, "parts"));
        EXPECT_THROW((void)ruvia::http_byte_range_slicer(ruvia::resolve_http_byte_range_set("bytes=0-1", 10), 10, invalid), std::invalid_argument);
    }
    const auto max_b = std::string(68, 'b') + " b";
    const auto max_p = ruvia::make_http_multipart_byte_range_plan(two, 10, {}, max_b);
    EXPECT_EQ(max_p.content_type(), "multipart/byteranges; boundary=\"" + max_b + "\"");
    EXPECT_THROW((void)ruvia::make_http_multipart_byte_range_plan(two, 10, {}, max_b + "b"), std::invalid_argument);

    // RFC 9110 erratum 7306 OWS after '=' and omitted part Content-Type.
    const auto no_ct = ruvia::resolve_http_byte_range_set("bytes=\t0-0, 1-1, -2", 10);
    constexpr std::string_view no_ct_exp = "--parts\r\nContent-Range: bytes 0-1/10\r\n\r\n01\r\n--parts\r\nContent-Range: bytes 8-9/10\r\n\r\n89\r\n--parts--\r\n";
    expect_multipart_plan(no_ct, "0123456789", {}, "parts", "multipart/byteranges; boundary=parts", no_ct_exp);
    ruvia::http_byte_range_slicer no_ct_s(no_ct, 10, {}, "parts");
    EXPECT_TRUE(slice_all(no_ct_s, {"0123456789"}) == no_ct_exp && no_ct_s.content_range().empty() && no_ct_s.content_length() == no_ct_exp.size());

    // Inline capacity vs spilled byte_range_set copy/move/self-move & multipart plan framing checks.
    const std::string big = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789abcdefgh";
    for (const std::size_t n : {ruvia::http_byte_range_set::capacity, ruvia::http_byte_range_set::capacity + 1, big.size() / 2}) {
        auto r = ruvia::resolve_http_byte_range_set(disjoint_ranges(n), big.size(), {.max_ranges_ = n});
        auto mr = std::move(r);
        auto cl = ruvia::make_http_multipart_byte_range_plan(mr, big.size(), "application/octet-stream", "all").clone();
        const auto mp = std::move(cl);
        EXPECT_TRUE(cl.segments().empty() && mp.segments().size() == n * 2 + 1 && materialize_multipart(mp, big).size() == mp.content_length());
    }
    constexpr std::size_t spill_n = ruvia::http_byte_range_set::capacity + 1;
    const auto sf = disjoint_ranges(spill_n);
    EXPECT_TRUE(ruvia::resolve_http_byte_range_set(sf, spill_n * 2, {.max_ranges_ = spill_n - 1}).ignored());
    auto src = ruvia::resolve_http_byte_range_set(sf, spill_n * 2, {.max_ranges_ = spill_n});
    auto copy = src;
    auto moved = std::move(src);
    auto& alias = moved;
    moved = std::move(alias);
    EXPECT_TRUE(src.ignored() && !src.unsatisfiable() && src.ranges().empty() && src.begin() == src.end());
    EXPECT_THROW((void)src[0], std::out_of_range);
    src = std::move(moved);
    EXPECT_TRUE(moved.ignored() && src.size() == spill_n && copy[spill_n - 1].offset() == src[spill_n - 1].offset());
    EXPECT_THROW((void)src[spill_n], std::out_of_range);
    src = ruvia::resolve_http_byte_range_set("bytes=1-2", spill_n * 2);
    moved = copy;
    EXPECT_TRUE(src.size() == 1U && moved.size() == spill_n);

    auto fp = ruvia::make_http_multipart_byte_range_plan(two, 12, "text/plain", "parts");
    ruvia::response_body_sequence seq;
    const auto payload = std::make_shared<int>(1);
    for (const auto& seg : fp.segments()) {
        if (seg.kind_ == ruvia::http_multipart_byte_range_plan::segment_kind::metadata) {
            seq.append(fp.metadata().substr(seg.metadata_offset_, seg.metadata_length_));
        } else {
            seq.append_external({.length_ = seg.file_length_, .payload_ = payload});
        }
    }
    ruvia::http_response resp;
    resp.body(std::move(seq));
    EXPECT_EQ(ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, resp).content_length(), fp.content_length());
    auto mfp = std::move(fp);
    EXPECT_TRUE(fp.content_type().empty() && fp.metadata().empty() && fp.segments().empty() && fp.content_length() == 0U && mfp.content_length() > 0U);
}

TEST(RuviaHttpPublicApi, http1_partial_responses_full_coverage_binary_multipart_and_unknown_total) {
    // Full-coverage open-ended/suffix 206 responses preserve representation metadata.
    for (const auto field : {"bytes=0-", "bytes=-10"}) {
        const ruvia::http_header_view h[]{{"Range", field}};
        const auto request = ruvia::make_http_request("GET", "/", h, {});
        ASSERT_TRUE(request) << field;
        const auto plan = ruvia::plan_http_representation_response(*request, {.length_ = 10}, honor_ranges);
        ASSERT_TRUE(plan.status() == ruvia::http_status::partial_content && plan.partial() != nullptr);
        ruvia::http_byte_range_slicer s({plan.partial(), 1}, 10, "text/plain; charset=utf-8");
        ruvia::http_response resp;
        resp.status(plan.status());
        resp.header("Date", "Mon, 07 Nov 1994 08:49:37 GMT");
        resp.header("Content-Type", s.content_type());
        resp.header("Content-Range", s.content_range());
        resp.header("ETag", R"("digits")");
        resp.header("Last-Modified", "Sun, 06 Nov 1994 08:49:37 GMT");
        resp.body(slice_all(s, {"0123456789"}));
        expect_http1_206(serialize_http1(resp), h, "0123456789", "text/plain; charset=utf-8", "bytes 0-9/10");
    }

    // Binary octets for single & multipart 206 (Content-Range belongs to parts, not head) + unknown complete length '*'.
    using namespace std::string_view_literals;
    constexpr auto bin =
        "A\0\xff"
        "B\r\n\x80Z"sv;
    const ruvia::http_header_view sh[]{{"Range", "bytes=1-2"}};
    const auto single = ruvia::make_http_request("GET", "/", sh, {});
    ASSERT_TRUE(single);
    const auto sp = ruvia::plan_http_representation_response(*single, {.length_ = bin.size()}, honor_ranges);
    ASSERT_NE(sp.partial(), nullptr);
    ruvia::http_byte_range_slicer ss({sp.partial(), 1}, bin.size(), "application/octet-stream");
    EXPECT_TRUE(slice_all(ss, {bin.substr(0, 2), bin.substr(2)}) == "\0\xff"sv && ss.content_range() == "bytes 1-2/8");

    const ruvia::http_header_view mh[]{{"Range", "bytes=1-2,5-6"}};
    const auto multiple = ruvia::make_http_request("GET", "/", mh, {});
    ASSERT_TRUE(multiple);
    const auto mp = ruvia::plan_http_representation_response(*multiple, {.length_ = bin.size()}, honor_ranges);
    ASSERT_NE(mp.multipart_ranges(), nullptr);
    constexpr auto mp_exp = "--binary-parts\r\nContent-Type: application/octet-stream\r\nContent-Range: bytes 1-2/8\r\n\r\n\0\xff\r\n--binary-parts\r\nContent-Type: application/octet-stream\r\nContent-Range: bytes 5-6/8\r\n\r\n\n\x80\r\n--binary-parts--\r\n"sv;
    ruvia::http_byte_range_slicer ms(*mp.multipart_ranges(), bin.size(), "application/octet-stream", "binary-parts");
    auto mp_body = slice_all(ms, {bin.substr(0, 2), bin.substr(2, 4), bin.substr(6)});
    EXPECT_EQ(mp_body, mp_exp);
    ruvia::http_response mp_resp;
    mp_resp.status(mp.status());
    mp_resp.header("Date", "Sun, 06 Nov 1994 08:49:37 GMT");
    mp_resp.header("Content-Type", ms.content_type());
    mp_resp.body(std::move(mp_body));
    expect_http1_206(serialize_http1(mp_resp), mh, mp_exp, "multipart/byteranges; boundary=binary-parts", std::nullopt, true);

    constexpr ruvia::http_header_view star_h[]{{"Range", "bytes=42-43"}};
    expect_http1_206("HTTP/1.1 206 Partial Content\r\nDate: Sun, 06 Nov 1994 08:49:37 GMT\r\nContent-Range: bytes 42-43/*\r\nContent-Length: 2\r\n\r\nxy", star_h, "xy", std::nullopt, "bytes 42-43/*");
}
