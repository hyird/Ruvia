#include <array>
#include <cstdint>
#include <ctime>
#include <initializer_list>
#include <optional>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "ruvia/http_date.h"
#include "ruvia/http_header.h"
#include "ruvia/http_representation.h"
#include "ruvia/http_request.h"

namespace {

using ruvia::http_header_view;
using ruvia::http_representation_response_options;
using ruvia::http_selected_representation_metadata;
namespace http_status = ruvia::http_status;

constexpr std::time_t kCanonicalTime{784111777};
constexpr std::string_view kCanonicalDate = "Sun, 06 Nov 1994 08:49:37 GMT";
constexpr http_representation_response_options kRangeOpts{.range_policy_ = ruvia::http_range_request_policy::honor_byte_ranges};

template <typename request_type>
concept conditional_headers_accepts_request = requires(request_type&& request) { ruvia::get_http_conditional_headers(std::forward<request_type>(request)); };

static_assert(conditional_headers_accepts_request<const ruvia::http_request&>);
static_assert(!conditional_headers_accepts_request<ruvia::http_request>);
static_assert(conditional_headers_accepts_request<std::span<const http_header_view>>);
static_assert(conditional_headers_accepts_request<const std::vector<ruvia::http_header>&>);
static_assert(!conditional_headers_accepts_request<std::vector<ruvia::http_header>>);

auto make_req(std::string_view method, std::initializer_list<http_header_view> headers) {
    return ruvia::make_http_request(method, "/", std::span<const http_header_view>(headers.begin(), headers.size()), {}).value();
}

auto plan_for(std::string_view method, std::initializer_list<http_header_view> headers, const http_selected_representation_metadata& rep, http_representation_response_options opts = {}) {
    return ruvia::plan_http_representation_response(make_req(method, headers), rep, opts);
}

auto status_for(std::string_view method, std::initializer_list<http_header_view> headers, const http_selected_representation_metadata& rep, http_representation_response_options opts = {}) {
    return plan_for(method, headers, rep, opts).status();
}

}  // namespace

TEST(RuviaHttpPublicApi, entity_tag_validation_comparison_and_scanning) {
    constexpr std::string_view kOpaqueTag = "\"a,\x80\\\"";
    constexpr std::tuple<std::string_view, bool, bool, bool> syntax_cases[]{{"\"v1\"", true, true, false}, {"W/\"v1\"", true, false, true}, {"v1", false, false, false}, {"\"\"", true, true, false}, {kOpaqueTag, true, true, false}, {"\"\" ", false, false, false}};
    for (const auto& [tag, valid, strong, weak] : syntax_cases) {
        EXPECT_EQ(ruvia::is_valid_http_entity_tag(tag), valid) << tag;
        EXPECT_EQ(ruvia::is_strong_http_entity_tag(tag), strong) << tag;
        EXPECT_EQ(ruvia::is_weak_http_entity_tag(tag), weak) << tag;
    }

    constexpr std::tuple<std::string_view, std::string_view, bool, bool> cmp_cases[]{{"\"v1\"", "\"v1\"", true, true}, {"W/\"v1\"", "\"v1\"", false, true}, {"\"v1\"", "W/\"v1\"", false, true}, {"\"two words\"", "\"two words\"", false, false}, {"W/\"two words\"", "\"two words\"", false, false}, {"W/\"v1\"", "W/W/\"v1\"", false, false}};
    for (const auto& [lhs, rhs, strong, weak] : cmp_cases) {
        EXPECT_EQ(ruvia::http_strong_etag_equals(lhs, rhs), strong);
        EXPECT_EQ(ruvia::http_weak_etag_equals(lhs, rhs), weak);
    }
    EXPECT_EQ(ruvia::weaken_http_etag("\"v1\""), "W/\"v1\"");
    EXPECT_EQ(ruvia::weaken_http_etag("W/\"v1\""), "W/\"v1\"");

    for (const auto& [field, matches] : {std::pair{" \t\"\" , W/\"a,\x80\\\" \t", true}, std::pair{"W/\"a,\x80\\\", \"unfinished", false}}) {
        const std::array headers{http_header_view{"If-None-Match", field}};
        EXPECT_EQ(ruvia::get_http_etag_preconditions(std::span<const http_header_view>(headers), kOpaqueTag).if_none_match_.matches(), matches);
    }
}

TEST(Ruvia, conditional_method_plan_and_date_precondition_primitives) {
    using m = ruvia::http_known_method;
    constexpr std::tuple<m, bool, bool, bool, bool> methods[]{{m::get, true, true, true, true}, {m::head, true, true, true, false}, {m::post, true, false, false, false}, {m::put, true, false, false, false}, {m::delete_, true, false, false, false}, {m::patch, true, false, false, false}, {m::options, false, false, false, false}, {m::connect, false, false, false, false}, {m::unknown, false, false, false, false}};
    for (const auto& [method, precond, not_mod, ims, range] : methods) {
        const auto p = ruvia::plan_http_conditional_method(method);
        EXPECT_EQ(std::tuple(p.evaluates_preconditions_, p.uses_not_modified_response_, p.evaluates_if_modified_since_, p.evaluates_range_), std::tuple(precond, not_mod, ims, range));
    }

    constexpr std::tuple<std::string_view, std::time_t, bool, bool> dates[]{{kCanonicalDate, kCanonicalTime, true, true}, {kCanonicalDate, kCanonicalTime - 1, true, true}, {kCanonicalDate, kCanonicalTime + 1, false, false}, {"not-a-date", kCanonicalTime, false, true}, {"not-a-date", kCanonicalTime + 1, false, true}};
    for (const auto& [hdr, lm, not_mod, unmod] : dates) {
        EXPECT_EQ(ruvia::http_date_not_modified(hdr, lm), not_mod);
        EXPECT_EQ(ruvia::http_date_unmodified(hdr, lm), unmod);
    }
}

TEST(RuviaHttpPublicApi, conditional_dates_cover_all_formats_posix_bounds_and_leap_seconds) {
    constexpr http_representation_response_options date_opts{.rfc850_date_reference_ = kCanonicalTime};
    constexpr http_representation_response_options range_date_opts{.range_policy_ = ruvia::http_range_request_policy::honor_byte_ranges, .rfc850_date_reference_ = kCanonicalTime};
    for (const std::string_view date : {kCanonicalDate, std::string_view("Sun, 6 Nov 1994 08:49:37 GMT"), std::string_view("Sun Nov  6 08:49:37 1994"), std::string_view("Sunday, 06-Nov-94 08:49:37 GMT")}) {
        for (const int offset : {-1, 0, 1}) {
            SCOPED_TRACE(::testing::Message() << date << " offset=" << offset);
            http_selected_representation_metadata rep{.length_ = 10, .last_modified_ = kCanonicalTime + offset};
            EXPECT_EQ(status_for("GET", {{"If-Modified-Since", date}}, rep, date_opts), offset <= 0 ? http_status::not_modified : http_status::ok);
            EXPECT_EQ(status_for("PUT", {{"If-Unmodified-Since", date}}, rep, date_opts), offset <= 0 ? http_status::ok : http_status::precondition_failed);
            rep.strong_date_validator_ = true;
            const auto plan = plan_for("GET", {{"Range", "bytes=1-2"}, {"If-Range", date}}, rep, range_date_opts);
            EXPECT_EQ(plan.status(), offset == 0 ? http_status::partial_content : http_status::ok);
            if (offset == 0) {
                ASSERT_NE(plan.partial(), nullptr);
                EXPECT_EQ(plan.partial()->offset_, 1U);
                EXPECT_EQ(plan.partial()->length_, 2U);
            }
        }
    }

    // An inconsistent weekday makes a condition invalid, not a cache hit or a failed write.
    for (const auto date : {"Mon, 06 Nov 1994 08:49:37 GMT", "Mon Nov  6 08:49:37 1994", "Monday, 06-Nov-94 08:49:37 GMT"}) {
        EXPECT_EQ(status_for("GET", {{"If-Modified-Since", date}}, {.last_modified_ = kCanonicalTime}, date_opts), http_status::ok);
        EXPECT_EQ(status_for("PUT", {{"If-Unmodified-Since", date}}, {.last_modified_ = kCanonicalTime + 1}, date_opts), http_status::ok);
    }

    constexpr std::pair<const char*, std::int64_t> boundaries[]{{"Wed, 31 Dec 1969 23:59:59 GMT", -1}, {"Thu, 01 Jan 1970 00:00:00 GMT", 0}, {"Tue, 19 Jan 2038 03:14:08 GMT", 2'147'483'648}};
    for (const auto& [date, seconds] : boundaries) {
        if (!std::in_range<std::time_t>(seconds)) {
            continue;
        }
        for (const int offset : {-1, 0, 1}) {
            if (!std::in_range<std::time_t>(seconds + offset)) {
                continue;
            }
            const http_selected_representation_metadata rep{.length_ = 10, .last_modified_ = static_cast<std::time_t>(seconds + offset)};
            EXPECT_EQ(status_for("HEAD", {{"If-Modified-Since", date}}, rep), offset <= 0 ? http_status::not_modified : http_status::ok);
            EXPECT_EQ(status_for("PUT", {{"If-Unmodified-Since", date}}, rep), offset <= 0 ? http_status::ok : http_status::precondition_failed);
        }
    }

    constexpr auto leap = "Sat, 31 Dec 2016 23:59:60 GMT";
    constexpr auto midnight = "Sun, 01 Jan 2017 00:00:00 GMT";
    constexpr http_selected_representation_metadata mid_rep{.length_ = 10, .last_modified_ = std::time_t{1483228800}, .strong_date_validator_ = true};
    auto pre_leap = mid_rep;
    pre_leap.last_modified_ = *mid_rep.last_modified_ - 1;
    EXPECT_EQ(status_for("GET", {{"If-Modified-Since", leap}}, mid_rep), http_status::ok);
    EXPECT_EQ(status_for("PUT", {{"If-Unmodified-Since", leap}}, mid_rep), http_status::precondition_failed);
    EXPECT_EQ(status_for("GET", {{"If-Modified-Since", leap}}, pre_leap), http_status::not_modified);
    EXPECT_EQ(status_for("PUT", {{"If-Unmodified-Since", leap}}, pre_leap), http_status::ok);
    EXPECT_EQ(status_for("GET", {{"Range", "bytes=1-2"}, {"If-Range", leap}}, mid_rep, kRangeOpts), http_status::ok);
    EXPECT_EQ(status_for("GET", {{"Range", "bytes=1-2"}, {"If-Range", midnight}}, mid_rep, kRangeOpts), http_status::partial_content);
    auto leap_rep = mid_rep;
    leap_rep.last_modified_leap_second_ = true;
    constexpr auto previous = "Sat, 31 Dec 2016 23:59:59 GMT";
    EXPECT_EQ(status_for("GET", {{"If-Modified-Since", previous}}, leap_rep), http_status::ok);
    EXPECT_EQ(status_for("GET", {{"If-Modified-Since", leap}}, leap_rep), http_status::not_modified);
    EXPECT_EQ(status_for("PUT", {{"If-Unmodified-Since", leap}}, leap_rep), http_status::ok);
    EXPECT_EQ(status_for("PUT", {{"If-Unmodified-Since", previous}}, leap_rep), http_status::precondition_failed);
    EXPECT_EQ(status_for("GET", {{"Range", "bytes=1-2"}, {"If-Range", midnight}}, leap_rep, kRangeOpts), http_status::ok);
    EXPECT_EQ(status_for("GET", {{"Range", "bytes=1-2"}, {"If-Range", leap}}, leap_rep, kRangeOpts), http_status::partial_content);
    for (const auto date : {"Saturday, 31-Dec-16 23:59:60 GMT", "Sat Dec 31 23:59:60 2016"}) {
        ASSERT_EQ(ruvia::parse_http_date(date, mid_rep.last_modified_), mid_rep.last_modified_);
        EXPECT_FALSE(ruvia::http_if_range_allows(date, {}, mid_rep.last_modified_, true, mid_rep.last_modified_));
    }
}

TEST(RuviaHttpPublicApi, if_range_and_range_precondition_interactions) {
    constexpr std::tuple<std::string_view, std::optional<std::time_t>, bool, bool> allow_cases[]{{"", kCanonicalTime, true, false}, {"\"abc\"", kCanonicalTime, true, true}, {"W/\"abc\"", kCanonicalTime, true, false}, {kCanonicalDate, kCanonicalTime, true, true}, {kCanonicalDate, kCanonicalTime + 1, true, false}, {kCanonicalDate, kCanonicalTime, false, false}, {kCanonicalDate, std::nullopt, true, false}, {"\"abc\"", std::nullopt, false, true}};
    for (const auto& [if_range, lm, strong, ok] : allow_cases) {
        EXPECT_EQ(ruvia::http_if_range_allows(if_range, "\"abc\"", lm, strong), ok);
    }

    EXPECT_EQ(status_for("GET", {{"Range", "bytes=0-4"}, {"If-Range", "\"two words\""}}, {.length_ = 10, .etag_ = "\"two words\""}, kRangeOpts), http_status::ok);
    const auto weak_plan = plan_for("GET", {{"Range", "bytes=2-4"}, {"If-Range", "\"v1\""}}, {.length_ = 10, .etag_ = "W/\"v1\""}, kRangeOpts);
    EXPECT_EQ(weak_plan.status(), http_status::ok);
    EXPECT_NE(weak_plan.full(), nullptr);
    const auto strong_plan = plan_for("GET", {{"Range", "bytes=2-4"}, {"If-Range", "\"v1\""}}, {.length_ = 10, .etag_ = "\"v1\""}, kRangeOpts);
    EXPECT_EQ(strong_plan.status(), http_status::partial_content);
    EXPECT_TRUE(strong_plan.authorized_by_if_range());

    // Weak If-Range date ignores even an unsatisfiable Range, while still allowing If-Modified-Since revalidation.
    http_selected_representation_metadata rep{.length_ = 10, .last_modified_ = kCanonicalTime};
    const auto full_plan = plan_for("GET", {{"Range", "bytes=10-"}, {"If-Range", kCanonicalDate}}, rep, kRangeOpts);
    EXPECT_EQ(full_plan.status(), http_status::ok);
    EXPECT_NE(full_plan.full(), nullptr);
    EXPECT_EQ(status_for("GET", {{"Range", "bytes=10-"}, {"If-Range", kCanonicalDate}, {"If-Modified-Since", kCanonicalDate}}, rep, kRangeOpts), http_status::not_modified);
    rep.strong_date_validator_ = true;
    EXPECT_EQ(status_for("GET", {{"Range", "bytes=10-"}, {"If-Range", kCanonicalDate}, {"If-Modified-Since", kCanonicalDate}}, rep, kRangeOpts), http_status::not_modified);
    EXPECT_EQ(status_for("GET", {{"Range", "bytes=10-"}, {"If-Range", kCanonicalDate}}, rep, kRangeOpts), http_status::range_not_satisfiable);

    // If-Unmodified-Since permits range without strong date validator and fails with 412 when modified.
    rep.strong_date_validator_ = false;
    const auto ok_partial = plan_for("GET", {{"Range", "bytes=3-5"}, {"If-Unmodified-Since", kCanonicalDate}}, rep, kRangeOpts);
    EXPECT_EQ(ok_partial.status(), http_status::partial_content);
    ASSERT_NE(ok_partial.partial(), nullptr);
    EXPECT_EQ(std::pair(ok_partial.partial()->offset_, ok_partial.partial()->length_), std::pair(std::uint64_t{3}, std::uint64_t{3}));
    ++*rep.last_modified_;
    EXPECT_EQ(status_for("GET", {{"Range", "bytes=3-5"}, {"If-Unmodified-Since", kCanonicalDate}}, rep, kRangeOpts), http_status::precondition_failed);
}

TEST(RuviaHttpPublicApi, precondition_precedence_and_multiline_etag_matching) {
    // HEAD evaluates If-Unmodified-Since before If-Modified-Since.
    constexpr std::tuple<std::string_view, int, ruvia::http_status_code> head_cases[]{{kCanonicalDate, 0, http_status::not_modified}, {kCanonicalDate, 1, http_status::ok}, {"Sun, 06 Nov 1994 08:49:39 GMT", 2, http_status::precondition_failed}};
    for (const auto& [ims, delta, expected] : head_cases) {
        const auto plan = plan_for("HEAD", {{"If-Modified-Since", ims}, {"If-Unmodified-Since", "Sun, 06 Nov 1994 08:49:38 GMT"}}, {.length_ = 10, .last_modified_ = kCanonicalTime + delta});
        EXPECT_EQ(plan.status(), expected);
        EXPECT_NE(expected == http_status::not_modified ? static_cast<const void*>(plan.not_modified()) : (expected == http_status::ok ? static_cast<const void*>(plan.full()) : static_cast<const void*>(plan.precondition_failed())), nullptr);
    }

    // Repeated ETag lines with embedded commas, weak vs strong comparison, and case sensitivity.
    constexpr http_selected_representation_metadata chapter{.length_ = 10, .etag_ = R"("chapter,2")"};
    EXPECT_EQ(status_for("GET", {{"If-None-Match", R"("stale", W/"chapter,1")"}, {"if-none-match", R"(W/"chapter,2")"}}, chapter), http_status::not_modified);
    EXPECT_EQ(status_for("PUT", {{"If-None-Match", R"("stale", W/"chapter,1")"}, {"if-none-match", R"(W/"chapter,2")"}}, chapter), http_status::precondition_failed);
    EXPECT_EQ(status_for("GET", {{"If-None-Match", R"("stale", W/"chapter,1")"}, {"if-none-match", R"(W/"chapter,2")"}}, {.length_ = 10, .etag_ = R"("Chapter,2")"}), http_status::ok);
    EXPECT_EQ(status_for("PUT", {{"If-Match", R"("stale", W/"chapter,1")"}, {"If-Match", R"(W/"chapter,2")"}}, chapter), http_status::precondition_failed);
    EXPECT_EQ(status_for("PUT", {{"If-Match", R"("stale", W/"chapter,1")"}, {"If-Match", R"("chapter,2")"}}, chapter), http_status::ok);

    // Weak current ETag checked after If-Unmodified-Since unless overridden by If-Match: *.
    http_selected_representation_metadata weak_rep{.length_ = 10, .etag_ = R"(W/"current")"};
    for (const auto& [method, status] : {std::pair{"GET", http_status::not_modified}, std::pair{"HEAD", http_status::not_modified}, std::pair{"PUT", http_status::precondition_failed}}) {
        EXPECT_EQ(status_for(method, {{"If-None-Match", R"("current")"}, {"If-Unmodified-Since", "Sun, 06 Nov 1994 08:49:36 GMT"}}, weak_rep), status) << method;
    }
    weak_rep.last_modified_ = kCanonicalTime;
    EXPECT_EQ(status_for("GET", {{"If-None-Match", R"("current")"}, {"If-Unmodified-Since", "Sun, 06 Nov 1994 08:49:36 GMT"}}, weak_rep), http_status::precondition_failed);
    EXPECT_EQ(status_for("GET", {{"If-None-Match", R"("current")"}, {"If-Unmodified-Since", "Sun, 06 Nov 1994 08:49:36 GMT"}, {"If-Match", "*"}}, weak_rep), http_status::not_modified);

    // PUT prioritizes If-Match over If-Unmodified-Since, then evaluates If-None-Match.
    constexpr http_selected_representation_metadata put_rep{.length_ = 10, .etag_ = R"("current")", .last_modified_ = kCanonicalTime};
    constexpr http_representation_response_options no_content{.normal_status_ = http_status::no_content};
    EXPECT_EQ(status_for("PUT", {{"If-Unmodified-Since", "Sun, 06 Nov 1994 08:49:36 GMT"}}, put_rep, no_content), http_status::precondition_failed);
    EXPECT_EQ(status_for("PUT", {{"If-Unmodified-Since", "Sun, 06 Nov 1994 08:49:36 GMT"}, {"If-Match", R"("current")"}}, put_rep, no_content), http_status::no_content);
    EXPECT_EQ(status_for("PUT", {{"If-Unmodified-Since", "Sun, 06 Nov 1994 08:49:36 GMT"}, {"If-Match", R"("current")"}, {"If-None-Match", R"(W/"current")"}}, put_rep, no_content), http_status::precondition_failed);
    EXPECT_EQ(status_for("PUT", {{"If-Unmodified-Since", "Sun, 06 Nov 1994 08:49:38 GMT"}}, put_rep, no_content), http_status::no_content);
    EXPECT_EQ(status_for("PUT", {{"If-Unmodified-Since", "Sun, 06 Nov 1994 08:49:38 GMT"}, {"If-Match", R"(W/"current")"}}, put_rep, no_content), http_status::precondition_failed);
}

TEST(Ruvia, conditional_headers_and_etag_preconditions_extraction) {
    const std::array fields{http_header_view{"If-Unmodified-Since", kCanonicalDate}, http_header_view{"If-Modified-Since", kCanonicalDate}, http_header_view{"Range", "bytes=0-9"}, http_header_view{"If-Range", ""}, http_header_view{"If-Match", R"("a", "b")"}, http_header_view{"If-None-Match", R"(W/"x")"}, http_header_view{"if-none-match", R"("b")"}};
    const auto span = std::span<const http_header_view>(fields);
    const auto headers = ruvia::get_http_conditional_headers(span);
    EXPECT_EQ(headers.if_unmodified_since_, kCanonicalDate);
    EXPECT_EQ(headers.if_modified_since_, kCanonicalDate);
    EXPECT_EQ(headers.range_, "bytes=0-9");
    EXPECT_TRUE(headers.has_if_range_ && headers.if_range_.empty());

    const auto etags = ruvia::get_http_etag_preconditions(span, R"("b")");
    EXPECT_TRUE(etags.if_match_.present_ && etags.if_match_.matches());
    EXPECT_TRUE(etags.if_none_match_.present_ && etags.if_none_match_.matches());

    const auto wild = ruvia::get_http_etag_preconditions(make_req("GET", {{"If-Match", "*"}}), R"("unused")");
    EXPECT_TRUE(wild.if_match_.present_ && wild.if_match_.matches() && wild.if_match_.wildcard_);

    // Repeated date preconditions collapse to empty views per RFC 9110 §13.1.3-13.1.4.
    const std::array repeated{http_header_view{"If-Modified-Since", kCanonicalDate}, http_header_view{"If-Modified-Since", "Mon, 07 Nov 1994 08:49:37 GMT"}, http_header_view{"If-Unmodified-Since", kCanonicalDate}, http_header_view{"If-Unmodified-Since", "Mon, 07 Nov 1994 08:49:37 GMT"}};
    const auto collapsed = ruvia::get_http_conditional_headers(std::span<const http_header_view>(repeated));
    EXPECT_TRUE(collapsed.if_modified_since_.empty() && collapsed.if_unmodified_since_.empty() && !collapsed.has_if_range_);
}
