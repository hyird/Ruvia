#include <algorithm>
#include <array>
#include <cstddef>
#include <initializer_list>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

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

namespace {

struct stack_drain final {
    std::string out_;
    std::optional<http_content_decode_error> err_;
};

stack_drain drain_stack(http_transfer_coding_stack_decoder& stack, std::string_view wire, std::size_t scratch_size, std::size_t feed_size = 0) {
    stack_drain d;
    std::vector<char> scratch(scratch_size);
    const auto step = feed_size == 0 ? wire.size() : feed_size;
    for (std::size_t cur = 0, g = 0; g < 4096; ++g) {
        const auto res = stack.decode(cur < wire.size() ? wire.substr(cur, std::min(step, wire.size() - cur)) : std::string_view{}, scratch);
        cur += res.consumed_bytes();
        if (const auto* bytes = res.get_if<ruvia::decode_output>()) {
            d.out_.append(bytes->text());
        } else if (const auto* fail = res.get_if<http_transfer_coding_decode_failure>()) {
            d.err_ = fail->error();
            return d;
        } else if (res.holds<ruvia::decode_complete>() || cur == wire.size()) {
            return d;
        }
    }
    return d;
}

std::string frame_chunks(std::initializer_list<std::string_view> parts, std::string_view trailers = {}) {
    std::string wire;
    for (const auto p : parts) {
        const ruvia::http1_chunk_header hdr(p.size());
        wire.append(hdr.view()).append(p).append("\r\n");
    }
    return wire.append("0\r\n").append(trailers).append("\r\n");
}

struct body_drain final {
    std::string out_;
    std::string trailers_;
    std::size_t consumed_{0};
    std::optional<ruvia::http1_body_decode_error> err_;
    bool saw_trailers_{false};
    bool complete_{false};
};

body_drain drain_body(ruvia::http1_body_decoder& dec, std::string_view wire, std::size_t msg_end, std::size_t scratch_size, std::size_t offer, bool eof = false) {
    body_drain d;
    std::vector<char> scratch(scratch_size);
    for (std::size_t g = 0; g < wire.size() * 4 + 64; ++g) {
        const auto in = wire.substr(d.consumed_, offer - d.consumed_);
        const auto res = dec.decode(in, scratch);
        EXPECT_LE(res.consumed_bytes(), in.size());
        d.consumed_ += res.consumed_bytes();
        if (const auto* bytes = res.get_if<ruvia::decode_output>()) {
            d.out_.append(bytes->text());
        } else if (const auto* tr = res.get_if<ruvia::http1_body_trailers>()) {
            EXPECT_FALSE(d.saw_trailers_);
            d.saw_trailers_ = true;
            for (const auto& f : tr->fields()) {
                d.trailers_.append(f.name()).append("=").append(f.value()).append(";");
            }
        } else if (const auto* err = res.get_if<ruvia::http1_body_decode_failure>()) {
            d.err_ = err->error();
            return d;
        } else if (res.holds<ruvia::decode_complete>()) {
            d.complete_ = true;
            return d;
        } else if (offer < msg_end) {
            offer = offer + 1 == msg_end ? wire.size() : offer + 1;
        } else {
            d.complete_ = eof && dec.finish_input({}, scratch).holds<ruvia::decode_complete>();
            return d;
        }
    }
    return d;
}

void expect_stack_fail(const auto& res, http_content_decode_error err, ruvia::http_status_code status) {
    const auto* f = res.template get_if<http_transfer_coding_decode_failure>();
    ASSERT_NE(f, nullptr);
    EXPECT_TRUE(f->error() == err && ruvia::make_http_protocol_error(f->error(), ruvia::http_coding_field::transfer_encoding).status() == status);
}

}  // namespace

TEST(RuviaHttpPublicApi, transfer_codec_native_budget_unwinds_and_recovers_on_reset) {
    constexpr std::array one_gzip{http_content_coding::gzip};
    const auto limit = protocol_byte_limit::limited(32 * 1024);
    std::size_t stage_bytes = 0;
    {
        ruvia::http_codec_memory m;
        http_transfer_coding_stack_decoder d(one_gzip, limit, &m);
        stage_bytes = m.live_bytes();
    }
    ASSERT_GT(stage_bytes, 0U);
    ruvia::http_codec_memory shared(stage_bytes);
    EXPECT_THROW((void)http_transfer_coding_stack_decoder((std::array{http_content_coding::gzip, http_content_coding::gzip}), limit, &shared), std::bad_alloc);
    EXPECT_EQ(shared.live_bytes(), 0U);

    const auto wire = gzip_compress(std::string(16 * 1024, 'x'));
    http_transfer_coding_stack_decoder dec(one_gzip, limit, &shared);
    std::array<char, 1> scratch{};
    ASSERT_THROW((void)dec.decode(wire, scratch), std::bad_alloc);
    const auto rep = dec.decode(wire, {});
    EXPECT_TRUE(dec.state() == ruvia::codec_state::failed && rep.holds<http_transfer_coding_decode_failure>() && rep.consumed_bytes() == 0U && dec.finish_input().holds<http_transfer_coding_decode_failure>());

    dec.reset();
    std::string out;
    EXPECT_TRUE(!append_transfer_decoded(dec, gzip_compress("ok"), out).failed_ && out == "ok" && dec.finish_input().holds<ruvia::decode_complete>());
}

TEST(Ruvia, transfer_coding_stack_validation_ownership_state_pending_and_aliasing) {
    // Reject invalid lengths & non-transfer codings before constructing stages.
    const std::array<http_content_coding, ruvia::max_content_codings + 1> too_long{};
    for (const auto seq : {std::span<const http_content_coding>{}, std::span<const http_content_coding>(too_long)}) {
        EXPECT_THROW((void)http_transfer_coding_stack_decoder(seq, protocol_byte_limit::unlimited()), std::invalid_argument);
    }
    for (const auto c : {http_content_coding::identity, http_content_coding::brotli, http_content_coding::zstd, static_cast<http_content_coding>(255)}) {
        EXPECT_THROW((void)http_transfer_coding_stack_decoder(std::array{c}, protocol_byte_limit::unlimited()), std::invalid_argument);
    }

    // Owns coding sequence after mutation; finished replays without consuming input.
    auto owned = std::array{http_content_coding::deflate};
    http_transfer_coding_stack_decoder single(owned, protocol_byte_limit::limited(1024));
    owned[0] = http_content_coding::gzip;
    std::string out;
    EXPECT_TRUE(!append_transfer_decoded(single, zlib_deflate_compress("one deflate stage"), out).failed_ && out == "one deflate stage" && single.state() == ruvia::codec_state::finished);
    std::array<char, 64> scratch{};
    for (const std::string_view extra : {"", "more"}) {
        const auto rep = single.decode(extra, scratch);
        EXPECT_TRUE(rep.holds<ruvia::decode_complete>() && rep.consumed_bytes() == 0U && single.state() == ruvia::codec_state::finished);
    }

    // Reverse-order 1B feed/scratch, max-depth sequence, state/reset recovery, and pending-member drain vs reset drop.
    constexpr std::string_view plain = "stacked transfer coding payload";
    constexpr std::array stack_codings{http_content_coding::gzip, http_content_coding::deflate};
    http_transfer_coding_stack_decoder tiny(stack_codings, protocol_byte_limit::limited(1024));
    const auto tiny_res = drain_stack(tiny, zlib_deflate_compress(gzip_compress(plain)), 1, 1);
    EXPECT_TRUE(!tiny_res.err_ && tiny.finish_input().holds<ruvia::decode_complete>() && tiny_res.out_ == plain);

    std::array<http_content_coding, ruvia::max_content_codings> max_codings{};
    std::string layered("bounded sequence payload");
    for (std::size_t i = 0; i < max_codings.size(); ++i) {
        max_codings[i] = i % 2 == 0 ? http_content_coding::gzip : http_content_coding::deflate;
        layered = i % 2 == 0 ? gzip_compress(layered) : zlib_deflate_compress(layered);
    }
    http_transfer_coding_stack_decoder deep(max_codings, protocol_byte_limit::limited(4096));
    out.clear();
    EXPECT_TRUE(!append_transfer_decoded(deep, layered, out).failed_ && deep.finish_input().holds<ruvia::decode_complete>() && out == "bounded sequence payload");

    http_transfer_coding_stack_decoder st(stack_codings, protocol_byte_limit::limited(1024));
    EXPECT_TRUE(st.state() == ruvia::codec_state::active && st.decode("not-deflate", scratch).holds<http_transfer_coding_decode_failure>() && st.state() == ruvia::codec_state::failed);
    st.reset();
    EXPECT_TRUE(st.state() == ruvia::codec_state::active && st.finish_input().holds<ruvia::decode_complete>() && st.state() == ruvia::codec_state::finished);

    const auto two_members = zlib_deflate_compress(gzip_compress("A") + gzip_compress("B"));
    std::array<char, 1> one{};
    for (const bool restart : {false, true}) {
        st.reset();
        const auto first = st.decode(two_members, one);
        ASSERT_TRUE(first.consumed_bytes() == two_members.size() && first.holds<ruvia::decode_output>() && first.get_if<ruvia::decode_output>()->text() == "A");
        EXPECT_TRUE(st.finish_input().holds<ruvia::decode_need_input>() && st.state() == ruvia::codec_state::active);
        out.clear();
        if (restart) {
            st.reset();
            EXPECT_TRUE(!append_transfer_decoded(st, zlib_deflate_compress(gzip_compress("new")), out).failed_ && out == "new");
        } else {
            EXPECT_TRUE(!append_transfer_decoded(st, {}, out).failed_ && out == "B");
        }
        EXPECT_TRUE(st.finish_input().holds<ruvia::decode_complete>() && st.state() == ruvia::codec_state::finished);
    }

    // Overlapping buffers rejected without mutating input; multi-member gzip & caller storage rebinding/poisoning.
    const auto gz_wire = gzip_compress(plain);
    const auto st_wire = zlib_deflate_compress(gz_wire);
    for (const std::size_t layers : {1U, 2U}) {
        const auto& w = layers == 1 ? gz_wire : st_wire;
        http_transfer_coding_stack_decoder dec(std::span<const http_content_coding>(stack_codings).first(layers), protocol_byte_limit::limited(1024));
        auto aliased = w;
        EXPECT_THROW((void)dec.decode(aliased, std::span<char>(aliased).subspan(1)), std::invalid_argument);
        EXPECT_TRUE(aliased == w && dec.state() == ruvia::codec_state::active);
        const auto ok = dec.decode(w, scratch);
        EXPECT_TRUE(ok.consumed_bytes() == w.size() && ok.holds<ruvia::decode_output>() && ok.get_if<ruvia::decode_output>()->text() == plain);
    }
    const auto m1 = gzip_compress("first-");
    const auto m2 = gzip_compress("second");
    for (const bool split : {false, true}) {
        http_transfer_coding_stack_decoder dec(std::array{http_content_coding::gzip}, protocol_byte_limit::limited(1024));
        out.clear();
        EXPECT_FALSE(split ? (append_transfer_decoded(dec, m1, out).failed_ || append_transfer_decoded(dec, m2, out).failed_) : append_transfer_decoded(dec, m1 + m2, out).failed_);
        EXPECT_TRUE(dec.finish_input().holds<ruvia::decode_complete>() && out == "first-second");
    }
    const std::string big(4096, 'a');
    std::string moving = gzip_compress(big);
    http_transfer_coding_stack_decoder rebind(std::array{http_content_coding::gzip}, protocol_byte_limit::limited(big.size()));
    std::array<std::array<char, 7>, 2> wins{};
    out.clear();
    for (std::size_t t = 0; t < 2048; ++t) {
        auto& w = wins[t % 2];
        const auto r = rebind.decode(moving, w);
        ASSERT_FALSE(r.holds<http_transfer_coding_decode_failure>());
        if (const auto* b = r.get_if<ruvia::decode_output>()) {
            out.append(b->text());
        }
        std::string next(moving.substr(r.consumed_bytes()));
        moving.swap(next);
        std::fill(w.begin(), w.end(), '#');
        if (r.holds<ruvia::decode_need_input>() || r.holds<ruvia::decode_complete>()) {
            break;
        }
    }
    EXPECT_TRUE(moving.empty() && rebind.finish_input().holds<ruvia::decode_complete>() && out == big);
}

TEST(Ruvia, transfer_coding_stack_layer_limits_bombs_and_wire_failures) {
    constexpr std::array stacked{http_content_coding::gzip, http_content_coding::deflate};

    // Final-layer & intermediate-layer (1024B RFC 1952 FEXTRA XLEN) decoded limits + 1 MiB gzip bomb.
    auto extra_gz = gzip_compress("small decoded body");
    extra_gz[3] = static_cast<char>(static_cast<unsigned char>(extra_gz[3]) | 0x04U);
    extra_gz.insert(10, std::string("\x00\x04", 2) + std::string(1024, 'x'));
    for (const auto& w : {zlib_deflate_compress(gzip_compress(std::string(4096, 'x'))), zlib_deflate_compress(extra_gz)}) {
        http_transfer_coding_stack_decoder st(stacked, protocol_byte_limit::limited(1024));
        EXPECT_EQ(drain_stack(st, w, 31).err_, http_content_decode_error::decoded_size_exceeded);
    }
    http_transfer_coding_stack_decoder bomb(std::array{http_content_coding::gzip}, protocol_byte_limit::limited(1024));
    std::string out;
    const auto obs = append_transfer_decoded(bomb, gzip_compress(std::string(1u << 20, 'a')), out);
    ASSERT_TRUE(obs.failed_ && obs.protocol_error_ && obs.protocol_error_->status() == ruvia::http_status::content_too_large);
    expect_stack_fail(bomb.finish_input(), http_content_decode_error::decoded_size_exceeded, ruvia::http_status::content_too_large);

    // Truncated inner gzip, empty inner stream, bad gzip header, truncated/trailing gzip + replay, empty scratch.
    auto trunc_in = gzip_compress("truncated stacked transfer coding");
    trunc_in.resize(trunc_in.size() - 4);
    for (const auto& w : {zlib_deflate_compress(trunc_in), zlib_deflate_compress("")}) {
        http_transfer_coding_stack_decoder st(stacked, protocol_byte_limit::limited(1024));
        EXPECT_FALSE(drain_stack(st, w, 3).err_.has_value());
        expect_stack_fail(st.finish_input(), http_content_decode_error::invalid_content, ruvia::http_status::bad_request);
    }
    std::array<char, 8 * 1024> win{};
    http_transfer_coding_stack_decoder bad(std::array{http_content_coding::gzip}, protocol_byte_limit::limited(1024));
    expect_stack_fail(bad.decode("not-gzip", win), http_content_decode_error::invalid_content, ruvia::http_status::bad_request);
    auto trunc_gz = gzip_compress("truncated");
    trunc_gz.resize(trunc_gz.size() - 4);
    for (const auto& w : {trunc_gz, gzip_compress("complete") + "x"}) {
        http_transfer_coding_stack_decoder dec(std::array{http_content_coding::gzip}, protocol_byte_limit::limited(1024));
        EXPECT_FALSE(append_transfer_decoded(dec, w, out).failed_);
        expect_stack_fail(dec.finish_input(), http_content_decode_error::invalid_content, ruvia::http_status::bad_request);
        expect_stack_fail(dec.finish_input(), http_content_decode_error::invalid_content, ruvia::http_status::bad_request);
    }
    http_transfer_coding_stack_decoder no_scratch(std::array{http_content_coding::gzip}, protocol_byte_limit::limited(1024));
    EXPECT_THROW((void)no_scratch.decode("input", {}), std::invalid_argument);
}

TEST(Ruvia, http1_transfer_encoding_combines_quoted_parameters_before_framing) {
    // The apparent chunked token is parameter data, not a second coding.
    const std::string fields = "Transfer-Encoding: sample; note=\"a\\\r\nX-Other: ok\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: b\"";
    for (const auto& [suffix, valid] : {std::pair{", chunked", true}, {", chunked, chunked", false}, {";missing, chunked", false}}) {
        const auto head = fields + suffix + "\r\n\r\n";
        const auto request = parse_http1_request_message("POST / HTTP/1.1\r\nHost: x\r\n" + head);
        EXPECT_EQ(request.head_error_, valid ? ruvia::http_parse_error::unsupported_transfer_encoding : ruvia::http_parse_error::invalid_transfer_encoding);
        const auto response = parse_wire("GET", "HTTP/1.1 200 OK\r\n" + head);
        const auto* failure = response.get_if<ruvia::http1_client_response_parse_failure>();
        ASSERT_NE(failure, nullptr);
        EXPECT_EQ(failure->error(), valid ? http1_client_response_parse_error::unsupported_transfer_encoding : http1_client_response_parse_error::invalid_transfer_encoding);
    }

    constexpr std::string_view unclosed = "Transfer-Encoding: chunked, sample; note=\"a\r\nTransfer-Encoding: b\r\n\r\n";
    const auto request = parse_http1_request_message("POST / HTTP/1.1\r\nHost: x\r\n" + std::string(unclosed));
    EXPECT_EQ(request.head_error_, ruvia::http_parse_error::invalid_transfer_encoding);
    const auto response = parse_wire("GET", "HTTP/1.1 200 OK\r\n" + std::string(unclosed));
    const auto* failure = response.get_if<ruvia::http1_client_response_parse_failure>();
    ASSERT_NE(failure, nullptr);
    EXPECT_EQ(failure->error(), http1_client_response_parse_error::invalid_transfer_encoding);
}

TEST(Ruvia, http1_body_decoder_transfer_coded_errors_extensions_and_end_to_end) {
    // Close-delimited terminal replay without scratch & chunked error on chunk data after deflate stream end.
    ruvia::http_content_codings gz_only, def_only;
    gz_only.push_back(http_content_coding::gzip);
    def_only.push_back(http_content_coding::deflate);
    ruvia::http1_body_decoder close_dec(ruvia::http1_message_framing::close_delimited(gz_only));
    std::array<char, 64> scratch{};
    EXPECT_THROW((void)close_dec.decode("bad gzip", {}), std::invalid_argument);
    const auto rej = close_dec.decode("bad gzip", scratch);
    ASSERT_TRUE(rej.holds<ruvia::http1_body_decode_failure>());
    const auto rep = close_dec.finish_input("NEXT", {});
    EXPECT_TRUE(rep.holds<ruvia::http1_body_decode_failure>() && rep.consumed_bytes() == 0U && rep.get_if<ruvia::http1_body_decode_failure>()->error() == rej.get_if<ruvia::http1_body_decode_failure>()->error());
    close_dec.reset();
    EXPECT_TRUE(close_dec.finish_input({}, scratch).holds<ruvia::decode_complete>() && close_dec.decode("NEXT", {}).holds<ruvia::decode_complete>());

    const auto coded = zlib_deflate_compress("done");
    const ruvia::http1_chunk_header chdr(coded.size());
    std::string after_end = std::string(chdr.view()) + coded + "\r\n";
    const auto first_bytes = after_end.size();
    after_end.append("1\r\nx\r\n0\r\n\r\n");
    ruvia::http1_body_decoder chunk_dec(ruvia::http1_message_framing::chunked(def_only));
    const auto ed = drain_body(chunk_dec, after_end, after_end.size(), 64, after_end.size());
    EXPECT_TRUE(ed.err_ == ruvia::http1_body_decode_error::invalid_transfer_coding && ed.out_ == "done" && ed.consumed_ == first_bytes + 3 && chunk_dec.state() == ruvia::codec_state::failed);

    // RFC 9112 §7.2 extensions & compress/x-compress -> unsupported (501), not malformed; empty chunked body completes.
    for (const std::string_view c : {R"(sample-coding; profile="a,b;c\"d\\e"; mode=fast)", "sample \t; profile \t= \t\";\"", "CoMpReSs", "X-CoMpReSs"}) {
        const std::string fields = "Transfer-Encoding: " + std::string(c) + ", DeFlAtE\r\nTransfer-Encoding: ChUnKeD\r\n\r\n";
        const std::string req_w = "POST / HTTP/1.1\r\nHost: x\r\n" + fields;
        ruvia::http1_server_request_parser rp;
        const auto rq = rp.parse(req_w);
        ASSERT_TRUE(rq.holds<ruvia::http1_server_request_parse_failure>() && rq.get_if<ruvia::http1_server_request_parse_failure>()->error() == ruvia::http_parse_error::unsupported_transfer_encoding && ruvia::make_http_protocol_error(ruvia::http_parse_error::unsupported_transfer_encoding).status() == ruvia::http_status::not_implemented);
        const auto rs = parse_wire("GET", "HTTP/1.1 200 OK\r\n" + fields);
        ASSERT_TRUE(rs.holds<ruvia::http1_client_response_parse_failure>() && rs.get_if<ruvia::http1_client_response_parse_failure>()->error() == http1_client_response_parse_error::unsupported_transfer_encoding);
    }
    for (const std::string_view coding : {"compress;level=1", "X-CoMpReSs; mode=\"fast\"", "sample;", "sample; profile=\";\"; "}) {
        const std::string fields = "Transfer-Encoding: " + std::string(coding) + ", chunked\r\n\r\n";
        const auto req = parse_http1_request_message("POST / HTTP/1.1\r\nHost: x\r\n" + fields);
        EXPECT_EQ(req.head_error_, ruvia::http_parse_error::invalid_transfer_encoding);
        const auto resp = parse_wire("GET", "HTTP/1.1 200 OK\r\n" + fields);
        const auto* failure = resp.get_if<ruvia::http1_client_response_parse_failure>();
        ASSERT_NE(failure, nullptr);
        EXPECT_EQ(failure->error(), http1_client_response_parse_error::invalid_transfer_encoding);
    }
    const auto empty_req = parse_http1_request_message("POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: gzip, chunked\r\n\r\n0\r\n\r\n");
    ASSERT_TRUE(empty_req.complete() && empty_req.state_.body_plan().framing().kind() == ruvia::http1_framing_kind::chunked);
    http1_chunked_body_decoder ce({.body_limit_ = protocol_byte_limit::limited(1024)});
    EXPECT_EQ(ce.decode("0\r\n\r\n").consumed_bytes(), 5U);
    http_transfer_coding_stack_decoder se(empty_req.state_.body_plan().framing().transfer_codings(), protocol_byte_limit::limited(1024));
    http_transfer_coding_stack_decoder ste(std::array{http_content_coding::gzip, http_content_coding::deflate}, protocol_byte_limit::limited(1024));
    EXPECT_TRUE(se.finish_input().holds<ruvia::decode_complete>() && ste.decode({}, scratch).holds<ruvia::decode_need_input>() && ste.finish_input().holds<ruvia::decode_complete>());

    // End-to-end chunked requests: multi-field TE + trailers + pipeline, and TE + Content-Encoding: gzip preservation.
    constexpr std::string_view next_req = "GET /next HTTP/1.1\r\nHost: x\r\n\r\n";
    constexpr std::string_view plain = "RFC 9112 transfer coding followed by final chunked framing";
    constexpr std::string_view digest = "sha-256=:LFoBw1nu5dwgLmxZJus1p9r+28sJ4hlRqjhGqwlv6MI=:";
    const auto stacked_coded = zlib_deflate_compress(gzip_compress(plain));
    const std::string_view cb(stacked_coded);
    for (const auto gz_tok : {"GzIp", "X-gZiP"}) {
        const std::string head = "POST / HTTP/1.1\r\nHost: x\r\nTrailer: Content-Digest\r\nTransfer-Encoding: " + std::string(gz_tok) + "\r\ntRaNsFeR-EnCoDiNg: DeFlAtE, ChUnKeD\r\n\r\n";
        std::string body = frame_chunks({cb.substr(0, 1), cb.substr(1, cb.size() - 2), cb.substr(cb.size() - 1)}, "Content-Digest: " + std::string(digest) + "\r\n");
        const auto msg_end = body.size();
        body.append(next_req);
        const std::string full = head + body;
        ruvia::http1_server_request_parser p;
        ASSERT_TRUE(p.parse(full).consumed_bytes() == head.size());
        for (const auto offer : {std::size_t{1}, body.size()}) {
            ruvia::http1_body_decoder dec(p.body_plan().framing());
            const auto d = drain_body(dec, body, msg_end, 3, offer);
            EXPECT_TRUE(d.complete_ && d.saw_trailers_ && d.out_ == plain && d.consumed_ == msg_end && d.trailers_ == "content-digest=" + std::string(digest) + ";" && std::string_view(body).substr(d.consumed_) == next_req);
            const auto r = dec.decode(next_req, {});
            EXPECT_TRUE(r.holds<ruvia::decode_complete>() && r.consumed_bytes() == 0U);
        }
    }
    const auto repr = gzip_compress(std::string_view("\x00\xff\r\n", 4));
    const std::string_view rb(repr);
    for (const auto c : {http_content_coding::gzip, http_content_coding::deflate}) {
        const std::string head = "POST / HTTP/1.1\r\nHost: x\r\nContent-Encoding: gzip\r\nTransfer-Encoding: " + std::string(ruvia::http_content_coding_token(c)) + ", chunked\r\n\r\n";
        std::string tc = c == http_content_coding::gzip ? gzip_compress(rb.substr(0, 5)) : zlib_deflate_compress(rb);
        const std::size_t c1 = c == http_content_coding::gzip ? tc.size() - 1 : 1;
        if (c == http_content_coding::gzip) {
            tc.append(gzip_compress({}));
        }
        const std::size_t c2 = c == http_content_coding::gzip ? tc.size() : tc.size() - 1;
        if (c == http_content_coding::gzip) {
            tc.append(gzip_compress(rb.substr(5)));
        }
        const std::string_view tb(tc);
        std::string body = frame_chunks({tb.substr(0, c1), tb.substr(c1, c2 - c1), tb.substr(c2)});
        const auto msg_end = body.size();
        body.append(next_req);
        ruvia::http1_server_request_parser p;
        ASSERT_TRUE(p.parse(head).holds<ruvia::decode_complete>() && p.request().header("content-encoding") == "gzip");
        ruvia::http1_body_decoder dec(p.body_plan().framing());
        const auto d = drain_body(dec, body, msg_end, 1, 0);
        EXPECT_TRUE(d.complete_ && d.saw_trailers_ && d.out_ == repr && std::string_view(body).substr(d.consumed_) == next_req);
    }

    // End-to-end close-delimited & chunked responses preserving multi-stage TE and inner Content-Encoding.
    {
        const std::string body = gzip_compress(zlib_deflate_compress("close-delimited response"));
        const auto parsed = parse_wire("GET", "HTTP/1.1 200 OK\r\nTransfer-Encoding: DeFlAtE\r\nTransfer-Encoding: X-gZiP\r\n\r\n" + body);
        const auto* resp = parsed.get_if<ruvia::http1_parsed_client_response_head>();
        ASSERT_NE(resp, nullptr);
        const auto& fr = require_close_delimited(resp->plan());
        EXPECT_TRUE(resp->plan().close_policy() == http1_close_policy::close_after_response && fr.transfer_codings().size() == 2U && fr.transfer_codings()[0] == http_content_coding::deflate && fr.transfer_codings()[1] == http_content_coding::gzip);
        ruvia::http1_body_decoder dec(fr, {.obs_fold_ = ruvia::http1_trailer_obs_fold::accept, .trailer_message_ = ruvia::http1_trailer_message::response});
        const auto d = drain_body(dec, body, body.size(), 7, body.size(), true);
        EXPECT_TRUE(d.complete_ && d.out_ == "close-delimited response");
    }
    {
        constexpr ruvia::http_header_view req_h[]{{"Connection", "TE"}, {"TE", "deflate, gzip"}, {"Accept-Encoding", "gzip"}};
        const auto gz_repr = gzip_compress("a small gzip representation");
        const std::string body = chunked(gzip_compress(zlib_deflate_compress(gz_repr)));
        const auto parsed = parse_wire("GET", "HTTP/1.1 200 OK\r\ncOnTeNt-EnCoDiNg: gZiP\r\ntRaNsFeR-EnCoDiNg: DeFlAtE, GzIp, ChUnKeD\r\n\r\n" + body, http1_close_policy::allow_reuse, req_h);
        const auto* resp = parsed.get_if<ruvia::http1_parsed_client_response_head>();
        ASSERT_NE(resp, nullptr);
        const auto& fr = require_chunked(resp->plan());
        ruvia::http1_body_decoder dec(fr);
        const auto d = drain_body(dec, body, body.size(), 64, body.size());
        const auto cc = ruvia::parse_http_content_coding_headers(resp->head().headers());
        EXPECT_TRUE(d.complete_ && d.out_ == gz_repr && decode_http_content(cc.codings(), d.out_, {.max_decoded_bytes_ = 27}).value() == "a small gzip representation");
    }
}

}  // namespace transfer_coding_tests
