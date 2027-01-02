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
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <tl/expected.hpp>

#include "content_decoding_fixture.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/decode_step.h"
#include "ruvia/http1_client_response.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_cache.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request_body_failure.h"
#include "ruvia/http_response.h"
#include "ruvia/http_transfer_coding.h"
#include "ruvia/url_encoding.h"
#include "ruvia/utf8.h"

namespace content_coding_tests {

using namespace ruvia::test;
using ruvia::http_accepted_encoding_quality;
using ruvia::http_content_encoder;
using ruvia::http_response_coding_candidates;
using ruvia::http_response_coding_qualities;
using ruvia::http_response_coding_selection;

namespace {

constexpr std::array all_codings{http_content_coding::identity, http_content_coding::gzip, http_content_coding::deflate, http_content_coding::brotli, http_content_coding::zstd};
constexpr std::array compressing_codings{http_content_coding::gzip, http_content_coding::deflate, http_content_coding::brotli, http_content_coding::zstd};

class codec_alloc_error final : public std::bad_alloc {
public:
    [[nodiscard]] const char* what() const noexcept override {
        return "codec test allocation failure";
    }
};

struct alloc_probe final {
    std::size_t live_{0}, allocs_{0}, fail_at_{(std::numeric_limits<std::size_t>::max)()};
    ruvia::http_codec_memory* nested_mem_{nullptr};
    bool nested_tried_{false}, nested_denied_{false};

    static void* alloc(std::size_t n, std::size_t align, void* ctx) {
        auto& s = *static_cast<alloc_probe*>(ctx);
        if (s.nested_mem_ != nullptr && !std::exchange(s.nested_tried_, true)) {
            EXPECT_THROW((void)http_content_encoder(http_content_coding::gzip, {.memory_ = s.nested_mem_}), std::bad_alloc);
            s.nested_denied_ = true;
        }
        if (s.allocs_ == s.fail_at_) {
            throw codec_alloc_error();
        }
        void* p = ::operator new(n, std::align_val_t{align});
        ++s.allocs_;
        s.live_ += n;
        return p;
    }
    static void dealloc(void* p, std::size_t n, std::size_t align, void* ctx) noexcept {
        static_cast<alloc_probe*>(ctx)->live_ -= n;
        ::operator delete(p, n, std::align_val_t{align});
    }
    [[nodiscard]] ruvia::http_codec_allocation_callbacks callbacks() noexcept {
        return {this, &alloc, &dealloc};
    }
};

[[nodiscard]] std::optional<http_content_decode_error> decode_stream(ruvia::http_content_decoder& dec, std::string_view in, std::string& out, std::size_t frag = 0, std::size_t scratch_bytes = 3) {
    std::array<char, 17> scratch;
    const auto step_sz = frag == 0 ? std::max<std::size_t>(in.size(), 1) : frag;
    std::size_t off = 0;
    do {
        for (auto chunk = in.substr(off, step_sz);;) {
            const auto step = dec.decode(chunk, std::span(scratch).first(scratch_bytes));
            EXPECT_LE(step.consumed_bytes(), chunk.size());
            chunk.remove_prefix(step.consumed_bytes());
            if (const auto* b = step.get_if<ruvia::decode_output>()) {
                EXPECT_TRUE(!b->bytes().empty() && b->bytes().size() <= scratch_bytes);
                out.append(b->text());
            } else if (const auto* f = step.get_if<ruvia::http_content_decode_failure>()) {
                return f->error();
            } else {
                EXPECT_TRUE(chunk.empty());
                break;
            }
        }
        off += step_sz;
    } while (off < in.size());
    return std::nullopt;
}

[[nodiscard]] std::string require_encoded(tl::expected<std::string, ruvia::http_content_encode_error> result) {
    if (!result) {
        throw std::runtime_error("content encoding failed: " + testing::PrintToString(result.error()));
    }
    return std::move(*result);
}

[[nodiscard]] std::string write_finish(http_content_encoder& enc, std::string_view in) {
    std::string out;
    enc.write(in, out);
    enc.finish(out);
    return out;
}

[[nodiscard]] std::size_t measure_codec_bytes(http_content_coding coding, bool encoder, std::optional<int> level = std::nullopt, std::size_t max_decoded = 512) {
    ruvia::http_codec_memory m;
    if (encoder) {
        http_content_encoder e(coding, {.memory_ = &m, .compression_level_ = level});
        return m.live_bytes();
    }
    ruvia::http_content_decoder d(coding, {.max_decoded_bytes_ = max_decoded, .memory_ = &m});
    return m.live_bytes();
}

[[nodiscard]] std::string sample_body(std::size_t size, unsigned seed, bool high_entropy = false) {
    std::string body(size, '\0');
    std::uint32_t s = high_entropy ? seed : seed * 2654435761U + 1U;
    for (std::size_t i = 0; i < size; ++i) {
        s = high_entropy ? (s ^ (s << 13)) : (s * 1103515245U + 12345U);
        if (high_entropy) {
            s ^= s >> 17;
            s ^= s << 5;
        }
        body[i] = high_entropy ? static_cast<char>(s >> 24) : static_cast<char>('a' + ((s >> 16U) % 7U) + ((i / 64U) % 3U));
    }
    return body;
}

[[nodiscard]] http_response_coding_selection select_field(std::string_view hdr, http_response_coding_candidates cands = http_response_coding_candidates::all()) {
    http_response_coding_qualities q;
    q.update(hdr);
    return http_response_coding_selection::from_qualities(q, cands);
}

[[nodiscard]] ruvia::http_response_content_coding_status eval_ce(const http1_request_message& msg, const ruvia::http_response& resp) {
    return ruvia::evaluate_http_response_content_coding(ruvia::http_response_coding_selection_for(msg.state_.request()), resp, &msg.state_.request());
}

[[nodiscard]] std::string serialize_head(ruvia::http_known_method method, const ruvia::http_response& resp, const ruvia::http1_request_connection_plan& conn) {
    ruvia::http_response_head_buffer buf;
    EXPECT_TRUE(ruvia::append_http1_response_head(resp, buf, ruvia::plan_http1_buffered_response_head(ruvia::plan_buffered_http_response_write(method, resp), conn)).has_value());
    return std::string(buf.view());
}

[[nodiscard]] std::optional<std::string> url_decode(std::string_view in, ruvia::url_decode_mode mode) {
    std::string storage;
    const auto out = ruvia::decode_url_component(in, storage, mode);
    return out.has_value() ? std::optional<std::string>(*out) : std::nullopt;
}

[[nodiscard]] std::string encode_base64(std::string_view in, ruvia::base64_padding pad = ruvia::base64_padding::required) {
    std::string out(ruvia::base64_encoded_size(in.size(), pad), '\0');
    EXPECT_EQ(ruvia::base64_encode(std::span<char>(out), ruvia::as_bytes(in), ruvia::base64_charset::standard, pad), out);
    return out;
}

static_assert(std::is_constructible_v<ruvia::decode_output, std::string_view> && std::is_constructible_v<ruvia::decode_output, const std::string&>);
static_assert(!std::is_constructible_v<ruvia::decode_output, std::string&&> && !std::is_constructible_v<ruvia::decode_output, const std::string&&> && !std::is_constructible_v<ruvia::decode_output, std::initializer_list<char>>);
template <typename T>
concept decoder_accepts = requires(ruvia::http_content_decoder& d, T&& in, std::span<char> s) {
    d.decode(std::forward<T>(in), s);
};
static_assert(!decoder_accepts<std::string> && !decoder_accepts<const std::string> && !decoder_accepts<const std::initializer_list<char>&> && decoder_accepts<const std::string&> && decoder_accepts<std::string_view>);
template <typename T>
concept has_both_or_opt = requires { T::both; } || requires { T::optional; };
static_assert(!has_both_or_opt<ruvia::base64_charset> && !has_both_or_opt<ruvia::base64_padding>);

}  // namespace

TEST(RuviaHttpPublicApi, content_stack_commits_empty_eof_and_checks_the_full_intermediate_window) {
    struct reservation final {
        void resize_to(std::size_t bytes) {
            retained_ = bytes;
        }
        std::size_t retained_{0};
    } budget;
    constexpr std::array stack{http_content_coding::gzip, http_content_coding::gzip};
    auto wire = gzip_compress(gzip_compress("body"));
    std::array<http_content_coding, ruvia::max_content_codings + 1> deep;
    deep.fill(http_content_coding::gzip);
    constexpr std::array identity{http_content_coding::identity};
    constexpr std::array unknown{static_cast<http_content_coding>(255)};
    std::string decoded;
    const ruvia::http_decoded_content_sink sink{&decoded, [](void* context, std::string_view chunk) {
        static_cast<std::string*>(context)->append(chunk);
    }};
    using layers = std::span<const http_content_coding>;
    ruvia::http_codec_memory exhausted(0);
    for (const auto invalid : {layers{}, layers(deep), layers(identity), layers(unknown)}) {
        EXPECT_THROW((void)ruvia::http_content_coding_stack_decoder(invalid, {}, budget), std::invalid_argument);
        EXPECT_THROW((void)ruvia::http_content_coding_stack_decoder(invalid, {.memory_ = &exhausted}, budget), std::invalid_argument);
        EXPECT_THROW((void)ruvia::decode_content_layers(invalid, wire, {.memory_ = &exhausted}, sink), std::invalid_argument);
    }
    EXPECT_THROW((void)ruvia::decode_content_layers(stack, wire, {}, {}), std::invalid_argument);
    EXPECT_FALSE(ruvia::decode_content_layers(stack, {}, {.memory_ = &exhausted}, sink));
    EXPECT_EQ(ruvia::decode_content_layers(stack, gzip_compress(""), {}, sink), http_content_decode_error::invalid_content);
    EXPECT_TRUE(decoded.empty());
    std::array<char, 64> scratch;
    for (const bool initialized : {false, true}) {
        ruvia::http_content_coding_stack_decoder decoder(stack, {}, budget);
        if (initialized) {
            ASSERT_TRUE(decoder.decode({}, scratch, scratch.size()).holds<ruvia::decode_need_input>());
        }
        ASSERT_FALSE(decoder.finish_input());
        const auto late = decoder.decode(wire, scratch, scratch.size());
        EXPECT_EQ(late.consumed_bytes(), 0U);
        ASSERT_TRUE(late.holds<ruvia::http_content_decode_failure>());
        EXPECT_EQ(late.get_if<ruvia::http_content_decode_failure>()->error(), http_content_decode_error::invalid_content);
    }
    for (const auto limit : {std::size_t{0}, scratch.size() + 1}) {
        ruvia::http_content_coding_stack_decoder decoder(stack, {}, budget);
        EXPECT_THROW((void)decoder.decode(wire, scratch, limit), std::invalid_argument);
    }
    ruvia::http_content_coding_stack_decoder decoder(stack, {}, budget);
    EXPECT_THROW((void)decoder.decode(std::string_view(wire).substr(1), std::span<char>(wire), 1), std::invalid_argument);
    EXPECT_EQ(budget.retained_, 0U);

    ruvia::http_content_coding_stack_decoder::window window;
    EXPECT_THROW((void)window.retain("abc", 2, decoder), std::invalid_argument);
    EXPECT_EQ(budget.retained_, 0U);
    const auto first = window.retain("abcd", 4, decoder);
    EXPECT_EQ(window.retain(first.substr(1), 4, decoder), "bcd");
    EXPECT_EQ(budget.retained_, 4U);
}

TEST(RuviaHttpPublicApi, content_decoder_all_codings_streaming_limits_truncation_trailing_and_bombs) {
    // Identity borrows input without touching scratch; buffer errors stay failed until reset; unknown coding checked before allocation.
    const std::string id_in = "identity";
    ruvia::http_content_decoder id_dec(http_content_coding::identity, {.max_decoded_bytes_ = id_in.size()});
    std::array<char, 3> keep{'k', 'e', 'p'};
    const auto id_step = id_dec.decode(id_in, keep);
    ASSERT_TRUE(id_step.holds<ruvia::decode_output>() && id_step.consumed_bytes() == 3U && id_step.get_if<ruvia::decode_output>()->text().data() == id_in.data() && id_step.get_if<ruvia::decode_output>()->text() == "ide" && std::string_view(keep.data(), 3) == "kep");

    ruvia::http_content_decoder buf_dec(http_content_coding::gzip, {});
    auto gz_wire = gzip_compress("body");
    EXPECT_THROW((void)buf_dec.decode(gz_wire, {}), std::invalid_argument);
    EXPECT_EQ(buf_dec.state(), ruvia::codec_state::failed);
    buf_dec.reset();
    EXPECT_THROW((void)buf_dec.decode(gz_wire, std::span<char>(gz_wire)), std::invalid_argument);
    EXPECT_TRUE(buf_dec.state() == ruvia::codec_state::failed && buf_dec.finish_input().holds<ruvia::http_content_decode_failure>());

    ruvia::http_codec_memory exhausted(0);
    EXPECT_THROW((void)ruvia::http_content_decoder(static_cast<http_content_coding>(255), {.memory_ = &exhausted}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http_transfer_coding_stack_decoder((std::array{http_content_coding::brotli, http_content_coding::gzip}), protocol_byte_limit::unlimited(), &exhausted), std::invalid_argument);

    // Unified codec loop: fragmentation, output limits, empty wire, truncation, trailing garbage, concatenation, and 1 MiB bombs.
    const std::string stream_plain = std::string(257, 's') + " streaming payload", limit_plain(512, 'b'), bomb_plain(1u << 20, 'a');
    std::array<char, 1> one{};
    for (const auto coding : all_codings) {
        const auto wire = require_encoded(encode_http_content(coding, stream_plain, {.max_encoded_bytes_ = stream_plain.size() + 256}));
        ruvia::http_content_decoder dec(coding, {.max_decoded_bytes_ = stream_plain.size()});
        for (const std::size_t frag : {1U, 7U}) {
            std::string out;
            EXPECT_TRUE(!decode_stream(dec, wire, out, frag, 1) && dec.finish_input().holds<ruvia::decode_complete>() && out == stream_plain && dec.state() == ruvia::codec_state::finished);
            const auto rep = dec.decode("not another representation", one);
            dec.reset();
            EXPECT_TRUE(rep.holds<ruvia::decode_complete>() && rep.consumed_bytes() == 0U && dec.state() == ruvia::codec_state::active);
        }
        const auto lim_wire = require_encoded(encode_http_content(coding, limit_plain, {.max_encoded_bytes_ = limit_plain.size() + 256}));
        for (const std::size_t cap : {std::size_t{0}, limit_plain.size() - 1, limit_plain.size()}) {
            ruvia::http_content_decoder ldec(coding, {.max_decoded_bytes_ = cap});
            std::string out;
            const auto err = decode_stream(ldec, lim_wire, out, 0, 17);
            EXPECT_TRUE(out.size() <= cap && (cap == limit_plain.size() ? (!err && ldec.finish_input().holds<ruvia::decode_complete>() && out == limit_plain) : (err == http_content_decode_error::decoded_size_exceeded && out == limit_plain.substr(0, cap) && ldec.state() == ruvia::codec_state::failed && ldec.finish_input().holds<ruvia::http_content_decode_failure>())));
        }
        const auto empty_wire = require_encoded(encode_http_content(coding, {}, {.max_encoded_bytes_ = 256}));
        ruvia::http_content_decoder edec(coding, {.max_decoded_bytes_ = 0});
        std::string eout;
        EXPECT_TRUE(!decode_stream(edec, empty_wire, eout) && edec.finish_input().holds<ruvia::decode_complete>() && eout.empty() && decoded(coding, {}, 0).empty());
        EXPECT_EQ(decode_http_content(std::array{coding}, empty_wire, {.max_decoded_bytes_ = 0}), "");
        if (coding == http_content_coding::identity) {
            continue;
        }
        for (const std::size_t cut : {std::size_t{1}, std::min<std::size_t>(6, lim_wire.size() - 1)}) {
            ruvia::http_content_decoder tdec(coding, {.max_decoded_bytes_ = limit_plain.size()});
            std::string out;
            const auto err = decode_stream(tdec, std::string_view(lim_wire).substr(0, lim_wire.size() - cut), out);
            const auto end = tdec.finish_input(), rep = tdec.decode(lim_wire, one);
            ASSERT_TRUE((!err || *err == http_content_decode_error::invalid_content) && end.holds<ruvia::http_content_decode_failure>() && end.get_if<ruvia::http_content_decode_failure>()->error() == http_content_decode_error::invalid_content && tdec.state() == ruvia::codec_state::failed && rep.holds<ruvia::http_content_decode_failure>() && rep.consumed_bytes() == 0U);
            tdec.reset();
            out.clear();
            EXPECT_TRUE(!decode_stream(tdec, lim_wire, out) && tdec.finish_input().holds<ruvia::decode_complete>() && out == limit_plain);
            tdec.reset();
            EXPECT_TRUE(tdec.finish_input().holds<ruvia::decode_complete>());
        }
        const auto first = require_encoded(encode_http_content(coding, "first", {.max_encoded_bytes_ = 256}));
        const auto second = require_encoded(encode_http_content(coding, "second", {.max_encoded_bytes_ = 256}));
        EXPECT_EQ(decode_error(coding, first + "trailing-garbage", 1024), http_content_decode_error::invalid_content);
        ruvia::http_content_decoder cdec(coding, {.max_decoded_bytes_ = 11});
        std::string cout;
        const auto cerr = decode_stream(cdec, first + second, cout);
        if (coding == http_content_coding::gzip || coding == http_content_coding::zstd) {
            EXPECT_TRUE(!cerr && cdec.finish_input().holds<ruvia::decode_complete>() && cout == "firstsecond");
            cdec.reset();
            cout.clear();
            EXPECT_TRUE(!decode_stream(cdec, first, cout) && cdec.state() == ruvia::codec_state::active && !decode_stream(cdec, second, cout) && cdec.finish_input().holds<ruvia::decode_complete>() && cout == "firstsecond");
        } else {
            EXPECT_EQ(cerr, http_content_decode_error::invalid_content);
        }
        EXPECT_EQ(decode_error(coding, require_encoded(encode_http_content(coding, bomb_plain, {.max_encoded_bytes_ = 65536})), 1024), http_content_decode_error::decoded_size_exceeded);
    }
    EXPECT_EQ(decode_http_content(std::array{http_content_coding::gzip, http_content_coding::brotli, http_content_coding::zstd}, {}, {.max_decoded_bytes_ = 0, .memory_ = &exhausted}), "");
    EXPECT_FALSE(zstd_round_trip(std::string(4096, 'z'), 4));
}

TEST(RuviaHttpPublicApi, content_decoder_codec_specific_framing_and_stacked_pipelines) {
    // Zstd: RFC 8878 §3.1.2 skippable metadata frames & RFC 9659 window_log > 23 rejection.
    constexpr std::string_view meta("\x50\x2a\x4d\x18\x04\x00\x00\x00note", 12), empty_meta("\x5f\x2a\x4d\x18\x00\x00\x00\x00", 8);
    const std::string z_wire = std::string(meta) + zstd_compress("first-") + std::string(empty_meta) + zstd_compress({}) + zstd_compress("second") + std::string(meta);
    EXPECT_EQ(decoded(http_content_coding::zstd, z_wire, 12), "first-second");
    ruvia::http_content_decoder zdec(http_content_coding::zstd, {.max_decoded_bytes_ = 12}), mdec(http_content_coding::zstd, {.max_decoded_bytes_ = 0});
    std::string out;
    EXPECT_TRUE(!decode_stream(zdec, z_wire, out, 1, 1) && out == "first-second" && zdec.state() == ruvia::codec_state::active && zdec.finish_input().holds<ruvia::decode_complete>());
    out.clear();
    EXPECT_TRUE(!decode_stream(mdec, empty_meta, out, 1, 1) && out.empty() && mdec.finish_input().holds<ruvia::decode_complete>());
    // A known one-byte content size permits single-pass decoding. The window
    // descriptor still applies to every frame, even after a skippable frame.
    std::string small_frame("\x28\xb5\x2f\xfd\x80\x68\x01\x00\x00\x00\x09\x00\x00x", 14);
    EXPECT_EQ(decoded(http_content_coding::zstd, small_frame, 1), "x");  // 8 MiB
    small_frame[5] = '\x69';                                             // 9 MiB (same exponent, nonzero mantissa)
    EXPECT_EQ(decode_error(http_content_coding::zstd, small_frame, 1), http_content_decode_error::invalid_content);
    const auto oversized = std::string(meta) + small_frame;
    for (const std::size_t frag : {std::size_t{1}, oversized.size()}) {
        zdec.reset();
        out.clear();
        EXPECT_EQ(decode_stream(zdec, oversized, out, frag, 1), http_content_decode_error::invalid_content);
        EXPECT_TRUE(out.empty());
    }
    const std::string big_z(9 * 1024 * 1024, 'w');
    EXPECT_EQ(decode_error(http_content_coding::zstd, zstd_compress_with_window(big_z, 24), big_z.size()), http_content_decode_error::invalid_content);
    EXPECT_EQ(decoded(http_content_coding::zstd, require_encoded(encode_http_content(http_content_coding::zstd, big_z, {.max_encoded_bytes_ = big_z.size()})), big_z.size()), big_z);

    // Gzip: concatenated empty, optional-header/FHCRC/flushed, and NUL-containing members at every split.
    constexpr std::string_view em("\x1f\x8b\x08\x00\x00\x00\x00\x00\x00\xff\x03\x00\x00\x00\x00\x00\x00\x00\x00\x00", 20), fm("\x1f\x8b\x08\x1e\x00\x00\x00\x00\x00\xff\x06\x00\x53\x54\x02\x00\x7a\x21\x74\x69\x6e\x79\x2e\x74\x78\x74\x00\x66\x69\x78\x74\x75\x72\x65\x00\xa4\x39\x72\x04\x00\x00\x00\xff\xff\x4a\x4a\x06\x00\x00\x00\xff\xff\x53\x04\x00\x30\xd7\x06\x4b\x04\x00\x00\x00", 63), sm("\x1f\x8b\x08\x00\x00\x00\x00\x00\x00\xff\x63\x88\x02\x00\x15\xaa\x67\xca\x02\x00\x00\x00", 22), gplain("Abc!\0Z", 6);
    const std::string gwire = std::string(em) + std::string(em) + std::string(fm) + std::string(em) + std::string(sm) + std::string(em) + std::string(em);
    EXPECT_EQ(decoded(http_content_coding::gzip, gwire, gplain.size()), gplain);
    ruvia::http_content_decoder gdec(http_content_coding::gzip, {.max_decoded_bytes_ = gplain.size()});
    for (std::size_t frag = 1; frag <= gwire.size(); ++frag) {
        out.clear();
        ASSERT_FALSE(decode_stream(gdec, gwire, out, frag, 1).has_value());
        const auto end = gdec.finish_input();
        ASSERT_TRUE(out == gplain && end.holds<ruvia::decode_complete>() && end.consumed_bytes() == 0U);
        gdec.reset();
    }

    // Brotli: multi-block caps and delivering full body once before replaying trailing-input error.
    const std::string bin(65537, 'b');
    const auto benc = brotli_compress(bin), btrail = benc + "trailing";
    for (const std::size_t cap : {std::size_t{0}, std::size_t{16384}, std::size_t{65536}}) {
        EXPECT_EQ(decode_error(http_content_coding::brotli, benc, cap), http_content_decode_error::decoded_size_exceeded);
    }
    EXPECT_TRUE(decoded(http_content_coding::brotli, benc, bin.size()) == bin && decode_error(http_content_coding::brotli, std::string_view(benc).substr(0, benc.size() - 1), bin.size()) == http_content_decode_error::invalid_content);
    ruvia::http_content_decoder bdec(http_content_coding::brotli, {.max_decoded_bytes_ = bin.size()});
    std::vector<char> bscratch(bin.size());
    const auto bstep = bdec.decode(btrail, bscratch), bend = bdec.finish_input();
    ASSERT_TRUE(bstep.holds<ruvia::decode_output>() && bstep.get_if<ruvia::decode_output>()->text() == bin && bstep.consumed_bytes() == benc.size() && bdec.state() == ruvia::codec_state::failed);
    ASSERT_TRUE(bend.holds<ruvia::http_content_decode_failure>() && bend.get_if<ruvia::http_content_decode_failure>()->error() == http_content_decode_error::invalid_content && bend.consumed_bytes() == 0U);

    // Stacked pipelines: outer member validation after inner end, empty gzip+identity+br, and 1B fragmented br+zstd.
    constexpr std::array dg{http_content_coding::deflate, http_content_coding::gzip};
    const auto first = gzip_compress(zlib_deflate_compress("done")), empty_gz = gzip_compress("");
    EXPECT_EQ(decode_http_content(dg, first + empty_gz), "done");
    for (const auto& bad : {empty_gz, first + gzip_compress("!"), first + empty_gz.substr(0, empty_gz.size() - 1)}) {
        EXPECT_EQ(decode_http_content(dg, bad), tl::unexpected(http_content_decode_error::invalid_content));
    }
    EXPECT_EQ(decode_http_content(std::array{http_content_coding::gzip, http_content_coding::identity, http_content_coding::brotli}, brotli_compress(empty_gz), {.max_decoded_bytes_ = empty_gz.size()}), "");

    const std::string splain = std::string(1024, 'x') + " stacked content";
    const auto inner = brotli_compress(splain);
    const auto swire = zstd_compress(std::string_view(inner).substr(0, inner.size() / 2)) + zstd_compress(std::string_view(inner).substr(inner.size() / 2));
    const auto field = parse_http_content_coding("br, zstd");
    const ruvia::http_content_decode_options sopts{.max_decoded_bytes_ = splain.size()};
    EXPECT_EQ(decode_http_content(field.codings(), swire, sopts), splain);
    ruvia::http_content_decoder odec(field.codings().back(), sopts), idec(field.codings().front(), sopts);
    out.clear();
    for (const char& b : swire) {
        std::string mid;
        ASSERT_TRUE(!decode_stream(odec, std::string_view(&b, 1), mid, 1, 1) && !decode_stream(idec, mid, out, 1, 1));
    }
    EXPECT_TRUE(odec.finish_input().holds<ruvia::decode_complete>() && idec.finish_input().holds<ruvia::decode_complete>() && out == splain);
}

TEST(RuviaHttpPublicApi, content_codec_memory_budgets_c_boundary_rethrow_and_late_failure) {
    const std::string plain(512, 'm');
    for (const auto coding : compressing_codings) {
        SCOPED_TRACE(ruvia::http_content_coding_token(coding));
        const auto wire = require_encoded(encode_http_content(coding, plain, {.max_encoded_bytes_ = 1024}));
        alloc_probe probe;
        ruvia::http_codec_memory mem(32 * 1024 * 1024, probe.callbacks());
        {
            http_content_encoder enc(coding, {.memory_ = &mem});
            ruvia::http_content_decoder dec(coding, {.max_decoded_bytes_ = plain.size(), .memory_ = &mem});
            EXPECT_TRUE(mem.live_bytes() > 0U && probe.live_ > 0U);
            std::string out;
            EXPECT_TRUE(!decode_stream(dec, write_finish(enc, plain), out) && dec.finish_input().holds<ruvia::decode_complete>() && out == plain);
            enc.reset();
            dec.reset();
        }
        EXPECT_EQ(mem.live_bytes(), 0U);
        EXPECT_EQ(probe.live_, 0U);
        EXPECT_EQ(decode_http_content(coding, wire, {.max_decoded_bytes_ = plain.size(), .memory_ = &mem}), plain);
        EXPECT_EQ(mem.live_bytes(), 0U);
        ruvia::http_codec_memory exhausted(0);
        EXPECT_THROW((void)http_content_encoder(coding, {.memory_ = &exhausted}), std::bad_alloc);
        EXPECT_THROW((void)ruvia::http_content_decoder(coding, {.max_decoded_bytes_ = plain.size(), .memory_ = &exhausted}), std::bad_alloc);
        EXPECT_EQ(exhausted.live_bytes(), 0U);

        // C-boundary rethrows exact custom allocator exception at first & last allocation with zero leak.
        for (const bool is_enc : {false, true}) {
            const auto run = [&](ruvia::http_codec_memory& m) {
                if (is_enc) {
                    http_content_encoder enc(coding, {.memory_ = &m});
                    (void)write_finish(enc, plain);
                } else {
                    ruvia::http_content_decoder dec(coding, {.max_decoded_bytes_ = plain.size(), .memory_ = &m});
                    std::string out;
                    EXPECT_FALSE(decode_stream(dec, wire, out).has_value());
                }
            };
            alloc_probe base;
            {
                ruvia::http_codec_memory m(32 * 1024 * 1024, base.callbacks());
                run(m);
            }
            for (const auto fail_at : {std::size_t{0}, base.allocs_ - 1}) {
                alloc_probe fp{.fail_at_ = fail_at};
                ruvia::http_codec_memory m(32 * 1024 * 1024, fp.callbacks());
                EXPECT_THROW(run(m), codec_alloc_error);
                EXPECT_TRUE(m.live_bytes() == 0U && fp.live_ == 0U);
            }
        }

        // Late decode-time budget exhaustion is terminal, resettable, and leaks zero memory.
        alloc_probe lp;
        ruvia::http_codec_memory tight(measure_codec_bytes(coding, false, std::nullopt, plain.size()), lp.callbacks());
        {
            ruvia::http_content_decoder dec(coding, {.max_decoded_bytes_ = plain.size(), .memory_ = &tight});
            std::string out;
            EXPECT_THROW((void)decode_stream(dec, wire, out), std::bad_alloc);
            EXPECT_EQ(dec.state(), ruvia::codec_state::failed);
            dec.reset();
            EXPECT_TRUE(dec.state() == ruvia::codec_state::active && dec.finish_input().holds<ruvia::decode_complete>());
        }
        EXPECT_TRUE(tight.live_bytes() == 0U && lp.live_ == 0U);
    }

    // Shared budget across instances and reservation against nested allocator requests.
    const auto eb = measure_codec_bytes(http_content_coding::gzip, true);
    {
        ruvia::http_codec_memory shared(eb);
        http_content_encoder first(http_content_coding::gzip, {.memory_ = &shared});
        EXPECT_THROW((void)http_content_encoder(http_content_coding::gzip, {.memory_ = &shared}), std::bad_alloc);
        EXPECT_EQ(shared.live_bytes(), eb);
    }
    alloc_probe np;
    ruvia::http_codec_memory reserved(eb, np.callbacks());
    np.nested_mem_ = &reserved;
    {
        http_content_encoder enc(http_content_coding::gzip, {.memory_ = &reserved});
        EXPECT_TRUE(np.nested_denied_ && reserved.live_bytes() == eb);
    }
    EXPECT_TRUE(reserved.live_bytes() == 0U && np.live_ == 0U);
}

TEST(RuviaHttpPublicApi, content_encoder_streaming_levels_caps_flushes_aliasing_and_blocks) {
    // One-shot vs streaming separation.
    for (const auto coding : {http_content_coding::identity, http_content_coding::gzip}) {
        http_content_encoder enc(coding);
        std::string out;
        enc.write("prefix", out, true);
        EXPECT_THROW((void)enc.encode("suffix", {.max_encoded_bytes_ = 1024}), std::logic_error);
        ASSERT_EQ(enc.state(), ruvia::codec_state::active);
        enc.write("suffix", out);
        enc.finish(out);
        EXPECT_EQ(decoded(coding, out, 12), "prefixsuffix");
        enc.reset();
        enc.write({}, out);
        EXPECT_EQ(decoded(coding, require_encoded(enc.encode("fresh", {.max_encoded_bytes_ = 1024})), 5), "fresh");
    }

    // Coding-specific compression levels preserved across reset(), invalid levels rejected.
    const std::string lplain(512, 'l');
    for (const auto coding : compressing_codings) {
        for (const int lvl : coding == http_content_coding::brotli ? std::array{0, 5, 11} : (coding == http_content_coding::zstd ? std::array{-3, 1, 5} : std::array{-1, 0, 9})) {
            const ruvia::http_content_encoder_options opts{.compression_level_ = lvl};
            EXPECT_EQ(decoded(coding, require_encoded(encode_http_content(coding, lplain, {.max_encoded_bytes_ = 2048}, opts)), lplain.size()), lplain);
            http_content_encoder enc(coding, opts);
            std::string first_out;
            for (unsigned i = 0; i != 2; ++i) {
                std::string out;
                enc.write(std::string_view(lplain).substr(0, 11), out);
                enc.write(std::string_view(lplain).substr(11), out);
                enc.finish(out);
                EXPECT_TRUE((i == 0 ? (first_out = out, true) : out == first_out) && decoded(coding, out, lplain.size()) == lplain && enc.state() == ruvia::codec_state::finished);
                enc.reset();
                EXPECT_EQ(enc.state(), ruvia::codec_state::active);
            }
        }
    }
    for (const auto& [c, lvl] : {std::pair{http_content_coding::identity, 0}, std::pair{http_content_coding::gzip, -2}, std::pair{http_content_coding::brotli, -1}}) {
        EXPECT_THROW((void)http_content_encoder(c, {.compression_level_ = lvl}), std::invalid_argument);
    }
    // Exact output caps, write-after-finish rejection, empty flushes, and flush-before-finish visibility.
    const std::string cap_in(2048, 'e');
    for (const auto c : compressing_codings) {
        const auto full = require_encoded(encode_http_content(c, cap_in, {.max_encoded_bytes_ = cap_in.size()}));
        ASSERT_FALSE(full.empty());
        const auto exceeded = tl::unexpected(ruvia::http_content_encode_error::encoded_size_exceeded);
        EXPECT_EQ(encode_http_content(c, cap_in, {.max_encoded_bytes_ = full.size()}), full);
        EXPECT_EQ(encode_http_content(c, cap_in, {.max_encoded_bytes_ = full.size() - 1}), exceeded);
        EXPECT_EQ(encode_http_content(c, {}, {.max_encoded_bytes_ = 0}), exceeded);
        EXPECT_EQ(encode_http_content(c, cap_in, {.max_encoded_bytes_ = 0}), exceeded);
    }
    EXPECT_EQ(encode_http_content(http_content_coding::identity, "identity", {.max_encoded_bytes_ = 8}), "identity");
    EXPECT_EQ(encode_http_content(http_content_coding::identity, "identity", {.max_encoded_bytes_ = 0}), tl::unexpected(ruvia::http_content_encode_error::encoded_size_exceeded));
    EXPECT_EQ(encode_http_content(http_content_coding::identity, {}, {.max_encoded_bytes_ = 0}), "");
    for (const auto c : all_codings) {
        EXPECT_THROW((void)http_content_encoder(c, {.compression_level_ = (std::numeric_limits<int>::max)()}), std::invalid_argument);
        http_content_encoder enc(c);
        (void)write_finish(enc, "body");
        std::string out;
        EXPECT_THROW(enc.write("late", out), std::logic_error);
        enc.finish(out);
        EXPECT_TRUE(out.empty());
        enc.reset();
        for (const std::string_view p : {"", "first", "", "second", ""}) {
            enc.write(p, out, true);
        }
        enc.finish(out);
        EXPECT_EQ(decoded(c, out, 11), "firstsecond");
    }
    const std::string rand_plain = "before:" + sample_body(256 * 1024 + 17, 0x12345678, true);
    for (const auto c : {http_content_coding::gzip, http_content_coding::brotli, http_content_coding::zstd}) {
        http_content_encoder enc(c, {.compression_level_ = c == http_content_coding::gzip ? std::optional{0} : std::nullopt});
        ruvia::http_content_decoder dec(c, {.max_decoded_bytes_ = rand_plain.size() + 6});
        std::string encoded, out;
        enc.write("before:", encoded);
        enc.write({}, encoded, true);
        EXPECT_TRUE(!decode_stream(dec, encoded, out, 0, 17) && out == "before:" && dec.state() == ruvia::codec_state::active);
        encoded.clear();
        enc.write(std::string_view(rand_plain).substr(7), encoded, true);
        EXPECT_TRUE(!decode_stream(dec, encoded, out, 97, 17) && out == rand_plain && dec.state() == ruvia::codec_state::active);
        EXPECT_TRUE(!decode_stream(dec, write_finish(enc, ":after"), out, 0, 17) && dec.finish_input().holds<ruvia::decode_complete>() && out == rand_plain + ":after");
        if (c != http_content_coding::gzip) {
            enc.reset();
            std::string e_enc, e_out;
            enc.write({}, e_enc, true);
            enc.write({}, e_enc, true);
            enc.finish(e_enc);
            ruvia::http_content_decoder edec(c, {.max_decoded_bytes_ = 0});
            EXPECT_TRUE(!e_enc.empty() && !decode_stream(edec, e_enc, e_out, 1, 1) && edec.finish_input().holds<ruvia::decode_complete>() && e_out.empty());
        }
    }
    // Block boundaries up to 4 MiB + 1, aliased input borrowed from output buffer, and identity NUL terminator.
    for (const std::size_t sz : {std::size_t{0}, std::size_t{8191}, std::size_t{8192}, std::size_t{8193}, std::size_t{65537}, std::size_t{(4u << 20) + 1}}) {
        const auto in = sample_body(sz, 0x12345678, true);
        for (const auto c : {http_content_coding::gzip, http_content_coding::brotli, http_content_coding::zstd}) {
            const auto full = require_encoded(encode_http_content(c, in, {.max_encoded_bytes_ = sz * 2 + 1024}));
            ASSERT_FALSE(full.empty());
            EXPECT_EQ(decoded(c, full, sz), in);
            EXPECT_TRUE(sz < 8192 || full.size() > 8192);
            EXPECT_EQ(encode_http_content(c, in, {.max_encoded_bytes_ = full.size()}), full);
            EXPECT_EQ(encode_http_content(c, in, {.max_encoded_bytes_ = full.size() - 1}), tl::unexpected(ruvia::http_content_encode_error::encoded_size_exceeded));
        }
    }
    const auto alias_in = sample_body(8 * 1024 * 1024 + 37, 0x7313fc6dU, true);
    for (const auto c : all_codings) {
        for (const std::size_t off : {std::size_t{0}, std::size_t{23}}) {
            std::string out = std::string(off, 'p') + alias_in;
            const auto pad_off = out.size();
            out.resize(out.capacity(), '#');
            const auto pfx = out.size();
            http_content_encoder enc(c);
            enc.write(std::string_view(out).substr(off, alias_in.size()), out, true);
            enc.finish(out);
            ASSERT_GE(out.size(), pfx);
            EXPECT_EQ(std::string_view(out).substr(0, off), std::string(off, 'p'));
            EXPECT_EQ(std::string_view(out).substr(off, alias_in.size()), alias_in);
            EXPECT_EQ(std::string_view(out).substr(pad_off, pfx - pad_off), std::string(pfx - pad_off, '#'));
            EXPECT_EQ(decode_http_content(std::array{c}, std::string_view(out).substr(pfx), {.max_decoded_bytes_ = alias_in.size()}), alias_in);
        }
    }
    for (const bool spare : {false, true}) {
        std::string out = "prefix: payload";
        spare ? out.reserve(2 * out.size() + 1) : out.resize(out.capacity(), '#');
        const auto exp = out + out.substr(8) + std::string(1, '\0');
        http_content_encoder enc(http_content_coding::identity);
        enc.write(std::string_view(out.data() + 8, out.size() - 8 + 1), out);
        enc.finish(out);
        EXPECT_EQ(out, exp);
    }
}

TEST(RuviaHttpPublicApi, brotli_working_set_and_pooled_encoder_lifecycle) {
    // Brotli default & high-quality {10, 11} working-set reservation and bounded budget release.
    constexpr std::size_t budget = 32U * 1024U * 1024U;
    for (const std::optional<int> q : {std::optional<int>{std::nullopt}, std::optional<int>{10}, std::optional<int>{11}}) {
        const auto ws = measure_codec_bytes(http_content_coding::brotli, true, q);
        ASSERT_TRUE(ws > 0U && ws < budget);
        ruvia::http_codec_memory tight(ws - 1);
        EXPECT_THROW((void)http_content_encoder(http_content_coding::brotli, {.memory_ = &tight, .compression_level_ = q}), std::bad_alloc);
        EXPECT_EQ(tight.live_bytes(), 0U);
        if (!q) {
            EXPECT_THROW((void)http_content_encoder(http_content_coding::brotli, {.max_memory_bytes_ = ws - 1}), std::bad_alloc);
        }
        const auto payload = sample_body(q ? 32 * 1024 : 128 * 1024, q ? 11U + static_cast<unsigned>(*q) : 7U);
        for (const std::size_t lim : {budget, ws}) {
            alloc_probe probe;
            ruvia::http_codec_memory mem(lim, probe.callbacks());
            {
                http_content_encoder enc(http_content_coding::brotli, {.memory_ = &mem, .compression_level_ = q});
                EXPECT_EQ(mem.live_bytes(), ws);
                if (!q && lim == ws) {
                    EXPECT_THROW((void)http_content_encoder(http_content_coding::gzip, {.memory_ = &mem}), std::bad_alloc);
                }
                EXPECT_EQ(decoded(http_content_coding::brotli, write_finish(enc, payload), payload.size()), payload);
            }
            EXPECT_TRUE(mem.live_bytes() == 0U && probe.live_ == 0U);
        }
    }
}

TEST(Ruvia, http_content_coding_headers_stack_bounds_and_protocol_errors) {
    using tok_case = std::pair<std::string_view, http_content_coding>;
    for (const auto& [text, exp] : {tok_case{"gzip", http_content_coding::gzip}, tok_case{"x-gzip", http_content_coding::gzip}, tok_case{"X-GZIP", http_content_coding::gzip}, tok_case{"GZIP", http_content_coding::gzip}, tok_case{"  br ", http_content_coding::brotli}, tok_case{"zstd", http_content_coding::zstd}, tok_case{"deflate", http_content_coding::deflate}}) {
        const auto p = parse_http_content_coding(text);
        EXPECT_TRUE(!p.invalid() && !p.unsupported() && p.codings().size() == 1U && p.codings().front() == exp);
    }
    for (const std::string_view v : {"", "identity", "IDENTITY, identity"}) {
        const auto p = parse_http_content_coding(v);
        EXPECT_TRUE(!p.invalid() && !p.unsupported() && p.codings().empty());
    }
    for (const auto& [tok, c] : {tok_case{"identity", http_content_coding::identity}, tok_case{"gzip", http_content_coding::gzip}, tok_case{"deflate", http_content_coding::deflate}, tok_case{"br", http_content_coding::brotli}, tok_case{"zstd", http_content_coding::zstd}}) {
        EXPECT_TRUE(ruvia::http_content_coding_token(c) == tok && ruvia::parse_http_content_coding_token(tok) == c);
    }
    EXPECT_TRUE(ruvia::parse_http_content_coding_token("X-GZIP") == http_content_coding::gzip && ruvia::parse_http_content_coding_token("BR") == http_content_coding::brotli && !ruvia::parse_http_content_coding_token("compress") && !ruvia::parse_http_content_coding_token(""));
    const auto unsup = parse_http_content_coding("compress"), stacked = parse_http_content_coding("gzip, br");
    EXPECT_TRUE(!unsup.invalid() && unsup.unsupported() && stacked.codings().size() == 2U && stacked.codings()[0] == http_content_coding::gzip && stacked.codings()[1] == http_content_coding::brotli);
    for (const std::string_view bad : {"gzip;level=9", "bad coding", "gzip/deflate"}) {
        const auto r = parse_http_content_coding(bad);
        EXPECT_TRUE(!r.unsupported() && r.invalid() && r.invalid()->status() == ruvia::http_status::bad_request);
    }
    const std::array unrelated{ruvia::http_header("Content-Type", "text/plain")};
    const std::array lines{ruvia::http_header("Content-Encoding", "gzip"), ruvia::http_header("Content-Type", "text/plain"), ruvia::http_header("content-encoding", "deflate"), ruvia::http_header("Content-Encoding", "br")};
    const auto missing = ruvia::parse_http_content_coding_headers(unrelated), folded = ruvia::parse_http_content_coding_headers(lines);
    EXPECT_TRUE(missing.codings().empty() && !missing.invalid() && !missing.unsupported() && folded.codings().size() == 3U && folded.codings()[0] == http_content_coding::gzip && folded.codings()[1] == http_content_coding::deflate && folded.codings()[2] == http_content_coding::brotli);
    // Stack depth bounds (identity excluded) and identity decoded limits.
    std::string depth_val("identity");
    for (std::size_t i = 0; i < ruvia::max_content_codings; ++i) {
        depth_val += ", gzip, identity";
    }
    const auto b1 = parse_http_content_coding(depth_val);
    depth_val += ", identity";
    const auto b2 = parse_http_content_coding(depth_val);
    EXPECT_TRUE(b1.codings().size() == ruvia::max_content_codings && b2.codings().size() == ruvia::max_content_codings);
    depth_val += ", gzip";
    for (const std::string_view over : {std::string_view(depth_val), std::string_view("x1, x2, x3, x4, x5, x6, x7, x8, x9"), std::string_view("gzip, gzip, gzip, gzip, gzip, gzip, gzip, gzip, x-custom")}) {
        const auto r = parse_http_content_coding(over);
        EXPECT_TRUE(!r.invalid() && r.unsupported() && r.unsupported()->depth_exceeded() && r.codings().empty());
    }
    const auto bad_tail = parse_http_content_coding(depth_val + ", bad coding");
    EXPECT_NE(bad_tail.invalid(), nullptr);
    constexpr std::array id_stack{http_content_coding::identity, http_content_coding::identity};
    const auto gz_a = require_encoded(encode_http_content(http_content_coding::gzip, "a", {.max_encoded_bytes_ = 128}));
    EXPECT_EQ(decode_http_content(id_stack, "plain", {.max_decoded_bytes_ = 5}), "plain");
    EXPECT_EQ(decode_http_content(id_stack, "plain", {.max_decoded_bytes_ = 4}), tl::unexpected(http_content_decode_error::decoded_size_exceeded));
    EXPECT_EQ(decode_http_content(std::array{http_content_coding::gzip, http_content_coding::identity}, gz_a, {.max_decoded_bytes_ = 1}), tl::unexpected(http_content_decode_error::decoded_size_exceeded));
    // Protocol error status mapping, memory cap validation, excessive layers, and request body failures.
    constexpr auto bad_c = static_cast<http_content_coding>(255);
    using err_case = std::tuple<std::vector<http_content_coding>, std::string_view, std::size_t, ruvia::http_status_code>;
    for (const auto& [cs, body, cap, status] : {err_case{{http_content_coding::gzip}, "not-gzip", 1024, ruvia::http_status::bad_request}, err_case{{http_content_coding::identity}, "too large", 4, ruvia::http_status::content_too_large}, err_case{{bad_c}, {}, 1024, ruvia::http_status::unsupported_media_type}, err_case{{bad_c, http_content_coding::gzip}, "not-gzip", 1024, ruvia::http_status::unsupported_media_type}, err_case{{bad_c, http_content_coding::identity}, "too large", 4, ruvia::http_status::unsupported_media_type}}) {
        const auto r = decode_http_content(cs, body, {.max_decoded_bytes_ = cap});
        EXPECT_TRUE(!r && ruvia::make_http_protocol_error(r.error(), ruvia::http_coding_field::content_encoding).status() == status);
    }
    ruvia::http_codec_memory exhausted(0);
    EXPECT_EQ(decode_http_content(std::array{bad_c, http_content_coding::gzip}, "x", {.memory_ = &exhausted}), tl::unexpected(http_content_decode_error::unsupported_coding));
    EXPECT_EQ(decode_http_content(std::vector<http_content_coding>(ruvia::max_content_codings + 1, http_content_coding::identity), "ok"), tl::unexpected(http_content_decode_error::unsupported_coding));
    EXPECT_THROW((void)ruvia::http_content_decoder(http_content_coding::gzip, {.max_memory_bytes_ = 0}), std::invalid_argument);
    EXPECT_THROW((void)decode_http_content(std::array{http_content_coding::gzip}, {}, {.max_memory_bytes_ = 0}), std::invalid_argument);
    EXPECT_THROW((void)http_content_encoder(http_content_coding::gzip, {.max_memory_bytes_ = 0}), std::invalid_argument);
    EXPECT_THROW((void)http_content_encoder(http_content_coding::gzip, {.max_memory_bytes_ = 64}), std::bad_alloc);

    const auto too_large = ruvia::http_request_body_size_failure(5, protocol_byte_limit::limited(4));
    ASSERT_TRUE(too_large.has_value());
    const auto err_lg = ruvia::make_http_protocol_error(*too_large), err_inc = ruvia::make_http_protocol_error(ruvia::http_request_body_failure::incomplete);
    EXPECT_TRUE(err_lg.status() == ruvia::http_status::content_too_large && std::string_view(err_lg.what()) == "request body is too large" && !ruvia::http_request_body_addition_failure(2, 2, protocol_byte_limit::limited(4)) && ruvia::http_request_body_addition_failure(2, 3, protocol_byte_limit::limited(4)).has_value() && err_inc.status() == ruvia::http_status::bad_request && std::string_view(err_inc.what()) == "incomplete request body");
}

TEST(Ruvia, http_response_coding_negotiation_and_accept_encoding_rules) {
    // Candidate sets & single-pass vs per-coding scan equivalence.
    for (const auto c : all_codings) {
        auto cands = http_response_coding_candidates::empty();
        cands.include(c);
        const auto sel = select_field(std::string(ruvia::http_content_coding_token(c)) + ";q=1,*;q=0" + (c == http_content_coding::identity ? "" : ",identity;q=0"), cands);
        EXPECT_TRUE(sel.acceptable() && sel.coding() == c);
        for (const auto o : all_codings) {
            EXPECT_TRUE(cands.contains(o) == (o == c) && sel.accepts(o) == (o == c) && http_response_coding_candidates::all().contains(o));
        }
    }
    const auto eq_q = [](const http_accepted_encoding_quality& a, std::string_view h, std::string_view c) {
        http_accepted_encoding_quality b;
        b.update(h, c);
        return a.explicit_quality_ == b.explicit_quality_ && a.wildcard_quality_ == b.wildcard_quality_;
    };
    for (const std::string_view h : {"gzip, br, zstd", "gzip;q=0.5, br;q=0.8, zstd;q=0.3", "*", "*;q=0.1, gzip;q=0.9", "br;q=0, *;q=0.5", "identity, gzip", "  gzip ,  br ", "GZIP, Br, ZSTD", "x-gzip, br", "X-GZIP;q=0.8, gzip;q=0.2, *;q=0.1", "gzip;q=0.2, x-gzip;q=0.8", "", "deflate;q=0.2", "gzip;q=0, gzip;q=0.9", ", gzip, , br,", "gzip;q=1.0, br;q=0.500", R"(gzip;note="a,b";q=0, br;q=0.5)"}) {
        http_response_coding_qualities agg;
        agg.update(h);
        EXPECT_TRUE(eq_q(agg.gzip_, h, "gzip") && eq_q(agg.brotli_, h, "br") && eq_q(agg.zstd_, h, "zstd") && eq_q(agg.identity_, h, "identity")) << h;
    }
    // Ranking table, split lines, empty vs absent headers, available-candidate snapshots, aliases, and RFC 9110 §12.5.3 identity rules.
    using sel_case = std::pair<std::string_view, http_content_coding>;
    for (const auto& [h, e] : {sel_case{"gzip, br, zstd", http_content_coding::brotli}, sel_case{"identity;q=0, gzip;q=0.9, br;q=0.1", http_content_coding::gzip}, sel_case{"identity;q=0, br;q=0, *;q=0.5", http_content_coding::zstd}, sel_case{"gzip;q=0.9", http_content_coding::identity}, sel_case{"*;q=0.5", http_content_coding::identity}, sel_case{"identity;q=0.1, gzip;q=0.5", http_content_coding::gzip}, sel_case{"identity;q=0.1, deflate;q=0.5", http_content_coding::deflate}, sel_case{"identity;q=0.5, gzip;q=0.9, gzip;q=0.1", http_content_coding::gzip}, sel_case{"identity;q=0.5, gzip;q=0.1, gzip;q=0.9", http_content_coding::gzip}, sel_case{"identity;q=0, *;q=0.8, *;q=0.1", http_content_coding::brotli}, sel_case{"identity;q=0.5, gzip;level=9", http_content_coding::identity}, sel_case{"identity;q=0.5, gzip;q =1", http_content_coding::gzip}, sel_case{"identity;q=0.5, gzip;q= 1", http_content_coding::gzip}, sel_case{"identity;q=0.5, gzip \t; \tq=0.8", http_content_coding::gzip}}) {
        const auto s = select_field(h);
        EXPECT_TRUE(s.acceptable() && s.coding() == e) << h;
    }
    http_response_coding_qualities sq;
    sq.update("gzip;q=0.9, *;q=0.8");
    sq.update("gzip;q=0.1, *;q=0.2");
    EXPECT_TRUE(sq.gzip_.explicit_quality_ == 900 && sq.brotli_.wildcard_quality_ == 800 && !select_field("identity;q=0").acceptable() && !select_field("identity;q=0").identity_accepted() && !select_field("*;q=0").acceptable());
    auto gz_only = http_response_coding_candidates::empty(), id_gz = http_response_coding_candidates::identity_only(), br_only = http_response_coding_candidates::empty();
    gz_only.include(http_content_coding::gzip);
    id_gz.include(http_content_coding::gzip);
    br_only.include(http_content_coding::brotli);
    const auto exp_empty = select_field(""), no_hdr = http_response_coding_selection::from_qualities(http_response_coding_qualities{}), id_sel = select_field("br, gzip, identity;q=0", http_response_coding_candidates::identity_only());
    EXPECT_TRUE(exp_empty.acceptable() && exp_empty.coding() == http_content_coding::identity && !exp_empty.accepts(http_content_coding::gzip) && no_hdr.acceptable() && no_hdr.accepts(http_content_coding::gzip) && http_response_coding_selection::from_qualities(http_response_coding_qualities{}, gz_only).coding() == http_content_coding::gzip && !select_field("", gz_only).acceptable() && select_field("br, gzip, identity;q=0", id_gz).coding() == http_content_coding::gzip && !id_sel.acceptable() && id_sel.accepts(http_content_coding::brotli) && id_sel.select(br_only).coding() == http_content_coding::brotli);
    for (const std::string_view c : {"gzip", "x-gzip", "X-GZIP"}) {
        EXPECT_TRUE(ruvia::http_accepts_encoding("x-gzip", c) && ruvia::http_accepts_encoding("GZIP", c) && ruvia::http_accepts_encoding("x-gzip;q=0.8, *;q=0", c) && !ruvia::http_accepts_encoding("x-gzip;q=0, *;q=1", c) && !ruvia::http_accepts_encoding("gzip;q=0, *;q=1", c));
    }
    for (const bool af : {false, true}) {
        const auto a = af ? "x-gzip;q=0.8" : "gzip;q=0.2", b = af ? "gzip;q=0.2" : "X-GZIP;q=0.8";
        http_response_coding_qualities q;
        q.update(a);
        q.update(b);
        EXPECT_EQ(q.gzip_.explicit_quality_, 800);
        for (const std::string_view c : {"gzip", "x-gzip"}) {
            http_accepted_encoding_quality aq;
            aq.update(a, c);
            aq.update(b, c);
            EXPECT_EQ(aq.explicit_quality_, 800);
        }
    }
    using acc_case = std::tuple<std::string_view, std::string_view, bool>;
    for (const auto& [h, c, ok] : {acc_case{"", "identity", true}, acc_case{"", "gzip", false}, acc_case{"gzip", "identity", true}, acc_case{"*;q=0.5", "identity", true}, acc_case{"identity;q=0", "identity", false}, acc_case{"gzip, identity;q=0", "identity", false}, acc_case{"*;q=0", "identity", false}, acc_case{"gzip, *;q=0", "identity", false}, acc_case{"gzip, *;q=0, identity;q=0.5", "identity", true}, acc_case{"identity;q=0.1", "identity", true}, acc_case{"*;;q=1", "extension", false}, acc_case{"extension;q=0.8;", "extension", false}, acc_case{"extension;q=0.8", "extension", true}}) {
        EXPECT_EQ(ruvia::http_accepts_encoding(h, c), ok) << h;
    }
    http_accepted_encoding_quality id_q;
    id_q.update("gzip", "identity");
    EXPECT_TRUE(id_q.accepts(true) && !id_q.accepts(false));
    for (const std::string_view bad : {"gzip;", "gzip;;q=1", "gzip;q=1;", "gzip; ;q=1;"}) {
        http_response_coding_qualities q;
        q.update("identity;q=0.5");
        q.update(bad);
        const auto s = http_response_coding_selection::from_qualities(q);
        EXPECT_TRUE(!ruvia::http_accepts_encoding(bad, "gzip") && s.acceptable() && s.coding() == http_content_coding::identity && !s.accepts(http_content_coding::gzip));
    }

    // Quality values, media ranges, Cache-Control no-transform, and media-type compressibility.
    EXPECT_TRUE(ruvia::parse_http_quality_value("0") == 0 && ruvia::parse_http_quality_value("0.") == 0 && ruvia::parse_http_quality_value("0.125") == 125 && ruvia::parse_http_quality_value("1.000") == 1000);
    for (const auto bad : {" 0.5", "0.5 ", ".5", "1.001", "0.1234", "-1", "\"0.5\""}) {
        EXPECT_FALSE(ruvia::parse_http_quality_value(bad));
    }
    const auto wc = ruvia::parse_http_media_range("*/*;q=0.25"), ty = ruvia::parse_http_media_range("Text/*;charset=utf-8;q=0");
    EXPECT_TRUE(wc && ty && wc->type_ == "*" && wc->subtype_ == "*" && wc->quality_ == 250 && ty->type_ == "Text" && ty->subtype_ == "*" && ty->quality_ == 0 && ty->parameter_count_ == 1U && !ruvia::parse_http_media_range("*/json") && !ruvia::parse_http_media_range("text/*;q=bad") && !ruvia::parse_http_media_range("text/*;q=0.5;q=1"));
    EXPECT_TRUE(!ruvia::has_http_cache_no_transform("public, ext=\"a, no-transform, b\", max-age=60") && ruvia::has_http_cache_no_transform("public, ext=\"a, b\", no-transform, max-age=60") && ruvia::is_http_media_type_compressible("text/html; charset=utf-8") && ruvia::is_http_media_type_compressible("application/problem+json") && ruvia::is_http_media_type_compressible("application/wasm") && !ruvia::is_http_media_type_compressible("application/zip") && !ruvia::is_http_media_type_compressible("image/png"));
}

TEST(RuviaHttpPublicApi, response_custom_codings_validators_vary_and_http1_roundtrips) {
    using status = ruvia::http_response_content_coding_status;
    const auto conn = ruvia::plan_http1_request_connection(ruvia::http_protocol_version::http11);
    struct owned_req final {
        std::unique_ptr<std::string> wire_;
        http1_request_message msg_;
        [[nodiscard]] const http1_request_message& msg() const noexcept {
            return msg_;
        }
    };
    const auto get_req = [](std::string_view hdrs, std::string_view method = "GET") {
        auto wire = std::make_unique<std::string>(std::string(method) + " / HTTP/1.1\r\nHost: example.test\r\n" + std::string(hdrs) + "\r\n");
        auto msg = parse_http1_request_message(*wire);
        return owned_req{std::move(wire), std::move(msg)};
    };

    // Custom coding negotiation: missing vs empty, multi-line override, duplicate stack, > decoder depth.
    const auto missing = get_req(""), empty = get_req("Accept-Encoding:\r\n"), multi = get_req("Accept-Encoding: *;q=0.8, custom;q=0, gzip\r\nAccept-Encoding: CUSTOM;q=0.4, unrelated;note=\"a, compress;q=1, tail\", x-compress;q=0, *;q=0\r\n");
    const auto sreq = get_req("Accept-Encoding: gzip, custom, other, br;q=0\r\n"), dreq = get_req("Accept-Encoding: *, first, FIRST, second;q=0.2\r\nAccept-Encoding: ninth;q=0\r\n");
    const auto msel = ruvia::http_response_coding_selection_for(multi.msg().state_.request());
    ruvia::http_response cresp, sresp, dresp, hresp;
    cresp.header("Content-Encoding", "custom");
    EXPECT_TRUE(ruvia::http_accepts_encoding(missing.msg().state_.request(), "custom") && !ruvia::http_accepts_encoding(empty.msg().state_.request(), "custom") && ruvia::http_accepts_encoding(empty.msg().state_.request(), "identity") && eval_ce(missing.msg(), cresp) == status::accepted && eval_ce(empty.msg(), cresp) == status::not_acceptable && msel.accepts("CuStOm", multi.msg().state_.request()) && msel.accepts("another", multi.msg().state_.request()) && !msel.accepts("compress", multi.msg().state_.request()));
    cresp.header("Content-Encoding", "gzip, CUSTOM, another");
    EXPECT_EQ(eval_ce(multi.msg(), cresp), status::accepted);
    EXPECT_THROW(cresp.header("Content-Encoding", "compress, X-COMPRESS", ruvia::http_response_header_mode::append), std::invalid_argument);
    EXPECT_EQ(eval_ce(multi.msg(), cresp), status::accepted);
    cresp.header("Content-Encoding", "compress, COMPRESS", ruvia::http_response_header_mode::append);
    EXPECT_TRUE(eval_ce(multi.msg(), cresp) == status::not_acceptable && eval_ce(sreq.msg(), sresp) == status::absent);
    sresp.header("Content-Encoding", "gzip, CUSTOM, other, custom");
    EXPECT_EQ(eval_ce(sreq.msg(), sresp), status::accepted);
    sresp.header("Content-Encoding", "br", ruvia::http_response_header_mode::append);
    EXPECT_EQ(eval_ce(sreq.msg(), sresp), status::not_acceptable);
    EXPECT_THROW(sresp.header("Content-Encoding", "gzip;param=value"), std::invalid_argument);
    dresp.header("Content-Encoding", "first, second, third, fourth, fifth, sixth, seventh, eighth, ninth");
    EXPECT_EQ(eval_ce(dreq.msg(), dresp), status::not_acceptable);
    dresp.header("Content-Encoding", "first, second, third, fourth, fifth, sixth, seventh, eighth, tenth");
    EXPECT_EQ(eval_ce(dreq.msg(), dresp), status::accepted);

    const auto coded_only = get_req("Accept-Encoding: gzip, custom, identity;q=0\r\n");
    ruvia::http_response mixed;
    EXPECT_THROW(mixed.header("Content-Encoding", "Identity"), std::invalid_argument);
    mixed.header("Content-Encoding", "");
    EXPECT_EQ(eval_ce(coded_only.msg(), mixed), status::not_acceptable);
    mixed.header("Content-Encoding", "gzip, custom");
    EXPECT_THROW(mixed.header("Content-Encoding", "gzip, IDENTITY"), std::invalid_argument);
    EXPECT_EQ(eval_ce(coded_only.msg(), mixed), status::accepted);
    EXPECT_EQ(eval_ce(empty.msg(), mixed), status::not_acceptable);

    // Mixed custom+known HEAD response preserves application order and negotiates every coding.
    hresp.header("Content-Encoding", "exi, Example+Delta");
    hresp.header("Content-Type", "application/xml");
    hresp.header("content-encoding", "gzip", ruvia::http_response_header_mode::append);
    for (const auto& [fields, exp] : {std::pair{std::string_view{"Accept-Encoding: gzip, exi\r\naccept-encoding: *;q=0.250\r\n"}, status::accepted}, std::pair{std::string_view{"Accept-Encoding: *;q=0.25, exi, example+delta\r\naccept-encoding: GZIP;q=0.\r\n"}, status::not_acceptable}, std::pair{std::string_view{"Accept-Encoding: gzip, exi, *;q=0.25\r\naccept-encoding: EXAMPLE+DELTA;q=0.000\r\n"}, status::not_acceptable}, std::pair{std::string_view{"Accept-Encoding: *;q=0., Example+Delta \t; \tQ=0.001\r\naccept-encoding: gzip;Q=1., EXI\r\n"}, status::accepted}, std::pair{std::string_view{"Accept-Encoding: *;q=0., gzip\r\naccept-encoding: EXI\r\n"}, status::not_acceptable}}) {
        const auto head_req = get_req(fields, "HEAD");
        EXPECT_EQ(eval_ce(head_req.msg(), hresp), exp);
    }
    const auto hwire = serialize_head(ruvia::http_known_method::head, hresp, conn);
    const auto hrecv = parse_wire("HEAD", hwire);
    const auto* hp = hrecv.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_NE(hp, nullptr);
    constexpr std::array<std::string_view, 3> order{"exi", "example+delta", "gzip"};
    std::size_t idx = 0;
    for (const auto& f : hp->head().headers()) {
        if (ruvia::http_ascii_equals_ignore_case(f.name(), "Content-Encoding")) {
            ruvia::http_visit_comma_separated_quoted_field_items(f.value(), [&](std::string_view c) {
                EXPECT_TRUE(idx < order.size() && ruvia::http_ascii_equals_ignore_case(c, order[idx++]));
                return true;
            });
        }
    }
    const auto hplan = ruvia::parse_http_content_coding_headers(hp->head().headers());
    EXPECT_TRUE(idx == order.size() && hplan.unsupported() && !hplan.invalid());

    // Weighted HTTP/1 response weakens ETag, strips Accept-Ranges, and decodes deflate body.
    const auto rmsg = get_req("Accept-Encoding: gzip;q=0.73, br;q=0.9\r\naccept-encoding: zstd;q=0.729, identity;q=0.2, DeFlAtE;q=0.731\r\n");
    auto cands = http_response_coding_candidates::identity_only();
    cands.include(http_content_coding::gzip).include(http_content_coding::zstd).include(http_content_coding::deflate);
    const auto wsel = ruvia::http_response_coding_selection_for(rmsg.msg().state_.request()).select(cands);
    ASSERT_TRUE(wsel.acceptable() && wsel.coding() == http_content_coding::deflate);
    constexpr std::string_view notes = "Release notes for today.\nRelease notes for today.\nRelease notes for today.\n";
    auto coded = require_encoded(encode_http_content(wsel.coding(), notes, {.max_encoded_bytes_ = 256}));
    const auto clen = coded.size();
    ruvia::http_response wresp;
    for (const auto& [k, v] : {std::pair{"Content-Type", "text/plain; charset=utf-8"}, std::pair{"ETag", R"("notes-v1")"}, std::pair{"Accept-Ranges", "bytes"}}) {
        wresp.header(k, v);
    }
    wresp.header("Content-Length", std::to_string(notes.size()));
    wresp.body(notes);
    wresp.replace_body_with_content_encoding(std::move(coded), ruvia::http_content_coding_token(wsel.coding()));
    const std::string wwire = serialize_head(ruvia::http_known_method::get, wresp, rmsg.msg().state_.connection_plan()) + std::string(wresp.body());
    const auto wrecv = parse_wire("GET", wwire);
    const auto* wp = wrecv.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_NE(wp, nullptr);
    EXPECT_TRUE(wp->head().header("Content-Encoding") == "deflate" && wp->head().content_length() == clen && wp->head().header("ETag") == R"(W/"notes-v1")" && !wp->head().header("Accept-Ranges") && decoded(http_content_coding::deflate, std::string_view(wwire).substr(wrecv.consumed_bytes()), notes.size()) == notes);

    // Validator weakening, Vary folding, RFC 9111 §4.1 wildcard matching, and HTTP/1 POST request body decodes.
    constexpr std::string_view vplain = "Hello World!\nHello World!\nHello World!\nHello World!\nHello World!\n";
    const auto gz = gzip_compress(vplain);
    using vary_case = std::tuple<std::string_view, std::string_view, std::string_view, std::string_view, std::string_view, bool>;
    constexpr std::array id_req{ruvia::http_header_view{"Accept-Encoding", "identity"}}, gz_req{ruvia::http_header_view{"Accept-Encoding", "gzip"}};
    for (const auto& [etag, gz_etag, v1, v2, exp, wc] : {vary_case{R"("Page,42")", R"(W/"Page,42")", "Accept-Language, Origin", "User-Agent", "Accept-Language, Origin, User-Agent, Accept-Encoding", false}, vary_case{R"(W/"Page,42")", R"(W/"Page,42")", "Accept-Language", "aCcEpT-eNcOdInG, Origin", "Accept-Language, Accept-Encoding, Origin", false}, vary_case{R"("Page,42")", R"(W/"Page,42")", "*", {}, "*", true}, vary_case{R"(W/"Page,42")", R"(W/"Page,42")", "Accept-Language", "Origin, *", "*", true}}) {
        for (const auto& req : {id_req, gz_req}) {
            const bool is_gz = req.front().value() == "gzip";
            ruvia::http_response resp;
            resp.header("Content-Type", "text/plain");
            resp.header("ETag", etag);
            resp.header("Vary", v1);
            if (!v2.empty()) {
                resp.header("vary", v2, ruvia::http_response_header_mode::append);
            }
            resp.body(vplain);
            resp.add_vary_token("Accept-Encoding");
            if (is_gz) {
                resp.replace_body_with_content_encoding(std::string(gz), "gzip");
            }
            const auto wire = serialize_head(ruvia::http_known_method::get, resp, conn);
            const auto recv = parse_wire("GET", wire, http1_close_policy::allow_reuse, req);
            const auto* p = recv.get_if<ruvia::http1_parsed_client_response_head>();
            ASSERT_NE(p, nullptr);
            std::string vary_val;
            for (const auto& f : p->head().headers()) {
                if (ruvia::http_ascii_equals_ignore_case(f.name(), "Vary")) {
                    vary_val.append(vary_val.empty() ? "" : ", ").append(f.value());
                }
            }
            const auto vary = ruvia::parse_http_vary(p->head().headers());
            EXPECT_TRUE(p->head().content_length() == (is_gz ? gz.size() : vplain.size()) && p->head().unique_header("ETag").value_ == (is_gz ? gz_etag : etag) && ruvia::http_ascii_equals_ignore_case(vary_val, exp) && ruvia::http_vary_requests_match(vary, req, req) == !wc && !ruvia::http_vary_requests_match(vary, id_req, gz_req));
        }
    }

    const auto decode_post = [](std::string_view hdrs, const std::string& body, std::string_view expected) {
        const std::string post_wire = "POST /notes HTTP/1.1\r\nHost: example.test\r\n" + std::string(hdrs) + "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
        const auto m = parse_http1_request_message(post_wire);
        const auto cc = ruvia::parse_http_request_content_coding(m.state_.request());
        ASSERT_TRUE(m.complete() && !cc.invalid() && !cc.unsupported());
        EXPECT_EQ(decode_http_content(cc.codings(), m.body_, {.max_decoded_bytes_ = decoded_body_limit}), expected);
    };
    decode_post("cOnTeNt-EnCoDiNg: DeFlAtE\r\n", zlib_deflate_compress("Release notes for today.\n"), "Release notes for today.\n");
    constexpr std::string_view utf8_plain = "Caf\xc3\xa9 du matin.\n";
    constexpr auto split = std::string_view("Caf\xc3").size();
    decode_post("Content-Encoding: GZip\r\nContent-Type: text/plain; charset=utf-8\r\ncontent-encoding: Br\r\n", brotli_compress(gzip_compress(utf8_plain.substr(0, split)) + gzip_compress(utf8_plain.substr(split))), utf8_plain);
}

TEST(Ruvia, url_encoding_path_equivalence_and_pair_visitor) {
    using mode = ruvia::url_decode_mode;
    const auto dec_at = [](std::size_t off) {
        std::array<char, 8> b{'a', '%', '2', 'B', '+', '-', '-', '-'};
        return std::pair{ruvia::decode_url_bytes({b.data(), 5}, std::span(b).subspan(off), mode::form), b};
    };
    constexpr auto sh = dec_at(1), ip = dec_at(0), adj = dec_at(5);
    std::array<char, 2> tiny{};
    EXPECT_TRUE(!sh.first && std::string_view(sh.second.data(), 8) == "a%2B+---" && dec_at(1) == sh && ip.first == 3U && std::string_view(ip.second.data(), 3) == "a+ " && dec_at(0) == ip && adj.first == 3U && std::string_view(adj.second.data() + 5, 3) == "a+ " && dec_at(5) == adj && !ruvia::decode_url_bytes("%41%42+", tiny, mode::form) && ruvia::decode_url_bytes("%41%42", tiny, mode::form) == 2U && std::string_view(tiny.data(), 2) == "AB");

    // percent, form, strict_form modes, storage preservation, aliasing, all 256 bytes, component & URI-ref encoding.
    EXPECT_TRUE(url_decode("hello", mode::percent) == "hello" && url_decode("%41%42%43", mode::percent) == "ABC" && url_decode("a%2Fb", mode::percent) == "a/b" && url_decode("%00", mode::percent) == std::string(1, '\0') && url_decode("a+b", mode::percent) == "a+b" && url_decode("100%", mode::form) == "100%" && url_decode("%zz+%41", mode::form) == "%zz A" && url_decode("%4%41", mode::form) == "%4A" && url_decode("a+b%2Bc%00", mode::strict_form) == std::string("a b+c\0", 6) && ruvia::has_url_encoding("a+b", mode::strict_form) && ruvia::has_url_encoding(std::string(80, 'x') + "+", mode::strict_form));
    for (const std::string_view bad : {"%", "%0", "%GG", "a+b%2", "%41+%zz"}) {
        std::string keep("preserve");
        EXPECT_TRUE(!ruvia::decode_url_component(bad, keep, mode::strict_form) && keep == "preserve");
    }
    std::string ebuf, al("a+b%zz");
    ebuf.reserve(64);
    const auto cap = ebuf.capacity();
    const std::string bad_long = std::string(cap, 'a') + "+%zz";
    EXPECT_TRUE(!ruvia::decode_url_component(bad_long, ebuf, mode::strict_form) && ebuf.empty() && ebuf.capacity() == cap && !ruvia::decode_url_component(al, al, mode::strict_form) && al == "a+b%zz");
    al.assign("a+b%2B");
    EXPECT_EQ(ruvia::decode_url_component(al, al, mode::strict_form), "a b+");

    constexpr std::string_view hex = "0123456789aBcDeF", unres = "AZaz09-._~", canon = "/a%20b?x=1#frag";
    std::string all_b, all_pct, exp_comp, st("replace");
    for (unsigned b = 0; b < 256; ++b) {
        all_b.push_back(static_cast<char>(b));
        all_pct.append({'%', hex[b >> 4], hex[b & 15]});
        ruvia::is_uri_unreserved_byte(static_cast<unsigned char>(b)) ? exp_comp.push_back(static_cast<char>(b)) : ruvia::append_percent_byte(exp_comp, static_cast<unsigned char>(b));
    }
    for (const auto m : {mode::percent, mode::form}) {
        EXPECT_EQ(url_decode(all_pct, m), all_b);
        for (const std::string_view sfx : {"%", "%0", "%xz"}) {
            const auto r = url_decode(all_pct + std::string(sfx), m);
            EXPECT_TRUE(m == mode::percent ? !r : (r && *r == all_b + std::string(sfx)));
        }
    }
    EXPECT_TRUE(ruvia::percent_encode_url_component(all_b, st) == exp_comp && url_decode(st, mode::percent) == all_b && ruvia::percent_encode_url_component(unres, st).data() == unres.data() && ruvia::percent_encode_url_component("", st) == "" && ruvia::percent_encode_url_component("/?%20+#", st) == "%2F%3F%2520%2B%23");
    st = "a+b%20/";
    EXPECT_EQ(ruvia::percent_encode_url_component(st, st), "a%2Bb%2520%2F");
    st.clear();
    EXPECT_EQ(ruvia::percent_encode_url_component("a b", st), "a%20b");
    st.reserve(128);
    EXPECT_TRUE(ruvia::percent_encode_url_component("a/b", st) == "a%2Fb" && ruvia::decode_percent_byte("a%2Fb", 1) == std::optional<unsigned char>('/') && !ruvia::decode_percent_byte("abc", std::string_view::npos) && !ruvia::decode_percent_byte("abc", 3) && !ruvia::decode_percent_byte("%2", 0) && !ruvia::decode_percent_byte("%G0", 0) && !ruvia::decode_percent_byte("x20", 0));

    st = "keep";
    EXPECT_TRUE(ruvia::percent_encode_uri_reference(canon, st).data() == canon.data() && st == "keep");
    const auto eref = ruvia::percent_encode_uri_reference("/a b?x=%zz", st);
    EXPECT_TRUE(eref.data() == st.data() && eref == "/a%20b?x=%25zz");
    st = "/c d";
    EXPECT_EQ(ruvia::percent_encode_uri_reference(st, st), "/c%20d");
    const std::string seg(256, 'a');
    st = "/a " + seg + "%2b#frag#" + seg + "%zz";
    EXPECT_TRUE(ruvia::percent_encode_uri_reference(st, st) == "/a%20" + seg + "%2b#frag%23" + seg + "%25zz" && ruvia::is_valid_url_encoding("plain") && ruvia::is_valid_url_encoding("%41%42") && ruvia::is_valid_url_encoding("") && !ruvia::is_valid_url_encoding("%4") && !ruvia::is_valid_url_encoding("%zz"));

    // Zero-copy borrow, bounds safety, and 129x256 binary scan for has_url_encoding.
    std::string bbuf;
    for (const std::string_view v : {"", "plain", "a/b?c=d", "no-plus"}) {
        for (const auto m : {mode::percent, mode::form, mode::strict_form}) {
            const auto d = ruvia::decode_url_component(v, bbuf, m);
            EXPECT_TRUE(!ruvia::has_url_encoding(v, m) && d && d->data() == v.data());
        }
    }
    const std::string guarded = "%+" + std::string(129, 'a') + "+%";
    const auto sl = std::string_view(guarded).substr(2, 129);
    for (const auto m : {mode::percent, mode::form}) {
        EXPECT_TRUE(bbuf.empty() && !ruvia::has_url_encoding(sl, m) && !ruvia::has_url_encoding(sl.substr(0, 0), m) && !ruvia::has_url_encoding(sl.substr(129), m) && ruvia::has_url_encoding(std::string_view("a\0b%00c", 7), m));
    }
    std::string bin(129, 'a');
    for (std::size_t pos = 0; pos < bin.size(); ++pos) {
        for (unsigned b = 0; b < 256; ++b) {
            bin[pos] = static_cast<char>(b);
            EXPECT_TRUE(ruvia::has_url_encoding(bin, mode::percent) == (b == '%') && ruvia::has_url_encoding(bin, mode::form) == (b == '%' || b == '+'));
        }
        bin[pos] = 'a';
    }

    // URI path equivalence/ordering & query pair visiting (skip vs preserve, early stop).
    using pcase = std::tuple<std::string_view, std::string_view, bool>;
    for (const auto& [a, b, eq] : {pcase{"/users/admin", "/users/%61dmin", true}, pcase{"/caf%C3%A9", "/caf%c3%a9", true}, pcase{"/a:b", "/a%3Ab", true}, pcase{"", "", true}, pcase{"/a/b", "/a%2Fb", false}, pcase{"/a%2fb", "/a%2Fb", true}, pcase{"/a+b", "/a%20b", false}, pcase{"/api", "/apix", false}, pcase{"/%zz", "/%zz", false}, pcase{"/%2", "/%2", false}}) {
        EXPECT_EQ(ruvia::uri_paths_equivalent(a, b), eq);
    }
    EXPECT_TRUE(ruvia::compare_uri_paths("%61", "a") == 0 && ruvia::compare_uri_paths("a", "%62") < 0 && ruvia::compare_uri_paths("%62", "a") > 0 && ruvia::compare_uri_paths("ab", "%61") > 0 && ruvia::compare_uri_paths("a", "a%2F") < 0 && ruvia::compare_uri_paths("a/", "a%FF") > 0 && ruvia::compare_uri_paths("a%2F", "a/") < 0);

    using pvec = std::vector<std::pair<std::string_view, std::string_view>>;
    const auto collect = [](std::string_view in, ruvia::url_empty_pair_policy pol = ruvia::url_empty_pair_policy::skip) {
        pvec out;
        EXPECT_TRUE(ruvia::visit_url_encoded_pairs(in, [&](std::string_view k, std::string_view v) {
            out.emplace_back(k, v);
        }, pol));
        return out;
    };
    EXPECT_TRUE(collect("flag&key=a=b%26c&key==&tail") == (pvec{{"flag", ""}, {"key", "a=b%26c"}, {"key", "="}, {"tail", ""}}) && collect("&a=1&&b=2&") == (pvec{{"a", "1"}, {"b", "2"}}) && collect("k=&&=v&&=&&") == (pvec{{"k", ""}, {"", "v"}, {"", ""}}) && collect("").empty());
    EXPECT_TRUE(collect("&a=1&&=x&b=&", ruvia::url_empty_pair_policy::preserve) == (pvec{{"", ""}, {"a", "1"}, {"", ""}, {"", "x"}, {"b", ""}, {"", ""}}) && collect("", ruvia::url_empty_pair_policy::preserve) == (pvec{{"", ""}}) && collect("&&", ruvia::url_empty_pair_policy::preserve) == (pvec{{"", ""}, {"", ""}, {"", ""}}));
    std::size_t vis = 0;
    EXPECT_FALSE(ruvia::visit_url_encoded_pairs("a=1&b=2&c=3", [&](std::string_view, std::string_view) {
        return ++vis < 2;
    }));
    EXPECT_EQ(vis, 2U);
    vis = 0;
    EXPECT_FALSE(ruvia::visit_url_encoded_pairs("&a=1", [&](std::string_view, std::string_view) {
        return ++vis, false;
    }, ruvia::url_empty_pair_policy::preserve));
    EXPECT_EQ(vis, 1U);
}

TEST(Ruvia, incremental_base64_flushes_only_complete_groups_until_finish) {
    using ruvia::base64_charset;
    using ruvia::base64_encoder;
    using ruvia::base64_padding;

    std::string output = "prefix:";
    base64_encoder encoder(output);
    encoder.append("f");
    encoder.append("o");
    EXPECT_EQ(output, "prefix:");
    encoder.append("o");
    EXPECT_EQ(output, "prefix:Zm9v");
    encoder.append("b");
    encoder.finish();
    encoder.finish();
    EXPECT_EQ(output, "prefix:Zm9vYg==");
    EXPECT_THROW(encoder.append("a"), std::logic_error);
    EXPECT_THROW((void)base64_encoder(output, static_cast<base64_charset>(255)), std::invalid_argument);
    EXPECT_THROW((void)base64_encoder(output, base64_charset::standard, static_cast<base64_padding>(255)), std::invalid_argument);
    EXPECT_EQ(output, "prefix:Zm9vYg==");

    constexpr std::string_view bytes("\xfb\xff\0node\n", 8);
    for (const auto charset : {base64_charset::standard, base64_charset::url_safe}) {
        for (const auto padding : {base64_padding::required, base64_padding::forbidden}) {
            for (std::size_t n = 0; n <= bytes.size(); ++n) {
                const auto input = bytes.substr(0, n);
                const auto expected = ruvia::base64_encode(input, charset, padding);
                for (std::size_t i = 0; i <= n; ++i) {
                    for (std::size_t j = i; j <= n; ++j) {
                        std::string text;
                        base64_encoder chunks(text, charset, padding);
                        chunks.append(input.substr(0, i));
                        chunks.append(ruvia::as_bytes(input.substr(i, j - i)));
                        chunks.append(input.substr(j));
                        EXPECT_EQ(text, expected.substr(0, n / 3 * 4));
                        chunks.finish();
                        EXPECT_EQ(text, expected);
                    }
                }
            }
        }
    }
}

TEST(Ruvia, incremental_base64_rebinds_aliased_input_including_the_terminator) {
    for (const std::string_view prefix : {"", "a", "ab"}) {
        for (std::size_t offset = 0; offset < 3; ++offset) {
            std::string output(80, 'x');
            output.resize(output.capacity(), 'x');
            const auto original = output;
            const auto plain = std::string(prefix) + original.substr(offset) + '\0';
            ruvia::base64_encoder encoder(output);
            encoder.append(prefix);
            encoder.append(std::string_view(output.data() + offset, output.size() - offset + 1));
            encoder.finish();
            EXPECT_EQ(output, original + ruvia::base64_encode(plain));
        }
    }
}

TEST(Ruvia, hex_utf8_ascii_number_and_base64_primitives) {
    // Hex nibbles, overlap-safe lower/upper encode & aliased append, and bulk decode.
    EXPECT_TRUE(ruvia::decode_hex_nibble('0') == 0 && ruvia::decode_hex_nibble('a') == 10 && ruvia::decode_hex_nibble('F') == 15 && ruvia::decode_hex_nibble('g') == -1 && ruvia::lower_hex_digit(15) == 'f' && ruvia::upper_hex_digit(15) == 'F');
    const std::string hs = std::string("ab\x01\xff") + "cdef";
    for (std::size_t sz = 0; sz <= hs.size(); ++sz) {
        const auto in = std::string_view(hs).substr(0, sz);
        std::string elo(2 * sz, '\0'), ehi(2 * sz, '\0');
        EXPECT_TRUE(ruvia::encode_lower_hex(std::span<char>(elo), ruvia::as_bytes(in)) == elo && ruvia::encode_upper_hex(std::span<char>(ehi), ruvia::as_bytes(in)) == ehi);
        for (std::size_t off = 16 - 2 * sz; off <= 16 + sz; ++off) {
            std::array<char, 48> buf{};
            in.copy(buf.data() + 16, sz);
            EXPECT_EQ(ruvia::encode_lower_hex(std::span<char>(buf).subspan(off), ruvia::as_bytes(std::string_view(buf.data() + 16, sz))), elo);
            in.copy(buf.data() + 16, sz);
            EXPECT_EQ(ruvia::encode_upper_hex(std::span<char>(buf).subspan(off), ruvia::as_bytes(std::string_view(buf.data() + 16, sz))), ehi);
        }
    }
    std::string whole("\x01\xab"), part(std::string(64, 'z') + "\xff"), term("A"), nul("A"), hi_out(std::string(63, 'x') + "\xff"), hi_term("A");
    for (auto* s : {&whole, &part, &term, &hi_out}) {
        s->shrink_to_fit();
    }
    ruvia::append_lower_hex(whole, ruvia::as_bytes(std::string_view(whole)));
    ruvia::append_lower_hex(part, ruvia::as_bytes(std::string_view(part).substr(63, 2)));
    ruvia::append_lower_hex(term, ruvia::as_bytes(std::string_view(term.data(), 2)));
    nul.resize(nul.capacity(), 'B');
    const auto filled = nul.size();
    ruvia::append_lower_hex(nul, ruvia::as_bytes(std::string_view(nul.data() + filled, 1)));
    ruvia::append_upper_hex(hi_out, ruvia::as_bytes(std::string_view(hi_out).substr(63)));
    ruvia::append_upper_hex(hi_term, ruvia::as_bytes(std::string_view(hi_term.data(), 2)));
    EXPECT_TRUE(whole == std::string("\x01\xab") + "01ab" && std::string_view(part).substr(65) == "7aff" && term == "A4100" && std::string_view(nul).substr(filled - 1) == "B00" && std::string_view(hi_out).substr(64) == "FF" && hi_term == "A4100");

    std::array<std::uint8_t, 4> bytes{};
    EXPECT_TRUE(ruvia::decode_hex("00aBfF19", ruvia::as_mutable_bytes(std::span(bytes))) == 4U && bytes == (std::array<std::uint8_t, 4>{0, 0xAB, 0xFF, 0x19}) && ruvia::decode_hex("", {}) == 0U);
    for (const std::string_view bad : {"0", "000", "0g", "g0", " 0", "00\n0"}) {
        EXPECT_FALSE(ruvia::decode_hex(bad, ruvia::as_mutable_bytes(std::span(bytes))).has_value());
    }
    bytes.fill(0xAA);
    std::array<char, 12> al{'4', '1', '4', '2', '4', '3'};
    const std::string_view ain(al.data(), 6);
    EXPECT_TRUE(!ruvia::decode_hex("0000000000", ruvia::as_mutable_bytes(std::span(bytes))) && bytes[0] == 0xAA && !ruvia::decode_hex(ain, ruvia::as_mutable_bytes(std::span(al).subspan(1))) && al[1] == '1' && ruvia::decode_hex(ain, ruvia::as_mutable_bytes(std::span(al))) == 3U && std::string_view(al.data(), 3) == "ABC" && ruvia::is_lower_hex("0123456789abcdef", 16) && ruvia::is_lower_hex("", 0) && !ruvia::is_lower_hex("ab", 4) && !ruvia::is_lower_hex("AB", 2) && !ruvia::is_lower_hex(std::string_view("a\0", 2), 2));

    // UTF-8 prefix, ASCII case-fold, and decimal/number formatting.
    constexpr std::string_view utf8 = "A\xC2\xA2\xE2\x82\xAC\xF0\x90\x8D\x88Z";
    constexpr std::array<std::size_t, 12> lens{0, 1, 1, 3, 3, 3, 6, 6, 6, 6, 10, 11};
    for (std::size_t lim = 0; lim < lens.size(); ++lim) {
        EXPECT_TRUE(ruvia::utf8_prefix(utf8, lim).data() == utf8.data() && ruvia::utf8_prefix(utf8, lim) == utf8.substr(0, lens[lim]));
    }
    EXPECT_TRUE(ruvia::utf8_prefix(utf8, (std::numeric_limits<std::size_t>::max)()) == utf8 && ruvia::utf8_prefix("", 10) == "" && ruvia::utf8_prefix(std::string_view("A\0B", 3), 3) == std::string_view("A\0B", 3));
    for (const std::string_view inv : {"\x80", "\xC0\xAF", "\xC2", "\xE0\x80\x80", "\xED\xA0\x80", "\xF0\x80\x80\x80", "\xF4\x90\x80\x80", "\xF5\x80\x80\x80", "\xE2\x82"}) {
        const std::string t = "ok" + std::string(inv) + "tail";
        EXPECT_TRUE(ruvia::utf8_prefix(t, t.size()) == "ok" && ruvia::utf8_prefix(inv, inv.size()) == "");
    }
    EXPECT_TRUE(ruvia::http_ascii_equals_ignore_case("Text/HTML", "text/html") && ruvia::http_ascii_equals_ignore_case("", "") && ruvia::http_ascii_equals_ignore_case("\xC3\xA9", "\xC3\xA9") && !ruvia::http_ascii_equals_ignore_case("abc", "abcd") && !ruvia::http_ascii_equals_ignore_case("abc", "abd") && !ruvia::http_ascii_equals_ignore_case("[", "{") && !ruvia::http_ascii_equals_ignore_case("@", "`") && !ruvia::http_ascii_equals_ignore_case("\xC3\xA9", "\xC3\x89") && ruvia::decimal_size(0) == 1U && ruvia::decimal_size(999) == 3U && ruvia::decimal_size((std::numeric_limits<std::uint64_t>::max)()) == 20U);
    std::string num, dmin, dmax;
    ruvia::append_number(num, std::int64_t{-42}, "f");
    ruvia::append_number(num, std::uint64_t{123}, "f");
    ruvia::append_finite_number(num, 1.5, "nf", "f");
    EXPECT_THROW(ruvia::append_finite_number(num, std::numeric_limits<double>::infinity(), "nf", "f"), std::invalid_argument);
    ruvia::append_decimal(dmin, (std::numeric_limits<std::int64_t>::min)());
    ruvia::append_decimal(dmax, (std::numeric_limits<std::int64_t>::max)());
    EXPECT_TRUE(num == "-421231.5" && dmin == "-9223372036854775808" && dmax == "9223372036854775807");

    // Base64 standard vectors, overlap-safe encode, size boundaries, alphabets, decode overlap, and encode-only options.
    for (const auto& [in, exp] : {std::pair{std::string_view{""}, std::string_view{""}}, std::pair{std::string_view{"f"}, std::string_view{"Zg=="}}, std::pair{std::string_view{"fo"}, std::string_view{"Zm8="}}, std::pair{std::string_view{"foo"}, std::string_view{"Zm9v"}}, std::pair{std::string_view{"foobar"}, std::string_view{"Zm9vYmFy"}}, std::pair{std::string_view{"\xfb\xff"}, std::string_view{"+/8="}}}) {
        EXPECT_EQ(encode_base64(in), exp);
    }
    constexpr std::string_view bt = "abcdefghij";
    for (const auto pad : {ruvia::base64_padding::required, ruvia::base64_padding::forbidden}) {
        for (std::size_t sz = 0; sz <= bt.size(); ++sz) {
            const auto in = bt.substr(0, sz);
            const auto exp_s = encode_base64(in, pad);
            for (auto off = 16 - exp_s.size(); off <= 16 + sz; ++off) {
                std::array<char, 48> buf{};
                in.copy(buf.data() + 16, sz);
                EXPECT_EQ(ruvia::base64_encode(std::span<char>(buf).subspan(off), ruvia::as_bytes(std::string_view(buf.data() + 16, sz)), ruvia::base64_charset::standard, pad), exp_s);
            }
        }
    }
    constexpr auto max_sz = (std::numeric_limits<std::size_t>::max)(), groups = max_sz / 4;
    EXPECT_TRUE(ruvia::base64_encoded_size(4) == 8U && ruvia::base64_encoded_size(3 * groups - 2) == groups * 4 && ruvia::base64_encoded_size(3 * groups - 1) == groups * 4 && ruvia::base64_encoded_size(3 * groups) == groups * 4 && ruvia::base64_encoded_size(3 * groups + 1, ruvia::base64_padding::forbidden) == max_sz - 1 && ruvia::base64_encoded_size(3 * groups + 2, ruvia::base64_padding::forbidden) == max_sz);
    for (const auto sz : {3 * groups + 1, max_sz - 1, max_sz}) {
        EXPECT_THROW((void)ruvia::base64_encoded_size(sz), std::length_error);
    }
    EXPECT_THROW((void)ruvia::base64_encoded_size(3 * groups + 3, ruvia::base64_padding::forbidden), std::length_error);

    for (std::size_t i = 0; i < ruvia::base64_alphabet.size(); ++i) {
        EXPECT_TRUE(ruvia::base64_decode_char(ruvia::base64_alphabet[i]) == static_cast<int>(i) && ruvia::base64_url_decode_char(ruvia::base64_url_alphabet[i]) == static_cast<int>(i));
    }
    constexpr auto std_cs = ruvia::base64_decode_charset::standard, both = ruvia::base64_decode_charset::both;
    constexpr auto req = ruvia::base64_decode_padding::required, opt = ruvia::base64_decode_padding::optional;
    for (const auto padding : {req, opt}) {
        std::array<char, 4> padded{'Z', 'g', '=', '='};
        const std::string_view encoded(padded.data(), padded.size());
        for (const auto offset : {2U, 3U}) {
            EXPECT_FALSE(ruvia::base64_decode(encoded, ruvia::as_mutable_bytes(std::span(padded).subspan(offset)), std_cs, padding));
            EXPECT_EQ(encoded, "Zg==");
        }
    }
    std::array<char, 16> sh{'Q', 'U', 'J', 'D', 'R', 'E', 'V', 'G'}, ip{'Q', 'U', 'J', 'D', 'R', 'E', 'V', 'G'}, af{'Q', 'U', 'J', 'D', 'R', 'E', 'V', 'G'};
    EXPECT_TRUE(ruvia::base64_decode_char('=') == -1 && ruvia::base64_decode_char('-') == -1 && ruvia::base64_url_decode_char('+') == -1 && ruvia::base64_url_decode_char('/') == -1 && ruvia::base64_url_decode_char('=') == -1 && !ruvia::base64_decode(std::string_view(sh.data(), 8), ruvia::as_mutable_bytes(std::span(sh).subspan(4, 6)), std_cs, req) && std::string_view(sh.data(), 8) == "QUJDREVG" && ruvia::base64_decode(std::string_view(ip.data(), 8), ruvia::as_mutable_bytes(std::span(ip).first(8)), std_cs, req) == 6U && std::string_view(ip.data(), 6) == "ABCDEF" && ruvia::base64_decode(std::string_view(af.data(), 8), ruvia::as_mutable_bytes(std::span(af).subspan(8, 8)), std_cs, req) == 6U && std::string_view(af.data() + 8, 6) == "ABCDEF");

    std::array<std::uint8_t, 8> out{};
    const auto ob = ruvia::as_mutable_bytes(std::span(out));
    for (const std::string_view s : {"+/8=", "-_8=", "+_8=", "-/8=", "+/8", "-_8", "+_8", "-/8"}) {
        EXPECT_TRUE(ruvia::base64_decode(s, ob, both, opt) == 2U && out[0] == 0xFB && out[1] == 0xFF);
    }
    for (const std::string_view s : {"", "Zg", "Zg==", "Zm8", "Zm8=", "Zm9v"}) {
        EXPECT_TRUE(ruvia::base64_decode(s, ob, both, opt).has_value());
    }
    for (const std::string_view bad : {"Z", "Zg=", "Zg===", "Zg==x", "=Zg=", "Zm=8", "Zh", "Zh==", "Zm9", "Zm9=", "Zg\n", "Zg== ", "====", "A==="}) {
        EXPECT_FALSE(ruvia::base64_decode(bad, ob, both, opt).has_value());
    }
    EXPECT_TRUE(!ruvia::base64_decode("Zg", {}, both, opt) && !ruvia::base64_decode("-_8=", ob, std_cs, opt) && !ruvia::base64_decode("+/8=", ob, ruvia::base64_decode_charset::url_safe, opt) && !ruvia::base64_decode("Zg", ob, both, req) && !ruvia::base64_decode("Zg==", ob, both, ruvia::base64_decode_padding::forbidden));
    std::array<char, 4> keep{'k', 'e', 'e', 'p'};
    const std::array<std::byte, 1> one{std::byte{'f'}};
    EXPECT_THROW((void)ruvia::base64_encode(keep, one, static_cast<ruvia::base64_charset>(2)), std::invalid_argument);
    EXPECT_THROW((void)ruvia::base64_encode(keep, one, ruvia::base64_charset::standard, static_cast<ruvia::base64_padding>(2)), std::invalid_argument);
    EXPECT_THROW((void)ruvia::base64_encoded_size(0, static_cast<ruvia::base64_padding>(2)), std::invalid_argument);
    EXPECT_EQ(std::string_view(keep.data(), 4), "keep");
}

}  // namespace content_coding_tests
