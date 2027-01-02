#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <gtest/gtest.h>

#include "ruvia/http1_chunked_body.h"
#include "ruvia/http_header.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"

namespace {

using ruvia::codec_state;
using ruvia::decode_need_input;
using ruvia::decode_output;
using ruvia::http1_chunk_decode_complete;
using ruvia::http1_chunk_decode_error;
using ruvia::http1_chunk_decode_failure;
using ruvia::http1_chunked_body_decoder;
using ruvia::protocol_byte_limit;

template <typename decoder_type>
concept chunk_decode_available = requires(decoder_type&& decoder) {
    std::forward<decoder_type>(decoder).decode(std::string_view{});
};

static_assert(chunk_decode_available<http1_chunked_body_decoder&> && !chunk_decode_available<http1_chunked_body_decoder>);

std::string rendered(const ruvia::http_header_block& fields) {
    std::string text;
    for (const auto& f : fields) {
        text.append(f.name()).append("=").append(f.value()).append(";");
    }
    return text;
}

struct chunked_drain final {
    std::string body_;
    std::string trailers_;
    std::size_t consumed_{0};
    std::optional<http1_chunk_decode_error> error_;
    bool complete_{false};
};

chunked_drain decode_parts(http1_chunked_body_decoder& dec, std::string_view wire, std::size_t split, std::size_t quota = (std::numeric_limits<std::size_t>::max)()) {
    chunked_drain out;
    for (const auto end : {split, wire.size()}) {
        for (;;) {
            const auto step = dec.decode(wire.substr(out.consumed_, end - out.consumed_), quota);
            out.consumed_ += step.consumed_bytes();
            EXPECT_LE(out.consumed_, end);
            if (const auto* chunk = step.get_if<decode_output>()) {
                EXPECT_TRUE(!chunk->bytes().empty() && chunk->bytes().size() <= quota);
                out.body_.append(chunk->text());
                continue;
            }
            if (const auto* done = step.get_if<http1_chunk_decode_complete>()) {
                out.trailers_ = rendered(done->trailers());
                out.complete_ = true;
                return out;
            }
            if (const auto* fail = step.get_if<http1_chunk_decode_failure>()) {
                out.error_ = fail->error();
                return out;
            }
            break;
        }
        if (end == wire.size()) {
            break;
        }
    }
    return out;
}

chunked_drain drain_chunked(http1_chunked_body_decoder& dec, std::string_view wire, std::size_t quota = (std::numeric_limits<std::size_t>::max)()) {
    return decode_parts(dec, wire, wire.size(), quota);
}

void expect_failure(const auto& res, http1_chunk_decode_error expected) {
    const auto* fail = res.template get_if<http1_chunk_decode_failure>();
    ASSERT_NE(fail, nullptr);
    EXPECT_EQ(fail->error(), expected);
}

}  // namespace

TEST(Ruvia, protocol_byte_limit_semantics_and_negative_rejection) {
    constexpr auto max_sz = (std::numeric_limits<std::size_t>::max)();
    const auto unlim = protocol_byte_limit::unlimited();
    const auto lim = protocol_byte_limit::limited(8);
    const auto fmax = protocol_byte_limit::limited(max_sz);
    EXPECT_TRUE(!unlim.is_limited() && !unlim.exceeds(max_sz) && unlim.addition_exceeds(max_sz, 1));
    EXPECT_TRUE(lim.is_limited() && !lim.exceeds(8) && lim.exceeds(9) && !lim.addition_exceeds(3, 5) && lim.addition_exceeds(3, 6));
    EXPECT_TRUE(fmax.is_limited() && !fmax.exceeds(max_sz) && fmax.addition_exceeds(max_sz, 1));

    EXPECT_THROW((void)protocol_byte_limit::limited(0), std::invalid_argument);
    auto retained = protocol_byte_limit::limited(2);
    for (const std::int64_t bad : {(std::numeric_limits<std::int64_t>::min)(), std::int64_t{-1}}) {
        EXPECT_THROW(retained = protocol_byte_limit::limited(bad), std::invalid_argument);
    }
    http1_chunked_body_decoder exact({.body_limit_ = retained});
    const auto ok = drain_chunked(exact, "2\r\nok\r\n0\r\n\r\n");
    EXPECT_TRUE(ok.complete_ && ok.body_ == "ok");
    http1_chunked_body_decoder excess({.body_limit_ = retained});
    expect_failure(excess.decode("3\r\nbad\r\n0\r\n\r\n"), http1_chunk_decode_error::body_limit_exceeded);
}

TEST(Ruvia, chunked_body_decoder_failures_bare_lf_quota_reset_and_replay) {
    // Immediate invalid-framing & bare-LF rejections + poisoned replay without consumption.
    struct bad_case final {
        std::string_view wire_;
        std::optional<std::size_t> consumed_;
    };
    for (const auto& [wire, exp_c] : {bad_case{"xyz\r\n", {}}, bad_case{"1\r\nxXY", 4}, bad_case{"0\r\nX-Trace abc\r\n\r\n", {}}, bad_case{"5\nhello\n0\n\n", {}}, bad_case{"5;a=b\n", {}}, bad_case{"\n", {}}, bad_case{"0\r\nX-Trace: ok\n\n", {}}, bad_case{"0\r\n\n", {}}, bad_case{"0\r\nX-Trace: ok\r\n\n", {}}, bad_case{"1\r\nx\n", 4}}) {
        http1_chunked_body_decoder dec({.body_limit_ = protocol_byte_limit::limited(1024)});
        const auto res = dec.decode(wire);
        expect_failure(res, http1_chunk_decode_error::invalid_framing);
        if (exp_c) {
            EXPECT_EQ(res.consumed_bytes(), *exp_c) << wire;
        }
        const auto rep = dec.decode("0\r\n\r\n");
        expect_failure(rep, http1_chunk_decode_error::invalid_framing);
        EXPECT_EQ(rep.consumed_bytes(), 0U);
    }
    EXPECT_TRUE(ruvia::make_http_protocol_error(http1_chunk_decode_error::invalid_framing).status() == ruvia::http_status::bad_request && ruvia::make_http_protocol_error(http1_chunk_decode_error::body_limit_exceeded).status() == ruvia::http_status::content_too_large && ruvia::make_http_protocol_error(http1_chunk_decode_error::framing_limit_exceeded).status() == ruvia::http_status::content_too_large);

    // Fragmented bare LF in partial size line & after chunk data; incomplete CRLF leaves CR unconsumed.
    for (const std::string_view prefix : {"x", "\r", " 1"}) {
        http1_chunked_body_decoder invalid_size;
        expect_failure(invalid_size.decode(prefix), http1_chunk_decode_error::invalid_framing);
    }
    http1_chunked_body_decoder frag_ext;
    const auto p = frag_ext.decode("5;a=");
    EXPECT_TRUE(p.holds<decode_need_input>() && p.consumed_bytes() == 0U);
    expect_failure(frag_ext.decode("5;a=b\nhello\r\n"), http1_chunk_decode_error::invalid_framing);

    http1_chunked_body_decoder frag_cr;
    ASSERT_TRUE(frag_cr.decode("1;x=y\r").holds<decode_need_input>());
    expect_failure(frag_cr.decode("1;x=y\rZ"), http1_chunk_decode_error::invalid_framing);
    expect_failure(frag_cr.decode("1;x=y\r\nx\r\n"), http1_chunk_decode_error::invalid_framing);
    http1_chunked_body_decoder trailer;
    const auto pending = trailer.decode("0\r\nX: y\r");
    ASSERT_TRUE(pending.holds<decode_need_input>());
    ASSERT_EQ(pending.consumed_bytes(), 3U);
    expect_failure(trailer.decode("X: y\rZ"), http1_chunk_decode_error::invalid_framing);
    http1_chunked_body_decoder frag_lf;
    const auto c1 = frag_lf.decode("1\r\nx");
    ASSERT_TRUE(c1.holds<decode_output>() && c1.consumed_bytes() == 4U);
    const auto lf = frag_lf.decode("\n");
    expect_failure(lf, http1_chunk_decode_error::invalid_framing);
    EXPECT_TRUE(lf.consumed_bytes() == 0U && frag_lf.state() == codec_state::failed);

    http1_chunked_body_decoder split_delim;
    constexpr std::string_view half = "1\r\nx\r";
    const auto bd = split_delim.decode(half);
    ASSERT_TRUE(bd.holds<decode_output>() && bd.consumed_bytes() == 4U && bd.get_if<decode_output>()->text().data() == half.data() + 3);
    EXPECT_TRUE(split_delim.decode(half.substr(4)).holds<decode_need_input>());
    constexpr std::string_view tail = "\r\n0\r\n\r\nNEXT";
    const auto dd = split_delim.decode(tail);
    EXPECT_TRUE(dd.holds<http1_chunk_decode_complete>() && tail.substr(dd.consumed_bytes()) == "NEXT");

    // Body limits, zero-quota throw, bounded quota split, reset transitions, and completion replay without retaining trailers.
    http1_chunked_body_decoder lim1({.body_limit_ = protocol_byte_limit::limited(10)});
    const auto f1 = lim1.decode("b\r\n");
    expect_failure(f1, http1_chunk_decode_error::body_limit_exceeded);
    EXPECT_EQ(f1.consumed_bytes(), 3U);
    http1_chunked_body_decoder lim2({.body_limit_ = protocol_byte_limit::limited(10)});
    const auto r2 = drain_chunked(lim2, "8\r\n12345678\r\n5\r\nabcde\r\n0\r\n\r\n");
    EXPECT_TRUE(r2.body_ == "12345678" && r2.error_ == http1_chunk_decode_error::body_limit_exceeded);

    http1_chunked_body_decoder qdec({.body_limit_ = protocol_byte_limit::unlimited()});
    constexpr std::string_view qw = "3\r\nabc\r\n0\r\n\r\n";
    EXPECT_THROW((void)qdec.decode(qw, 0), std::invalid_argument);
    const auto qa = qdec.decode(qw, 2);
    const auto qb = qdec.decode(qw.substr(qa.consumed_bytes()), 1);
    ASSERT_TRUE(qa.holds<decode_output>() && qa.get_if<decode_output>()->text() == "ab" && qa.consumed_bytes() == 5U);
    ASSERT_TRUE(qb.holds<decode_output>() && qb.get_if<decode_output>()->text() == "c" && qb.consumed_bytes() == 3U);

    http1_chunked_body_decoder st;
    EXPECT_TRUE(st.state() == codec_state::active && st.decode("0\r\nX-Trace: ok\r\n\r\n").holds<http1_chunk_decode_complete>() && st.state() == codec_state::finished);
    const auto rep = st.decode({});
    ASSERT_TRUE(rep.holds<http1_chunk_decode_complete>() && rep.get_if<http1_chunk_decode_complete>()->trailers().empty());
    st.reset();
    EXPECT_TRUE(st.state() == codec_state::active && st.decode("xyz\r\n").holds<http1_chunk_decode_failure>() && st.state() == codec_state::failed);
    st.reset();
    const auto rec = drain_chunked(st, "2\r\nok\r\n0\r\n\r\n");
    EXPECT_TRUE(rec.complete_ && rec.body_ == "ok" && st.state() == codec_state::finished);
}

TEST(Ruvia, chunked_body_decoder_extensions_split_boundaries_and_response_drain) {
    // RFC 9112 §7.1.1 permits BWS around ";" and "=", not at the
    // end of the size line. An ignored extension must still be well formed.
    for (const std::string_view line : {" 0\r\n", "0 \r\n", "0;flag\t\r\n", "0;x=v \r\n", "0;x=\"\"\t\r\n", "0;=v\r\n", "0;x=\r\n", "0;x=\"a\\\x7f\"\r\n", "0;x=\"a\"b\r\n", "0;x=v ;\t\r\n"}) {
        http1_chunked_body_decoder dec;
        const auto result = decode_parts(dec, line, line.size() - 1);
        EXPECT_EQ(result.error_, http1_chunk_decode_error::invalid_framing) << line;
    }

    // Rich chunk-ext with quoted-string escapes & trailers tested at every byte split with quota=3.
    constexpr std::string_view wire =
        "A \t; Flag \t; Kind \t= \tToken\r\nabcdefghij\r\n"
        "b; note=\"semi; equals= quote\\\" slash\\\\ \xE9\" \t;empty=\"\" ;flag\r\n01234567890\r\n"
        "000 \t; End=done\r\nX-Trace: \tfirst\r\nx-TRACE:\t second \t\r\nX-Empty:\r\n\r\nNEXT";
    for (std::size_t split = 0; split <= wire.size() - 4; ++split) {
        http1_chunked_body_decoder dec;
        const auto r = decode_parts(dec, wire, split, 3);
        EXPECT_TRUE(r.complete_ && r.body_ == "abcdefghij01234567890" && r.trailers_ == "x-trace=first;x-trace=second;x-empty=;" && r.consumed_ == wire.size() - 4 && dec.state() == codec_state::finished);
    }

    // Fragmented response chunks with bounded output across split CR/LF terminators.
    http1_chunked_body_decoder rdec({.trailer_message_ = ruvia::http1_trailer_message::response});
    std::string pending;
    std::string rbody;
    for (const auto& [frag, exp] : {std::pair{std::string_view{"5;part=one\r\nhello\r"}, std::string_view{"hello"}}, std::pair{std::string_view{"\n6;part=\"two; end\"\r\n world\r\n"}, std::string_view{"hello world"}}, std::pair{std::string_view{"00;end\r\nX-Trace: alpha\r\nX-Check: done\r\n\r"}, std::string_view{"hello world"}}}) {
        pending.append(frag);
        const auto step = drain_chunked(rdec, pending, 2);
        EXPECT_FALSE(step.complete_ || step.error_.has_value());
        rbody.append(step.body_);
        pending.erase(0, step.consumed_);
        EXPECT_EQ(rbody, exp);
    }
    constexpr std::string_view final_read = "\nHTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
    pending.append(final_read);
    const auto last = rdec.decode(pending, 2);
    ASSERT_TRUE(last.holds<http1_chunk_decode_complete>() && rendered(last.get_if<http1_chunk_decode_complete>()->trailers()) == "x-trace=alpha;x-check=done;" && std::string_view(pending).substr(last.consumed_bytes()) == final_read.substr(1));

    // Empty trailer terminator & varied trailer name lengths across every split preserve pipeline boundary.
    constexpr std::string_view empty_tr = "000; End=\"\"\r\n\r\nNEXT";
    for (std::size_t split = 0; split <= empty_tr.size() - 5; ++split) {
        http1_chunked_body_decoder dec;
        const auto r = decode_parts(dec, empty_tr, split);
        EXPECT_TRUE(r.complete_ && r.trailers_.empty() && r.consumed_ == empty_tr.size() - 4);
    }
    for (const std::size_t len : {1U, 3U, 4U, 9U, 128U}) {
        const std::string msg = "0\r\n" + std::string(len, 'X') + ": \tfirst:second\t \r\nX-Next: done\r\n\r\n";
        const std::string full = msg + "NEXT";
        for (std::size_t split = 0; split < msg.size(); ++split) {
            http1_chunked_body_decoder dec;
            const auto r = decode_parts(dec, full, split);
            EXPECT_TRUE(r.complete_ && r.trailers_ == std::string(len, 'x') + "=first:second;x-next=done;" && r.consumed_ == msg.size());
        }
    }
}

TEST(Ruvia, chunked_body_decoder_budgets_unbounded_chunks_and_exact_framing_limits) {
    // Independent body vs framing budgets and 20,000-chunk stream.
    const std::string sl = "1;x=" + std::string(ruvia::max_http_header_bytes / 4 - 6, 'a') + "\r\n";
    const std::string ext_wire = sl + "x\r\n" + sl + "y\r\n" + sl + "z\r\n0\r\n\r\nNEXT";
    http1_chunked_body_decoder ext_dec({.body_limit_ = protocol_byte_limit::limited(3)});
    const auto ext_res = drain_chunked(ext_dec, ext_wire);
    EXPECT_TRUE(ext_res.complete_ && ext_res.body_ == "xyz" && std::string_view(ext_wire).substr(ext_res.consumed_) == "NEXT");

    constexpr std::size_t chunk_count = 20000;
    std::string many;
    many.reserve(chunk_count * 6 + 9);
    for (std::size_t i = 0; i < chunk_count; ++i) {
        many.append("1\r\n").push_back(static_cast<char>('a' + i % 26));
        many.append("\r\n");
    }
    many.append("0\r\n\r\nNEXT");
    http1_chunked_body_decoder many_dec({.body_limit_ = protocol_byte_limit::limited(chunk_count)});
    const auto many_res = drain_chunked(many_dec, many);
    ASSERT_TRUE(many_res.complete_ && many_res.body_.size() == chunk_count && std::string_view(many).substr(many_res.consumed_) == "NEXT");
    for (std::size_t i = 0; i < chunk_count; ++i) {
        ASSERT_EQ(many_res.body_[i], static_cast<char>('a' + i % 26));
    }

    // Exact boundaries (0 vs +1) for single size line, cumulative overhead, trailers (full/split), field count, and normalized budget.
    for (const std::size_t ex : {0U, 1U}) {
        const std::string w1 = "1;x=" + std::string(ruvia::max_http_header_bytes + ex - 6, 'a') + "\r\nx\r\n0\r\n\r\nNEXT";
        http1_chunked_body_decoder d1({.body_limit_ = protocol_byte_limit::limited(ruvia::default_max_buffered_body_bytes)});
        const auto r1 = drain_chunked(d1, w1, 1);
        const auto rep1 = d1.decode("NEXT");
        EXPECT_TRUE(ex == 0 ? (r1.complete_ && r1.body_ == "x" && std::string_view(w1).substr(r1.consumed_) == "NEXT" && rep1.holds<http1_chunk_decode_complete>() && rep1.consumed_bytes() == 0U) : (r1.error_ == http1_chunk_decode_error::framing_limit_exceeded && r1.consumed_ == 0U && rep1.holds<http1_chunk_decode_failure>() && rep1.consumed_bytes() == 0U));

        constexpr auto zeros = ruvia::max_http_header_bytes / 2;
        std::string cum(zeros, '0');
        cum.append("1\r\nx\r\n");
        const auto off2 = cum.size();
        cum.append("1;x=").append(ruvia::max_http_header_bytes - zeros - 3 + ex, 'a').append("\r\ny\r\n0\r\n\r\nNEXT");
        http1_chunked_body_decoder d2;
        const auto r2 = drain_chunked(d2, cum);
        EXPECT_TRUE(ex == 0 ? (r2.complete_ && r2.body_ == "xy" && std::string_view(cum).substr(r2.consumed_) == "NEXT") : (r2.error_ == http1_chunk_decode_error::framing_limit_exceeded && r2.consumed_ == off2 && r2.body_ == "x"));

        const std::string tr = "X-Trace: " + std::string(ruvia::max_http_header_bytes + ex - 14, ' ') + "x\r\n\r\n";
        const std::string w3 = "0\r\n" + tr + "NEXT";
        for (const auto split : {w3.size(), 3 + tr.size() - 1}) {
            http1_chunked_body_decoder d3;
            const auto r3 = decode_parts(d3, w3, split);
            const auto rep3 = d3.decode({});
            EXPECT_TRUE(ex == 0 ? (r3.complete_ && r3.trailers_ == "x-trace=x;" && r3.consumed_ == 3 + tr.size()) : (r3.error_ == http1_chunk_decode_error::framing_limit_exceeded && r3.consumed_ == 3U && rep3.holds<http1_chunk_decode_failure>() && rep3.consumed_bytes() == 0U));
        }

        std::string w4 = "0\r\n";
        for (std::size_t i = 0; i < ruvia::max_http_header_fields + ex; ++i) {
            w4.append("X-Trace: hop\r\n");
        }
        w4.append("\r\n");
        http1_chunked_body_decoder d4;
        const auto r4 = d4.decode(w4);
        EXPECT_TRUE(ex == 0 ? (r4.holds<http1_chunk_decode_complete>() && r4.get_if<http1_chunk_decode_complete>()->trailers().size() == ruvia::max_http_header_fields) : (r4.holds<http1_chunk_decode_failure>() && r4.get_if<http1_chunk_decode_failure>()->error() == http1_chunk_decode_error::framing_limit_exceeded));

        const auto vlen = ruvia::max_http_header_bytes - std::string_view("X: \r\n\r\n").size();
        const std::string w5 = "0\r\nX:" + std::string(vlen + ex, 'a') + "\r\n\r\n";
        http1_chunked_body_decoder d5;
        const auto r5 = d5.decode(w5);
        EXPECT_TRUE(ex == 0 ? (r5.holds<http1_chunk_decode_complete>() && r5.get_if<http1_chunk_decode_complete>()->trailers().front().value().size() == vlen) : (r5.holds<http1_chunk_decode_failure>() && r5.get_if<http1_chunk_decode_failure>()->error() == http1_chunk_decode_error::framing_limit_exceeded));
    }

    // A pending CRLF must still fit inside the line budget.
    std::string prefix(ruvia::max_http_header_bytes - 2, '0');
    http1_chunked_body_decoder pending;
    ASSERT_TRUE(pending.decode(prefix).holds<decode_need_input>());
    prefix.push_back('0');
    expect_failure(pending.decode(prefix), http1_chunk_decode_error::framing_limit_exceeded);

    std::string trailer = "0\r\nX:";
    trailer.append(ruvia::max_http_header_bytes - 6, ' ');
    http1_chunked_body_decoder incomplete;
    const auto first = incomplete.decode(trailer);
    ASSERT_TRUE(first.holds<decode_need_input>() && first.consumed_bytes() == 3U);
    trailer.push_back('x');
    expect_failure(incomplete.decode(std::string_view(trailer).substr(3)), http1_chunk_decode_error::framing_limit_exceeded);

    // Unterminated oversized line & byte cap prioritized before later bare-LF framing error.
    for (const std::string& wire : {"1;x=" + std::string(ruvia::max_http_header_bytes, 'a'), "1;x=" + std::string(ruvia::max_http_header_bytes, 'a') + "\n\r\n\r\n", "0\r\nX-Trace: " + std::string(ruvia::max_http_header_bytes, 'a') + "\n\r\n\r\n"}) {
        http1_chunked_body_decoder dec;
        expect_failure(dec.decode(wire), http1_chunk_decode_error::framing_limit_exceeded);
    }
}

TEST(Ruvia, chunked_body_decoder_trailer_filtering_obs_fold_and_fuzz) {
    struct filter_case final {
        std::string_view trailers_, req_, resp_;
    };
    for (const auto& [trailers, req, resp] : {filter_case{"Content-Length: 1", "", ""}, filter_case{"Accept-Ranges: bytes", "", "accept-ranges=bytes;"}, filter_case{"Date: Sun, 06 Nov 1994 08:49:37 GMT\r\nX-Trace: ok", "x-trace=ok;", "x-trace=ok;"}, filter_case{"Cache-Control: no-cache\r\nX-Trace: abc\r\nETag: \"v\"", "x-trace=abc;etag=\"v\";", "x-trace=abc;etag=\"v\";"}}) {
        const std::string wire = "0\r\n" + std::string(trailers) + "\r\n\r\nNEXT";
        for (const auto msg : {ruvia::http1_trailer_message::request, ruvia::http1_trailer_message::response}) {
            http1_chunked_body_decoder dec({.trailer_message_ = msg});
            const auto res = dec.decode(wire);
            ASSERT_TRUE(res.holds<http1_chunk_decode_complete>() && res.consumed_bytes() == wire.size() - 4);
            EXPECT_EQ(rendered(res.get_if<http1_chunk_decode_complete>()->trailers()), msg == ruvia::http1_trailer_message::request ? req : resp);
        }
    }

    // obs-fold policy, invalid continuations, and folded-field count accounting.
    constexpr std::string_view folded = "0\r\nX-T: a\r\n \t b\r\n\t\r\n c\r\nX-U: d\r\n\r\nNEXT";
    http1_chunked_body_decoder req_fold;
    expect_failure(req_fold.decode(folded), http1_chunk_decode_error::invalid_framing);
    http1_chunked_body_decoder resp_fold({.obs_fold_ = ruvia::http1_trailer_obs_fold::accept});
    const auto ok_fold = resp_fold.decode(folded);
    ASSERT_TRUE(ok_fold.holds<http1_chunk_decode_complete>() && ok_fold.consumed_bytes() == folded.size() - 4 && rendered(ok_fold.get_if<http1_chunk_decode_complete>()->trailers()) == "x-t=a b  c;x-u=d;");
    for (const std::string_view bad : {"0\r\n x: a\r\n\r\n", "0\r\nX-T: a\r\n b\x01\r\n\r\n", "0\r\nX-T: a\r\nbad\r\n\r\n"}) {
        http1_chunked_body_decoder dec({.obs_fold_ = ruvia::http1_trailer_obs_fold::accept});
        EXPECT_TRUE(dec.decode(bad).holds<http1_chunk_decode_failure>());
    }
    const auto folded_wire = [](std::size_t n) {
        std::string s = "0\r\n";
        for (std::size_t i = 0; i < n; ++i) {
            s.append("X: a\r\n b\r\n");
        }
        return s.append("\r\n");
    };
    const auto at_lim = folded_wire(ruvia::max_http_header_fields);
    const auto over_lim = folded_wire(ruvia::max_http_header_fields + 1);
    http1_chunked_body_decoder f_ok({.obs_fold_ = ruvia::http1_trailer_obs_fold::accept}), f_req, f_over({.obs_fold_ = ruvia::http1_trailer_obs_fold::accept});
    EXPECT_TRUE(f_ok.decode(at_lim).holds<http1_chunk_decode_complete>() && f_req.decode(at_lim).holds<http1_chunk_decode_failure>());
    expect_failure(f_over.decode(over_lim), http1_chunk_decode_error::framing_limit_exceeded);

    // Deterministic arbitrary fragmented byte fuzz (2048 samples).
    std::uint64_t s = 0x4348'554E'4B45'4455ULL;
    const auto next = [&s] {
        s ^= s << 7U;
        s ^= s >> 9U;
        return s;
    };
    for (std::size_t sample = 0; sample < 2048; ++sample) {
        std::string input(static_cast<std::size_t>(next() % 513U), '\0');
        for (auto& b : input) {
            b = static_cast<char>(next());
        }
        http1_chunked_body_decoder dec({.body_limit_ = protocol_byte_limit::limited(1024)});
        std::string pending;
        bool terminal = false;
        for (const char b : input) {
            pending.push_back(b);
            for (std::size_t step = 0; !terminal && step <= pending.size(); ++step) {
                const auto res = dec.decode(pending);
                EXPECT_TRUE((static_cast<unsigned>(res.holds<decode_need_input>()) + static_cast<unsigned>(res.holds<decode_output>()) + static_cast<unsigned>(res.holds<http1_chunk_decode_complete>()) + static_cast<unsigned>(res.holds<http1_chunk_decode_failure>())) == 1U && res.consumed_bytes() <= pending.size());
                if (const auto* body = res.get_if<decode_output>()) {
                    EXPECT_TRUE(!body->bytes().empty() && pending.find(body->text()) != std::string::npos);
                }
                pending.erase(0, res.consumed_bytes());
                if (res.holds<http1_chunk_decode_complete>() || res.holds<http1_chunk_decode_failure>()) {
                    terminal = true;
                } else if (res.holds<decode_need_input>()) {
                    break;
                } else {
                    EXPECT_NE(res.consumed_bytes(), 0U);
                }
            }
            if (terminal) {
                break;
            }
        }
    }
}
