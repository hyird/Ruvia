#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include "content_decoding_fixture.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http1_client_response.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http1_message_body.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_cache.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"

namespace {

using ruvia::http1_framing_kind;
using ruvia::http1_message_framing;
using ruvia::http1_response_head_plan;
using ruvia::http_header_view;
using ruvia::http_interim_response_head;
using ruvia::http_known_method;
using ruvia::http_multiplexed_frames;
using ruvia::http_protocol_version;
using ruvia::http_response;
using ruvia::http_response_head_error;
using ruvia::http_response_header_mode;
using ruvia::http_response_header_transfer;
using ruvia::http_response_stream_framing;
using ruvia::http_response_trailer_intent;
namespace http_status = ruvia::http_status;

ruvia::http1_request_connection_plan conn_plan(http_protocol_version ver) {
    return ruvia::plan_http1_request_connection(ver);
}
std::string emit_head(const http_response& r, const http1_response_head_plan& p, std::optional<std::time_t> date = std::nullopt) {
    ruvia::http_response_head_buffer buf;
    if (!ruvia::append_http1_response_head(r, buf, p, date)) {
        throw std::invalid_argument("HTTP/1 response head rejected");
    }
    return std::string(buf.view());
}
std::string emit_buffered(http_response& r, http_known_method m = http_known_method::get, http_protocol_version v = http_protocol_version::http11, std::optional<std::time_t> date = std::nullopt) {
    return emit_head(r, ruvia::plan_http1_buffered_response_head(ruvia::plan_buffered_http_response_write(m, r), conn_plan(v)), date);
}
std::string emit_stream(http_response& r, http1_message_framing f, http_known_method m = http_known_method::get, http_protocol_version v = http_protocol_version::http11) {
    const auto connection = f.kind() == http1_framing_kind::close_delimited ? conn_plan(v).require_close() : conn_plan(v);
    return emit_head(r, ruvia::plan_http1_response_stream_head(ruvia::plan_http_response_body(m, r.status()), connection, f));
}
std::size_t count_sub(std::string_view hay, std::string_view needle) {
    std::size_t n = 0;
    for (auto pos = hay.find(needle); pos != std::string_view::npos; pos = hay.find(needle, pos + needle.size())) {
        ++n;
    }
    return n;
}
ruvia::prepared_http1_response_stream prepare_stream(std::string_view req, http_response resp, http_response_trailer_intent tr = http_response_trailer_intent::none) {
    ruvia::http1_server_request_parser p;
    if (!p.parse(req).holds<ruvia::decode_complete>()) {
        throw std::logic_error("parse failed");
    }
    auto prep = ruvia::prepare_http1_response_stream_head(std::move(resp), ruvia::plan_http1_response_stream(p, ruvia::http1_close_policy::allow_reuse, ruvia::http1_request_body_consumption::complete), tr);
    if (!prep) {
        throw std::logic_error("prepare failed");
    }
    return std::move(*prep);
}
constexpr std::uint32_t mbit(http_known_method m) {
    return ruvia::http_known_method_bit(m);
}
std::string upgrade_head(const http_response& resp, std::string_view req_wire) {
    const auto parsed = ruvia::test::parse_http1_request_message(req_wire);
    EXPECT_TRUE(parsed.complete()) << req_wire;
    const auto upgrade = ruvia::prepare_http1_upgrade_response_head(resp, parsed.state_.request());
    if (!upgrade) {
        return {};
    }
    EXPECT_EQ(upgrade->status(), http_status::switching_protocols);
    ruvia::http_response_head_buffer head;
    return ruvia::append_http1_response_head(*upgrade, head) ? std::string(head.view()) : std::string{};
}
bool interim_rejects_untouched(std::span<const http_header_view> fields, char sentinel) {
    std::array<char, 64> buf;
    buf.fill(sentinel);
    const auto res = ruvia::prepare_http1_interim_response_head(http_interim_response_head(http_status::early_hints, fields), buf);
    return std::holds_alternative<http_response_head_error>(res) && std::ranges::all_of(buf, [sentinel](char c) {
        return c == sentinel;
    });
}

struct message_with_copied_headers final {
    std::vector<ruvia::http_header> headers() const;
};
template <typename T>
concept both_lookups_ok = requires(T&& s) { ruvia::find_unique_http_header(std::forward<T>(s), "X-Test"); ruvia::find_first_http_header(std::forward<T>(s), "X-Test"); };
template <typename T>
concept neither_lookup_ok = !requires(T&& s) { ruvia::find_unique_http_header(std::forward<T>(s), "X-Test"); } && !requires(T&& s) { ruvia::find_first_http_header(std::forward<T>(s), "X-Test"); };
template <typename T>
concept body_ops_ok = requires(T&& d) { std::forward<T>(d).decode(std::string_view{}, std::span<char>{}); std::forward<T>(d).finish_input(std::string_view{}, std::span<char>{}); };
template <typename T>
concept arg_span_ok = requires(T&& l) { std::forward<T>(l).span(); };

static_assert(std::is_constructible_v<ruvia::borrowed_http_headers, std::vector<http_header_view>&> && std::is_constructible_v<ruvia::borrowed_http_headers, const std::vector<http_header_view>&> && std::is_constructible_v<ruvia::borrowed_http_headers, const std::array<http_header_view, 1>&> && !std::is_constructible_v<ruvia::borrowed_http_headers, std::vector<http_header_view>> && !std::is_constructible_v<ruvia::borrowed_http_headers, std::array<http_header_view, 1>> && !std::is_constructible_v<ruvia::borrowed_http_headers, std::initializer_list<http_header_view>>);
static_assert(std::is_constructible_v<http_interim_response_head, ruvia::http_status_code, const std::vector<http_header_view>&> && !std::is_constructible_v<http_interim_response_head, ruvia::http_status_code, std::vector<http_header_view>> && !std::is_constructible_v<http_interim_response_head, ruvia::http_status_code, std::array<http_header_view, 1>> && arg_span_ok<ruvia::argument_list<http_header_view>&> && !arg_span_ok<ruvia::argument_list<http_header_view>>);
static_assert(both_lookups_ok<std::vector<ruvia::http_header>&> && both_lookups_ok<const std::vector<ruvia::http_header>&> && both_lookups_ok<std::span<const ruvia::http_header>> && both_lookups_ok<std::span<const http_header_view>> && both_lookups_ok<ruvia::http_header_range_view> && both_lookups_ok<ruvia::borrowed_http_headers> && both_lookups_ok<ruvia::borrowed_span<ruvia::http_header>> && both_lookups_ok<http_interim_response_head> && both_lookups_ok<http_response&> && both_lookups_ok<const http_response&> && both_lookups_ok<ruvia::http_request&> && both_lookups_ok<const ruvia::http_request&> && both_lookups_ok<ruvia::http_client_response_head&> && both_lookups_ok<const ruvia::http_client_response_head&>);
static_assert(neither_lookup_ok<std::vector<ruvia::http_header>> && neither_lookup_ok<const std::vector<ruvia::http_header>> && neither_lookup_ok<std::array<http_header_view, 1>> && neither_lookup_ok<std::initializer_list<http_header_view>> && neither_lookup_ok<ruvia::argument_list<http_header_view>> && neither_lookup_ok<ruvia::http_request> && neither_lookup_ok<ruvia::http_client_response_head> && neither_lookup_ok<http_response> && neither_lookup_ok<const http_response> && neither_lookup_ok<const message_with_copied_headers&>);
static_assert(std::is_constructible_v<ruvia::http_header_range_view, std::vector<ruvia::http_header>> && std::is_constructible_v<ruvia::http_header_range_view, http_response> && std::is_constructible_v<ruvia::http_header_range_view, http_interim_response_head> && !std::is_constructible_v<ruvia::http_header_range_view, const message_with_copied_headers&> && body_ops_ok<ruvia::http1_body_decoder&> && !body_ops_ok<ruvia::http1_body_decoder>);

}  // namespace

TEST(Ruvia, http1_response_head_buffer_copy_aliasing_commit_and_spill) {
    for (const auto size : {std::size_t{8}, ruvia::response_head_stack_bytes + 1}) {
        const std::string committed(size, 'a');
        ruvia::http_response_head_buffer src;
        src.append(committed);
        auto copy = src;
        src.reset();
        src.append("replacement");
        copy.append("!");
        EXPECT_TRUE(copy.view() == committed + "!" && src.view() == "replacement");
    }
    for (const auto back : {std::size_t{0}, std::size_t{1}, ruvia::response_head_stack_bytes / 8, ruvia::response_head_stack_bytes / 4}) {
        ruvia::http_response_head_buffer buf;
        const auto sz = ruvia::response_head_stack_bytes / 4;
        std::string prefix(sz, 'a'), gen(sz, 'A');
        for (std::size_t i = 0; i < sz; ++i) {
            prefix[i] = static_cast<char>('a' + i % 26);
            gen[i] = static_cast<char>('A' + i % 26);
        }
        buf.append(prefix);
        auto* const cur = buf.stack_cursor(sz);
        ASSERT_NE(cur, nullptr);
        std::memcpy(cur, gen.data(), sz);
        const std::string_view src(cur - back, sz);
        const std::string exp = prefix + std::string(src);
        buf.append(src);
        EXPECT_EQ(buf.view(), exp);
    }

    ruvia::http_response_head_buffer buf, other;
    buf.append("prefix");
    EXPECT_THROW(buf.commit_stack(nullptr), std::invalid_argument);
    EXPECT_THROW(buf.commit_stack(other.stack_cursor(1)), std::invalid_argument);
    const auto rem = ruvia::response_head_stack_bytes - buf.view().size();
    auto* const cur = buf.stack_cursor(rem);
    ASSERT_NE(cur, nullptr);
    std::memset(cur, 's', rem);
    buf.commit_stack(cur + rem);
    EXPECT_EQ(buf.view(), "prefix" + std::string(rem, 's'));
    buf.commit_stack(cur);
    EXPECT_EQ(buf.view(), "prefix");
    buf.commit_stack(cur - 6);
    EXPECT_TRUE(buf.view().empty());
    buf.append("prefix");
    auto* const before_spill = buf.stack_cursor(1);
    ASSERT_NE(before_spill, nullptr);
    before_spill[0] = 'x';
    buf.reserve_additional(ruvia::response_head_stack_bytes);
    EXPECT_THROW(buf.commit_stack(before_spill + 1), std::logic_error);
    buf.append("-retained");
    EXPECT_EQ(buf.view(), "prefix-retained");
    buf.reset();
    auto* const fresh = buf.stack_cursor(1);
    ASSERT_NE(fresh, nullptr);
    fresh[0] = 'y';
    buf.commit_stack(fresh + 1);
    EXPECT_EQ(buf.view(), "y");
}

TEST(Ruvia, http1_response_trailers_preserve_fields_borrowed_from_output) {
    const std::array valid{http_header_view{"ETag", "\"v1\""}, http_header_view{"X-Trace", "trace-1"}};
    const std::array invalid{http_header_view{"Content-Type", "text/plain"}};
    const auto checked = ruvia::validate_http_response_trailers(valid);
    EXPECT_TRUE(!checked.empty() && checked.fields().size() == 2U && ruvia::response_trailer_intent(checked) == http_response_trailer_intent::present);
    EXPECT_THROW((void)ruvia::validate_http_response_trailers(invalid), std::exception);

    for (const std::size_t size : {std::size_t{8}, std::size_t{32}, std::size_t{4096}}) {
        for (const bool reserve_first : {false, true}) {
            std::string output = "X-Tail" + std::string(size, 'v');
            if (reserve_first) {
                output.reserve(output.size() * 4 + 64);
            }
            const std::string prefix(output);
            const std::array<http_header_view, 2> fields{{{std::string_view(output).substr(0, 6), std::string_view(output).substr(6)}, {"X-Again", std::string_view(output).substr(6)}}};
            const auto section = ruvia::validate_http_response_trailers(fields);
            ruvia::append_http1_response_trailers(output, section);
            EXPECT_EQ(output, prefix + "X-Tail: " + std::string(size, 'v') + "\r\nX-Again: " + std::string(size, 'v') + "\r\n");
        }
    }
}

TEST(Ruvia, http1_response_trailers_fit_the_exact_section_budget) {
    constexpr std::string_view name = "X-Tail";
    constexpr auto value_size = ruvia::max_http_header_bytes - name.size() - std::string_view(": \r\n").size() - std::string_view("\r\n").size();
    const std::string value(value_size + 1, 'v');
    const std::array over_budget{http_header_view{name, value}};
    EXPECT_THROW((void)ruvia::validate_http_response_trailers(over_budget), std::invalid_argument);

    const auto exact = std::string_view(value).substr(0, value_size);
    const std::array within_budget{http_header_view{name, exact}};
    const auto section = ruvia::validate_http_response_trailers(within_budget);
    const auto expected_fields = std::string(name) + ": " + std::string(exact) + "\r\n";
    std::string fields, chunk;
    ruvia::append_http1_response_trailers(fields, section);
    ruvia::append_http1_final_chunk(chunk, section);
    EXPECT_TRUE(fields == expected_fields && chunk == "0\r\n" + expected_fields + "\r\n");
}

TEST(Ruvia, http1_partial_response_round_trips_digest_trailers_separately_from_headers) {
    // RFC 9530 Appendix B.3: range SHA-512 header and chunked SHA-256 trailers stay distinct.
    constexpr std::string_view content = "\"world\"}\n", next = "HTTP/1.1 204 No Content\r\n\r\n";
    constexpr std::string_view content_sha512 = "sha-512=:LjiUF7XppOtGZfy5jRBXQiTTfXDN7/vwKQUi130tWGaJG4rTF27+eUIcPxZ9CSqa0SlwONCI3UNKulgXFR5r7w==:";
    constexpr std::string_view content_sha256 = "sha-256=:jjcgBDWNAtbYUXI37CVG3gRuGOAjaaDRGpIUFsdyepQ=:";
    constexpr std::string_view repr_sha256 = "sha-256=:RK/0qy18MlBSVnWgjwz6lZEWjP/lF5HF9bvEF8FabDg=:";
    http_response resp;
    resp.status(http_status::partial_content);
    resp.header("Content-Type", "application/json");
    resp.content_range({.offset_ = 10, .length_ = content.size(), .total_ = 19});
    resp.header("Content-Digest", content_sha512);
    resp.header("Trailer", "Repr-Digest, Content-Digest");
    std::string wire = emit_stream(resp, http1_message_framing::chunked());
    const auto head_size = wire.size();
    const std::array trailers{http_header_view{"Repr-Digest", repr_sha256}, http_header_view{"Content-Digest", content_sha256}};
    ruvia::append_http1_chunk(wire, content);
    ruvia::append_http1_final_chunk(wire, ruvia::validate_http_response_trailers(trailers));
    wire.append(next);

    const std::array req_hdrs{http_header_view{"Range", "bytes=10-18"}, http_header_view{"TE", "trailers"}, http_header_view{"Connection", "TE"}};
    const auto parsed = ruvia::test::parse_wire("GET", wire, ruvia::http1_close_policy::allow_reuse, req_hdrs);
    const auto* acc = parsed.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_TRUE(acc != nullptr && parsed.consumed_bytes() == head_size && acc->plan().framing() != nullptr && acc->plan().framing()->kind() == http1_framing_kind::chunked);
    EXPECT_TRUE(acc->head().status() == http_status::partial_content && acc->head().header("Trailer") == "Repr-Digest, Content-Digest" && acc->head().header("Content-Range") == "bytes 10-18/19");

    ruvia::http1_body_decoder dec(*acc->plan().framing(), {.trailer_message_ = ruvia::http1_trailer_message::response});
    auto avail = std::string_view(wire).substr(head_size);
    const auto body = dec.decode(avail, {});
    ASSERT_TRUE(body.get_if<ruvia::decode_output>() != nullptr && body.get_if<ruvia::decode_output>()->text() == content);
    avail.remove_prefix(body.consumed_bytes());
    const auto end = dec.decode(avail, {});
    const auto* term = end.get_if<ruvia::http1_body_trailers>();
    ASSERT_TRUE(term != nullptr && term->fields().size() == 2U);
    EXPECT_TRUE(term->fields()[0].name() == "repr-digest" && term->fields()[0].value() == repr_sha256 && term->fields()[1].name() == "content-digest" && term->fields()[1].value() == content_sha256 && avail.substr(end.consumed_bytes()) == next && acc->head().header("Content-Digest") == content_sha512 && !acc->head().header("Repr-Digest").has_value());
}

TEST(Ruvia, http1_response_head_rejects_non_empty_trailer_without_chunked_framing) {
    http_response r;
    r.header("Trailer", "ETag");
    EXPECT_THROW((void)emit_buffered(r), std::invalid_argument);
    EXPECT_THROW((void)emit_stream(r, http1_message_framing::close_delimited()), std::invalid_argument);
    EXPECT_THROW((void)emit_stream(r, http1_message_framing::chunked(), http_known_method::head), std::invalid_argument);
    EXPECT_NO_THROW((void)emit_stream(r, http1_message_framing::chunked()));
}

TEST(Ruvia, http1_response_combines_trailer_lines_before_commit) {
    http_response response;
    response.header("Trailer", "");
    EXPECT_NE(emit_buffered(response).find("Trailer: \r\n"), std::string::npos);
    for (const auto& [first, second] : {std::pair{"", "Digest"}, std::pair{"Digest", ""}, std::pair{"", ""}}) {
        response.header("Trailer", first);
        response.header("trailer", second, http_response_header_mode::append);
        EXPECT_THROW((void)emit_stream(response, http1_message_framing::chunked()), std::invalid_argument);
        EXPECT_EQ(ruvia::commit_http1_final_response(response, ruvia::http1_request_connection_plan::http11_close()), tl::unexpected(http_response_head_error::invalid_message));
        EXPECT_FALSE(response.header("Connection"));
    }
    response.header("Trailer", "Digest");
    response.header("Trailer", "X-Sum", http_response_header_mode::append);
    EXPECT_NE(emit_stream(response, http1_message_framing::chunked()).find("Trailer: Digest\r\nTrailer: X-Sum\r\n"), std::string::npos);
}

TEST(Ruvia, http1_request_publishes_digest_trailer_lines_in_received_order) {
    constexpr std::string_view sha256 = "sha-256=:uU0nuZNNPgilLlLX2n2r+sSE7+N6U4DukIj3rOLvzek=:";
    constexpr std::string_view sha512 = "sha-512=:MJ7MSJwS1utMxA9QyQLytNDtd+5RGnx6m808qG1M2G+YndNbxf9JlnDaNCVbRbDP2DDoH2Bdz33FVC6TrpzXbw==:";
    constexpr std::string_view next = "GET / HTTP/1.1\r\nHost: example.test\r\n\r\n";
    const std::string wire = "PUT /item HTTP/1.1\r\nHost: example.test\r\nContent-Type: text/plain\r\nTransfer-Encoding: chunked\r\nTrailer: Content-Digest, Repr-Digest\r\n\r\nb\r\nhello world\r\n0\r\nContent-Digest: " + std::string(sha512) + "\r\nRepr-Digest: " + std::string(sha256) + "\r\ncontent-digest: " + std::string(sha256) + "\r\n\r\n" + std::string(next);

    ruvia::http1_server_request_parser parser;
    const auto parsed = parser.parse(wire);
    ASSERT_TRUE(parsed.holds<ruvia::decode_complete>() && parser.body_plan().framing().kind() == http1_framing_kind::chunked && parser.request().header("Trailer") == "Content-Digest, Repr-Digest");
    ruvia::http1_body_decoder dec(parser.body_plan().framing());
    auto avail = std::string_view(wire).substr(parsed.consumed_bytes());
    const auto body = dec.decode(avail, {});
    ASSERT_TRUE(body.get_if<ruvia::decode_output>() != nullptr && body.get_if<ruvia::decode_output>()->text() == "hello world");
    avail.remove_prefix(body.consumed_bytes());
    // Withhold final LF: trailers must not publish early or consume the next request.
    const auto partial = dec.decode(avail.substr(0, avail.size() - next.size() - 1), {});
    ASSERT_TRUE(partial.holds<ruvia::decode_need_input>());
    avail.remove_prefix(partial.consumed_bytes());
    const auto end = dec.decode(avail, {});
    ASSERT_TRUE(end.holds<ruvia::http1_body_trailers>());
    ruvia::http_request_trailers recv;
    ASSERT_EQ(recv.append_received(dec.extract_trailers()), ruvia::http_request_trailer_status::accepted);
    const auto& f = recv.fields();
    EXPECT_TRUE(f.size() == 3U && f[0].name() == "content-digest" && f[0].value() == sha512 && f[1].name() == "repr-digest" && f[1].value() == sha256 && f[2].name() == "content-digest" && f[2].value() == sha256 && avail.substr(end.consumed_bytes()) == next && !parser.request().header("Content-Digest") && !parser.request().header("Repr-Digest"));
}

TEST(Ruvia, http1_head_responses_preserve_representation_length_semantics) {
    for (const auto ver : {http_protocol_version::http10, http_protocol_version::http11}) {
        http_response r;
        r.mark_head_metadata_only();
        EXPECT_EQ(emit_buffered(r, http_known_method::head, ver).find("Content-Length:"), std::string::npos);
        r.header("Content-Length", "256");
        EXPECT_TRUE(emit_buffered(r, http_known_method::head, ver).find("Content-Length: 256\r\n") != std::string::npos && emit_buffered(r, http_known_method::get, ver).find("Content-Length: 0\r\n") != std::string::npos);
        r.remove_header("Content-Length");
        r.body("");
        EXPECT_NE(emit_buffered(r, http_known_method::head, ver).find("Content-Length: 0\r\n"), std::string::npos);
    }

    http_response meta, mat, coded, empty_file, chunk_meta, chunk_unk;
    meta.header("Content-Length", "1048576");
    mat.body("hello");
    mat.header("Content-Length", "999");
    coded.header("Content-Length", "1024");
    coded.apply_content_encoding("gzip");
    const auto coded_wire = emit_buffered(coded, http_known_method::head);
    EXPECT_TRUE(emit_buffered(meta, http_known_method::head).find("Content-Length: 1048576\r\n") != std::string::npos && emit_buffered(mat, http_known_method::head).find("Content-Length: 5\r\n") != std::string::npos && count_sub(coded_wire, "Content-Length:") == 0U && coded_wire.find("Content-Encoding: gzip\r\n") != std::string::npos);

    empty_file.body("hello");
    empty_file.header("Content-Length", "5");
    empty_file.fixed_representation_body(std::string{});
    empty_file.header("ETag", "\"empty-file\"");
    for (const auto m : {http_known_method::get, http_known_method::head}) {
        const auto w = emit_buffered(empty_file, m);
        EXPECT_TRUE(count_sub(w, "Content-Length:") == 1U && w.find("Content-Length: 0\r\n") != std::string::npos && w.find("ETag: \"empty-file\"\r\n") != std::string::npos);
    }

    auto gzip = ruvia::test::gzip_compress("");
    ASSERT_FALSE(gzip.empty());
    const auto coded_cl = "Content-Length: " + std::to_string(gzip.size()) + "\r\n";
    http_response gzip_empty;
    gzip_empty.body("");
    gzip_empty.replace_body_with_content_encoding(std::move(gzip), "gzip");
    EXPECT_TRUE(ruvia::plan_buffered_http_response_write(http_known_method::get, gzip_empty).send_body() && !ruvia::plan_buffered_http_response_write(http_known_method::head, gzip_empty).send_body());
    for (const auto& w : {emit_buffered(gzip_empty, http_known_method::get), emit_buffered(gzip_empty, http_known_method::head)}) {
        EXPECT_TRUE(count_sub(w, "Content-Length:") == 1U && w.find(coded_cl) != std::string::npos && w.find("Content-Encoding: gzip\r\n") != std::string::npos);
    }
    gzip_empty.mark_head_metadata_only();
    EXPECT_NE(emit_buffered(gzip_empty, http_known_method::head).find(coded_cl), std::string::npos);

    chunk_meta.header("Content-Length", "5");
    chunk_meta.header("Transfer-Encoding", "chunked");
    const auto cmw = emit_stream(chunk_meta, http1_message_framing::chunked(), http_known_method::head);
    const auto cuw = emit_stream(chunk_unk, http1_message_framing::chunked(), http_known_method::head);
    EXPECT_TRUE(cmw.find("Content-Length: 5\r\n") != std::string::npos && cmw.find("Transfer-Encoding:") == std::string::npos && cuw.find("Content-Length:") == std::string::npos && cuw.find("Transfer-Encoding:") == std::string::npos);
}

TEST(Ruvia, response_plans_classify_methods_statuses_snapshots_and_exclusive_framing) {
    using sem = ruvia::http_response_content_semantics;
    for (const auto& [m, st, allows, supp, send, semantics, cl] : std::array<std::tuple<http_known_method, ruvia::http_status_code, bool, bool, bool, sem, std::uint64_t>, 6>{{{http_known_method::get, http_status::ok, true, false, true, sem::with_content, 5}, {http_known_method::head, http_status::ok, true, true, false, sem::without_content, 5}, {http_known_method::get, http_status::no_content, false, true, false, sem::without_content, 0}, {http_known_method::get, http_status::reset_content, false, true, false, sem::with_content, 0}, {http_known_method::connect, http_status::ok, true, true, false, sem::connect_tunnel, 0}, {http_known_method::connect, http_status::bad_request, true, false, true, sem::with_content, 5}}}) {
        http_response r;
        r.status(st);
        r.body("hello");
        const auto wp = ruvia::plan_buffered_http_response_write(m, r);
        EXPECT_TRUE(wp.matches_response(r) && wp.body_plan().status_allows_body() == allows && wp.body_plan().body_suppressed() == supp && wp.body_plan().content_semantics() == semantics && wp.send_body() == send && wp.content_length() == cl);
    }
    const auto info = ruvia::plan_http_response_body(http_known_method::get, ruvia::http_status_code(199)), sw = ruvia::plan_http_response_body(http_known_method::get, http_status::switching_protocols);
    EXPECT_TRUE(info.content_semantics() == sem::informational && info.body_suppressed() && !info.status_allows_body() && sw.content_semantics() == sem::protocol_switch && sw.body_suppressed());

    http_response snap;
    snap.status(http_status::multi_status);
    snap.body("old");
    const auto wp = ruvia::plan_buffered_http_response_write(http_known_method::get, snap);
    const auto hp = ruvia::plan_http1_buffered_response_head(wp, conn_plan(http_protocol_version::http11));
    snap.body("longer");
    EXPECT_FALSE(wp.matches_response(snap));
    EXPECT_THROW((void)emit_head(snap, hp), std::invalid_argument);
    snap.body("old");
    snap.status(http_status::already_reported);
    EXPECT_FALSE(wp.matches_response(snap));
    EXPECT_THROW((void)emit_head(snap, hp), std::invalid_argument);

    for (const auto& [req_wire, exp_ver, want_ka] : std::array<std::tuple<std::string_view, http_protocol_version, bool>, 2>{{{"GET / HTTP/1.0\r\nConnection: keep-alive\r\n\r\n", http_protocol_version::http10, true}, {"GET / HTTP/1.1\r\nHost: x\r\n\r\n", http_protocol_version::http11, false}}}) {
        http_response r;
        r.body("hello");
        const auto cp = ruvia::test::parse_http1_request_message(req_wire).state_.take_parsed_request().connection_plan_;
        if (want_ka) {
            r.header("Connection", "keep-alive");
        }
        const auto rhp = ruvia::plan_http1_buffered_response_head(ruvia::plan_buffered_http_response_write(http_known_method::get, r), cp);
        const auto head = emit_head(r, rhp);
        EXPECT_TRUE(rhp.protocol_version() == exp_ver && rhp.content_source() == ruvia::http1_response_content_source::buffered && rhp.framing().kind() == http1_framing_kind::known_length && rhp.framing().content_length() == 5U && head.starts_with("HTTP/1.1 200 OK\r\n") && (head.find("Connection: keep-alive\r\n") != std::string::npos) == want_ka);
    }
    const auto bp = ruvia::plan_http_response_body(http_known_method::get, http_status::ok);
    const auto chk = ruvia::plan_http1_response_stream_head(bp, conn_plan(http_protocol_version::http11), http1_message_framing::chunked());
    const auto cls = ruvia::plan_http1_response_stream_head(bp, ruvia::http1_request_connection_plan::http11_close(), http1_message_framing::close_delimited());
    EXPECT_TRUE(chk.content_source() == ruvia::http1_response_content_source::streamed && chk.framing().kind() == http1_framing_kind::chunked && cls.content_source() == ruvia::http1_response_content_source::streamed && cls.framing().kind() == http1_framing_kind::close_delimited);
}

TEST(Ruvia, generated_last_modified_is_capped_only_on_the_wire) {
    constexpr auto midnight = "Sun, 01 Jan 2017 00:00:00 GMT";
    constexpr auto leap = "Sat, 31 Dec 2016 23:59:60 GMT";
    http_response response;
    response.header("Last-Modified", midnight);
    const auto clockless = emit_buffered(response);
    EXPECT_NE(clockless.find("Last-Modified: Sun, 01 Jan 2017 00:00:00 GMT\r\n"), std::string::npos);
    const auto earlier = emit_buffered(response, http_known_method::get, http_protocol_version::http11, std::time_t{0});
    EXPECT_NE(earlier.find("Last-Modified: Thu, 01 Jan 1970 00:00:00 GMT\r\n"), std::string::npos);
    EXPECT_EQ(response.header("Last-Modified"), midnight);
    response.header("Date", leap);
    EXPECT_NE(emit_buffered(response).find("Last-Modified: Sat, 31 Dec 2016 23:59:60 GMT\r\n"), std::string::npos);
    response.header("Last-Modified", leap);
    response.header("Date", midnight);
    EXPECT_NE(emit_buffered(response).find("Last-Modified: Sat, 31 Dec 2016 23:59:60 GMT\r\n"), std::string::npos);

    const std::array fields{http_header_view{"Last-Modified", midnight}, http_header_view{"Date", leap}};
    std::array<char, 256> buffer{};
    const auto interim = ruvia::prepare_http1_interim_response_head(http_interim_response_head(http_status::early_hints, fields), buffer);
    const auto* head = std::get_if<ruvia::prepared_http1_interim_response>(&interim);
    ASSERT_NE(head, nullptr);
    EXPECT_NE(head->head().find("Last-Modified: Sat, 31 Dec 2016 23:59:60 GMT\r\n"), std::string_view::npos);

    // An intermediary retains the origin's values, even if they disagree.
    http_response cached;
    cached.header("Last-Modified", midnight);
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(cached, fields));
    EXPECT_NE(emit_buffered(cached).find("Last-Modified: Sun, 01 Jan 2017 00:00:00 GMT\r\n"), std::string::npos);
    cached.header("Last-Modified", midnight);
    EXPECT_NE(emit_buffered(cached).find("Last-Modified: Sat, 31 Dec 2016 23:59:60 GMT\r\n"), std::string::npos);
}

TEST(Ruvia, forwarded_date_caps_local_validators_in_imf_fixdate_only) {
    constexpr auto modified = "Sun, 01 Jan 2017 00:00:00 GMT";
    for (const auto& [date, expected] : {std::pair{"Sun Nov  6 08:49:37 1994", "Sun, 06 Nov 1994 08:49:37 GMT"}, {"Sun, 06 Nov 1994 08:49:37 UTC", "Sun, 06 Nov 1994 08:49:37 GMT"}, {"Sat Dec 31 23:59:60 2016", "Sat, 31 Dec 2016 23:59:60 GMT"}, {"invalid", modified}}) {
        SCOPED_TRACE(date);
        const std::array fields{http_header_view{"Last-Modified", modified}, http_header_view::forward("Date", date)};
        std::array<char, 256> buffer{};
        const auto result = ruvia::prepare_http1_interim_response_head(http_interim_response_head(http_status::early_hints, fields), buffer);
        const auto* interim = std::get_if<ruvia::prepared_http1_interim_response>(&result);
        ASSERT_NE(interim, nullptr);
        const auto suffix = std::string("Last-Modified: ") + expected + "\r\nDate: " + date + "\r\n";
        EXPECT_TRUE(interim->head().ends_with(suffix + "\r\n"));

        http_response response;
        ASSERT_TRUE(ruvia::merge_http_304_response_headers(response, std::span(fields).last(1)));
        response.header("Last-Modified", modified);
        const auto head = emit_buffered(response);
        EXPECT_NE(head.find(std::string("Date: ") + date + "\r\n"), std::string::npos);
        EXPECT_NE(head.find(std::string("Last-Modified: ") + expected + "\r\n"), std::string::npos);
        EXPECT_EQ(response.header("Last-Modified"), modified);
    }
}

TEST(Ruvia, capsule_indications_fail_before_non_success_response_commit) {
    for (const auto indication : {"?1;future=1", "?0"}) {
        const std::array fields{http_header_view{"Capsule-Protocol", indication}};
        EXPECT_TRUE(interim_rejects_untouched(fields, '!'));
        http_response response;
        response.header("Capsule-Protocol", indication);
        response.status(http_status::bad_request);
        EXPECT_EQ(ruvia::commit_http1_final_response(response, ruvia::http1_request_connection_plan::http11_close()), tl::unexpected(http_response_head_error::invalid_message));
        EXPECT_FALSE(response.header("Connection"));
        EXPECT_THROW((void)emit_buffered(response), std::invalid_argument);
        response.remove_header("capsule-protocol");
        EXPECT_TRUE(emit_buffered(response).starts_with("HTTP/1.1 400 "));
    }
    http_response response;
    response.header("Content-Location", "/before");
    EXPECT_THROW(response.header("Content-Location", "/after#fragment"), std::invalid_argument);
    EXPECT_EQ(response.header("Content-Location"), "/before");
    for (const auto field : {http_header_view{"Content-Location", "/second"}, {"Capsule-Protocol", "?0"}}) {
        EXPECT_THROW(response.header(field.name(), field.value(), http_response_header_mode::append), std::invalid_argument);
    }
    const std::array duplicate{http_header_view{"Content-Location", "/one"}, http_header_view{"content-location", "/two"}};
    EXPECT_TRUE(interim_rejects_untouched(duplicate, '!'));
}

TEST(Ruvia, response_head_formatting_dates_retry_after_64bit_range_and_upgrade_roundtrip) {
    http_response r;
    r.header("X-Foo", "bar");
    r.body("hello");
    const auto clockless = emit_buffered(r);
    EXPECT_TRUE(clockless.starts_with("HTTP/1.1 200 OK\r\n") && clockless.find("X-Foo: bar\r\n") != std::string::npos && clockless.find("Server:") == std::string::npos && clockless.find("Date:") == std::string::npos && clockless.find("Content-Length: 5\r\n") != std::string::npos && clockless.ends_with("\r\n\r\n"));
    EXPECT_NE(emit_buffered(r, http_known_method::get, http_protocol_version::http11, std::time_t{1'700'000'000}).find("Date: Tue, 14 Nov 2023 22:13:20 GMT\r\n"), std::string::npos);
    for (const auto ts : {std::int64_t{-2'208'988'801}, std::int64_t{253'402'300'800}}) {
        if (std::in_range<std::time_t>(ts)) {
            EXPECT_EQ(emit_buffered(r, http_known_method::get, http_protocol_version::http11, static_cast<std::time_t>(ts)), clockless);
        }
    }
    r.header("Server", "custom");
    r.header("Date", "Wed, 21 Oct 2015 07:28:00 GMT");
    const auto sd = emit_buffered(r, http_known_method::get, http_protocol_version::http11, std::time_t{1'700'000'000});
    EXPECT_TRUE(count_sub(sd, "Server: ") == 1U && count_sub(sd, "Date: ") == 1U && sd.find("Server: custom\r\n") != std::string::npos && sd.find("Date: Wed, 21 Oct 2015 07:28:00 GMT\r\n") != std::string::npos);

    http_response ext, retry, partial, unsat;
    ext.status(ruvia::http_status_code(299));
    const auto ext_head = emit_buffered(ext);
    EXPECT_TRUE(ext_head.starts_with("HTTP/1.1 299 \r\n") && ext_head.find("Bad Request") == std::string::npos);

    retry.status(http_status::service_unavailable);
    retry.header("Date", "Thu, 01 Jan 1970 00:00:00 GMT");
    for (const auto& [name, val] : std::array<std::pair<std::string_view, std::string_view>, 3>{{{"Retry-After", "1"}, {"retry-after", "0"}, {"RETRY-AFTER", "Thu, 01 Jan 1970 00:02:00 GMT"}}}) {
        retry.header(name, val);
        const auto parsed = ruvia::test::parse_wire("GET", emit_buffered(retry));
        const auto* acc = parsed.get_if<ruvia::http1_parsed_client_response_head>();
        ASSERT_TRUE(acc != nullptr && acc->head().status() == http_status::service_unavailable && acc->head().unique_header("Retry-After").value_ == val);
    }

    constexpr std::uint64_t big = 4'294'967'299ULL;
    partial.status(http_status::partial_content);
    partial.body("xy");
    partial.content_range({.offset_ = big - 2, .length_ = 2, .total_ = big});
    unsat.status(http_status::range_not_satisfiable);
    unsat.content_range_unsatisfied(big);
    EXPECT_TRUE(emit_buffered(partial).find("\r\nContent-Range: bytes 4294967297-4294967298/4294967299\r\n") != std::string::npos && emit_buffered(unsat).find("\r\nContent-Range: bytes */4294967299\r\n") != std::string::npos);

    for (const std::string_view conn : {"", "keep-alive", "close"}) {
        http_response bad;
        bad.header("Upgrade", "example/1");
        if (!conn.empty()) {
            bad.header("Connection", conn);
        }
        ruvia::http_response_head_buffer out;
        out.append("existing");
        EXPECT_TRUE(!ruvia::append_http1_response_head(bad, out, ruvia::plan_http1_buffered_response_head(ruvia::plan_buffered_http_response_write(http_known_method::get, bad), conn_plan(http_protocol_version::http11))) && out.view() == "existing");
    }
    for (unsigned combo = 0; combo != 3; ++combo) {
        http_response up;
        up.header("uPgRaDe", "example/1");
        up.body("hello");
        if (combo == 0) {
            up.header("cOnNeCtIoN", "keep-alive, UpGrAdE");
        } else {
            up.header("Connection", combo == 1 ? "keep-alive" : "UpGrAdE");
            up.header("cOnNeCtIoN", combo == 1 ? "UpGrAdE" : "keep-alive", http_response_header_mode::append);
        }
        const auto head = emit_buffered(up);
        const auto parsed = ruvia::test::parse_wire("GET", head);
        const auto* acc = parsed.get_if<ruvia::http1_parsed_client_response_head>();
        ASSERT_TRUE(acc != nullptr && acc->plan().framing() != nullptr && parsed.consumed_bytes() == head.size() && acc->plan().framing()->kind() == http1_framing_kind::known_length && acc->plan().framing()->content_length() == 5U && acc->plan().close_policy() == ruvia::http1_close_policy::allow_reuse);
    }
}

TEST(Ruvia, required_response_fields_are_checked_before_commit_and_on_emission) {
    const auto connection = conn_plan(http_protocol_version::http11).require_close();
    for (const auto& [status, field, value] : std::array<std::tuple<ruvia::http_status_code, std::string_view, std::string_view>, 3>{{{http_status::unauthorized, "wWw-Authenticate", R"(Basic realm="one,two", Bearer)"}, {http_status::proxy_authentication_required, "proxy-authenticate", "Negotiate"}, {http_status::method_not_allowed, "Allow", ""}}}) {
        http_response response;
        response.status(status);
        if (status != http_status::method_not_allowed) {
            response.header(status == http_status::unauthorized ? "Proxy-Authenticate" : "WWW-Authenticate", "Bearer");
        }
        EXPECT_EQ(ruvia::commit_http1_final_response(response, connection), tl::unexpected(http_response_head_error::invalid_message));
        EXPECT_FALSE(response.header("Connection"));
        if (status != http_status::method_not_allowed) {
            for (const auto invalid : {"", ",", R"(realm="one,two")", R"(realm = "one,two")"}) {
                response.header(field, invalid);
                EXPECT_THROW((void)emit_buffered(response), std::invalid_argument);
            }
        }
        response.header(field, value);
        const auto committed = ruvia::commit_http1_final_response(response, connection);
        ASSERT_TRUE(committed);
        const auto plan = ruvia::plan_http1_buffered_response_head(ruvia::plan_buffered_http_response_write(http_known_method::get, response), *committed);
        ruvia::http_response_head_buffer out;
        ASSERT_TRUE(ruvia::append_http1_response_head(response, out, plan));
        const auto parsed = ruvia::test::parse_wire("GET", out.view());
        const auto* accepted = parsed.get_if<ruvia::http1_parsed_client_response_head>();
        ASSERT_NE(accepted, nullptr);
        EXPECT_EQ(accepted->head().header(field), value);
        response.remove_header(field);
        const auto size = out.view().size();
        EXPECT_EQ(ruvia::append_http1_response_head(response, out, plan), tl::unexpected(http_response_head_error::invalid_message));
        EXPECT_EQ(out.view().size(), size);
    }
}

TEST(Ruvia, conditional_and_range_responses_require_an_eligible_request_method) {
    const auto post = ruvia::test::parse_http1_request_message("POST / HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n");
    const auto query = ruvia::test::parse_http1_request_message("QUERY / HTTP/1.1\r\nHost: a\r\nContent-Type: text/plain\r\nContent-Length: 1\r\n\r\nx");
    ASSERT_TRUE(post.complete() && query.complete());
    const auto independent = conn_plan(http_protocol_version::http11);
    const auto stream = ruvia::plan_http1_response_stream(post.state_.request(), independent, ruvia::http1_close_policy::allow_reuse, ruvia::http1_request_body_consumption::complete);
    for (const auto status : {http_status::not_modified, http_status::partial_content, http_status::range_not_satisfiable}) {
        SCOPED_TRACE(status.value());
        http_response response;
        response.status(status);
        if (status == http_status::partial_content) {
            response.header("Content-Range", "bytes 0-1/3");
            response.body("ab");
        }
        const auto connection = post.state_.connection_plan().require_close();
        EXPECT_EQ(ruvia::commit_http1_final_response(response, connection), tl::unexpected(http_response_head_error::invalid_message));
        EXPECT_FALSE(response.header("Connection"));
        ruvia::http_response_head_buffer output;
        output.append("previous");
        const auto get = ruvia::plan_buffered_http_response_write(http_known_method::get, response);
        EXPECT_EQ(ruvia::append_http1_response_head(response, output, ruvia::plan_http1_buffered_response_head(get, connection)), tl::unexpected(http_response_head_error::response_plan_mismatch));
        for (const auto method : {http_known_method::post, http_known_method::put, http_known_method::delete_, http_known_method::patch, http_known_method::options, http_known_method::head}) {
            if (method == http_known_method::head && status == http_status::not_modified) {
                EXPECT_TRUE(emit_buffered(response, method).starts_with("HTTP/1.1 304 "));
                continue;
            }
            const auto write = ruvia::plan_buffered_http_response_write(method, response);
            EXPECT_EQ(ruvia::append_http1_response_head(response, output, ruvia::plan_http1_buffered_response_head(write, independent)), tl::unexpected(http_response_head_error::invalid_message));
        }
        EXPECT_EQ(output.view(), "previous");
        // QUERY is an extension in the method enum but supports retrieval of
        // the selected result, including its ranges (RFC 10008 §§2.6, 2.8).
        const auto accepted = ruvia::commit_http1_final_response(response, query.state_.connection_plan());
        ASSERT_TRUE(accepted);
        const auto write = ruvia::plan_buffered_http_response_write(query.state_.request().known_method(), response);
        EXPECT_TRUE(emit_head(response, ruvia::plan_http1_buffered_response_head(write, *accepted)).starts_with("HTTP/1.1 " + std::to_string(status.value()) + " "));
        const auto rejected = ruvia::prepare_http1_response_stream_head(std::move(response), stream);
        ASSERT_FALSE(rejected);
        EXPECT_EQ(rejected.error(), http_response_head_error::invalid_message);
    }
}

TEST(Ruvia, partial_response_validates_the_selected_range_before_commit_or_emission) {
    const auto connection = ruvia::http1_request_connection_plan::http11_close();
    http_response response;
    response.status(http_status::partial_content);
    response.body("ab");
    const auto plan = ruvia::plan_http1_buffered_response_head(ruvia::plan_buffered_http_response_write(http_known_method::get, response), connection);
    ruvia::http_response_head_buffer output;
    output.append("previous");
    const auto reject = [&] {
        EXPECT_EQ(ruvia::commit_http1_final_response(response, connection), tl::unexpected(http_response_head_error::invalid_message));
        EXPECT_FALSE(response.header("Connection"));
        EXPECT_EQ(ruvia::append_http1_response_head(response, output, plan), tl::unexpected(http_response_head_error::invalid_message));
        EXPECT_EQ(output.view(), "previous");
    };
    reject();
    for (const auto value : {"", "NoNe 0-1/2", "bytes */10", "bytes 3-2/10", "bytes 1-2/2", "bytes  1-2/3", "bytes 1-2/3!", "bytes 1-1/10", "bytes 1-3/10", "bytes 18446744073709551616-18446744073709551615/*", "bytes 18446744073709551616-18446744073709551617/18446744073709551617", "bytes 99999999999999999999-100000000000000000001/*"}) {
        SCOPED_TRACE(value);
        response.header("Content-Range", value);
        reject();
    }
    for (const auto value : {"bytes 42-43/*", "ByTeS 00042-00043/44", "bytes 18446744073709551615-18446744073709551616/*", "bytes 99999999999999999999-100000000000000000000/100000000000000000001", "exampleunit 1.2-4.3/25"}) {
        response.header("Content-Range", value);
        const auto wire = emit_buffered(response);
        EXPECT_NE(wire.find(std::string("Content-Range: ") + value + "\r\n"), std::string::npos);
        EXPECT_NE(wire.find("Content-Length: 2\r\n"), std::string::npos);
    }
}

TEST(Ruvia, unsatisfied_response_checks_only_a_supplied_content_range) {
    const auto connection = ruvia::http1_request_connection_plan::http11_close();
    http_response response;
    response.status(http_status::range_not_satisfiable);
    response.body("error");
    const auto plan = ruvia::plan_http1_buffered_response_head(ruvia::plan_buffered_http_response_write(http_known_method::get, response), connection);
    ruvia::http_response_head_buffer output;
    ASSERT_TRUE(ruvia::append_http1_response_head(response, output, plan));
    EXPECT_EQ(output.view().find("Content-Range:"), std::string_view::npos);
    const std::string previous(output.view());
    for (const auto value : {"", "none */10", "bytes 0-1/10", "bytes */*", "bytes */", "bytes  */10", "bytes */1x", "bytes */-1", "bad unit */1"}) {
        SCOPED_TRACE(value);
        response.header("Content-Range", value);
        EXPECT_EQ(ruvia::commit_http1_final_response(response, connection), tl::unexpected(http_response_head_error::invalid_message));
        EXPECT_FALSE(response.header("Connection"));
        EXPECT_EQ(ruvia::append_http1_response_head(response, output, plan), tl::unexpected(http_response_head_error::invalid_message));
        EXPECT_EQ(output.view(), previous);
    }
    for (const auto value : {"bytes */0", "ByTeS */18446744073709551616", "exampleunit */25"}) {
        response.header("Content-Range", value);
        ASSERT_TRUE(ruvia::commit_http1_final_response(response, connection));
        EXPECT_NE(emit_head(response, plan).find(std::string("Content-Range: ") + value + "\r\n"), std::string::npos);
    }
}

TEST(Ruvia, partial_response_requires_a_boundary_and_no_top_level_range_for_multipart) {
    http_response response;
    response.status(http_status::partial_content);
    response.body("--a:b\r\nContent-Range: bytes 0-0/4\r\n\r\na\r\n--a:b\r\nContent-Range: bytes 3-3/4\r\n\r\nd\r\n--a:b--\r\n");
    for (const auto type : {"multipart/byteranges", "multipart/byteranges; boundary=\"\"", "multipart/byteranges; boundary=\"end \"", "multipart/byteranges; boundary=12345678901234567890123456789012345678901234567890123456789012345678901"}) {
        EXPECT_THROW(response.header("Content-Type", type), std::invalid_argument) << type;
    }
    response.header("Content-Type", "Multipart/ByteRanges; boundary=\"a:b\"");
    response.header("Content-Range", "bytes 0-0/4");
    EXPECT_THROW((void)emit_buffered(response), std::invalid_argument);
    response.remove_header("Content-Range");
    EXPECT_NE(emit_buffered(response).find("Multipart/ByteRanges; boundary=\"a:b\"\r\n"), std::string::npos);
}

TEST(Ruvia, partial_stream_checks_only_the_length_kept_by_the_writer) {
    constexpr std::string_view get = "GET / HTTP/1.1\r\nHost: a\r\n\r\n";
    const auto partial = [] {
        http_response response;
        response.status(http_status::partial_content);
        response.header("Content-Range", "bytes 1-2/3");
        response.header("Content-Length", "1");
        return response;
    };
    EXPECT_THROW((void)prepare_stream(get, partial()), std::logic_error);
    auto head = partial();
    head.header("Content-Length", "2");
    EXPECT_THROW((void)prepare_stream("HEAD / HTTP/1.1\r\nHost: a\r\n\r\n", std::move(head)), std::logic_error);
    auto correct = partial();
    correct.header("Content-Length", "2");
    const auto known = prepare_stream(get, std::move(correct));
    EXPECT_EQ(known.response_head_plan().framing().content_length(), 2U);
    auto replaced = partial();
    replaced.header("Transfer-Encoding", "chunked");
    const auto chunked = prepare_stream(get, std::move(replaced));
    EXPECT_FALSE(chunked.response().header("Content-Length"));
    EXPECT_NE(emit_head(chunked.response(), chunked.response_head_plan()).find("Transfer-Encoding: chunked\r\n"), std::string::npos);
    auto unknown = partial();
    unknown.remove_header("Content-Length");
    EXPECT_NE(emit_stream(unknown, http1_message_framing::close_delimited()).find("Content-Range: bytes 1-2/3\r\n"), std::string::npos);
}

TEST(Ruvia, response_metadata_is_checked_after_transforms_and_before_commit) {
    for (const auto& field : {http_header_view{"ETag", "no-quotes"}, {"ETag", R"("x", "y")"}, {"Vary", "\"Origin\""}, {"Accept-Ranges", "bytes,"}, {"Content-Range", "bytes 5-3/*"}, {"Accept", "text/plain,,*/*"}, {"Accept-Encoding", "gzip;q=2"}, {"Date", "Sun Nov  6 08:49:37 1994"}, {"Last-Modified", "not a date"}, {"Expires", "0"}, {"Age", "1, 2"}, {"Retry-After", "-1"}, {"Server", "edge/1 (unclosed"}, {"WWW-Authenticate", "Basic ???"}, {"Proxy-Authenticate", ""}}) {
        http_response response;
        response.header(field.name(), field.value());
        EXPECT_EQ(ruvia::commit_http1_final_response(response, ruvia::http1_request_connection_plan::http11_close()), tl::unexpected(http_response_head_error::invalid_message));
        EXPECT_FALSE(response.header("Connection"));
        EXPECT_THROW((void)emit_buffered(response), std::invalid_argument);
    }
    http_response response;
    EXPECT_THROW(response.header("Forwarded", "for=192.0.2.1"), std::invalid_argument);
    response.header("ETag", "W/\"x\"");
    response.header("Accept-Ranges", "bytes");
    response.header("Accept-Ranges", "exampleunit", http_response_header_mode::append);
    response.header("Vary", "");
    const auto head = emit_buffered(response);
    EXPECT_NE(head.find("ETag: W/\"x\"\r\n"), std::string::npos);
    EXPECT_NE(head.find("Accept-Ranges: bytes\r\nAccept-Ranges: exampleunit\r\n"), std::string::npos);
    response.header("accept-ranges", "NONE", http_response_header_mode::append);
    EXPECT_THROW((void)emit_buffered(response), std::invalid_argument);
    response.header("Accept-Ranges", "none");
    EXPECT_NE(emit_buffered(response).find("Accept-Ranges: none\r\n"), std::string::npos);
    response.header("Vary", "Origin", http_response_header_mode::append);
    EXPECT_THROW((void)emit_buffered(response), std::invalid_argument);
}

TEST(Ruvia, content_language_keeps_empty_lists_separate_from_language_tags) {
    for (const auto& [first, second] : {std::pair{"", "en"}, std::pair{"fr", ""}}) {
        const http_header_view fields[]{{"Content-Language", first}, {"content-language", second}};
        EXPECT_TRUE(interim_rejects_untouched(fields, '#'));
        http_response response;
        response.header("Content-Language", first);
        EXPECT_THROW(response.header("content-language", second, http_response_header_mode::append), std::invalid_argument);
        http_response additions;
        additions.header("Content-Language", second, http_response_header_mode::append);
        EXPECT_THROW(response.transfer_headers_from(additions, http_response_header_transfer::apply), std::invalid_argument);
        EXPECT_EQ(response.unique_header("Content-Language").value_, first);
    }
    http_response response;
    const std::array received{http_header_view{"Content-Language", "en_US"}};
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(response, received));
    EXPECT_NE(emit_buffered(response).find("Content-Language: en_US\r\n"), std::string::npos);
    EXPECT_THROW(response.header("Content-Language", "*"), std::invalid_argument);
    EXPECT_EQ(response.header("Content-Language"), "en_US");
}

TEST(Ruvia, method_advertisements_preserve_received_lines_until_regenerated) {
    for (const auto& [name, invalid] : {std::pair{"Accept-Query", "text/plain;q=1"}, {"Accept-Query", R"(text/plain;q="1")"}, {"Accept-Patch", "text/*"}, {"Accept-Patch", "multipart/related;type=text"}}) {
        SCOPED_TRACE(name);
        const std::array received{http_header_view{name, invalid}};
        EXPECT_TRUE(interim_rejects_untouched(received, '#'));
        http_response response;
        ASSERT_TRUE(ruvia::merge_http_304_response_headers(response, received));
        EXPECT_NE(emit_buffered(response).find(invalid), std::string::npos);
        response.header(name, "text/plain");
        EXPECT_THROW(response.header(name, invalid), std::invalid_argument);
        EXPECT_EQ(response.unique_header(name).value_, "text/plain");
        response.header(name, "application/example", http_response_header_mode::append);
        const auto wire = emit_buffered(response);
        EXPECT_NE(wire.find(std::string(name) + ": text/plain\r\n" + name + ": application/example\r\n"), std::string::npos);
    }
}

TEST(Ruvia, alt_svc_clear_stands_alone_only_when_generating_responses) {
    constexpr std::string_view alt = R"(h3=":443")";
    constexpr std::string_view clear = "clear";
    for (const auto& [first, second] : {std::pair{clear, alt}, std::pair{alt, clear}, std::pair{clear, clear}}) {
        const http_header_view fields[]{{"Alt-Svc", first}, {"alt-svc", second}};
        EXPECT_TRUE(interim_rejects_untouched(fields, '#'));
        http_response response;
        response.header("Alt-Svc", first);
        EXPECT_THROW(response.header("alt-svc", second, http_response_header_mode::append), std::invalid_argument);
        EXPECT_EQ(response.unique_header("Alt-Svc").value_, first);
    }
    http_response response;
    response.header("Alt-Svc", alt);
    response.header("alt-svc", R"(h2=":8443")", http_response_header_mode::append);
    EXPECT_NE(emit_buffered(response).find("Alt-Svc: h3=\":443\"\r\nalt-svc: h2=\":8443\"\r\n"), std::string::npos);
    EXPECT_THROW(response.header("Alt-Svc", "h3"), std::invalid_argument);
    const http_header_view received[]{{"Alt-Svc", alt}, {"alt-svc", "clear"}};
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(response, received));
    EXPECT_NE(emit_buffered(response).find("alt-svc: clear\r\n"), std::string::npos);
}

TEST(Ruvia, response_generated_lists_distinguish_empty_from_repeated) {
    for (const auto& [name, value] : {std::pair{"Accept", "application/json"}, {"Accept-Encoding", "identity"}, {"Cache-Control", "no-store"}}) {
        http_response response;
        response.status(http_status::unsupported_media_type);
        response.header(name, "");
        const std::string prefix = std::string(name) + ": ";
        EXPECT_NE(emit_buffered(response).find(prefix + "\r\n"), std::string::npos);
        response.header(name, value, http_response_header_mode::append);
        EXPECT_THROW((void)emit_buffered(response), std::invalid_argument);
        response.header(name, value);
        response.header(name, "", http_response_header_mode::append);
        EXPECT_THROW((void)emit_buffered(response), std::invalid_argument);
        const http_header_view hints[]{{name, value}, {name, ""}};
        EXPECT_TRUE(interim_rejects_untouched(hints, '#'));
    }
    http_response response;
    response.header("Accept-Encoding", "gzip, deflate, br, zstd");
    response.header("accept-encoding", "identity;q=0.2", http_response_header_mode::append);
    EXPECT_NE(emit_buffered(response).find("Accept-Encoding: gzip, deflate, br, zstd\r\naccept-encoding: identity;q=0.2\r\n"), std::string::npos);
}

TEST(Ruvia, response_cache_refresh_preserves_received_metadata_until_replaced) {
    http_response cached;
    const std::array received{http_header_view{"Date", "Sun Nov  6 08:49:37 1994"}, http_header_view{"Expires", "0"}, http_header_view{"Accept", ""}, http_header_view{"accept", "text/plain"}, http_header_view{"retry-after", "2"}, http_header_view{"Server", "legacy/"}};
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(cached, received));
    cached.commit_headers(cached.headers().clone());
    http_response copy;
    copy.transfer_headers_from(cached, http_response_header_transfer::apply);
    const auto head = emit_buffered(copy);
    EXPECT_NE(head.find("Date: Sun Nov  6 08:49:37 1994\r\n"), std::string::npos);
    EXPECT_NE(head.find("Expires: 0\r\n"), std::string::npos);
    EXPECT_NE(head.find("Accept: \r\naccept: text/plain\r\n"), std::string::npos);
    EXPECT_EQ(copy.unique_header("Retry-After").value_, "2");
    EXPECT_NE(head.find("Server: legacy/\r\n"), std::string::npos);
    copy.header("Server", "broken/");
    EXPECT_THROW((void)emit_buffered(copy), std::invalid_argument);
    copy.header("Server", "edge/1 (proxy)");
    copy.header("Accept", "image/png", http_response_header_mode::append);
    EXPECT_THROW((void)emit_buffered(copy), std::invalid_argument);
    copy.header("Accept", "text/html");
    EXPECT_NE(emit_buffered(copy).find("Accept: text/html\r\n"), std::string::npos);
    copy.header("Expires", "1");
    EXPECT_THROW((void)emit_buffered(copy), std::invalid_argument);
}

TEST(Ruvia, response_cache_control_refresh_retains_received_syntax_until_regenerated) {
    http_response cached;
    const std::array received{http_header_view{"Cache-Control", R"(max-age="60")"}, http_header_view{"Cache-Control", "private"}};
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(cached, received));
    EXPECT_EQ(ruvia::parse_cache_control(cached).max_age(), 60U);
    EXPECT_NE(emit_buffered(cached).find("Cache-Control: max-age=\"60\"\r\nCache-Control: private\r\n"), std::string::npos);

    cached.header("Cache-Control", received.front().value());
    EXPECT_EQ(ruvia::commit_http1_final_response(cached, conn_plan(http_protocol_version::http11)), tl::unexpected(http_response_head_error::invalid_message));
    EXPECT_TRUE(interim_rejects_untouched(std::span(received).first(1), '#'));
    cached.header("Cache-Control", "max-age=60");
    EXPECT_NE(emit_buffered(cached).find("Cache-Control: max-age=60\r\n"), std::string::npos);
}

TEST(Ruvia, response_cache_refresh_checks_received_lists_as_a_field_section) {
    http_response cached;
    cached.status(http_status::method_not_allowed);
    const std::array received{http_header_view{"Allow", ""}, http_header_view{"Allow", ", GET,, HEAD,"}, http_header_view{"Accept-Ranges", ","}, http_header_view{"Accept-Ranges", ", bytes,"}, http_header_view{"Vary", ", Origin,,"}};
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(cached, received));
    const auto wire = emit_buffered(cached);
    EXPECT_NE(wire.find("Allow: \r\nAllow: , GET,, HEAD,\r\n"), std::string::npos);
    EXPECT_NE(wire.find("Accept-Ranges: ,\r\nAccept-Ranges: , bytes,\r\n"), std::string::npos);
    EXPECT_NE(wire.find("Vary: , Origin,,\r\n"), std::string::npos);
    cached.header("Allow", "POST", http_response_header_mode::append);
    EXPECT_THROW((void)emit_buffered(cached), std::invalid_argument);

    for (const auto field : {http_header_view{"Accept-Ranges", ", ,"}, {"Accept-Ranges", ",bad unit,"}, {"Allow", "GET,,BAD METHOD"}, {"Vary", ",\"Origin\","}}) {
        http_response response;
        const std::array lines{field};
        ASSERT_TRUE(ruvia::merge_http_304_response_headers(response, lines));
        EXPECT_THROW((void)emit_buffered(response), std::invalid_argument) << field.value();
    }
}

TEST(Ruvia, received_response_dictionaries_preserve_repeated_keys_on_forwarding) {
    http_response cached;
    const std::array received{http_header_view{"Priority", "u=4"}, http_header_view{"Priority", "i=?1, u=2"}};
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(cached, received));
    EXPECT_NE(emit_buffered(cached).find("Priority: u=4\r\nPriority: i=?1, u=2\r\n"), std::string::npos);
    EXPECT_THROW(cached.header("priority", "u=5", http_response_header_mode::append), std::invalid_argument);
    cached.header("Priority", "u=0");
    EXPECT_NE(emit_buffered(cached).find("Priority: u=0\r\n"), std::string::npos);
}

TEST(Ruvia, cors_generation_distinguishes_request_and_response_lists) {
    for (const auto value : {",X-A", "X-A,,X-B", "X-A, "}) {
        EXPECT_FALSE(ruvia::is_valid_http_request_application_field("Access-Control-Request-Headers", value));
    }
    for (const auto name : {"Access-Control-Allow-Headers", "Access-Control-Expose-Headers", "Access-Control-Allow-Methods"}) {
        EXPECT_TRUE(ruvia::is_valid_http_response_field(name, ""));
        EXPECT_TRUE(ruvia::is_valid_http_response_field(name, "GET, CUSTOM"));
        EXPECT_FALSE(ruvia::is_valid_http_response_field(name, "GET,,POST"));
        http_response response;
        response.header(name, "");
        response.header(name, "GET", http_response_header_mode::append);
        EXPECT_THROW((void)emit_buffered(response), std::invalid_argument);
    }
    for (const auto field : {http_header_view{"Access-Control-Allow-Origin", "https://example.org/"}, {"Access-Control-Allow-Credentials", "True"}, {"Access-Control-Max-Age", "-1"}}) {
        SCOPED_TRACE(field.name());
        const std::array fields{field};
        EXPECT_TRUE(interim_rejects_untouched(fields, '@'));
        http_response response;
        ASSERT_TRUE(ruvia::merge_http_304_response_headers(response, fields));
        EXPECT_NE(emit_buffered(response).find(field.value()), std::string::npos);
        response.header(field.name(), field.value());
        EXPECT_THROW((void)emit_buffered(response), std::invalid_argument);
    }
}

TEST(Ruvia, generated_response_lists_cannot_mix_empty_and_nonempty_lines) {
    for (const auto field : {http_header_view{"Via", "1.1 relay"}, {"Content-Encoding", "gzip"}, {"Link", "</a>; rel=next"}, {"Authentication-Info", "nextnonce=\"a,b\""}, {"Proxy-Authentication-Info", "qop=auth"}}) {
        SCOPED_TRACE(field.name());
        http_response response;
        response.header(field.name(), "");
        EXPECT_THROW(response.header(field.name(), field.value(), http_response_header_mode::append), std::invalid_argument);
        EXPECT_NE(emit_buffered(response).find(std::string(field.name()) + ": \r\n"), std::string::npos);
        response.header(field.name(), field.value());
        EXPECT_THROW(response.header(field.name(), "", http_response_header_mode::append), std::invalid_argument);
        EXPECT_NE(emit_buffered(response).find(field.value()), std::string::npos);
        const std::array lines{field, http_header_view{field.name(), ""}};
        EXPECT_TRUE(interim_rejects_untouched(lines, '@'));
    }
}

TEST(Ruvia, link_forwarding_preserves_received_values_without_generating_them) {
    const std::array fields{http_header_view{"Link", "<a>; rel=prev; rel=next"}};
    http_response response;
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(response, fields));
    EXPECT_NE(emit_buffered(response).find("Link: <a>; rel=prev; rel=next\r\n"), std::string::npos);
    EXPECT_THROW(response.header("Link", fields[0].value()), std::invalid_argument);
    EXPECT_TRUE(interim_rejects_untouched(fields, '@'));
}

TEST(Ruvia, optional_response_challenges_preserve_lists_and_check_generated_parameters) {
    http_response response;
    response.header("WWW-Authenticate", "");
    EXPECT_NE(emit_buffered(response).find("WWW-Authenticate: \r\n"), std::string::npos);
    response.header("www-authenticate", "Basic", http_response_header_mode::append);
    EXPECT_THROW((void)emit_buffered(response), std::invalid_argument);

    response.header("WWW-Authenticate", "Digest realm=here");
    response.header("www-authenticate", "nonce=one, Basic realm=there", http_response_header_mode::append);
    response.header("Proxy-Authenticate", "Negotiate abc==");
    response.header("Content-Range", "bytes 5-6/7");
    const auto wire = emit_buffered(response);
    EXPECT_NE(wire.find("www-authenticate: nonce=one, Basic realm=there\r\n"), std::string::npos);
    EXPECT_NE(wire.find("Content-Range: bytes 5-6/7\r\n"), std::string::npos);
    response.header("www-authenticate", "REALM=again", http_response_header_mode::append);
    EXPECT_EQ(ruvia::prepare_http1_connect_response_head(response, http_protocol_version::http11), tl::unexpected(http_response_head_error::invalid_message));
    EXPECT_THROW((void)emit_buffered(response), std::invalid_argument);

    http_response forwarded;
    const std::array received{http_header_view{"WWW-Authenticate", ", Digest realm = here,,"}};
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(forwarded, received));
    EXPECT_NE(emit_buffered(forwarded).find("WWW-Authenticate: , Digest realm = here,,\r\n"), std::string::npos);
    forwarded.header("www-authenticate", "REALM=again", http_response_header_mode::append);
    EXPECT_THROW((void)emit_buffered(forwarded), std::invalid_argument);
}

TEST(Ruvia, forwarded_empty_challenge_lists_are_optional_only_outside_401) {
    http_response response;
    const std::array received{http_header_view{"WWW-Authenticate", ""}, http_header_view{"WWW-Authenticate", ", ,"}};
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(response, received));
    EXPECT_NE(emit_buffered(response).find("WWW-Authenticate: \r\nWWW-Authenticate: , ,\r\n"), std::string::npos);

    response.status(http_status::unauthorized);
    EXPECT_THROW((void)emit_buffered(response), std::invalid_argument);
    response.header("WWW-Authenticate", "Basic", http_response_header_mode::append);
    EXPECT_NE(emit_buffered(response).find("WWW-Authenticate: Basic\r\n"), std::string::npos);
}

TEST(Ruvia, received_challenge_parameters_span_lines_but_not_token68) {
    http_response response;
    response.status(http_status::unauthorized);
    const std::array received{http_header_view{"WWW-Authenticate", "Digest realm = \"one,two\",,"}, http_header_view{"WWW-Authenticate", "nonce \t= token, Negotiate +/a=="}};
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(response, received));
    EXPECT_NE(emit_buffered(response).find("WWW-Authenticate: Digest realm = \"one,two\",,\r\nWWW-Authenticate: nonce \t= token, Negotiate +/a==\r\n"), std::string::npos);
    const std::array leading_empty{http_header_view{"WWW-Authenticate", "Digest , , realm=x, nonce=y, Basic realm=z"}};
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(response, leading_empty));
    EXPECT_NE(emit_buffered(response).find("WWW-Authenticate: Digest , , realm=x, nonce=y, Basic realm=z\r\n"), std::string::npos);
    for (const auto value : {", ,", "Digest, realm=x", "Digest\t, realm=x", "Digest , realm=x, REALM=y", "Digest realm = x, REALM = y", "Negotiate +/a==, realm = x", "Digest realm = \"open", "Digest realm = x, nonce ="}) {
        const std::array invalid{http_header_view{"WWW-Authenticate", value}};
        ASSERT_TRUE(ruvia::merge_http_304_response_headers(response, invalid));
        EXPECT_THROW((void)emit_buffered(response), std::invalid_argument) << value;
    }
}

TEST(Ruvia, challenge_quoted_values_span_field_lines_without_starting_a_new_scheme) {
    http_response response;
    response.status(http_status::unauthorized);
    constexpr http_header_view first{"WWW-Authenticate", "Digest realm = \"one\\"};
    constexpr http_header_view middle{"WWW-Authenticate", "Basic realm=hidden"};
    const std::array received{first, middle, http_header_view{"WWW-Authenticate", R"(two\",three", nonce = x, Basic realm=y)"}};
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(response, received));
    EXPECT_NE(emit_buffered(response).find("WWW-Authenticate: Digest realm = \"one\\\r\nWWW-Authenticate: Basic realm=hidden\r\nWWW-Authenticate: two\\\",three\", nonce = x, Basic realm=y\r\n"), std::string::npos);
    for (const auto tail : {"open", "two\"junk", "two\", REALM = again"}) {
        const std::array invalid{first, middle, http_header_view{"WWW-Authenticate", tail}};
        ASSERT_TRUE(ruvia::merge_http_304_response_headers(response, invalid));
        EXPECT_THROW((void)emit_buffered(response), std::invalid_argument) << tail;
    }

    http_response proxy;
    proxy.status(http_status::proxy_authentication_required);
    proxy.header("Proxy-Authenticate", "Digest realm=\"one");
    proxy.header("Proxy-Authenticate", "two\", nonce=x", http_response_header_mode::append);
    EXPECT_NE(emit_buffered(proxy).find("Proxy-Authenticate: Digest realm=\"one\r\nProxy-Authenticate: two\", nonce=x\r\n"), std::string::npos);
    proxy.header("Proxy-Authenticate", ", Basic", http_response_header_mode::append);
    EXPECT_THROW((void)emit_buffered(proxy), std::invalid_argument);
}

TEST(Ruvia, required_response_fields_validate_combined_sender_lists) {
    const auto connection = ruvia::http1_request_connection_plan::http11_close();
    for (const auto status : {http_status::unauthorized, http_status::proxy_authentication_required}) {
        const auto field = status == http_status::unauthorized ? "WWW-Authenticate" : "Proxy-Authenticate";
        http_response response;
        response.status(status);
        for (const auto invalid : {"Basic ???", "Basic , realm=auth", "Basic realm =auth", "Basic realm= auth", "Basic realm=\"unterminated", "Negotiate YWJj==, realm=extra", "Bearer, , Basic", "Bearer, Bad;scheme"}) {
            response.header(field, invalid);
            EXPECT_EQ(ruvia::commit_http1_final_response(response, connection), tl::unexpected(http_response_head_error::invalid_message)) << invalid;
            EXPECT_FALSE(response.header("Connection"));
        }
        response.header(field, R"(Digest realm="one,two", nonce="a\"b")");
        response.header(field, "REALM=other", http_response_header_mode::append);
        EXPECT_THROW((void)emit_buffered(response), std::invalid_argument);
        response.header(field, R"(Digest realm="one,two", nonce="a\"b")");
        response.header(field, "stale=false, Basic realm=other, Negotiate   +/a==", http_response_header_mode::append);
        const auto wire = emit_buffered(response);
        EXPECT_NE(wire.find(R"(Digest realm="one,two", nonce="a\"b")"), std::string::npos);
        EXPECT_NE(wire.find("stale=false, Basic realm=other, Negotiate   +/a==\r\n"), std::string::npos);
    }

    http_response response;
    response.status(http_status::method_not_allowed);
    for (const auto invalid : {"GET POST", "GET,", ",POST", "GET, ,HEAD", "GET, \"PATCH\""}) {
        response.header("Allow", invalid);
        EXPECT_THROW((void)emit_buffered(response), std::invalid_argument) << invalid;
    }
    response.header("Allow", "");
    response.header("allow", "GET", http_response_header_mode::append);
    EXPECT_EQ(ruvia::commit_http1_final_response(response, connection), tl::unexpected(http_response_head_error::invalid_message));
    response.header("Allow", "GET, HEAD");
    response.header("Allow", "PropFind", http_response_header_mode::append);
    EXPECT_NE(emit_buffered(response).find("Allow: GET, HEAD\r\nAllow: PropFind\r\n"), std::string::npos);
    EXPECT_THROW(response.header("Connection", "close, WWW-Authenticate"), std::invalid_argument);
}

TEST(Ruvia, http1_keep_alive_parameters_follow_the_committed_connection_option) {
    http_response response;
    response.header("Keep-Alive", "timeout=5");
    EXPECT_THROW((void)emit_buffered(response), std::invalid_argument);
    const auto reusable = ruvia::commit_http1_final_response(response, conn_plan(http_protocol_version::http11));
    ASSERT_TRUE(reusable && reusable->close_policy() == ruvia::http1_close_policy::allow_reuse);
    const auto persistent = emit_buffered(response);
    EXPECT_NE(persistent.find("\r\nKeep-Alive: timeout=5\r\n"), std::string::npos);
    EXPECT_NE(persistent.find("\r\nConnection: keep-alive\r\n"), std::string::npos);

    const auto committed = ruvia::commit_http1_final_response(response, reusable->require_close());
    ASSERT_TRUE(committed);
    const auto closing = emit_head(response, ruvia::plan_http1_buffered_response_head(ruvia::plan_buffered_http_response_write(http_known_method::get, response), *committed));
    EXPECT_EQ(closing.find("Keep-Alive:"), std::string::npos);
    EXPECT_NE(closing.find("\r\nConnection: close\r\n"), std::string::npos);
}

TEST(Ruvia, http1_response_head_rejects_reuse_after_close_or_protocol_handoff) {
    const auto reusable = conn_plan(http_protocol_version::http11);
    http_response response;
    ruvia::http_response_head_buffer out;
    out.append("previous");
    const auto stream_plan = [&](http_known_method method) {
        return ruvia::plan_http1_response_stream_head(ruvia::plan_http_response_body(method, response.status()), reusable, http1_message_framing::close_delimited());
    };
    const auto mismatch = tl::unexpected(http_response_head_error::response_plan_mismatch);
    EXPECT_EQ(ruvia::append_http1_response_head(response, out, stream_plan(http_known_method::get)), mismatch);
    EXPECT_EQ(ruvia::append_http1_response_head(response, out, stream_plan(http_known_method::connect)), mismatch);

    const auto buffered = ruvia::plan_http1_buffered_response_head(ruvia::plan_buffered_http_response_write(http_known_method::get, response), reusable);
    response.header("Connection", "X-Hop");
    response.header("connection", "ClOsE", http_response_header_mode::append);
    EXPECT_EQ(ruvia::append_http1_response_head(response, out, buffered), mismatch);
    EXPECT_EQ(out.view(), "previous");

    // HEAD ends at the empty line even if the equivalent GET needs EOF.
    response.remove_header("Connection");
    response.header("Content-Length", "42");
    EXPECT_NE(emit_head(response, stream_plan(http_known_method::head)).find("Content-Length: 42\r\n"), std::string::npos);
}

TEST(Ruvia, response_head_framing_canonicalization_transfer_encoding_bodyless_and_limits) {
    std::uint64_t rng = 0x5d28'c4f1'9e73'ab06ULL;
    const auto rcase = [&rng](std::string_view s) {
        std::string out(s);
        for (char& c : out) {
            rng ^= rng << 13U;
            rng ^= rng >> 7U;
            rng ^= rng << 17U;
            if ((rng & 1U) != 0 && ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))) {
                c ^= 0x20;
            }
        }
        return out;
    };
    for (int sample = 0; sample < 64; ++sample) {
        http_response buf, chk;
        buf.body("payload");
        buf.header(rcase("Content-Length"), "999");
        buf.header(rcase("Transfer-Encoding"), rcase("chunked"));
        chk.header(rcase("Content-Length"), "999");
        chk.header(rcase("Transfer-Encoding"), rcase("chunked"));
        const auto bh = emit_buffered(buf), ch = emit_stream(chk, http1_message_framing::chunked());
        EXPECT_TRUE(count_sub(bh, "Content-Length: ") == 1U && bh.find("Content-Length: 7\r\n") != std::string::npos && bh.find("Transfer-Encoding:") == std::string::npos && ch.find("Content-Length:") == std::string::npos && count_sub(ch, "Transfer-Encoding: chunked\r\n") == 1U);
    }

    {
        http_response r;
        r.body("hello");
        EXPECT_THROW((void)emit_stream(r, http1_message_framing::chunked(), http_known_method::get, http_protocol_version::http10), std::invalid_argument);
    }
    const auto rej_untouched = [](const http_response& r, const http1_response_head_plan& p) {
        ruvia::http_response_head_buffer buf;
        buf.append("keep");
        return !ruvia::append_http1_response_head(r, buf, p) && buf.view() == "keep";
    };
    // An ordinary response cannot end at the head, nor can a stream writer
    // silently discard the transfer stack of an incoming framing plan.
    const auto received = ruvia::test::parse_wire("GET", "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip, chunked\r\n\r\n");
    const auto* parsed = received.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_TRUE(parsed && parsed->plan().framing());
    http_response plain;
    for (const auto& framing : {http1_message_framing::no_content(), *parsed->plan().framing()}) {
        EXPECT_TRUE(rej_untouched(plain, ruvia::plan_http1_response_stream_head(ruvia::plan_http_response_body(http_known_method::get, plain.status()), conn_plan(http_protocol_version::http11), framing)));
    }
    for (const std::string_view coding : {"gzip", "gzip, chunked", "identity", "", "chunked, chunked", "chunked;q=1"}) {
        for (const auto st : {http_status::ok, http_status::no_content, http_status::reset_content, http_status::not_modified}) {
            for (const auto m : {http_known_method::get, http_known_method::head}) {
                http_response r;
                r.status(st);
                r.header("Transfer-Encoding", coding);
                const auto bp = ruvia::plan_http_response_body(m, st);
                EXPECT_TRUE(rej_untouched(r, ruvia::plan_http1_buffered_response_head(ruvia::plan_buffered_http_response_write(m, r), conn_plan(http_protocol_version::http11))) && rej_untouched(r, ruvia::plan_http1_response_stream_head(bp, conn_plan(http_protocol_version::http11), http1_message_framing::chunked())) && rej_untouched(r, ruvia::plan_http1_response_stream_head(bp, conn_plan(http_protocol_version::http10), http1_message_framing::close_delimited())));
            }
        }
        http_response committed;
        committed.header("Transfer-Encoding", coding);
        EXPECT_TRUE(!ruvia::commit_http1_final_response(committed, ruvia::plan_http1_request_connection(http_protocol_version::http11, {.close_ = true})) && !committed.header("Connection"));
        for (const auto fr : {http_response_stream_framing(http1_framing_kind::chunked), http_response_stream_framing(http1_framing_kind::close_delimited), http_response_stream_framing(http_multiplexed_frames{})}) {
            http_response s;
            s.header("Transfer-Encoding", coding);
            EXPECT_FALSE(ruvia::prepare_http_response_stream_head(std::move(s), ruvia::plan_http_response_stream_commit(fr, http_known_method::get, http_status::ok, http_response_trailer_intent::none)).has_value());
        }
    }
    for (const auto fr : {http_response_stream_framing(http1_framing_kind::chunked), http_response_stream_framing(http1_framing_kind::close_delimited), http_response_stream_framing(http_multiplexed_frames{})}) {
        http_response s;
        s.header("Transfer-Encoding", "CHUNKED");
        const auto prep = ruvia::prepare_http_response_stream_head(std::move(s), ruvia::plan_http_response_stream_commit(fr, http_known_method::get, http_status::ok, http_response_trailer_intent::none));
        ASSERT_TRUE(prep.has_value());
        EXPECT_EQ(prep->response().header("Transfer-Encoding"), fr == http_response_stream_framing(http1_framing_kind::chunked) ? std::optional<std::string_view>("chunked") : std::nullopt);
    }

    http_response nc, rc, cd, nm;
    nc.status(http_status::no_content);
    EXPECT_TRUE(emit_buffered(nc).starts_with("HTTP/1.1 204 No Content\r\n") && emit_buffered(nc).find("Content-Length:") == std::string::npos);
    rc.status(http_status::reset_content);
    rc.body("must-not-be-sent");
    rc.header("Content-Length", "16");
    rc.header("Transfer-Encoding", "chunked");
    for (const auto& h : {emit_buffered(rc), emit_stream(rc, http1_message_framing::chunked())}) {
        EXPECT_TRUE(h.starts_with("HTTP/1.1 205 Reset Content\r\n") && count_sub(h, "Content-Length: 0\r\n") == 1U && h.find("Transfer-Encoding:") == std::string::npos);
    }
    cd.body("streamed");
    cd.header("Transfer-Encoding", "chunked");
    cd.header("Content-Length", "8");
    const auto cd_get = emit_stream(cd, http1_message_framing::close_delimited()), cd_head = emit_stream(cd, http1_message_framing::close_delimited(), http_known_method::head);
    EXPECT_TRUE(cd_get.find("Transfer-Encoding:") == std::string::npos && cd_get.find("Content-Length:") == std::string::npos && cd_head.find("Transfer-Encoding:") == std::string::npos && cd_head.find("Content-Length: 8\r\n") != std::string::npos);
    nm.status(http_status::not_modified);
    nm.header("Transfer-Encoding", "chunked");
    nm.header("Content-Length", "0007, 7");
    EXPECT_TRUE(emit_buffered(nm).find("Content-Length: 7\r\n") != std::string::npos && emit_stream(nm, http1_message_framing::close_delimited()).find("Content-Length: 7\r\n") != std::string::npos);
    for (const std::string_view bad_cl : {"invalid", "7, 8"}) {
        nm.header("Content-Length", bad_cl);
        EXPECT_THROW((void)emit_buffered(nm), std::invalid_argument);
    }
    cd.header("Content-Length", "bad");
    EXPECT_THROW((void)emit_stream(cd, http1_message_framing::close_delimited(), http_known_method::head), std::invalid_argument);

    for (const bool explicit_date : {false, true}) {
        for (const bool chunked : {false, true}) {
            http_response r;
            r.body("hello");
            if (explicit_date) {
                r.header("Date", "Sun, 06 Nov 1994 08:49:37 GMT");
            }
            for (std::size_t i = 0; i < ruvia::max_http_header_fields - 2; ++i) {
                r.header("X-Test", "x", http_response_header_mode::append);
            }
            const auto plan = chunked ? ruvia::plan_http1_response_stream_head(ruvia::plan_http_response_body(http_known_method::get, r.status()), conn_plan(http_protocol_version::http11), http1_message_framing::chunked()) : ruvia::plan_http1_buffered_response_head(ruvia::plan_buffered_http_response_write(http_known_method::get, r), conn_plan(http_protocol_version::http11));
            ruvia::http_response_head_buffer out;
            ASSERT_TRUE(ruvia::append_http1_response_head(r, out, plan, std::time_t{1'700'000'000}).has_value());
            EXPECT_EQ(count_sub(out.view(), "\r\n"), ruvia::max_http_header_fields + 2U);
            r.header("X-Extra", "x");
            out.reset();
            out.append("existing");
            const auto rej = ruvia::append_http1_response_head(r, out, plan, std::time_t{1'700'000'000});
            EXPECT_TRUE(!rej && rej.error() == http_response_head_error::invalid_message && out.view() == "existing");
        }
    }
    http_response big_head, oversized;
    const std::string pad(200, 'v');
    for (int i = 0; i < 10; ++i) {
        big_head.header("X-Pad-" + std::to_string(i), pad);
    }
    big_head.body("body");
    const auto spilled_wire = emit_buffered(big_head);
    EXPECT_TRUE(spilled_wire.find("X-Pad-9: " + pad + "\r\n") != std::string::npos && spilled_wire.find("Content-Length: 4\r\n") != std::string::npos);
    oversized.header("X-Oversized", std::string(ruvia::max_http_header_bytes, 'v'));
    EXPECT_THROW((void)emit_buffered(oversized), std::invalid_argument);

    const auto close_cp = ruvia::plan_http1_request_connection(http_protocol_version::http11, {.close_ = true});
    const std::string long_opt = "X-" + std::string(300, 'a');
    for (const auto& [st, upg, in_conn, exp_conn] : std::array<std::tuple<ruvia::http_status_code, std::string_view, std::string, std::string>, 3>{{{http_status::ok, "", "keep-alive, X-Custom-Hop", "close, X-Custom-Hop"}, {http_status::upgrade_required, "example/1", "X-Hop-2", "close, Upgrade, X-Hop-2"}, {http_status::ok, "", "keep-alive, X-First, " + long_opt + ", X-Last", "close, X-First, " + long_opt + ", X-Last"}}}) {
        http_response r;
        r.status(st);
        if (!upg.empty()) {
            r.header("Upgrade", upg);
        }
        r.header("Connection", in_conn);
        const auto committed = ruvia::commit_http1_final_response(r, close_cp);
        EXPECT_TRUE(committed && committed->close_policy() == ruvia::http1_close_policy::close_after_response && r.header("Connection") == exp_conn);
    }
}

TEST(Ruvia, http1_response_proxy_connection_pair_survives_close_and_is_rechecked) {
    const auto close = ruvia::http1_request_connection_plan::http11_close();
    http_response response;
    response.header("Proxy-Connection", "close");
    response.header("Connection", "keep-alive");
    const auto unpaired = ruvia::commit_http1_final_response(response, close);
    ASSERT_FALSE(unpaired);
    EXPECT_EQ(unpaired.error(), http_response_head_error::invalid_message);
    EXPECT_EQ(response.header("Connection"), "keep-alive");

    response.header("Connection", "pRoXy-CoNnEcTiOn", http_response_header_mode::append);
    const auto committed = ruvia::commit_http1_final_response(response, close);
    ASSERT_TRUE(committed);
    const auto plan = ruvia::plan_http1_buffered_response_head(ruvia::plan_buffered_http_response_write(http_known_method::get, response), *committed);
    const auto wire = emit_head(response, plan);
    EXPECT_NE(wire.find("\r\nConnection: close, pRoXy-CoNnEcTiOn\r\n"), std::string::npos);
    EXPECT_NE(wire.find("\r\nProxy-Connection: close\r\n"), std::string::npos);

    response.header("Connection", "close");
    ruvia::http_response_head_buffer head;
    head.append("prefix");
    EXPECT_EQ(ruvia::append_http1_response_head(response, head, plan), tl::unexpected(http_response_head_error::invalid_message));
    EXPECT_EQ(head.view(), "prefix");

    constexpr http_header_view fields[]{{"Proxy-Connection", "keep-alive"}};
    EXPECT_TRUE(interim_rejects_untouched(fields, '#'));
}

TEST(Ruvia, stream_preparation_requires_a_valid_retained_length_and_body_delimiter) {
    const auto prepare = [](http_response_stream_framing framing, http_response response) {
        const auto plan = ruvia::plan_http_response_stream_commit(framing, http_known_method::get, response.status(), http_response_trailer_intent::none);
        return ruvia::prepare_http_response_stream_head(std::move(response), plan);
    };
    for (const auto framing : {http1_framing_kind::no_content, http1_framing_kind::known_length}) {
        const auto missing = prepare(framing, {});
        ASSERT_FALSE(missing);
        EXPECT_EQ(missing.error(), http_response_head_error::response_plan_mismatch);
    }
    http_response empty;
    empty.header("Content-Length", "0");
    const auto fixed = prepare(http1_framing_kind::known_length, std::move(empty));
    ASSERT_TRUE(fixed);
    EXPECT_EQ(fixed->response().header("Content-Length"), "0");

    for (const auto framing : {http_response_stream_framing(http1_framing_kind::known_length), http_response_stream_framing(http_multiplexed_frames{})}) {
        http_response response;
        response.header("Content-Length", "5, 6");
        const auto invalid = prepare(framing, std::move(response));
        ASSERT_FALSE(invalid);
        EXPECT_EQ(invalid.error(), http_response_head_error::invalid_message);
    }
    for (const auto wire : {"GET / HTTP/1.1\r\nHost: a\r\n\r\n", "HEAD / HTTP/1.0\r\n\r\n"}) {
        ruvia::http1_server_request_parser parser;
        ASSERT_TRUE(parser.parse(std::string_view(wire)).holds<ruvia::decode_complete>());
        const auto plan = ruvia::plan_http1_response_stream(parser, ruvia::http1_close_policy::allow_reuse, ruvia::http1_request_body_consumption::complete);
        for (const auto status : {http_status::ok, http_status::not_modified}) {
            http_response response;
            response.status(status);
            response.header("Content-Length", "bad");
            const auto invalid = ruvia::prepare_http1_response_stream_head(std::move(response), plan);
            ASSERT_FALSE(invalid);
            EXPECT_EQ(invalid.error(), http_response_head_error::invalid_message);
        }
    }
}

TEST(Ruvia, stream_preparation_exposes_only_the_wire_content_length) {
    for (const auto status : {http_status::no_content, http_status::reset_content, http_status::not_modified, http_status::ok}) {
        const auto response = [status] {
            http_response result;
            result.status(status);
            result.header("Content-Length", "007, 7");
            return result;
        };
        const std::optional<std::string_view> expected = status == http_status::no_content ? std::nullopt : std::optional<std::string_view>(status == http_status::reset_content ? "0" : "7");
        const auto prepared = prepare_stream("GET / HTTP/1.1\r\nHost: a\r\n\r\n", response());
        EXPECT_EQ(prepared.response().header("Content-Length"), expected);
        const auto wire = emit_head(prepared.response(), prepared.response_head_plan());
        if (expected) {
            EXPECT_NE(wire.find("Content-Length: " + std::string(*expected) + "\r\n"), std::string::npos);
        } else {
            EXPECT_EQ(wire.find("Content-Length:"), std::string::npos);
        }
        const auto plan = ruvia::plan_http_response_stream_commit(http_multiplexed_frames{}, http_known_method::get, status, http_response_trailer_intent::none);
        const auto multiplexed = ruvia::prepare_http_response_stream_head(response(), plan);
        ASSERT_TRUE(multiplexed);
        EXPECT_EQ(multiplexed->response().header("Content-Length"), expected);
    }
}

TEST(Ruvia, http1_stream_replaced_length_is_not_parsed_as_a_delimiter) {
    http_response response;
    response.header("Content-Length", "5, 6");
    for (const auto framing : {http1_message_framing::chunked(), http1_message_framing::close_delimited()}) {
        const auto wire = emit_stream(response, framing);
        EXPECT_EQ(wire.find("Content-Length:"), std::string::npos);
        EXPECT_EQ(wire.find("Transfer-Encoding: chunked\r\n") != std::string::npos, framing.kind() == http1_framing_kind::chunked);
    }
    EXPECT_THROW((void)emit_stream(response, http1_message_framing::known_length(5)), std::invalid_argument);
}

TEST(Ruvia, http1_stream_preparation_length_matching_and_trailer_commit_rules) {
    http_response cl_resp;
    cl_resp.header("Content-Length", "5");
    cl_resp.header("Trailer", "X-Checksum");
    auto cl_prep = prepare_stream("GET / HTTP/1.1\r\nHost: a\r\n\r\n", std::move(cl_resp), http_response_trailer_intent::present);
    const auto cl_wire = emit_head(cl_prep.response(), cl_prep.response_head_plan());
    EXPECT_TRUE(cl_prep.response_head_plan().framing().kind() == http1_framing_kind::known_length && cl_prep.response_head_plan().framing().content_length() == 5U && !cl_prep.commit_plan().trailers_available() && cl_prep.connection_plan().close_policy() == ruvia::http1_close_policy::allow_reuse && count_sub(cl_wire, "Content-Length: 5\r\n") == 1U && cl_wire.find("Transfer-Encoding:") == std::string::npos && cl_wire.find("Trailer:") == std::string::npos);

    for (const std::string_view req : {"GET / HTTP/1.0\r\nHost: a\r\n\r\n", "GET / HTTP/1.1\r\nHost: a\r\n\r\n"}) {
        http_response r;
        r.header("Content-Length", "5");
        auto prep = prepare_stream(req, std::move(r));
        const auto head_plan = prep.response_head_plan();
        auto mutated = std::move(prep).take_response();
        ruvia::http_response_head_buffer out;
        out.append("prev");
        mutated.header("Content-Length", "6");
        EXPECT_EQ(ruvia::append_http1_response_head(mutated, out, head_plan), tl::unexpected(http_response_head_error::response_plan_mismatch));
        EXPECT_EQ(out.view(), "prev");
        mutated.remove_header("Content-Length");
        EXPECT_EQ(ruvia::append_http1_response_head(mutated, out, head_plan), tl::unexpected(http_response_head_error::response_plan_mismatch));
        mutated.header("Content-Length", "5, 6");
        EXPECT_EQ(ruvia::append_http1_response_head(mutated, out, head_plan), tl::unexpected(http_response_head_error::invalid_message));
        mutated.header("Content-Length", "005, 5");
        EXPECT_TRUE(ruvia::append_http1_response_head(mutated, out, head_plan).has_value() && out.view().ends_with("Content-Length: 5\r\n\r\n"));
    }

    http_response te_r, h10_r, head_r;
    te_r.header("Content-Length", "5");
    te_r.header("Transfer-Encoding", "chunked");
    h10_r.header("Content-Length", "5");
    head_r.header("Content-Length", "5");
    auto te_p = prepare_stream("GET / HTTP/1.1\r\nHost: a\r\n\r\n", std::move(te_r));
    auto h10_p = prepare_stream("GET / HTTP/1.0\r\nHost: a\r\nConnection: keep-alive\r\n\r\n", std::move(h10_r));
    auto head_p = prepare_stream("HEAD / HTTP/1.1\r\nHost: a\r\n\r\n", std::move(head_r));
    EXPECT_TRUE(te_p.response_head_plan().framing().kind() == http1_framing_kind::chunked && emit_head(te_p.response(), te_p.response_head_plan()).find("Content-Length:") == std::string::npos && h10_p.response_head_plan().framing().kind() == http1_framing_kind::known_length && h10_p.connection_plan().close_policy() == ruvia::http1_close_policy::allow_reuse && head_p.response_head_plan().framing().kind() != http1_framing_kind::known_length);

    for (const auto fr : {http_response_stream_framing(http1_framing_kind::close_delimited), http_response_stream_framing(http1_framing_kind::chunked), http_response_stream_framing(http_multiplexed_frames{})}) {
        const bool carries = fr != http_response_stream_framing(http1_framing_kind::close_delimited);
        for (const auto m : {http_known_method::get, http_known_method::head}) {
            http_response r;
            r.header("Trailer", "X-Checksum");
            const auto plan = ruvia::plan_http_response_stream_commit(fr, m, http_status::ok, http_response_trailer_intent::present);
            const bool open = carries && m == http_known_method::get;
            const auto prep = ruvia::prepare_http_response_stream_head(std::move(r), plan);
            ASSERT_TRUE(plan.trailer_intent_allowed() && plan.trailers_available() == open && prep.has_value() && prep->response().header("Trailer").has_value() == open);
            if (m == http_known_method::head) {
                EXPECT_EQ(prep->commit_plan().head_disposition(), ruvia::http_response_stream_head_disposition::message_ended);
            } else if (open) {
                EXPECT_EQ(prep->commit_plan().head_disposition(), ruvia::http_response_stream_head_disposition::body_open);
            }
        }
        if (carries) {
            for (const auto st : {ruvia::http_status_code(199), http_status::no_content, http_status::reset_content, http_status::not_modified}) {
                const auto plan = ruvia::plan_http_response_stream_commit(fr, http_known_method::get, st, http_response_trailer_intent::present);
                EXPECT_FALSE(plan.trailer_intent_allowed());
                if (st.value() >= 200) {
                    http_response r;
                    r.status(st);
                    EXPECT_FALSE(ruvia::prepare_http_response_stream_head(std::move(r), plan).has_value());
                }
            }
        }
    }
}

TEST(Ruvia, response_header_staging_vary_transfer_and_self_aliasing) {
    http_response resp, vary, big_vary, alias;
    auto staged = resp.headers().clone();
    staged.reserve(12);
    staged.header("Content-Type", "text/plain");
    staged.allow_methods({mbit(http_known_method::get), {}});
    staged.content_range({.offset_ = 0, .length_ = 4, .total_ = 10});
    staged.content_range_unsatisfied(10);
    resp.commit_headers(std::move(staged));
    EXPECT_TRUE(!staged.header("Content-Type") && resp.header("Content-Type") == "text/plain" && resp.header("Allow") == "GET" && resp.header("Content-Range") == "bytes */10");
    staged.header("Content-Type", "application/json");
    EXPECT_EQ(resp.header("Content-Type"), "text/plain");

    resp.content_range({.offset_ = 5, .length_ = 3, .total_ = 10});
    for (const auto bad : {std::numeric_limits<std::int64_t>::min(), std::int64_t{-1}}) {
        EXPECT_THROW(resp.content_range({.offset_ = bad, .length_ = 3, .total_ = 10}), std::exception);
        EXPECT_THROW(resp.content_range({.offset_ = 5, .length_ = bad, .total_ = 10}), std::exception);
        EXPECT_THROW(resp.content_range({.offset_ = 5, .length_ = 3, .total_ = bad}), std::exception);
        EXPECT_THROW(resp.content_range_unsatisfied(bad), std::exception);
    }
    EXPECT_EQ(resp.header("Content-Range"), "bytes 5-7/10");

    const auto cloned = [] {
        http_response r;
        std::string s = "X-Originoriginal";
        r.header(std::string_view(s).substr(0, 8), std::string_view(s).substr(8));
        auto c = r.headers().clone();
        s.assign(s.size(), 'x');
        return c;
    }();
    EXPECT_EQ(cloned.header("X-Origin"), "original");

    vary.add_vary_token(" Origin ");
    vary.add_vary_token("Origin");
    vary.add_vary_token("  \t");
    vary.add_vary_token(" Accept\t");
    EXPECT_TRUE(vary.headers().size() == 1U && vary.header("Vary") == "Origin, Accept");
    EXPECT_THROW(vary.add_vary_token("bad token"), std::invalid_argument);
    vary.header("Vary", "Accept-Encoding, \"Origin, *\"");
    vary.header("Vary", "Accept-Language, oRiGiN", http_response_header_mode::append);
    vary.add_vary_token("Origin");
    vary.add_vary_token("Cookie");
    EXPECT_EQ(vary.header("Vary"), "Accept-Encoding, \"Origin, *\", Accept-Language, oRiGiN, Cookie");
    vary.header("Vary", "Accept, *", http_response_header_mode::append);
    vary.add_vary_token("X-New");
    const std::string ext_v = "X-" + std::string(300, 'a');
    big_vary.header("Vary", "Origin");
    big_vary.header("Vary", ext_v, http_response_header_mode::append);
    big_vary.add_vary_token("Accept-Encoding");
    EXPECT_TRUE(vary.header("Vary") == "*" && big_vary.headers().size() == 1U && big_vary.header("Vary") == "Origin, " + ext_v + ", Accept-Encoding");

    for (const auto mode : {http_response_header_transfer::merge, http_response_header_transfer::assign, http_response_header_transfer::apply}) {
        http_response src, dst;
        src.header("X-Source", "one");
        src.header("Vary", "Origin", http_response_header_mode::append);
        src.header("Vary", "Accept", http_response_header_mode::append);
        src.header("Set-Cookie", "a=1");
        src.header("Set-Cookie", "b=2", http_response_header_mode::append);
        src.header("Content-Type", "text/csv");
        dst.body("payload");
        dst.header("X-Existing", "kept");
        dst.transfer_headers_from(src, mode);
        const bool is_assign = mode == http_response_header_transfer::assign;
        EXPECT_TRUE(dst.body() == "payload" && dst.headers().size() == (is_assign ? 6U : 7U) && dst.header("Content-Type").value_or("") == (is_assign ? "" : "text/csv"));
        dst.header("Set-Cookie", "a=3", http_response_header_mode::append);
        dst.header("Vary", "Cookie");
        EXPECT_TRUE(dst.headers().size() == (is_assign ? 5U : 6U) && dst.header("Set-Cookie") == "a=3" && dst.header("Vary") == "Cookie");
    }
    ruvia::http_response_headers self_f, pdst, psrc;
    self_f.header("Set-Cookie", "a=first; Path=/");
    self_f.header("Set-Cookie", "b=second", http_response_header_mode::append);
    for (const auto mode : {http_response_header_transfer::merge, http_response_header_transfer::assign, http_response_header_transfer::apply}) {
        self_f.transfer_from(self_f, mode);
        EXPECT_TRUE(self_f.size() == 2U && self_f.begin()[1].value() == "b=second");
    }
    EXPECT_THROW(self_f.transfer_from(self_f, static_cast<http_response_header_transfer>(255)), std::invalid_argument);

    for (const auto& [k, v, m] : std::array<std::tuple<std::string_view, std::string_view, http_response_header_mode>, 6>{{{"Set-Cookie", "a=old", http_response_header_mode::replace}, {"X-List", "first", http_response_header_mode::append}, {"X-Tag", "one", http_response_header_mode::replace}, {"X-List", "second", http_response_header_mode::append}, {"Set-Cookie", "b=old", http_response_header_mode::append}, {"Vary", "Origin", http_response_header_mode::replace}}}) {
        pdst.header(k, v, m);
    }
    for (const auto& [k, v, m] : std::array<std::tuple<std::string_view, std::string_view, http_response_header_mode>, 7>{{{"x-list", "final", http_response_header_mode::replace}, {"Set-Cookie", "c=new", http_response_header_mode::replace}, {"x-tag", "one", http_response_header_mode::append}, {"X-Tag", "One", http_response_header_mode::append}, {"Vary", "Origin", http_response_header_mode::append}, {"X-Tag", "one", http_response_header_mode::append}, {"Vary", "Accept", http_response_header_mode::append}}}) {
        psrc.header(k, v, m);
    }
    pdst.transfer_from(psrc, http_response_header_transfer::assign);
    constexpr std::array<std::string_view, 7> paired{"final", "one", "Origin", "c=new", "One", "one", "Accept"};
    ASSERT_EQ(pdst.size(), paired.size());
    for (std::size_t i = 0; i < paired.size(); ++i) {
        EXPECT_EQ(pdst.begin()[i].value(), paired[i]);
    }
    for (const std::size_t n : {std::size_t{32}, std::size_t{300}}) {
        ruvia::http_response_headers ed, es;
        ed.header("X-Tag", "old");
        for (std::size_t i = 0; i < n; ++i) {
            ed.header("X-Key-" + std::to_string(i), "old");
            es.header("x-key-" + std::to_string(n - 1 - i), std::to_string(i));
        }
        ed.header("x-tag", "obsolete", http_response_header_mode::append);
        es.header("x-tag", "single");
        es.header("X-New", "same", http_response_header_mode::append);
        es.header("x-new", "same", http_response_header_mode::append);
        ed.transfer_from(es, http_response_header_transfer::apply);
        EXPECT_TRUE(ed.size() == n + 3U && ed.begin()->value() == "single" && ed.begin()[1].value() == std::to_string(n - 1) && ed.begin()[n + 2].name() == "x-new");
    }
    for (const auto mode : {http_response_header_transfer::merge, http_response_header_transfer::apply}) {
        ruvia::http_response_headers cd, cs;
        for (const auto v : {"sid2=long; Path=/", "sid=old; Path=/", "sid=local; Path=/shop", "sid=prior; Domain=EXAMPLE.test"}) {
            cd.header("Set-Cookie", v, http_response_header_mode::append);
        }
        for (const auto v : {"sid=fresh; Path=/", "sid=next; Domain=example.test", "sid=separate; Path=/; Secure; Partitioned"}) {
            cs.header("Set-Cookie", v, http_response_header_mode::append);
        }
        cd.transfer_from(cs, mode);
        cs.remove_header("Set-Cookie");
        ASSERT_EQ(cd.size(), 2U);
        EXPECT_EQ(cd.begin()[0].value(), "sid2=long; Path=/");
        EXPECT_EQ(cd.begin()[1].value(), "sid=separate; Path=/; Secure; Partitioned");
    }

    alias.header("X-Owned", "X-CopyValue");
    const auto ex = *alias.header("X-Owned");
    alias.header(ex.substr(0, 6), ex.substr(6));
    alias.header("X-Owned", "replaced-with-longer-owned-header-value");
    alias.header("X-Owned", alias.header("X-Owned")->substr(14));
    const auto borrowed_val = *alias.header("X-Copy");
    alias.header("X-List", {}, http_response_header_mode::append);
    for (int i = 0; i < 64; ++i) {
        alias.header("X-List", borrowed_val, http_response_header_mode::append);
    }
    alias.header("Allow", "FOO, BAR");
    const auto cur_allow = *alias.header("Allow");
    const std::array reordered{cur_allow.substr(5), cur_allow.substr(0, 3)};
    alias.allow_methods({0, reordered});
    EXPECT_TRUE(alias.header("X-Copy") == "Value" && alias.header("X-Owned") == "longer-owned-header-value" && alias.headers().size() == 68U && alias.header("Allow") == "BAR, FOO");
}

TEST(Ruvia, allow_header_and_cookie_plan_formatting_limits_and_validation) {
    http_response r, ck, lim, part;
    ruvia::http_methods methods;
    methods.add(http_known_method::get);
    methods.add("POST");
    methods.add("GET");
    methods.add(http_known_method::head);
    r.allow_methods(methods);
    EXPECT_EQ(r.header("Allow"), "GET, POST, HEAD");
    r.allow_methods({mbit(http_known_method::connect), {}});
    EXPECT_EQ(r.header("Allow"), "CONNECT");
    std::string ext = "PROPFIND";
    ruvia::http_methods mixed;
    mixed.add(http_known_method::get);
    mixed.add(http_known_method::options);
    mixed.add(http_known_method::connect);
    mixed.add(ext);
    mixed.add(ext);
    ext.assign("CHANGED!");
    r.allow_methods(mixed);
    EXPECT_EQ(r.header("Allow"), "GET, OPTIONS, CONNECT, PROPFIND");
    const std::array<std::string_view, 2> custom{"custom", "!#$%&'*+-.^_`|~"};
    r.allow_methods({mbit(http_known_method::get), custom});
    EXPECT_EQ(r.header("Allow"), "GET, custom, !#$%&'*+-.^_`|~");

    r.allow_methods({});
    r.status(http_status::method_not_allowed);
    const auto parsed_405 = ruvia::test::parse_wire("GET", emit_buffered(r));
    const auto* acc = parsed_405.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_TRUE(acc != nullptr && acc->head().status() == http_status::method_not_allowed && acc->head().unique_header("Allow").status_ == ruvia::unique_lookup_status::found && acc->head().header("Allow") == std::optional(std::string_view{}));
    ruvia::http_methods variants;
    variants.add("GET");
    variants.add("get");
    variants.add("PROPFIND");
    variants.add("PropFind");
    r.allow_methods(variants);
    EXPECT_NE(emit_buffered(r).find("\r\nAllow: GET, get, PROPFIND, PropFind\r\n"), std::string::npos);

    for (const std::string_view bad : {std::string_view{}, std::string_view("BAD METHOD"), std::string_view("GET, POST"), std::string_view("BAD\r\nX-Injected: yes"), std::string_view("BAD\0METHOD", 10), std::string_view("BAD\xff", 4)}) {
        http_response guard;
        guard.header("Allow", "GET");
        const std::array invalid{std::string_view("PROPFIND"), bad};
        EXPECT_THROW(guard.allow_methods({mbit(http_known_method::post), invalid}), std::invalid_argument);
        EXPECT_THROW(variants.add(bad), std::invalid_argument);
        EXPECT_EQ(guard.header("Allow"), "GET");
    }

    ck.header("Set-Cookie", "first=one");
    ck.set_cookie(ruvia::set_cookie_plan("second", "two", {}));
    EXPECT_EQ(ck.headers().size(), 2U);
    ck.header("Set-Cookie", "final=three");
    EXPECT_TRUE(ck.headers().size() == 1U && ck.header("Set-Cookie") == "final=three");

    const std::string max_path(1024, '/'), max_val(4096 - 12, 'v');
    const ruvia::cookie_options opt{.path_ = max_path, .prefix_ = ruvia::cookie_prefix::secure, .secure_ = ruvia::cookie_attribute_policy::emit};
    lim.set_cookie(ruvia::set_cookie_plan("sid", max_val, opt));
    lim.set_cookie(ruvia::set_cookie_plan("sid", max_val, opt));
    EXPECT_EQ(lim.headers().size(), 1U);

    const ruvia::cookie_options p_opt{.secure_ = ruvia::cookie_attribute_policy::emit, .partitioned_ = ruvia::cookie_attribute_policy::emit};
    const ruvia::cookie_options o_opt{.secure_ = ruvia::cookie_attribute_policy::emit};
    part.set_cookie(ruvia::set_cookie_plan("session", "p1", p_opt));
    part.set_cookie(ruvia::set_cookie_plan("session", "o1", o_opt));
    part.set_cookie(ruvia::set_cookie_plan("session", "p2", p_opt));
    part.header("Set-Cookie", "session=o-final; Path=/; Secure", http_response_header_mode::append);
    part.header("Set-Cookie", "session=p-final; Path=/; Secure; Partitioned", http_response_header_mode::append);
    ASSERT_EQ(part.headers().size(), 1U);
    EXPECT_EQ(part.header("Set-Cookie"), "session=p-final; Path=/; Secure; Partitioned");
}

TEST(Ruvia, content_disposition_sender_grammar_and_received_metadata) {
    constexpr std::string_view valid = R"(attachment; filename = "EURO; \"rates\", 1"; FILENAME*=utf-8'en-GB'%e2%82%AC%20rates; x*=opaque)";
    http_response response;
    response.header("Content-Disposition", valid);
    EXPECT_EQ(response.header("content-disposition"), valid);
    for (const auto value : {"inline", "custom; file=one", "inline; filename=\"\"", "attachment; filename*=UTF-8''", "inline; filename*=UTF-8'zh-Hant'%F0%9F%93%84+%27%2A%25"}) {
        EXPECT_TRUE(ruvia::is_valid_http_response_field("Content-Disposition", value)) << value;
    }
    for (const auto bad : {"", "inline, attachment", "attachment;", "attachment;; a=b", "inline; a", "inline; =name", "inline; bad name=x", "inline; filename=a b", "inline; filename=\"open", "inline; filename=a; FileName=b", "inline; X=a; x=b", "inline; filename*=UTF-8''a; FILENAME*=UTF-8''b", "inline; filename*=\"UTF-8''name\"", "inline; filename*=ISO-8859-1''a", "inline; filename*=UTF-8'en", "inline; filename*=UTF-8'en_US'file", "inline; filename*=UTF-8''a*b", "inline; filename*=UTF-8''a'b", "inline; filename*=UTF-8''%", "inline; filename*=UTF-8''%0g", "inline; filename*=UTF-8''%C0%AF", "inline; filename*=UTF-8''%E2%82", "inline; filename*=UTF-8''%E2x%82%AC", "inline; filename*=UTF-8''%ED%A0%80"}) {
        EXPECT_FALSE(ruvia::is_valid_http_response_field("cOnTeNt-DiSpOsItIoN", bad)) << bad;
        EXPECT_THROW(response.header("content-disposition", bad), std::invalid_argument) << bad;
    }
    EXPECT_THROW(response.header("Content-Disposition", R"(inline; filename="a\;b")"), std::invalid_argument);
    EXPECT_THROW(response.header("Connection", "Content-Disposition"), std::invalid_argument);
    EXPECT_THROW(response.header("content-disposition", "inline", http_response_header_mode::append), std::invalid_argument);
    EXPECT_EQ(response.header("Content-Disposition"), valid);
    constexpr std::array repeated{http_header_view{"Content-Disposition", "inline"}, http_header_view{"content-disposition", "attachment"}};
    std::array<char, 128> buffer{};
    const auto interim = ruvia::prepare_http1_interim_response_head(http_interim_response_head(http_status::early_hints, repeated), buffer);
    EXPECT_TRUE(std::holds_alternative<http_response_head_error>(interim));
    std::string parameters = "inline";
    for (unsigned i = 0; i < 64; ++i) {
        parameters.append("; x").append(std::to_string(i)).append("=v");
    }
    EXPECT_TRUE(ruvia::is_valid_http_response_field("Content-Disposition", parameters));
    EXPECT_FALSE(ruvia::is_valid_http_response_field("Content-Disposition", parameters + "; next=v"));
    constexpr std::array received{http_header_view{"Content-Disposition", R"(attachment; filename="a\;b"; filename*=ISO-8859-1''caf%E9)"}};
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(response, received));
    EXPECT_NE(emit_buffered(response).find("Content-Disposition: attachment; filename=\"a\\;b\"; filename*=ISO-8859-1''caf%E9\r\n"), std::string::npos);
}

TEST(Ruvia, generated_set_cookie_checks_storage_constraints_independent_of_attribute_order) {
    for (const auto value : {"__Host-id=x; Path=/; Secure", "__secure-id=x; secure", "id=x; SameSite=None; Partitioned; Secure", "id=x; Secure; Partitioned; SameSite=Lax"}) {
        EXPECT_TRUE(ruvia::is_valid_http_response_field("Set-Cookie", value)) << value;
    }
    for (const auto value : {"__Host-id=x; Secure", "__Host-id=x; Path=/; Secure; Domain=example.test", "__hOsT-id=x; Secure; Path=/app", "__Secure-id=x", "id=x; SameSite=None", "id=x; Partitioned; SameSite=Lax", "id=x; Secure; Partitioned=1"}) {
        EXPECT_FALSE(ruvia::is_valid_http_response_field("Set-Cookie", value)) << value;
    }
    const auto pair = "a=" + std::string(4095, 'x');
    const auto path = "a=x; Path=" + std::string(1024, '/');
    const auto age = "a=x; Max-Age=" + std::string(1024, '1');
    const auto extension = "a=x; Ext = " + std::string(1024, 'v');
    for (const auto* value : {&pair, &path, &age, &extension}) {
        EXPECT_TRUE(ruvia::is_valid_http_response_field("Set-Cookie", *value));
        EXPECT_FALSE(ruvia::is_valid_http_response_field("Set-Cookie", *value + 'x'));
    }
}

TEST(Ruvia, set_cookie_sender_grammar_and_received_lines_remain_distinct) {
    http_response generated;
    constexpr std::string_view valid = R"(sid="a=b"; Path=/my path; Max-Age=10; Expires=Wed, 09 Jun 2027 10:18:14 GMT; Domain=example.test; Secure; HttpOnly; SameSite=None; Priority=High; X = some value)";
    generated.header("Set-Cookie", valid);
    EXPECT_TRUE(ruvia::is_valid_http_response_field("Set-Cookie", "sid=x; Expires=Sat, 31 Dec 2016 23:59:59 GMT"));
    EXPECT_FALSE(ruvia::is_valid_http_response_field("Set-Cookie", "sid=x; Expires=Sat, 31 Dec 2016 23:59:60 GMT"));
    for (const auto bad : {"opaque", "=value", "a =b", "a= value", "a=b c", "a=1;", "a=b; Path =/", "a=b; Path= /", "a=b; Path=/; PATH=/x", "a=b; Domain=.example.test", "a=b; Secure=1", "a=b; Secure =1", "a=b; HttpOnly; httponly", "a=b; SameSite=maybe", "a=b; Max-Age=0", "a=b; Max-Age=010", "a=b; Expires=01 Jan 1970 0:0:0", "a=b; X=A; x = B", "a=b; X=\x80"}) {
        EXPECT_FALSE(ruvia::is_valid_http_response_field("Set-Cookie", bad)) << bad;
        EXPECT_THROW(generated.header("set-cookie", bad, http_response_header_mode::append), std::invalid_argument) << bad;
    }
    ASSERT_EQ(generated.headers().size(), 1U);
    EXPECT_EQ(generated.header("Set-Cookie"), valid);
    constexpr std::array distinct{http_header_view{"Set-Cookie", "a=1"}, http_header_view{"set-cookie", "A=2"}};
    std::array<char, 64> buffer{};
    const auto interim = ruvia::prepare_http1_interim_response_head(http_interim_response_head(http_status::early_hints, distinct), buffer);
    const auto* head = std::get_if<ruvia::prepared_http1_interim_response>(&interim);
    ASSERT_NE(head, nullptr);
    EXPECT_NE(head->head().find("a=1\r\nset-cookie: A=2\r\n"), std::string_view::npos);
    constexpr std::array duplicate{http_header_view{"Set-Cookie", "a=1"}, http_header_view{"set-cookie", "a=2"}};
    EXPECT_TRUE(interim_rejects_untouched(duplicate, '#'));

    http_response cached;
    constexpr std::array received{http_header_view{"Set-Cookie", "sid =old; Path=/"}, http_header_view{"Set-Cookie", "opaque"}, http_header_view{"Set-Cookie", "sid=other; Path=/app"}};
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(cached, received));
    http_response copy;
    copy.header("Set-Cookie", "sid=local");
    copy.transfer_headers_from(cached, http_response_header_transfer::apply);
    EXPECT_NE(emit_buffered(copy).find("Set-Cookie: sid =old; Path=/\r\nSet-Cookie: opaque\r\nSet-Cookie: sid=other; Path=/app\r\n"), std::string::npos);
    copy.set_cookie(ruvia::set_cookie_plan("sid", "new"));
    cached.transfer_headers_from(generated, http_response_header_transfer::merge);
    ASSERT_EQ(copy.headers().size(), 2U);
    ASSERT_EQ(cached.headers().size(), 2U);
    EXPECT_EQ(copy.header("Set-Cookie"), "sid=new; Path=/");
    EXPECT_EQ(cached.header("Set-Cookie"), valid);
    EXPECT_EQ(copy.headers().begin()[1].value(), "opaque");
    EXPECT_EQ(cached.headers().begin()[1].value(), "opaque");
}

TEST(Ruvia, http1_connect_and_upgrade_head_preparation) {
    for (const auto ver : {http_protocol_version::http10, http_protocol_version::http11}) {
        for (unsigned st = 200; st != 300; ++st) {
            http_response r;
            r.status(ruvia::http_status_code(st));
            r.header("x-tunnel", "established");
            const auto plan = ruvia::prepare_http1_connect_response_head(r, ver);
            if (r.status() == http_status::partial_content) {
                // A tunnel cannot enclose a range of a representation.
                ASSERT_FALSE(plan);
                EXPECT_EQ(plan.error(), http_response_head_error::invalid_message);
                continue;
            }
            ruvia::http_response_head_buffer head;
            ASSERT_TRUE(plan && ruvia::append_http1_response_head(r, head, *plan));
            EXPECT_TRUE(head.view().starts_with("HTTP/1.1 ") && head.view().find("x-tunnel: established\r\n") != std::string_view::npos && head.view().find("Content-Length:") == std::string_view::npos && head.view().find("Transfer-Encoding:") == std::string_view::npos && head.view().ends_with("\r\n\r\n"));
        }
    }
    for (const auto& [name, val] : std::array<std::pair<std::string_view, std::string_view>, 2>{{{"Content-Length", "0"}, {"Transfer-Encoding", "chunked"}}}) {
        http_response r;
        r.header(name, val);
        EXPECT_FALSE(ruvia::prepare_http1_connect_response_head(r, http_protocol_version::http11).has_value());
    }
    http_response bad_conn;
    bad_conn.status(http_status::forbidden);
    EXPECT_FALSE(ruvia::prepare_http1_connect_response_head(bad_conn, http_protocol_version::http11).has_value());
    bad_conn.status(http_status::ok);
    bad_conn.body("HTTP payload");
    EXPECT_FALSE(ruvia::prepare_http1_connect_response_head(bad_conn, http_protocol_version::http11).has_value());

    constexpr std::string_view offer = "GET /chat HTTP/1.1\r\nHost: example.test\r\nConnection: keep-alive, Upgrade\r\nUpgrade: echo/1, other\r\n\r\n";
    for (const auto& [wire, expected] : std::array<std::pair<std::string_view, bool>, 8>{{{offer, true}, {"GET / HTTP/1.1\r\nHost: x\r\nconnection: UPGRADE\r\nupgrade: Echo\r\n\r\n", true}, {"GET / HTTP/1.1\r\nHost: x\r\nConnection: keep-alive\r\nConnection: upgrade\r\nUpgrade: , echo\r\n\r\n", true}, {"GET / HTTP/1.1\r\nHost: x\r\nUpgrade: echo\r\n\r\n", false}, {"GET / HTTP/1.1\r\nHost: x\r\nConnection: upgrade\r\n\r\n", false}, {"GET / HTTP/1.1\r\nHost: x\r\nConnection: upgrade\r\nUpgrade: ,\r\n\r\n", false}, {"GET / HTTP/1.0\r\nHost: x\r\nConnection: upgrade\r\nUpgrade: echo\r\n\r\n", false}, {"CONNECT example.test:443 HTTP/1.1\r\nHost: example.test:443\r\nConnection: upgrade\r\nUpgrade: echo\r\n\r\n", false}}}) {
        const auto parsed = ruvia::test::parse_http1_request_message(wire);
        ASSERT_TRUE(parsed.complete());
        EXPECT_EQ(ruvia::http1_request_offers_upgrade(parsed.state_.request()), expected);
    }

    http_response required;
    required.status(http_status::upgrade_required);
    EXPECT_THROW((void)emit_buffered(required), std::invalid_argument);
    required.header("Connection", "close, Upgrade");
    required.header("Upgrade", "echo/1");
    const auto required_plan = ruvia::plan_http1_buffered_response_head(ruvia::plan_buffered_http_response_write(http_known_method::get, required), ruvia::http1_request_connection_plan::http11_close());
    EXPECT_NE(emit_head(required, required_plan).find("\r\nUpgrade: echo/1\r\n"), std::string::npos);

    http_response def_up, exp_up, hop_up, r_no_offer, r_body;
    def_up.header("x-tunnel", "echo");
    const auto h1 = upgrade_head(def_up, offer);
    exp_up.header("Upgrade", "OTHER");
    exp_up.header("Connection", "upgrade");
    const auto h2 = upgrade_head(exp_up, offer);
    hop_up.header("Connection", "x-hop");
    hop_up.header("x-hop", "1");
    const auto h3 = upgrade_head(hop_up, offer);
    EXPECT_TRUE(def_up.status().value() == 200 && h1.starts_with("HTTP/1.1 101 Switching Protocols\r\n") && h1.find("\r\nUpgrade: echo/1\r\n") != std::string::npos && h1.find("\r\nConnection: Upgrade\r\n") != std::string::npos && h1.find("Content-Length:") == std::string::npos && h1.find("Transfer-Encoding:") == std::string::npos);
    EXPECT_TRUE(h2.find("\r\nUpgrade: OTHER\r\n") != std::string::npos && h2.find("echo/1") == std::string::npos && exp_up.headers().size() == 2U && h3.find("\r\nConnection: x-hop\r\n") != std::string::npos && h3.find("\r\nConnection: Upgrade\r\n") != std::string::npos);

    const auto refused = [](http_response& r, std::string_view req) {
        const auto n = r.headers().size();
        return upgrade_head(r, req).empty() && r.status().value() == 200 && r.headers().size() == n;
    };
    r_body.body("payload");
    EXPECT_TRUE(refused(r_no_offer, "GET / HTTP/1.1\r\nHost: x\r\nUpgrade: echo\r\n\r\n") && refused(r_body, offer));
    for (const auto& [k, v] : std::array<std::pair<std::string_view, std::string_view>, 7>{{{"Upgrade", "echo/2"}, {"Upgrade", "other, unoffered"}, {"Content-Length", "0"}, {"Transfer-Encoding", "chunked"}, {"Trailer", "X-Checksum"}, {"Connection", "close"}, {"Keep-Alive", "timeout=5"}}}) {
        http_response r;
        r.header(k, v);
        EXPECT_TRUE(refused(r, offer)) << k << "=" << v;
    }
}

TEST(Ruvia, http1_switch_keeps_the_negotiated_protocol_stack_until_write) {
    const auto incoming = ruvia::test::parse_http1_request_message("GET / HTTP/1.1\r\nHost: x\r\nConnection: Upgrade\r\nUpgrade: transport/V1, application, other\r\n\r\n");
    ASSERT_TRUE(incoming.complete());
    http_response response;
    response.header("Upgrade", "Transport/V1");
    response.header("Upgrade", "application", http_response_header_mode::append);
    const auto prepared = ruvia::prepare_http1_upgrade_response_head(response, incoming.state_.request());
    ASSERT_TRUE(prepared);
    // The prepared 101 head owns its validated fields independently, so later
    // mutations to the source http_response cannot alter the serialized stack.
    response.header("Upgrade", "unoffered");
    response.header("Connection", "close");
    response.body("not tunnel bytes");
    ruvia::http_response_head_buffer output;
    output.append("prefix");
    ASSERT_TRUE(ruvia::append_http1_response_head(*prepared, output));
    EXPECT_TRUE(output.view().starts_with("prefixHTTP/1.1 101 Switching Protocols\r\n"));
    EXPECT_NE(output.view().find("\r\nUpgrade: Transport/V1\r\n"), std::string_view::npos);
    EXPECT_NE(output.view().find("\r\nUpgrade: application\r\n"), std::string_view::npos);
    EXPECT_EQ(output.view().find("unoffered"), std::string_view::npos);
}

TEST(Ruvia, http1_handoffs_cannot_acquire_http_content_after_preparation) {
    const auto incoming = ruvia::test::parse_http1_request_message("GET / HTTP/1.1\r\nHost: x\r\nConnection: Upgrade\r\nUpgrade: example\r\n\r\n");
    ASSERT_TRUE(incoming.complete());
    {
        http_response response;
        const auto plan = ruvia::prepare_http1_connect_response_head(response, http_protocol_version::http11);
        ASSERT_TRUE(plan);
        ruvia::http_response_head_buffer output;
        for (const auto& [name, value] : std::array<std::pair<std::string_view, std::string_view>, 3>{{{"Content-Length", "0"}, {"Transfer-Encoding", "chunked"}, {"Trailer", "X-Checksum"}}}) {
            response.header(name, value);
            EXPECT_EQ(ruvia::append_http1_response_head(response, output, *plan), tl::unexpected(http_response_head_error::invalid_message)) << name;
            response.remove_header(name);
        }
        response.body("not tunnel bytes");
        EXPECT_EQ(ruvia::append_http1_response_head(response, output, *plan), tl::unexpected(http_response_head_error::invalid_message));
        EXPECT_TRUE(output.view().empty());
    }
    for (const auto& [name, value] : std::array<std::pair<std::string_view, std::string_view>, 3>{{{"Content-Length", "0"}, {"Transfer-Encoding", "chunked"}, {"Trailer", "X-Checksum"}}}) {
        http_response response;
        response.header(name, value);
        EXPECT_EQ(ruvia::prepare_http1_upgrade_response_head(response, incoming.state_.request()), tl::unexpected(http_response_head_error::invalid_message)) << name;
    }
    http_response with_body;
    with_body.body("not tunnel bytes");
    EXPECT_EQ(ruvia::prepare_http1_upgrade_response_head(with_body, incoming.state_.request()), tl::unexpected(http_response_head_error::invalid_message));
}

TEST(Ruvia, http1_interim_forwarding_preserves_received_dates_and_rejects_invalid_mixed_heads_atomically) {
    ruvia::response_headers fields;
    fields.forward("Expires", "@");
    fields.forward("Last-Modified", "Sun Nov  6 08:49:37 1994");
    fields.append("Date", "Thu, 01 Jan 1970 00:00:00 GMT");
    fields.forward("Set-Cookie", "id=one; Max-Age=0");
    fields.append("Set-Cookie", "id=two; Max-Age=0");
    const http_interim_response_head hints(http_status::early_hints, fields);
    ruvia::http_response_head_buffer output;
    output.append("prefix");
    EXPECT_EQ(ruvia::append_http1_interim_response_head(hints, output), tl::unexpected(http_response_head_error::invalid_message));
    EXPECT_EQ(output.view(), "prefix");

    fields.replace_at(4, "Set-Cookie", "id=two; Path=/");
    fields.forward("Set-Cookie", "id=three; Expires=Sunday, 06-Nov-94 08:49:37 GMT");
    const std::string padding(ruvia::response_head_stack_bytes, 'p');
    fields.append("X-Pad", padding);
    ASSERT_TRUE(ruvia::append_http1_interim_response_head(hints, output));
    EXPECT_EQ(output.view(), "prefixHTTP/1.1 103 Early Hints\r\nExpires: @\r\nLast-Modified: Sun Nov  6 08:49:37 1994\r\nDate: Thu, 01 Jan 1970 00:00:00 GMT\r\nSet-Cookie: id=one; Max-Age=0\r\nSet-Cookie: id=two; Path=/\r\nSet-Cookie: id=three; Expires=Sunday, 06-Nov-94 08:49:37 GMT\r\nX-Pad: " + padding + "\r\n\r\n");

    for (const auto& field : {http_header_view::forward("Content-Length", "1"), http_header_view::forward("Connection", "close"), http_header_view::forward("X-Bad", "a\r\nb"), http_header_view::forward("Bad Name", "value")}) {
        const std::array bad{field};
        EXPECT_TRUE(interim_rejects_untouched(bad, '#'));
    }
}

TEST(Ruvia, http1_interim_response_writer_formatting_aliasing_and_transaction_safety) {
    std::array<char, 256> buf{};
    const auto c100 = ruvia::prepare_http1_interim_response_head(http_interim_response_head(http_status::continue_), buf);
    const auto* p100 = std::get_if<ruvia::prepared_http1_interim_response>(&c100);
    ASSERT_TRUE(p100 != nullptr && p100->head() == "HTTP/1.1 100 Continue\r\n\r\n" && p100->connection_disposition() == ruvia::http1_interim_connection_disposition::unchanged);

    const http_header_view hints[]{{"Link", R"(</style.css>; rel=preload; as=style; title="screen, print")"}, {"Content-Type", "text/html; charset=utf-8"}, {"Link", R"(</app.js>; rel=preload; as=script)"}, {"X-Hint", "warm"}};
    const auto c103 = ruvia::prepare_http1_interim_response_head(http_interim_response_head(http_status::early_hints, hints), buf);
    ASSERT_NE(std::get_if<ruvia::prepared_http1_interim_response>(&c103), nullptr);
    EXPECT_EQ(std::get<ruvia::prepared_http1_interim_response>(c103).head(), "HTTP/1.1 103 Early Hints\r\nLink: </style.css>; rel=preload; as=style; title=\"screen, print\"\r\nContent-Type: text/html; charset=utf-8\r\nLink: </app.js>; rel=preload; as=script\r\nX-Hint: warm\r\n\r\n");

    const auto c199 = ruvia::prepare_http1_interim_response_head(http_interim_response_head(ruvia::http_status_code(199)), buf);
    ASSERT_TRUE(std::holds_alternative<ruvia::prepared_http1_interim_response>(c199) && std::get<ruvia::prepared_http1_interim_response>(c199).head() == "HTTP/1.1 199 \r\n\r\n");

    const http_header_view close_fields[]{{"Connection", "close, Upgrade"}, {"Upgrade", "example/1"}};
    const auto cclose = ruvia::prepare_http1_interim_response_head(http_interim_response_head(http_status::early_hints, close_fields), buf);
    const auto* pclose = std::get_if<ruvia::prepared_http1_interim_response>(&cclose);
    ASSERT_TRUE(pclose != nullptr && pclose->connection_disposition() == ruvia::http1_interim_connection_disposition::close_after_interim_response && pclose->head().find("Upgrade: example/1\r\n") != std::string_view::npos);

    constexpr std::string_view exp_alias = "HTTP/1.1 103 Early Hints\r\nX-Hint: warm\r\nX-Next: ready\r\n\r\n";
    for (const std::size_t off : {std::size_t{0}, std::size_t{24}, std::size_t{32}}) {
        std::array<char, 128> out;
        out.fill('#');
        constexpr std::string_view raw = "X-HintwarmX-Nextready";
        std::ranges::copy(raw, out.begin() + off);
        const std::string_view in(out.data() + off, raw.size());
        const std::array f{http_header_view(in.substr(0, 6), in.substr(6, 4)), http_header_view(in.substr(10, 6), in.substr(16, 5))};
        const auto res = ruvia::prepare_http1_interim_response_head(http_interim_response_head(http_status::early_hints, f), out);
        const auto* p = std::get_if<ruvia::prepared_http1_interim_response>(&res);
        ASSERT_TRUE(p != nullptr && p->head() == exp_alias && p->head().data() == out.data() && out[exp_alias.size()] == '#');
    }

    std::array<char, 8> tiny;
    tiny.fill('#');
    const auto small = ruvia::prepare_http1_interim_response_head(http_interim_response_head(http_status::continue_), tiny);
    const auto* too_small = std::get_if<ruvia::http1_interim_response_buffer_too_small>(&small);
    EXPECT_TRUE(too_small != nullptr && too_small->required_head_bytes() == 25U && std::ranges::all_of(tiny, [](char c) {
        return c == '#';
    }));
    for (const auto& f : std::array<http_header_view, 15>{{{"Bad Name", "v"}, {"X-Test", "a\r\nb"}, {"Content-Encoding", "gzip;level=9"}, {"Via", "1.1"}, {"Authentication-Info", "a =x"}, {"Content-Type", "not a media type"}, {"Content-Type", ""}, {"Content-Length", "0"}, {"Transfer-Encoding", "chunked"}, {"Trailer", "X-Checksum"}, {"TE", "trailers"}, {"Connection", ","}, {"Connection", "close, date"}, {"Keep-Alive", "timeout=5"}, {"Upgrade", "example/1"}}}) {
        EXPECT_TRUE(interim_rejects_untouched(std::span(&f, 1), '@')) << f.name();
    }
    for (const auto field : {http_header_view{"Server", "edge/"}, {"Forwarded", "for=unknown"}, {"Content-Range", "bytes */*"}, {"Proxy-Authenticate", "Basic realm = x"}}) {
        EXPECT_TRUE(interim_rejects_untouched(std::span(&field, 1), '@')) << field.name();
    }
    const http_header_view duplicate_priority[]{{"Priority", "i, u=2"}, {"priority", "i=?0"}};
    EXPECT_TRUE(interim_rejects_untouched(duplicate_priority, '@'));
    const http_header_view duplicate_parameter[]{{"WWW-Authenticate", "Digest realm=x"}, {"www-authenticate", "REALM=y"}};
    EXPECT_TRUE(interim_rejects_untouched(duplicate_parameter, '@'));
    const http_header_view dup_srv[]{{"Server", "one"}, {"server", "two"}}, bad_upg[]{{"Connection", "Upgrade"}, {"Upgrade", "bad protocol"}};
    std::vector<http_header_view> many(80, http_header_view("X-Hint", "value"));
    std::array<char, 2048> many_buf{};
    const std::string huge(ruvia::max_http_header_bytes, 'x');
    const http_header_view oversized[]{{"X-Hint", huge}};
    EXPECT_TRUE(interim_rejects_untouched(dup_srv, '@') && interim_rejects_untouched(bad_upg, '@') && std::holds_alternative<ruvia::prepared_http1_interim_response>(ruvia::prepare_http1_interim_response_head(http_interim_response_head(http_status::early_hints, many), many_buf)) && interim_rejects_untouched(oversized, '!'));
}

TEST(Ruvia, http_header_lookups_and_client_head_borrow_and_transfer_storage) {
    const std::vector<ruvia::http_header> fields{{"X-Test", std::string(128, 't')}, {"x-test", "second"}, {"X-Other", "other"}};
    const auto first = ruvia::find_first_http_header(std::span<const ruvia::http_header>(fields), "x-TEST");
    const auto wrapped = ruvia::find_first_http_header(ruvia::http_header_range_view{std::span<const ruvia::http_header>(fields)}, "x-TEST");
    const auto uniq = ruvia::find_unique_http_header(std::span<const ruvia::http_header>(fields).first(1), "x-TEST");
    EXPECT_TRUE(first && first->data() == fields[0].value().data() && wrapped && wrapped->data() == fields[0].value().data() && uniq.status_ == ruvia::unique_lookup_status::found && uniq.value_.data() == fields[0].value().data() && ruvia::find_unique_http_header(fields, "X-Test").status_ == ruvia::unique_lookup_status::repeated && !ruvia::find_first_http_header(fields, "missing") && ruvia::find_unique_http_header(fields, "missing").status_ == ruvia::unique_lookup_status::absent);

    const std::array interim_f{http_header_view("X-Test", "value")};
    const auto ifirst = ruvia::find_first_http_header(http_interim_response_head(http_status::early_hints, interim_f), "x-test");
    const auto iuniq = ruvia::find_unique_http_header(http_interim_response_head(http_status::early_hints, interim_f), "x-test");
    EXPECT_TRUE(ifirst && ifirst->data() == interim_f[0].value().data() && iuniq.status_ == ruvia::unique_lookup_status::found && iuniq.value_.data() == interim_f[0].value().data());

    const auto cc_vec = ruvia::parse_cache_control(std::vector<ruvia::http_header>{{"Cache-Control", "public, max-age=60"}});
    http_response cc_resp;
    cc_resp.header("Cache-Control", "no-store");
    EXPECT_TRUE(cc_vec.is_public() && cc_vec.max_age() == 60U && ruvia::parse_cache_control(std::move(cc_resp)).no_store());

    auto parsed = ruvia::test::parse_wire("GET", "HTTP/1.1 200 OK\r\nContent-Length: 4\r\nX-Long: " + std::string(128, 'z') + "\r\n\r\n");
    auto* recv = parsed.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_NE(recv, nullptr);
    auto head = std::move(*recv).take_head();
    static_assert(std::same_as<decltype(head.headers()), const ruvia::http_header_block&>);
    ASSERT_EQ(head.headers().size(), 2U);
    const char* const raw_ptr = head.headers()[1].value().data();
    const auto taken = std::move(head).take_headers();
    EXPECT_TRUE(taken.size() == 2U && taken[1].value().data() == raw_ptr && head.headers().empty());
}
