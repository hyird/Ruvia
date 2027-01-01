#include <array>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "content_decoding_fixture.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_connect_udp.h"
#include "ruvia/http_header.h"
#include "ruvia/http_range.h"
#include "ruvia/http_representation.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "ruvia/outbound_bytes.h"

namespace {

using ruvia::http_header_view;
using ruvia::http_request;
using ruvia::http_response;
using ruvia::http_response_header_mode;
namespace http_status = ruvia::http_status;

template <typename value_type>
concept static_body_binds = requires(http_response& response, value_type&& value) { response.static_body(std::forward<value_type>(value)); };
static_assert(static_body_binds<ruvia::static_text>);
static_assert(!static_body_binds<ruvia::borrowed_text> && !static_body_binds<std::string_view> && !static_body_binds<const char (&)[3]> && !static_body_binds<std::string> && !static_body_binds<std::string&> && !static_body_binds<const std::string&>);

constexpr ruvia::http_selected_representation_metadata kRep{.length_ = 10, .etag_ = R"("v1")", .last_modified_ = std::time_t{784111777}, .strong_date_validator_ = true};
constexpr std::string_view kDate = "Sun, 06 Nov 1994 08:49:37 GMT";
constexpr ruvia::http_representation_response_options kRangeOpts{.range_policy_ = ruvia::http_range_request_policy::honor_byte_ranges};

http_request make_req(std::string_view method, std::initializer_list<http_header_view> fields = {}) {
    return ruvia::make_http_request(method, method == "CONNECT" ? "example.test:443" : "/", std::span<const http_header_view>(fields.begin(), fields.size()), {}).value();
}

auto plan_for(std::string_view method, std::initializer_list<http_header_view> fields, const ruvia::http_selected_representation_metadata& rep = kRep, ruvia::http_representation_response_options opts = {}) {
    return ruvia::plan_http_representation_response(make_req(method, fields), rep, opts);
}

bool is_full(const ruvia::http_representation_response_plan& p) noexcept {
    return p.full() != nullptr;
}
bool is_not_modified(const ruvia::http_representation_response_plan& p) noexcept {
    return p.not_modified() != nullptr;
}
bool is_precond_failed(const ruvia::http_representation_response_plan& p) noexcept {
    return p.precondition_failed() != nullptr;
}
bool is_partial(const ruvia::http_representation_response_plan& p) noexcept {
    return p.partial() != nullptr;
}
bool is_unsat(const ruvia::http_representation_response_plan& p) noexcept {
    return p.range_unsatisfiable() != nullptr;
}

std::vector<std::string_view> header_values(const http_response& resp, std::string_view name) {
    std::vector<std::string_view> out;
    for (const auto& h : resp.headers()) {
        if (ruvia::http_ascii_equals_ignore_case(h.name(), name)) {
            out.push_back(h.value());
        }
    }
    return out;
}

template <typename prepare_type, typename inspect_type>
void check_response_body_moves(prepare_type&& prepare, inspect_type&& inspect) {
    for (const bool assign : {false, true}) {
        http_response src;
        prepare(src);
        src.header("X-Source", "retained");
        std::optional<http_response> dst;
        if (assign) {
            dst.emplace();
            dst->body(std::string(256, 't'));
            *dst = std::move(src);
        } else {
            dst.emplace(std::move(src));
        }
        EXPECT_EQ(dst->header("X-Source"), "retained");
        inspect(*dst);
        EXPECT_TRUE(src.headers().empty() && src.body_bytes().empty() && !src.file_body().has_value() && !src.has_multipart_file_body() && !src.has_sequence_body() && !src.has_segmented_body() && src.body_segment_count() == 0U && ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, src).content_length() == 0U);
        src.body("source reused");
        EXPECT_EQ(src.body(), "source reused");
    }
}

std::size_t released_fds = 0;
ruvia::http_response_file_descriptor::native_type last_released_fd = 0;

void release_counted_fd(ruvia::http_response_file_descriptor::native_type value) noexcept {
    ++released_fds;
    last_released_fd = value;
}

struct reentrant_file_release final {
    std::size_t releases_{0};
    ruvia::http_response_file_descriptor* replacement_target_{nullptr};
    ruvia::http_response_file_descriptor* replacement_source_{nullptr};
    http_response* rewritten_response_{nullptr};

    ruvia::http_response_file_descriptor opened() & noexcept {
        return {reinterpret_cast<ruvia::http_response_file_descriptor::native_type>(this), release};
    }

    static void release(ruvia::http_response_file_descriptor::native_type value) noexcept {
        auto& rec = *reinterpret_cast<reentrant_file_release*>(value);
        ++rec.releases_;
        if (rec.replacement_target_ != nullptr) {
            *rec.replacement_target_ = std::move(*rec.replacement_source_);
        }
        if (rec.rewritten_response_ != nullptr) {
            rec.rewritten_response_->static_body(ruvia::static_text{"callback"});
        }
    }
};

template <typename T>
concept outbound_allows_rvalue_bytes = requires(T b) { std::move(b).bytes(); };
template <typename T>
concept outbound_allows_lvalue_take_text = requires(T& b) { b.take_text(); };
template <typename T>
concept outbound_allows_lvalue_take_bytes = requires(T& b) { b.take_bytes(); };

}  // namespace

TEST(Ruvia, representation_response_plan_eligibility_method_roles_and_precedence) {
    // Ineligible normal statuses skip preconditions and Range.
    for (const auto st : {http_status::not_found, http_status::temporary_redirect, http_status::not_implemented, http_status::method_not_allowed}) {
        for (const std::string_view m : {"GET", "UPDATE"}) {
            const auto p = plan_for(m, {{"If-None-Match", "*"}, {"If-Match", R"("stale")"}}, kRep, {.normal_status_ = st});
            EXPECT_TRUE(p.full() != nullptr && p.status() == st);
        }
    }
    EXPECT_TRUE(is_full(plan_for("GET", {{"Range", "bytes=1-2"}}, kRep, {.normal_status_ = http_status::created, .range_policy_ = ruvia::http_range_request_policy::honor_byte_ranges})));
    EXPECT_TRUE(is_not_modified(plan_for("GET", {{"If-None-Match", "*"}}, kRep, {.normal_status_ = http_status::created})));
    EXPECT_TRUE(is_full(plan_for("GET", {{"If-Match", R"("v1")"}}, kRep, {.normal_status_ = http_status::precondition_failed})));

    // Method-role matrix across standard and extension methods.
    for (const std::string_view m : {"GET", "HEAD"}) {
        EXPECT_EQ(plan_for(m, {{"If-None-Match", "*"}, {"Range", "bytes=2-4"}}, {.length_ = 10}, kRangeOpts).status(), http_status::not_modified);
        EXPECT_EQ(plan_for(m, {{"If-Match", R"("stale")"}}).status(), http_status::precondition_failed);
    }
    for (const std::string_view m : {"OPTIONS", "CONNECT", "TRACE"}) {
        EXPECT_TRUE(is_full(plan_for(m, {{"If-None-Match", "*"}, {"If-Match", R"("stale")"}, {"Range", "bytes=2-4"}}, kRep, kRangeOpts)));
    }
    for (const std::string_view m : {"POST", "PUT", "PATCH", "DELETE", "PROPFIND", "UPDATE", "MERGE", "get", "trace", "query"}) {
        EXPECT_EQ(plan_for(m, {{"If-None-Match", "*"}}, {.length_ = 10}).status(), http_status::precondition_failed);
        EXPECT_EQ(plan_for(m, {{"If-None-Match", R"(W/"v1")"}}).status(), http_status::precondition_failed);
        EXPECT_EQ(plan_for(m, {{"If-Match", R"(W/"v1")"}}).status(), http_status::precondition_failed);
        EXPECT_EQ(plan_for(m, {{"If-Unmodified-Since", "Sun, 06 Nov 1994 08:49:36 GMT"}}).status(), http_status::precondition_failed);
        EXPECT_EQ(plan_for(m, {{"If-Modified-Since", kDate}}).status(), http_status::ok);
        EXPECT_EQ(plan_for(m, {{"If-Match", "*"}}, {.length_ = 10}).status(), http_status::ok);
        EXPECT_EQ(plan_for(m, {{"Range", "bytes=2-4"}, {"If-Range", R"("v1")"}}, kRep, kRangeOpts).status(), http_status::ok);
        EXPECT_EQ(plan_for(m, {{"If-None-Match", "*"}}, kRep, {.normal_status_ = http_status::no_content}).status(), http_status::precondition_failed);
        EXPECT_TRUE(is_full(plan_for(m, {{"If-Match", R"("v1")"}}, kRep, {.normal_status_ = http_status::precondition_failed})));
    }
    EXPECT_TRUE(is_full(plan_for("HEAD", {{"Range", "bytes=2-4"}}, kRep, kRangeOpts)));

    // Presence precedence: empty If-None-Match suppresses IMS; failed If-Match beats INM & Range.
    EXPECT_TRUE(is_full(plan_for("GET", {{"If-None-Match", ""}, {"If-Modified-Since", "Sun, 06 Nov 1994 08:49:38 GMT"}})));
    EXPECT_TRUE(is_precond_failed(plan_for("GET", {{"If-Match", R"("stale")"}, {"If-None-Match", R"("v1")"}, {"Range", "bytes=2-4"}}, kRep, kRangeOpts)));
    EXPECT_TRUE(is_full(plan_for("GET", {{"If-Match", R"("v1")"}, {"If-Unmodified-Since", "Sun, 06 Nov 1994 08:49:36 GMT"}, {"If-None-Match", R"("stale")"}, {"If-Modified-Since", "Sun, 06 Nov 1994 08:49:38 GMT"}})));

    // Repeated date preconditions over raw HTTP/1 wire are ignored.
    for (const auto& [name, val] : std::array<std::pair<std::string_view, std::string_view>, 2>{{{"If-Modified-Since", "Sun, 06 Nov 1994 08:49:38 GMT"}, {"If-Unmodified-Since", "Sun, 06 Nov 1994 08:49:36 GMT"}}}) {
        for (const std::string_view m : {"GET", "HEAD", "POST"}) {
            for (const std::string_view first : {std::string_view{}, val}) {
                EXPECT_TRUE(is_full(plan_for(m, {{name, first}, {name, val}})));
                std::string wire = std::string(m) + " / HTTP/1.1\r\nHost: example.test\r\n" + std::string(name) + ": " + std::string(first) + "\r\n" + std::string(name) + ": " + std::string(val) + "\r\n\r\n";
                ruvia::http1_server_request_parser parser;
                ASSERT_TRUE(parser.parse(wire).holds<ruvia::decode_complete>());
                EXPECT_TRUE(is_full(ruvia::plan_http_representation_response(parser.request(), kRep)));
            }
        }
    }
    EXPECT_THROW((void)ruvia::plan_http_representation_response(make_req("GET"), kRep, {.range_policy_ = static_cast<ruvia::http_range_request_policy>(99)}), std::invalid_argument);
}

TEST(Ruvia, representation_response_plan_query_validates_and_ranges_the_equivalent_resource) {
    constexpr http_header_view type{"Content-Type", "application/sql"};
    EXPECT_EQ(plan_for("QUERY", {type, {"If-Modified-Since", kDate}}).status(), http_status::not_modified);
    EXPECT_EQ(plan_for("QUERY", {type, {"If-None-Match", R"(W/"v1")"}, {"Range", "bytes=2-4"}}, kRep, kRangeOpts).status(), http_status::not_modified);
    EXPECT_EQ(plan_for("QUERY", {type, {"If-Match", R"("stale")"}}).status(), http_status::precondition_failed);
    const auto partial = plan_for("QUERY", {type, {"Range", "bytes=2-4"}, {"If-Range", R"("v1")"}}, kRep, kRangeOpts);
    ASSERT_NE(partial.partial(), nullptr);
    EXPECT_TRUE(partial.authorized_by_if_range() && partial.partial()->offset_ == 2U && partial.partial()->length_ == 3U);
    EXPECT_EQ(plan_for("QUERY", {type, {"Range", "bytes=20-"}}, kRep, kRangeOpts).status(), http_status::range_not_satisfiable);
    EXPECT_TRUE(is_full(plan_for("QUERY", {type, {"Range", "bytes=20-"}, {"If-Range", R"("stale")"}}, kRep, kRangeOpts)));
}

TEST(Ruvia, representation_response_plan_ranges_coded_representations_if_range_and_lifetime) {
    const auto partial = plan_for("GET", {{"Range", "bytes=2-4"}}, kRep, kRangeOpts);
    ASSERT_TRUE(partial.partial() != nullptr && partial.status() == http_status::partial_content);
    EXPECT_TRUE(partial.partial()->offset_ == 2U && partial.partial()->length_ == 3U && !partial.authorized_by_if_range());

    EXPECT_TRUE(is_unsat(plan_for("GET", {{"Range", "bytes=20-"}}, kRep, kRangeOpts)));
    EXPECT_TRUE(is_unsat(plan_for("GET", {{"Range", "bytes=2-4"}}, {}, kRangeOpts)));
    EXPECT_EQ(plan_for("GET", {{"Range", "bytes=-1"}}, {}, kRangeOpts).status(), http_status::ok);
    EXPECT_TRUE(is_full(plan_for("GET", {{"Range", "bytes=2-4"}}, kRep)));
    for (const std::string_view bad : {"items=1-2", "bytes=garbage", "bytes=", ""}) {
        EXPECT_TRUE(is_full(plan_for("GET", {{"Range", bad}}, kRep, kRangeOpts)));
    }
    const auto multi = plan_for("GET", {{"Range", "bytes=1-2,4-5"}}, kRep, kRangeOpts);
    EXPECT_TRUE(multi.multipart_ranges() != nullptr && multi.multipart_ranges()->size() == 2U && !multi.authorized_by_if_range());

    // Empty comma-member limit preserves 416 up to 32 empty members and falls back to 200 past it.
    const std::string prefix = "bytes=" + std::string(32, ',');
    for (const std::string_view tail : {"20-", "20-29", "-0"}) {
        const std::string val = prefix + std::string(tail);
        EXPECT_EQ(plan_for("GET", {{"Range", val}}, kRep, kRangeOpts).status(), http_status::range_not_satisfiable);
    }
    const std::string over = prefix + ",20-";
    EXPECT_EQ(plan_for("GET", {{"Range", over}}, kRep, kRangeOpts).status(), http_status::ok);

    // RFC 9110 §8.4/§14.6: coded representations answer multiple ranges in full, single as 206, unsat as 416.
    auto coded = kRep;
    coded.content_coded_ = true;
    EXPECT_EQ(plan_for("GET", {{"Range", "bytes=0-1,4-5"}}, coded, kRangeOpts).status(), http_status::ok);
    EXPECT_TRUE(is_partial(plan_for("GET", {{"Range", "bytes=0-1"}}, coded, kRangeOpts)));
    EXPECT_TRUE(is_unsat(plan_for("GET", {{"Range", "bytes=20-30,40-50"}}, coded, kRangeOpts)));

    // RFC 9110 §15.3.7: authorized_by_if_range distinguishes conditional vs plain 206.
    for (const std::string_view range : {"bytes=2-4", "bytes=0-1,4-5"}) {
        const auto cond = plan_for("GET", {{"Range", range}, {"If-Range", R"("v1")"}}, kRep, kRangeOpts);
        EXPECT_TRUE(cond.status() == http_status::partial_content && cond.authorized_by_if_range());
    }
    EXPECT_FALSE(plan_for("GET", {}, kRep, kRangeOpts).authorized_by_if_range());

    // Resolved plan outlives mutated input strings and request.
    const auto retained = [] {
        std::string range = "bytes=2-4", etag = R"("temporary")";
        auto p = ruvia::plan_http_representation_response(make_req("GET", {{"Range", range}, {"If-Range", etag}}), {.length_ = 10, .etag_ = etag}, kRangeOpts);
        range.assign(range.size(), 'x');
        etag.assign(etag.size(), 'x');
        return p;
    }();
    ASSERT_TRUE(retained.partial() != nullptr && retained.status() == http_status::partial_content);
    EXPECT_TRUE(retained.partial()->offset_ == 2U && retained.partial()->length_ == 3U);
}

TEST(Ruvia, response_status_and_interim_head_status_ranges) {
    http_response resp;
    for (const auto bad : {http_status::continue_, http_status::switching_protocols, ruvia::http_status_code(199)}) {
        EXPECT_THROW(resp.status(bad), std::invalid_argument);
        EXPECT_EQ(resp.status(), http_status::ok);
    }
    EXPECT_NO_THROW(resp.status(http_status::ok));
    EXPECT_NO_THROW(resp.status(ruvia::http_status_code(599)));

    const http_header_view hints[]{{"Link", "</style.css>; rel=preload"}};
    const ruvia::http_interim_response_head early(http_status::early_hints, hints);
    EXPECT_TRUE(early.status() == http_status::early_hints && early.headers().size() == 1U && early.headers()[0].name() == "Link");
    for (const auto bad : {http_status::switching_protocols, http_status::ok, ruvia::http_status_code(599)}) {
        EXPECT_THROW((void)ruvia::http_interim_response_head(bad), std::invalid_argument);
    }
}

TEST(Ruvia, response_header_multiplicity_removal_set_cookie_and_take_headers) {
    http_response resp;
    EXPECT_FALSE(resp.header("X-Empty").has_value());
    resp.header("X-Empty", "");
    EXPECT_TRUE(resp.header("x-empty").has_value() && resp.header("x-empty")->empty());

    // Append preserves multiplicity across inline-to-heap spill; plain set collapses all occurrences.
    http_response spilled;
    spilled.header("X-Repeated", "first");
    for (int i = 0; i < 7; ++i) {
        spilled.header("X-Filler-" + std::to_string(i), "v");
    }
    spilled.header("x-repeated", "second", http_response_header_mode::append);
    EXPECT_TRUE(spilled.headers().size() == 9U && header_values(spilled, "X-Repeated").size() == 2U);
    spilled.header("X-Repeated", "replacement");
    EXPECT_TRUE(spilled.headers().size() == 8U && spilled.header("X-Repeated") == "replacement");
    spilled.header("Link", "</a>; rel=next", http_response_header_mode::append);
    spilled.header("link", "</b>; rel=prev", http_response_header_mode::append);
    spilled.header("LINK", "</final>; rel=self");
    EXPECT_EQ(header_values(spilled, "Link"), (std::vector<std::string_view>{"</final>; rel=self"}));

    // Set-Cookie append replaces the case-sensitive wire name; plain set collapses all lines.
    http_response cookies;
    cookies.header("Set-Cookie", "session=root-old; Path=/");
    cookies.header("Set-Cookie", "Session=upper; Path=/", http_response_header_mode::append);
    cookies.header("Set-Cookie", "session=admin; Path=/admin", http_response_header_mode::append);
    cookies.header("Set-Cookie", "session=domain-old; Path=/; Domain=Example.COM", http_response_header_mode::append);
    cookies.header("Set-Cookie", "session=root-new; Path=/", http_response_header_mode::append);
    cookies.header("Set-Cookie", "session=domain-new; Domain=example.com; Path=/", http_response_header_mode::append);
    EXPECT_EQ(header_values(cookies, "Set-Cookie"), (std::vector<std::string_view>{"session=domain-new; Domain=example.com; Path=/", "Session=upper; Path=/"}));
    cookies.header("Set-Cookie", "c=3");
    EXPECT_EQ(header_values(cookies, "Set-Cookie"), (std::vector<std::string_view>{"c=3"}));

    // Removal preserves unrelated fields across inline/spill and rebuilds known-header index.
    for (const int fillers : {0, 8}) {
        http_response r;
        r.header("Content-Type", "text/plain");
        r.header("Vary", "Accept-Encoding");
        r.header("Vary", "Origin", http_response_header_mode::append);
        for (int i = 0; i < fillers; ++i) {
            r.header("X-Filler-" + std::to_string(i), "v");
        }
        const auto base_size = r.headers().size();
        r.remove_header("content-length");
        r.remove_header("Set-Cookie");
        r.remove_header("X-Missing");
        EXPECT_EQ(r.headers().size(), base_size);
        r.header("Content-Length", "");
        r.remove_header("CONTENT-LENGTH");
        r.remove_header("vary");
        r.remove_header("Vary");
        EXPECT_TRUE(!r.header("Content-Length") && !r.header("Vary") && r.headers().size() == base_size - 2U);
        r.remove_header("Content-Type");
        EXPECT_FALSE(r.header("Content-Type").has_value());
        r.header("Content-Type", "application/json");
        EXPECT_EQ(header_values(r, "Content-Type"), (std::vector<std::string_view>{"application/json"}));
    }

    // take_headers preserves pointer identity, order, status, and body across capacities.
    for (const unsigned cap : {0U, 32U}) {
        http_response r;
        r.reserve_headers(cap);
        r.status(http_status::created);
        r.body("unchanged");
        r.header("Content-Type", "text/plain");
        const std::string big(512, 'x');
        r.header("X-Value", big);
        r.header("Link", "</first>; rel=first", http_response_header_mode::append);
        r.header("Link", "</second>; rel=next", http_response_header_mode::append);
        const auto* const storage = r.header("X-Value")->data();
        const auto taken = std::move(r).take_headers();
        EXPECT_TRUE(r.headers().empty() && r.status() == http_status::created && r.body() == "unchanged");
        r.header("X-Value", "replacement");
        ASSERT_EQ(taken.size(), 4U);
        EXPECT_TRUE(taken.header("content-type") == "text/plain" && taken.header("x-value") == big && taken.header("x-value")->data() == storage && taken.begin()[2].value() == "</first>; rel=first" && taken.begin()[3].value() == "</second>; rel=next");
    }
}

TEST(Ruvia, response_header_validation_injection_modes_and_control_lists) {
    http_response resp;
    EXPECT_THROW(resp.header("X-Test", "value", static_cast<http_response_header_mode>(255)), std::invalid_argument);
    EXPECT_TRUE(resp.headers().empty());

    // Single-value and framing fields forbid append; list/cookie fields allow append.
    for (const auto& [name, val] : std::array<std::pair<std::string_view, std::string_view>, 10>{{{"Content-Length", "5"}, {"Transfer-Encoding", "chunked"}, {"Location", "/next"}, {"Content-Type", "text/plain"}, {"ETag", "\"abc\""}, {"Access-Control-Allow-Origin", "https://example.com"}, {"Server", "ruvia"}, {"Age", "1"}, {"Expires", "Sun, 06 Nov 1994 08:49:37 GMT"}, {"Retry-After", "5"}}}) {
        EXPECT_THROW(resp.header(name, val, http_response_header_mode::append), std::invalid_argument) << name;
    }
    EXPECT_NO_THROW(resp.header("Content-Length", "5"));
    for (const auto& [name, val] : std::array<std::pair<std::string_view, std::string_view>, 3>{{{"Vary", "Origin"}, {"Cache-Control", "no-store"}, {"Set-Cookie", "a=1"}}}) {
        EXPECT_NO_THROW(resp.header(name, val, http_response_header_mode::append));
    }

    // Injection rejection on names and values (set & append).
    for (const auto& [name, val] : std::array<std::pair<std::string_view, std::string_view>, 6>{{{"X-Foo", std::string_view("a\r\nInjected: x", 14)}, {"X-Foo", std::string_view("a\nb", 3)}, {"X-Foo", std::string_view("a\rb", 3)}, {"X-Foo", std::string_view("a\0b", 3)}, {std::string_view("Bad\r\nName", 9), "v"}, {"Bad Name", "v"}}}) {
        EXPECT_THROW(resp.header(name, val), std::invalid_argument);
        EXPECT_THROW(resp.header(name, val, http_response_header_mode::append), std::invalid_argument);
    }
    EXPECT_NO_THROW(resp.header("X-Clean", "ok"));
    EXPECT_EQ(resp.header("X-Clean"), "ok");

    // Field-specific syntax and hop-by-hop control validation.
    for (const std::string_view bad : {"not a media type", "text/", "*/plain", "text/plain; charset"}) {
        EXPECT_THROW(resp.header("Content-Type", bad), std::invalid_argument);
    }
    EXPECT_NO_THROW(resp.header("Content-Type", "application/json; charset=utf-8"));
    EXPECT_EQ(resp.header("Content-Type"), "application/json; charset=utf-8");

    for (const std::string_view bad : {"gzip;level=9", "bad coding", "gzip/deflate", ",gzip", "gzip,", "gzip,,br"}) {
        EXPECT_THROW(resp.header("Content-Encoding", bad), std::invalid_argument);
    }
    for (const std::string_view ok : {"", "deflate", "gzip, br"}) {
        resp.header("Content-Encoding", ok);
        EXPECT_EQ(resp.header("Content-Encoding"), ok);
    }

    for (const std::string_view bad : {"Content-Length", "X-Checksum, bad field", ","}) {
        EXPECT_THROW(resp.header("Trailer", bad), std::invalid_argument);
        EXPECT_THROW(resp.header("Trailer", bad, http_response_header_mode::append), std::invalid_argument);
    }
    EXPECT_NO_THROW(resp.header("Trailer", "ETag, X-Checksum"));
    EXPECT_NO_THROW(resp.header("Trailer", "Server-Timing", http_response_header_mode::append));

    for (const std::string_view bad : {"close,", ", Upgrade", "close;invalid", "", "Content-Length", "Date", "Trailer", "Authorization", "Cookie", "Range", "Forwarded", "X-Forwarded-For", "X-Forwarded-Proto", "close, X-Forwarded-Host", "Accept-Charset", "Accept-Language", "Max-Forwards", "Age", "Expires", "Retry-After"}) {
        EXPECT_THROW(resp.header("Connection", bad), std::invalid_argument) << bad;
    }
    for (const std::string_view bad : {"websocket/", ", websocket", ""}) {
        EXPECT_THROW(resp.header("Upgrade", bad), std::invalid_argument);
    }
    EXPECT_THROW(resp.header("TE", "trailers"), std::invalid_argument);
    EXPECT_THROW(resp.header("TE", "trailers", http_response_header_mode::append), std::invalid_argument);
    EXPECT_NO_THROW(resp.header("Connection", "keep-alive, Upgrade"));
    EXPECT_NO_THROW(resp.header("Upgrade", "custom/1, websocket"));
}

TEST(Ruvia, response_body_ownership_static_encoding_and_stream_status) {
    http_response owned;
    std::string src_text = "owned copy";
    owned.body(src_text);
    src_text[0] = 'X';
    EXPECT_TRUE(owned.body() == "owned copy" && owned.body_bytes().size() == 10U && static_cast<const void*>(owned.body_bytes().data()) == static_cast<const void*>(owned.body().data()));

    http_response adopted;
    std::string payload(4096, 'x');
    const auto* storage = payload.data();
    adopted.body(std::move(payload));
    adopted.header("X-Test", "preserved");
    EXPECT_TRUE(adopted.body().data() == storage && adopted.body_bytes().size() == 4096U);
    const auto extracted = std::move(adopted).take_body();
    EXPECT_TRUE(extracted.data() == storage && extracted == std::string(4096, 'x') && adopted.body_bytes().empty() && adopted.header("X-Test") == "preserved");

    static constexpr char static_payload[] = "static\0body";
    constexpr ruvia::static_text st{static_payload};
    http_response st_src;
    st_src.static_body(st);
    http_response st_dst(std::move(st_src));
    EXPECT_TRUE(st_dst.body().data() == st.view().data() && st_dst.body() == std::string_view(static_payload, sizeof(static_payload) - 1));
    EXPECT_TRUE(std::move(st_dst).take_body() == st.view() && st_dst.body_bytes().empty());
    st_dst.static_body(st);
    EXPECT_FALSE(st_dst.shared_body());
    const auto static_copy = std::move(st_dst).take_body_bytes();
    EXPECT_TRUE(static_copy.text() == st.view() && st_dst.body().empty());

    // Self-aliased coding token borrowed from replaced Content-Length; ETag weakening/dropping.
    http_response coded;
    coded.header("Content-Length", "123");
    coded.replace_body_with_content_encoding(std::string(456, 'x'), coded.header("Content-Length").value());
    EXPECT_TRUE(coded.header("Content-Encoding") == "123" && coded.header("Content-Length") == "456" && coded.body().size() == 456U);
    for (const std::string_view malformed : {"unquoted", R"("a" "b")"}) {
        http_response r;
        r.header("ETag", malformed);
        r.apply_content_encoding("gzip");
        EXPECT_FALSE(r.header("ETag").has_value());
    }
    http_response strong;
    strong.header("ETag", R"("v1")");
    strong.apply_content_encoding("gzip");
    EXPECT_EQ(strong.header("ETag"), R"(W/"v1")");

    // Stream head rejects mismatched status plan.
    http_response stream_resp;
    stream_resp.status(http_status::created);
    auto plan = ruvia::plan_http_response_stream_commit(ruvia::http1_framing_kind::chunked, ruvia::http_known_method::get, http_status::accepted, ruvia::http_response_trailer_intent::none);
    EXPECT_FALSE(ruvia::prepare_http_response_stream_head(std::move(stream_resp), std::move(plan)).has_value());
}

TEST(Ruvia, response_coding_only_discards_old_digests_on_success) {
    for (const bool buffered : {false, true}) {
        http_response response;
        response.header("Content-Digest", "sha-256=:YWJj:");
        response.header("content-DIGEST", "sha-512=:ZGVm:", http_response_header_mode::append);
        response.header("cOntent-MD5", "YWJj");
        response.header("Repr-Digest", "sha-256=:YWJj:");
        response.header("Digest", "custom");
        response.header("Want-Repr-Digest", "sha-256=1");
        response.header("ETag", R"("original")");
        response.header("Content-Length", "3");
        response.body("abc");
        EXPECT_THROW(response.replace_body_with_content_encoding("other", "bad;coding"), std::invalid_argument);
        EXPECT_EQ(response.body(), "abc");
        EXPECT_EQ(response.header("Content-Digest"), "sha-256=:YWJj:");
        EXPECT_EQ(response.header("Repr-Digest"), "sha-256=:YWJj:");
        // The coding itself can borrow a field about to be removed.
        const auto coding = response.header("Digest").value();
        if (buffered) {
            response.replace_body_with_content_encoding("other", coding);
            EXPECT_EQ(response.header("Content-Length"), "5");
            EXPECT_EQ(response.body(), "other");
        } else {
            response.apply_content_encoding(coding);
            EXPECT_FALSE(response.header("Content-Length"));
        }
        EXPECT_EQ(response.header("Content-Encoding"), "custom");
        EXPECT_EQ(response.header("ETag"), R"(W/"original")");
        EXPECT_EQ(response.header("Want-Repr-Digest"), "sha-256=1");
        for (const auto name : {"Digest", "Content-MD5", "Content-Digest", "Repr-Digest"}) {
            EXPECT_FALSE(response.header(name)) << name;
        }
    }
}

TEST(Ruvia, response_shared_body_preserves_storage_length_and_representation) {
    auto cached = std::make_shared<const std::string>("a\0b", 3);
    const auto* data = cached->data();
    const std::weak_ptr lifetime = cached;
    http_response response;
    response.header("X-Test", "preserved");
    response.mark_head_metadata_only();
    response.body(cached);
    cached.reset();
    ASSERT_FALSE(lifetime.expired());
    EXPECT_FALSE(response.has_head_metadata_only() || response.has_file_representation() || response.file_body());
    ASSERT_EQ(response.body_segment_count(), 1U);
    EXPECT_EQ(response.body_segment(0).text().data(), data);
    EXPECT_EQ(static_cast<const void*>(response.body_segment(0).bytes().data()), static_cast<const void*>(data));
    EXPECT_EQ(response.body_segment(0).shared(), response.shared_body());
    EXPECT_EQ(response.body(), std::string_view("a\0b", 3));
    const auto head = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::head, response);
    EXPECT_TRUE(head.content_length() == 3U && !head.send_body());

    http_response moved(std::move(response));
    EXPECT_TRUE(response.body().empty() && response.headers().empty());
    auto bytes = std::move(moved).take_body_bytes();
    EXPECT_TRUE(moved.body().empty() && moved.header("X-Test") == "preserved");
    ASSERT_FALSE(lifetime.expired());
    EXPECT_EQ(bytes.text().data(), data);
    response.body(std::move(bytes));
    EXPECT_TRUE(bytes.empty() && response.body().data() == data && !response.has_file_representation());
    EXPECT_EQ(std::move(response).take_body(), std::string("a\0b", 3));
    EXPECT_TRUE(lifetime.expired());

    const auto file = std::make_shared<const std::string>("file bytes");
    response.file_representation_body(file);
    EXPECT_TRUE(response.has_file_representation() && !response.has_segmented_body() && response.body().data() == file->data());
    const auto shared_file = response.shared_body();
    ASSERT_TRUE(shared_file);
    EXPECT_EQ(shared_file->text().data(), file->data());
    auto file_bytes = std::move(response).take_body_bytes();
    EXPECT_TRUE(file_bytes.text().data() == file->data() && !response.has_file_representation());
    response.file_representation_body(std::make_shared<const std::string>());
    EXPECT_TRUE(response.has_file_representation() && response.body().empty());

    auto binary = std::make_shared<const std::vector<std::byte>>(32, std::byte{0xff});
    const std::weak_ptr binary_lifetime = binary;
    response.body(binary);
    EXPECT_FALSE(response.has_file_representation());
    EXPECT_EQ(response.body_bytes().data(), binary->data());
    ASSERT_NE(response.shared_body(), nullptr);
    std::optional<ruvia::shared_bytes> retained = *response.shared_body();
    EXPECT_EQ(retained->bytes().data(), binary->data());
    binary.reset();
    response.body(response.body().substr(1));
    EXPECT_FALSE(response.shared_body());
    ASSERT_FALSE(binary_lifetime.expired());
    EXPECT_TRUE(retained->size() == 32U && retained->bytes().front() == std::byte{0xff});
    retained.reset();
    EXPECT_TRUE(binary_lifetime.expired() && response.body_bytes().size() == 31U && response.body_bytes().front() == std::byte{0xff});
}

TEST(Ruvia, response_body_takes_owned_and_shared_byte_ranges_without_materializing_text) {
    http_response response;
    std::vector<std::byte> owned(512, std::byte{'x'});
    const auto* data = owned.data();
    response.body(ruvia::outbound_bytes(std::move(owned)));
    EXPECT_EQ(response.body_bytes().data(), data);
    EXPECT_FALSE(response.shared_body());
    auto taken = std::move(response).take_body_bytes().take_bytes();
    EXPECT_TRUE(taken.data() == data && taken.size() == 512U);

    const auto owner = std::make_shared<const std::vector<std::byte>>(std::initializer_list<std::byte>{std::byte{'a'}, std::byte{0}, std::byte{'b'}, std::byte{'c'}});
    check_response_body_moves([&](http_response& src) {
        src.body(ruvia::shared_bytes(owner, 1, 2));
    }, [&](const http_response& dst) {
        EXPECT_TRUE(!dst.has_file_representation() && dst.body_bytes().data() == owner->data() + 1);
        EXPECT_EQ(dst.body(), std::string_view("\0b", 2));
        const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, dst);
        EXPECT_TRUE(plan.send_body() && plan.content_length() == 2U);
    });
    response.body(ruvia::shared_bytes(owner, owner->size(), 0));
    EXPECT_TRUE(!response.has_file_representation() && response.body_segment_count() == 0U);
    EXPECT_TRUE(std::move(response).take_body_bytes().empty());
    response.body(std::make_shared<const std::vector<std::byte>>());
    const auto empty = response.shared_body();
    ASSERT_TRUE(empty);
    EXPECT_TRUE(empty->empty() && empty->slice(0, 0).empty());
    EXPECT_TRUE(response.body().empty() && std::move(response).take_body().empty());
}

TEST(Ruvia, response_shared_body_rejects_invalid_owners_and_ranges_before_replacement) {
    using buffer = std::vector<std::byte>;
    const auto owner = std::make_shared<const std::string>("keep");
    const auto raw = std::make_shared<const buffer>(2, std::byte{'x'});
    const std::shared_ptr<const std::string> unowned(std::shared_ptr<const std::string>{}, owner.get());
    const std::shared_ptr<const buffer> unowned_raw(std::shared_ptr<const buffer>{}, raw.get());
    http_response response;
    response.file_representation_body(owner);
    EXPECT_THROW(response.body(std::shared_ptr<const std::string>{}), std::invalid_argument);
    EXPECT_THROW(response.body(unowned), std::invalid_argument);
    EXPECT_THROW(response.body(unowned_raw), std::invalid_argument);
    EXPECT_THROW(response.body(std::shared_ptr<const buffer>(raw, nullptr)), std::invalid_argument);
    EXPECT_THROW(response.body(ruvia::shared_bytes(unowned, 0, 0)), std::invalid_argument);
    EXPECT_THROW(response.body(ruvia::shared_bytes(owner, 5, 0)), std::invalid_argument);
    EXPECT_THROW(response.body(ruvia::shared_bytes(raw, 1, (std::numeric_limits<std::size_t>::max)())), std::invalid_argument);
    EXPECT_TRUE(response.has_file_representation() && response.body().data() == owner->data());
}

TEST(Ruvia, response_shared_body_reentrant_release_observes_committed_state) {
    struct cache_entry final {
        http_response& response_;
        std::string bytes_{"cached"};
        ~cache_entry() {
            EXPECT_TRUE(response_.body().empty() && !response_.has_file_representation());
            response_.static_body(ruvia::static_text{"callback"});
        }
    };
    http_response response;
    auto entry = std::make_shared<cache_entry>(response);
    response.file_representation_body(std::shared_ptr<const std::string>(entry, &entry->bytes_));
    entry.reset();
    EXPECT_EQ(std::move(response).take_body(), "cached");
    EXPECT_EQ(response.body(), "callback");
}

TEST(Ruvia, response_body_sequence_moves_preserve_order_file_snapshots_and_shared_ranges) {
    const std::filesystem::path first("first.bin"), second("second.bin");
    const auto identity = ruvia::http_response_file_identity::checked({11, 22, 33, 44}, 55);
    reentrant_file_release descriptor;
    check_response_body_moves([&](http_response& src) {
        ruvia::response_body_sequence sequence;
        std::string prefix("start");
        sequence.append(prefix);
        prefix.front() = 'X';
        sequence.append_file(first.native(), {10, 3, 4}, identity, descriptor.opened());
        sequence.append(ruvia::shared_bytes(std::make_shared<const std::string>("xa\0by", 5), 1, 3));
        sequence.append_file(second.native(), {7, 7, 0}, ruvia::http_response_file_identity::unchecked());
        sequence.append("end");
        ASSERT_EQ(sequence.segment_count(), 5U);
        EXPECT_EQ(sequence.size(), 15U);
        EXPECT_THROW((void)sequence.segment(5), std::out_of_range);
        src.mark_head_metadata_only();
        src.body(std::move(sequence));
        EXPECT_TRUE(sequence.segment_count() == 0U && sequence.size() == 0U);
        sequence.append("reused");
        EXPECT_EQ(sequence.segment(0).text(), "reused");
        EXPECT_THROW((void)std::move(src).take_body(), std::logic_error);
        EXPECT_THROW((void)std::move(src).take_body_bytes(), std::logic_error);
    }, [&](const http_response& dst) {
        EXPECT_TRUE(dst.has_segmented_body() && dst.has_sequence_body() && dst.has_file_representation());
        EXPECT_FALSE(dst.has_head_metadata_only() || dst.has_multipart_file_body() || dst.file_body() || dst.shared_body());
        EXPECT_TRUE(dst.body().empty() && dst.body_bytes().empty());
        ASSERT_EQ(dst.body_segment_count(), 5U);
        EXPECT_TRUE(dst.body_segment(0).text() == "start" && !dst.body_segment(0).shared());
        const auto file = dst.body_segment(1);
        ASSERT_TRUE(file.file() && file.file()->opened_file());
        EXPECT_TRUE(file.bytes().empty() && !file.shared() && file.file()->native_path() == first.native());
        EXPECT_TRUE(file.file()->size() == 10U && file.file()->offset() == 3U && file.file()->length() == 4U && file.file()->identity() == identity);
        EXPECT_EQ(file.file()->opened_file()->native(), reinterpret_cast<ruvia::http_response_file_descriptor::native_type>(&descriptor));
        const auto range = dst.body_segment(2);
        ASSERT_TRUE(range.shared());
        EXPECT_EQ(range.shared()->text(), std::string_view("a\0b", 3));
        EXPECT_EQ(range.text().data(), range.shared()->text().data());
        const auto empty_file = dst.body_segment(3);
        ASSERT_TRUE(empty_file.is_file());
        EXPECT_TRUE(empty_file.file()->native_path() == second.native() && empty_file.file()->offset() == 7U && empty_file.file()->length() == 0U && !empty_file.file()->opened_file() && !empty_file.file()->identity().requires_validation());
        EXPECT_EQ(dst.body_segment(4).text(), "end");
        EXPECT_THROW((void)dst.body_segment(5), std::out_of_range);
        const auto get = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, dst);
        const auto head = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::head, dst);
        EXPECT_TRUE(get.send_body() && !head.send_body() && get.content_length() == 15U && head.content_length() == 15U);
    });
    EXPECT_EQ(descriptor.releases_, 2U);
}

TEST(Ruvia, response_body_sequence_memory_ranges_stay_segmented_and_cannot_be_tunnel_content) {
    auto owner = std::make_shared<const std::string>("[a\0bcache]", 10);
    const auto* cache = owner->data();
    std::vector<std::byte> bytes(512, std::byte{'b'});
    const auto* storage = bytes.data();
    ruvia::response_body_sequence source;
    source.append("");
    source.append_shared(owner, 1, 3);
    source.append(std::move(bytes));
    source.append_shared(owner, owner->size(), 0);
    EXPECT_THROW(source.append_shared(owner, owner->size(), 1), std::invalid_argument);
    EXPECT_THROW(source.append_shared(owner, 1, (std::numeric_limits<std::size_t>::max)()), std::invalid_argument);
    source.append_shared(ruvia::shared_bytes(std::move(owner), 1, 8), 3, 5);
    ruvia::response_body_sequence sequence;
    sequence.append_file(std::filesystem::path("retired").native(), {1, 0, 1}, ruvia::http_response_file_identity::unchecked());
    sequence = std::move(source);
    EXPECT_TRUE(source.size() == 0U && source.segment_count() == 0U);
    http_response response;
    response.body(std::move(sequence));
    EXPECT_TRUE(response.has_segmented_body() && response.has_sequence_body() && !response.has_file_representation());
    EXPECT_THROW((void)std::move(response).take_body_bytes(), std::logic_error);
    ASSERT_EQ(response.body_segment_count(), 3U);
    EXPECT_EQ(response.body_segment(0).text(), std::string_view("a\0b", 3));
    EXPECT_EQ(response.body_segment(0).text().data(), cache + 1);
    EXPECT_EQ(static_cast<const void*>(response.body_segment(1).bytes().data()), static_cast<const void*>(storage));
    ASSERT_TRUE(response.body_segment(2).shared());
    const auto retained = *response.body_segment(2).shared();
    EXPECT_EQ(ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response).content_length(), 520U);
    ruvia::http1_server_request_parser parser;
    ASSERT_TRUE(parser.parse("GET / HTTP/1.1\r\nHost: example.test\r\nConnection: Upgrade\r\nUpgrade: example\r\n\r\n").holds<ruvia::decode_complete>());
    ASSERT_TRUE(ruvia::http1_request_offers_upgrade(parser.request()));
    EXPECT_FALSE(ruvia::prepare_http1_upgrade_response_head(response, parser.request()));
    EXPECT_FALSE(ruvia::prepare_http1_connect_response_head(response, ruvia::http_protocol_version::http11));
    EXPECT_FALSE(ruvia::prepare_http_connect_udp_response(std::move(response), ruvia::http_protocol_version::http11));
    EXPECT_TRUE(retained.text().data() == cache + 4 && retained.text() == "cache");
}

TEST(Ruvia, response_body_sequence_empty_is_a_fixed_representation_for_head) {
    ruvia::response_body_sequence sequence;
    sequence.append(ruvia::outbound_bytes{});
    EXPECT_THROW((void)sequence.segment(0), std::out_of_range);
    http_response response;
    response.header("Content-Length", "42");
    response.body(std::move(sequence));
    EXPECT_TRUE(response.has_sequence_body() && !response.has_file_representation() && response.body_segment_count() == 0U);
    EXPECT_THROW((void)response.body_segment(0), std::out_of_range);
    const auto head = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::head, response);
    EXPECT_FALSE(head.send_body());
    ruvia::http_response_head_buffer wire;
    ASSERT_TRUE(ruvia::append_http1_response_head(response, wire, ruvia::plan_http1_buffered_response_head(head, ruvia::http1_request_connection_plan::http11_close())));
    EXPECT_NE(wire.view().find("Content-Length: 0\r\n"), std::string_view::npos);
    response.body("");
    EXPECT_FALSE(response.has_sequence_body() || response.has_segmented_body());
    EXPECT_THROW((void)response.body_segment(0), std::out_of_range);
}

TEST(Ruvia, response_body_sequence_rejects_invalid_snapshots_and_length_overflow_atomically) {
    const auto path = std::filesystem::path("range.bin").native();
    const auto identity = ruvia::http_response_file_identity::unchecked();
    constexpr auto maximum = (std::numeric_limits<std::uint64_t>::max)();
    reentrant_file_release rejected;
    ruvia::response_body_sequence sequence;
    sequence.append("x");
    EXPECT_THROW(sequence.append_file({}, {}, identity), std::invalid_argument);
    EXPECT_THROW(sequence.append_file(path + ruvia::http_native_path_char{} + path, {}, identity), std::invalid_argument);
    EXPECT_THROW(sequence.append_file(path, {1, 2, 0}, identity), std::invalid_argument);
    EXPECT_THROW(sequence.append_file(path, {maximum, maximum, 1}, identity, rejected.opened()), std::invalid_argument);
    EXPECT_EQ(rejected.releases_, 1U);
    sequence.append_file(path, {maximum, 1, maximum - 1}, identity);
    EXPECT_THROW(sequence.append("y"), std::length_error);
    EXPECT_THROW(sequence.append_file(path, {1, 0, 1}, identity, rejected.opened()), std::length_error);
    EXPECT_EQ(rejected.releases_, 2U);
    EXPECT_EQ(sequence.size(), maximum);
    ASSERT_EQ(sequence.segment_count(), 2U);
    EXPECT_EQ(sequence.segment(0).text(), "x");
    const auto file = sequence.segment(1);
    ASSERT_TRUE(file.file());
    EXPECT_EQ(file.file()->length(), maximum - 1);
    http_response response;
    response.body(std::move(sequence));
    EXPECT_EQ(ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response).content_length(), maximum);
}

TEST(Ruvia, response_file_body_validation_identity_adoption_and_moves) {
    const std::filesystem::path path("public-response.bin");
    const auto unchecked = ruvia::http_response_file_identity::unchecked();
    const auto checked = ruvia::http_response_file_identity::checked({11, 22, 33, 44}, 55);
    EXPECT_TRUE(checked.modified_token() == 55U && checked != ruvia::http_response_file_identity::checked({11, 22, 33, 44}, 56));

    // Rejects invalid path/ranges/unowned shared_ptr without replacing existing body.
    http_response resp;
    resp.body("preserved");
    const std::string borrowed("borrowed");
    const std::shared_ptr<const std::string> unowned(std::shared_ptr<const std::string>{}, &borrowed);
    EXPECT_THROW(resp.file_representation_body(unowned), std::invalid_argument);
    EXPECT_THROW(resp.file_body({}, {10, 0, 10}, unchecked), std::invalid_argument);
    EXPECT_THROW(resp.file_body(path.native(), {10, 8, 3}, unchecked), std::invalid_argument);
    for (const auto bad : {std::numeric_limits<std::int64_t>::min(), std::int64_t{-1}}) {
        EXPECT_THROW(resp.file_body(path.native(), {bad, 0, 0}, unchecked), std::invalid_argument);
        EXPECT_THROW(resp.file_body(path.native(), {10, bad, 0}, unchecked), std::invalid_argument);
        EXPECT_THROW(resp.file_body(path.native(), {10, 0, bad}, unchecked), std::invalid_argument);
    }
    EXPECT_TRUE(!resp.file_body() && resp.body() == "preserved");

    resp.file_body(path.native(), {16, 3, 7}, unchecked);
    ASSERT_TRUE(resp.file_body() && std::filesystem::path(resp.file_body()->native_path()) == path && !resp.file_body()->identity().requires_validation());
    EXPECT_THROW((void)std::move(resp).take_body(), std::logic_error);
    ASSERT_TRUE(resp.file_body() && resp.file_body()->length() == 7U);

    resp.file_body(std::filesystem::path("checked-response.bin").native(), {16, 3, 7}, checked);
    EXPECT_THROW(resp.file_body(std::filesystem::path("invalid.bin").native(), {10, 8, 3}, checked), std::invalid_argument);
    EXPECT_TRUE(resp.file_body() && resp.file_body()->identity() == checked && resp.file_body()->identity().requires_validation());

    std::string rep_bytes(4096, 'f');
    const auto* rep_ptr = rep_bytes.data();
    resp.file_representation_body(std::move(rep_bytes));
    const auto taken_rep = std::move(resp).take_body();
    EXPECT_TRUE(taken_rep.data() == rep_ptr && !resp.has_file_representation() && std::move(resp).take_body().empty());

    // Adopts native path storage for both single and multipart file bodies.
    for (const bool multipart : {false, true}) {
        http_response r;
        ruvia::http_native_path_string native(128, static_cast<ruvia::http_native_path_char>('f'));
        const auto* const storage = native.data();
        if (multipart) {
            auto plan = ruvia::make_http_multipart_byte_range_plan(ruvia::resolve_http_byte_range_set("bytes=0-1,4-5", 10), 10, "text/plain", "b");
            r.multipart_file_body(std::move(native), 10, checked, std::move(plan));
        } else {
            r.file_body(std::move(native), {10, 2, 4}, checked);
        }
        EXPECT_THROW((void)std::move(r).take_body_bytes(), std::logic_error);
        ASSERT_TRUE(r.file_body().has_value());
        EXPECT_TRUE(r.has_segmented_body() && !r.has_sequence_body() && r.file_body()->native_path_c_str() == storage && r.file_body()->identity() == checked && r.has_multipart_file_body() == multipart);
    }

    // Moves preserve both non-empty and empty file ranges as segments and leave source reusable.
    check_response_body_moves([&](http_response& s) {
        s.file_body(path.native(), {23, 4, 9}, checked);
    }, [&](const http_response& t) {
        ASSERT_TRUE(t.file_body().has_value());
        EXPECT_TRUE(std::filesystem::path(t.file_body()->native_path()) == path && t.file_body()->size() == 23U && t.file_body()->offset() == 4U && t.file_body()->length() == 9U && t.file_body()->identity() == checked && t.body_bytes().empty() && t.body_segment_count() == 1U);
    });
    for (const std::uint64_t size : {std::uint64_t{0}, std::uint64_t{23}}) {
        check_response_body_moves([&](http_response& s) {
            s.file_body(path.native(), {size, size, 0}, checked);
        }, [&](const http_response& t) {
            ASSERT_EQ(t.body_segment_count(), 1U);
            const auto seg = t.body_segment(0);
            ASSERT_TRUE(seg.is_file() && seg.bytes().empty() && seg.file() != nullptr);
            EXPECT_TRUE(seg.file()->size() == size && seg.file()->offset() == size && seg.file()->length() == 0U && seg.file()->identity() == checked && ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, t).content_length() == 0U);
        });
    }
}

TEST(Ruvia, response_file_opened_handle_ownership_and_reentrant_retirement) {
    released_fds = 0;
    const auto path = std::filesystem::path("opened-response.bin");
    const auto id = ruvia::http_response_file_identity::checked({1, 2, 3, 4});
    {
        http_response src, dst;
        src.file_body(path.native(), {16, 0, 16}, id, ruvia::http_response_file_descriptor(7, &release_counted_fd));
        ASSERT_TRUE(src.file_body() && src.file_body()->opened_file() != nullptr);
        EXPECT_EQ(src.file_body()->opened_file()->native(), ruvia::http_response_file_descriptor::native_type{7});
        dst = std::move(src);
        EXPECT_TRUE(released_fds == 0U && !src.file_body());
        dst.body("replaced");
        EXPECT_TRUE(released_fds == 1U && last_released_fd == ruvia::http_response_file_descriptor::native_type{7});
        EXPECT_THROW(dst.file_body(path.native(), {10, 8, 3}, id, ruvia::http_response_file_descriptor(8, &release_counted_fd)), std::invalid_argument);
        EXPECT_TRUE(released_fds == 2U && dst.body() == "replaced");
        dst.file_body(path.native(), {16, 0, 16}, id);
        EXPECT_TRUE(dst.file_body() && dst.file_body()->opened_file() == nullptr);
        dst.file_body(path.native(), {16, 0, 16}, id, ruvia::http_response_file_descriptor(9, &release_counted_fd));
    }
    EXPECT_TRUE(released_fds == 3U && last_released_fd == ruvia::http_response_file_descriptor::native_type{9});

    // Reentrant move-assignment: callback replaces target, detaches source, or rewrites source response.
    {
        reentrant_file_release prev, inc, repl;
        {
            auto target = prev.opened(), source = inc.opened(), next = repl.opened();
            prev.replacement_target_ = &target;
            prev.replacement_source_ = &next;
            target = std::move(source);
            EXPECT_TRUE(!source && !next && target.native() == reinterpret_cast<ruvia::http_response_file_descriptor::native_type>(&repl) && prev.releases_ == 1U && inc.releases_ == 1U && repl.releases_ == 0U);
        }
        EXPECT_TRUE(prev.releases_ == 1U && inc.releases_ == 1U && repl.releases_ == 1U);
    }
    {
        reentrant_file_release prev, inc;
        {
            auto target = prev.opened(), source = inc.opened();
            ruvia::http_response_file_descriptor empty;
            prev.replacement_target_ = &source;
            prev.replacement_source_ = &empty;
            target = std::move(source);
            EXPECT_TRUE(!source && target.native() == reinterpret_cast<ruvia::http_response_file_descriptor::native_type>(&inc) && prev.releases_ == 1U && inc.releases_ == 0U);
        }
        EXPECT_TRUE(prev.releases_ == 1U && inc.releases_ == 1U);
    }
    {
        reentrant_file_release prev, inc;
        {
            http_response src, dst;
            src.file_body(path.native(), {1, 0, 1}, ruvia::http_response_file_identity::unchecked(), inc.opened());
            src.header("X-Source", "retained");
            dst.file_body(path.native(), {1, 0, 1}, ruvia::http_response_file_identity::unchecked(), prev.opened());
            prev.rewritten_response_ = &src;
            dst = std::move(src);
            EXPECT_TRUE(prev.releases_ == 1U && inc.releases_ == 0U && dst.file_body().has_value() && dst.header("X-Source") == "retained" && src.body() == "callback" && !src.header("X-Source"));
        }
        EXPECT_TRUE(prev.releases_ == 1U && inc.releases_ == 1U);
    }
}

TEST(Ruvia, outbound_bytes_shared_owners_survive_moves_and_release_on_extraction) {
    auto text = std::make_shared<const std::string>("xa\0by", 5);
    const std::weak_ptr text_lifetime = text;
    ruvia::outbound_bytes whole = text;
    EXPECT_EQ(whole.text().data(), text->data());
    ruvia::shared_bytes shared(text, 1, 3);
    ruvia::outbound_bytes part = std::move(shared);
    EXPECT_TRUE(shared.empty() && shared.text().empty() && shared.bytes().empty());
    ruvia::outbound_bytes moved(std::move(part));
    EXPECT_EQ(moved.text().data(), text->data() + 1);
    ASSERT_NE(moved.shared(), nullptr);
    auto subrange = moved.shared()->slice(1, 2);
    EXPECT_EQ(subrange.text().data(), text->data() + 2);
    EXPECT_THROW((void)moved.shared()->slice(1, 3), std::invalid_argument);
    text.reset();
    whole = std::move(moved);
    for (auto* source : {&part, &moved}) {
        EXPECT_TRUE(source->empty() && source->size() == 0U && source->text().empty() && source->bytes().empty());
        EXPECT_TRUE(std::move(*source).take_bytes().empty() && std::move(*source).take_text().empty());
    }
    ASSERT_FALSE(text_lifetime.expired());
    EXPECT_EQ(std::move(whole).take_bytes(), (std::vector<std::byte>{std::byte{'a'}, std::byte{0}, std::byte{'b'}}));
    EXPECT_TRUE(whole.empty() && !whole.shared());
    ASSERT_FALSE(text_lifetime.expired());
    shared = std::move(subrange);
    EXPECT_TRUE(subrange.empty() && subrange.text().empty() && subrange.bytes().empty());
    EXPECT_EQ(ruvia::outbound_bytes(std::move(shared)).take_text(), std::string("\0b", 2));
    EXPECT_TRUE(text_lifetime.expired());

    auto raw = std::make_shared<const std::vector<std::byte>>(3, std::byte{'b'});
    const std::weak_ptr raw_lifetime = raw;
    ruvia::outbound_bytes payload = raw;
    EXPECT_EQ(payload.bytes().data(), raw->data());
    raw.reset();
    ASSERT_FALSE(raw_lifetime.expired());
    EXPECT_EQ(std::move(payload).take_text(), "bbb");
    EXPECT_TRUE(raw_lifetime.expired() && payload.empty());
}

TEST(Ruvia, outbound_bytes_shared_array_retains_alias_and_requires_owner_even_for_empty_input) {
    const auto backing = std::make_shared<const std::array<std::byte, 3>>(std::array{std::byte{'x'}, std::byte{0}, std::byte{'y'}});
    const std::shared_ptr<const std::byte[]> range(backing, backing->data() + 1);
    const std::shared_ptr<const std::byte[]> unowned(std::shared_ptr<const std::byte[]>{}, range.get());
    EXPECT_THROW((void)ruvia::shared_bytes(unowned, 0), std::invalid_argument);
    EXPECT_THROW((void)ruvia::shared_bytes(std::shared_ptr<const std::byte[]>(backing, nullptr), 0), std::invalid_argument);
    const ruvia::shared_bytes bytes(range, 2);
    EXPECT_TRUE(bytes.bytes().data() == range.get() && bytes.text() == std::string_view("\0y", 2));
    EXPECT_TRUE(ruvia::shared_bytes(range, 0).empty());
}

TEST(Ruvia, outbound_bytes_ownership_rvalue_empty_and_span_contracts) {
    static_assert(!outbound_allows_rvalue_bytes<ruvia::outbound_bytes> && !outbound_allows_lvalue_take_text<ruvia::outbound_bytes> && !outbound_allows_lvalue_take_bytes<ruvia::outbound_bytes>);

    std::string text(128, 't');
    ruvia::outbound_bytes copied_text(text);
    text.assign(128, 'x');
    EXPECT_EQ(copied_text.text(), std::string(128, 't'));

    std::array raw{std::byte{'a'}, std::byte{0}, std::byte{'b'}};
    ruvia::outbound_bytes copied_bytes{std::span<const std::byte>(raw)};
    raw.fill(std::byte{'x'});
    EXPECT_EQ(copied_bytes.text(), std::string_view("a\0b", 3));

    ruvia::outbound_bytes temp_bytes(std::vector<std::byte>{std::byte{'a'}, std::byte{0}, std::byte{'b'}});
    EXPECT_EQ(std::move(temp_bytes).take_text(), std::string("a\0b", 3));

    std::string movable(512, 'b');
    const void* const storage = movable.data();
    ruvia::outbound_bytes adopted(std::move(movable));
    const std::span<const std::byte> span_view = adopted.bytes();
    EXPECT_TRUE(static_cast<const void*>(span_view.data()) == storage && span_view.size() == 512U && span_view[0] == std::byte{'b'});
    const std::string extracted = std::move(adopted).take_text();
    EXPECT_TRUE(static_cast<const void*>(extracted.data()) == storage && extracted == std::string(512, 'b'));

    const std::string immutable(512, 'c');
    ruvia::outbound_bytes copied_const(std::move(immutable));
    EXPECT_TRUE(copied_const.text().data() != immutable.data() && copied_const.text() == immutable);

    for (auto& empty : std::array<ruvia::outbound_bytes, 5>{ruvia::outbound_bytes{}, ruvia::outbound_bytes(std::string_view{}), ruvia::outbound_bytes(std::span<const std::byte>{}), ruvia::outbound_bytes(std::vector<std::byte>{}), ruvia::outbound_bytes(std::string{})}) {
        EXPECT_TRUE(empty.empty() && empty.size() == 0U && empty.text().empty() && empty.bytes().empty() && std::move(empty).take_text().empty());
    }
}
