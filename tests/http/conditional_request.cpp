#include <array>
#include <cstdint>
#include <ctime>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "ruvia/http_date.h"
#include "ruvia/http_header.h"
#include "ruvia/http_representation.h"
#include "ruvia/http_request.h"

TEST(RuviaHttpPublicApi, entity_tag_validation_comparison_and_weakening) {
    EXPECT_TRUE(ruvia::is_valid_http_entity_tag("\"v1\""));
    EXPECT_TRUE(ruvia::is_strong_http_entity_tag("\"v1\""));
    EXPECT_FALSE(ruvia::is_weak_http_entity_tag("\"v1\""));
    EXPECT_TRUE(ruvia::is_weak_http_entity_tag("W/\"v1\""));
    EXPECT_FALSE(ruvia::is_valid_http_entity_tag("v1"));
    EXPECT_TRUE(ruvia::http_strong_etag_equals("\"v1\"", "\"v1\""));
    EXPECT_FALSE(ruvia::http_strong_etag_equals("W/\"v1\"", "\"v1\""));
    EXPECT_TRUE(ruvia::http_weak_etag_equals("W/\"v1\"", "\"v1\""));
    EXPECT_TRUE(ruvia::http_weak_etag_equals("\"v1\"", "W/\"v1\""));
    EXPECT_FALSE(ruvia::http_strong_etag_equals(R"("two words")", R"("two words")"));
    EXPECT_FALSE(ruvia::http_weak_etag_equals(R"(W/"two words")", R"("two words")"));
    EXPECT_FALSE(ruvia::http_weak_etag_equals(R"(W/"v1")", R"(W/W/"v1")"));
    EXPECT_EQ(ruvia::weaken_http_etag("\"v1\""), "W/\"v1\"");
    EXPECT_EQ(ruvia::weaken_http_etag("W/\"v1\""), "W/\"v1\"");
}

TEST(Ruvia, conditional_method_plan_follows_precondition_and_range_semantics) {
    using ruvia::http_conditional_method_plan;

    const auto get = plan_http_conditional_method(ruvia::http_known_method::get);
    EXPECT_TRUE(get.evaluates_preconditions_);
    EXPECT_TRUE(get.uses_not_modified_response_);
    EXPECT_TRUE(get.evaluates_if_modified_since_);
    EXPECT_TRUE(get.evaluates_range_);

    const auto head = plan_http_conditional_method(ruvia::http_known_method::head);
    EXPECT_TRUE(head.evaluates_preconditions_);
    EXPECT_TRUE(head.uses_not_modified_response_);
    EXPECT_TRUE(head.evaluates_if_modified_since_);
    EXPECT_TRUE(!head.evaluates_range_);

    for (const auto method : {ruvia::http_known_method::post, ruvia::http_known_method::put, ruvia::http_known_method::delete_, ruvia::http_known_method::patch}) {
        const auto plan = plan_http_conditional_method(method);
        EXPECT_TRUE(plan.evaluates_preconditions_);
        EXPECT_TRUE(!plan.uses_not_modified_response_);
        EXPECT_TRUE(!plan.evaluates_if_modified_since_);
        EXPECT_TRUE(!plan.evaluates_range_);
    }

    for (const auto method : {ruvia::http_known_method::options, ruvia::http_known_method::connect, ruvia::http_known_method::unknown}) {
        const auto plan = plan_http_conditional_method(method);
        EXPECT_TRUE(!plan.evaluates_preconditions_);
        EXPECT_TRUE(!plan.uses_not_modified_response_);
        EXPECT_TRUE(!plan.evaluates_if_modified_since_);
        EXPECT_TRUE(!plan.evaluates_range_);
    }
}

TEST(Ruvia, http_date_precondition_comparisons) {
    using ruvia::http_date_not_modified;
    using ruvia::http_date_unmodified;

    constexpr std::time_t canonical{784111777};
    const auto later = canonical + 1;
    const auto earlier = canonical - 1;
    constexpr auto header_value = "Sun, 06 Nov 1994 08:49:37 GMT";

    EXPECT_TRUE(http_date_not_modified(header_value, canonical));
    EXPECT_TRUE(http_date_not_modified(header_value, earlier));
    EXPECT_TRUE(!http_date_not_modified(header_value, later));
    EXPECT_TRUE(!http_date_not_modified("not-a-date", canonical));

    EXPECT_TRUE(http_date_unmodified(header_value, canonical));
    EXPECT_TRUE(http_date_unmodified(header_value, earlier));
    EXPECT_TRUE(!http_date_unmodified(header_value, later));
    EXPECT_TRUE(http_date_unmodified("not-a-date", later));
}

TEST(RuviaHttpPublicApi, conditional_dates_compare_all_http_date_formats) {
    using ruvia::http_header_view;
    namespace http_status = ruvia::http_status;
    constexpr std::time_t last_modified{784111777};
    constexpr ruvia::http_representation_response_options date_options{.rfc850_date_reference_ = last_modified};
    constexpr ruvia::http_representation_response_options options{.range_policy_ = ruvia::http_range_request_policy::honor_byte_ranges, .rfc850_date_reference_ = last_modified};

    for (const auto date : {"Sun, 06 Nov 1994 08:49:37 GMT", "Sun Nov  6 08:49:37 1994", "Sunday, 06-Nov-94 08:49:37 GMT"}) {
        const std::array modified_headers{http_header_view{"If-Modified-Since", date}};
        const std::array unmodified_headers{http_header_view{"If-Unmodified-Since", date}};
        const std::array range_headers{http_header_view{"Range", "bytes=1-2"}, http_header_view{"If-Range", date}};
        const auto modified = ruvia::make_http_request("GET", "/", modified_headers, {}).value();
        const auto unmodified = ruvia::make_http_request("PUT", "/", unmodified_headers, {}).value();
        const auto ranged = ruvia::make_http_request("GET", "/", range_headers, {}).value();

        for (const auto offset : {-1, 0, 1}) {
            SCOPED_TRACE(::testing::Message() << date << ", modification offset: " << offset);
            ruvia::http_selected_representation_metadata representation{.length_ = 10, .last_modified_ = last_modified + offset};
            EXPECT_EQ(ruvia::plan_http_representation_response(modified, representation, date_options).status(), offset <= 0 ? http_status::not_modified : http_status::ok);
            EXPECT_EQ(ruvia::plan_http_representation_response(unmodified, representation, date_options).status(), offset <= 0 ? http_status::ok : http_status::precondition_failed);

            representation.strong_date_validator_ = true;
            const auto plan = ruvia::plan_http_representation_response(ranged, representation, options);
            EXPECT_EQ(plan.status(), offset == 0 ? http_status::partial_content : http_status::ok);
            if (offset == 0) {
                ASSERT_NE(plan.partial(), nullptr);
                EXPECT_EQ(plan.partial()->offset_, std::uint64_t{1});
                EXPECT_EQ(plan.partial()->length_, std::uint64_t{2});
            }
        }
    }
}

TEST(RuviaHttpPublicApi, conditional_dates_compare_across_posix_time_boundaries) {
    using ruvia::http_header_view;
    namespace http_status = ruvia::http_status;
    constexpr std::pair<const char*, std::int64_t> dates[]{
        {"Wed, 31 Dec 1969 23:59:59 GMT", -1},
        {"Thu, 01 Jan 1970 00:00:00 GMT", 0},
        {"Tue, 19 Jan 2038 03:14:08 GMT", 2'147'483'648},
    };

    for (const auto& [date, seconds] : dates) {
        if (!std::in_range<std::time_t>(seconds)) {
            continue;
        }

        const std::array modified_headers{http_header_view{"If-Modified-Since", date}};
        const std::array unmodified_headers{http_header_view{"If-Unmodified-Since", date}};
        const auto head = ruvia::make_http_request("HEAD", "/", modified_headers, {}).value();
        const auto put = ruvia::make_http_request("PUT", "/", unmodified_headers, {}).value();

        for (const auto offset : {-1, 0, 1}) {
            const auto last_modified = seconds + offset;
            if (!std::in_range<std::time_t>(last_modified)) {
                continue;
            }
            SCOPED_TRACE(::testing::Message() << date << ", Last-Modified: " << last_modified);
            const ruvia::http_selected_representation_metadata representation{.length_ = 10, .last_modified_ = static_cast<std::time_t>(last_modified)};
            EXPECT_EQ(ruvia::plan_http_representation_response(head, representation).status(), offset <= 0 ? http_status::not_modified : http_status::ok);
            EXPECT_EQ(ruvia::plan_http_representation_response(put, representation).status(), offset <= 0 ? http_status::ok : http_status::precondition_failed);
        }
    }
}

TEST(RuviaHttpPublicApi, conditional_head_checks_if_unmodified_since_before_if_modified_since) {
    using ruvia::http_header_view;
    namespace http_status = ruvia::http_status;
    constexpr auto cached_date = "Sun, 06 Nov 1994 08:49:37 GMT";
    constexpr std::time_t cached_last_modified{784111777};
    const auto plan = [](const char* if_modified_since, std::time_t last_modified) {
        const std::array headers{
            http_header_view{"If-Modified-Since", if_modified_since},
            http_header_view{"If-Unmodified-Since", "Sun, 06 Nov 1994 08:49:38 GMT"},
        };
        const auto request = ruvia::make_http_request("HEAD", "/", headers, {}).value();
        return ruvia::plan_http_representation_response(request, {.length_ = 10, .last_modified_ = last_modified});
    };

    const auto unchanged = plan(cached_date, cached_last_modified);
    EXPECT_EQ(unchanged.status(), http_status::not_modified);
    EXPECT_NE(unchanged.not_modified(), nullptr);

    // The cached copy is stale, but the modification is within the allowed cutoff.
    const auto updated = plan(cached_date, cached_last_modified + 1);
    EXPECT_EQ(updated.status(), http_status::ok);
    EXPECT_NE(updated.full(), nullptr);

    // Even a fresh cached copy cannot bypass the earlier modification cutoff.
    const auto failed = plan("Sun, 06 Nov 1994 08:49:39 GMT", cached_last_modified + 2);
    EXPECT_EQ(failed.status(), http_status::precondition_failed);
    EXPECT_NE(failed.precondition_failed(), nullptr);
}

TEST(RuviaHttpPublicApi, conditional_dates_distinguish_leap_second_from_midnight) {
    using ruvia::http_header_view;
    constexpr auto leap_second = "Sat, 31 Dec 2016 23:59:60 GMT";
    constexpr auto midnight = "Sun, 01 Jan 2017 00:00:00 GMT";
    constexpr ruvia::http_selected_representation_metadata representation{
        .length_ = 10,
        .last_modified_ = std::time_t{1483228800},
        .strong_date_validator_ = true,
    };

    const std::array if_modified_since{http_header_view{"If-Modified-Since", leap_second}};
    const auto get = ruvia::make_http_request("GET", "/", if_modified_since, {}).value();
    EXPECT_EQ(ruvia::plan_http_representation_response(get, representation).status(), ruvia::http_status::ok);

    const std::array if_unmodified_since{http_header_view{"If-Unmodified-Since", leap_second}};
    const auto put = ruvia::make_http_request("PUT", "/", if_unmodified_since, {}).value();
    EXPECT_EQ(ruvia::plan_http_representation_response(put, representation).status(), ruvia::http_status::precondition_failed);

    auto last_second_before_leap = representation;
    last_second_before_leap.last_modified_ = *representation.last_modified_ - 1;
    EXPECT_EQ(ruvia::plan_http_representation_response(get, last_second_before_leap).status(), ruvia::http_status::not_modified);
    EXPECT_EQ(ruvia::plan_http_representation_response(put, last_second_before_leap).status(), ruvia::http_status::ok);

    constexpr ruvia::http_representation_response_options options{.range_policy_ = ruvia::http_range_request_policy::honor_byte_ranges};
    for (const auto& [date, status] : {std::pair{leap_second, ruvia::http_status::ok}, std::pair{midnight, ruvia::http_status::partial_content}}) {
        const std::array headers{http_header_view{"Range", "bytes=1-2"}, http_header_view{"If-Range", date}};
        const auto request = ruvia::make_http_request("GET", "/", headers, {}).value();
        const auto plan = ruvia::plan_http_representation_response(request, representation, options);
        EXPECT_EQ(plan.status(), status);
    }

    for (const auto date : {"Saturday, 31-Dec-16 23:59:60 GMT", "Sat Dec 31 23:59:60 2016"}) {
        SCOPED_TRACE(date);
        ASSERT_EQ(ruvia::parse_http_date(date, representation.last_modified_), representation.last_modified_);
        EXPECT_FALSE(ruvia::http_if_range_allows(date, {}, representation.last_modified_, true, representation.last_modified_));
    }
}

TEST(Ruvia, http_if_range_requires_exact_validator) {
    using ruvia::http_if_range_allows;

    constexpr std::time_t canonical{784111777};
    constexpr auto etag = R"("abc")";
    constexpr auto date = "Sun, 06 Nov 1994 08:49:37 GMT";

    EXPECT_TRUE(!http_if_range_allows("", etag, canonical, true));
    EXPECT_TRUE(http_if_range_allows(etag, etag, canonical, true));
    EXPECT_TRUE(!http_if_range_allows(R"(W/"abc")", etag, canonical, true));
    EXPECT_TRUE(http_if_range_allows(date, etag, canonical, true));
    EXPECT_TRUE(!http_if_range_allows(date, etag, canonical + 1, true));
    EXPECT_TRUE(!http_if_range_allows(date, etag, canonical, false));
    EXPECT_TRUE(!http_if_range_allows(date, etag, std::nullopt, true));
    EXPECT_TRUE(http_if_range_allows(etag, etag, std::nullopt, false));
}

TEST(RuviaHttpPublicApi, if_range_requires_valid_strong_entity_tags) {
    constexpr auto malformed = R"("two words")";
    const std::array headers{
        ruvia::http_header_view{"Range", "bytes=0-4"},
        ruvia::http_header_view{"If-Range", malformed},
    };
    const auto request = ruvia::make_http_request("GET", "/", headers, {}).value();
    const auto plan = ruvia::plan_http_representation_response(request, {.length_ = 10, .etag_ = malformed}, {.range_policy_ = ruvia::http_range_request_policy::honor_byte_ranges});
    EXPECT_EQ(plan.status(), ruvia::http_status::ok);
}

TEST(RuviaHttpPublicApi, strong_if_range_tag_does_not_match_a_weak_current_tag) {
    const std::array headers{
        ruvia::http_header_view{"Range", "bytes=2-4"},
        ruvia::http_header_view{"If-Range", R"("v1")"},
    };
    const auto request = ruvia::make_http_request("GET", "/", headers, {}).value();
    constexpr ruvia::http_representation_response_options options{.range_policy_ = ruvia::http_range_request_policy::honor_byte_ranges};
    const auto weak = ruvia::plan_http_representation_response(request, {.length_ = 10, .etag_ = R"(W/"v1")"}, options);
    EXPECT_EQ(weak.status(), ruvia::http_status::ok);
    EXPECT_NE(weak.full(), nullptr);

    const auto strong = ruvia::plan_http_representation_response(request, {.length_ = 10, .etag_ = R"("v1")"}, options);
    EXPECT_EQ(strong.status(), ruvia::http_status::partial_content);
    EXPECT_TRUE(strong.authorized_by_if_range());
}

TEST(RuviaHttpPublicApi, if_range_date_strength_controls_range_only_after_cache_preconditions) {
    using ruvia::http_header_view;
    constexpr auto last_modified = "Sun, 06 Nov 1994 08:49:37 GMT";
    constexpr ruvia::http_representation_response_options options{.range_policy_ = ruvia::http_range_request_policy::honor_byte_ranges};
    const std::array headers{
        http_header_view{"Range", "bytes=10-"},
        http_header_view{"If-Range", last_modified},
        http_header_view{"If-Modified-Since", last_modified},
    };
    const auto resume = ruvia::make_http_request("GET", "/", std::span(headers).first<2>(), {}).value();
    const auto revalidate = ruvia::make_http_request("GET", "/", headers, {}).value();
    ruvia::http_selected_representation_metadata representation{.length_ = 10, .last_modified_ = std::time_t{784111777}};

    // An exact but weak If-Range date ignores even an unsatisfiable Range.
    const auto full = ruvia::plan_http_representation_response(resume, representation, options);
    EXPECT_EQ(full.status(), ruvia::http_status::ok);
    EXPECT_NE(full.full(), nullptr);

    // The same weak date is sufficient for cache revalidation.
    const auto cached_weak = ruvia::plan_http_representation_response(revalidate, representation, options);
    EXPECT_EQ(cached_weak.status(), ruvia::http_status::not_modified);

    representation.strong_date_validator_ = true;
    const auto cached_strong = ruvia::plan_http_representation_response(revalidate, representation, options);
    EXPECT_EQ(cached_strong.status(), ruvia::http_status::not_modified);

    const auto unsatisfiable = ruvia::plan_http_representation_response(resume, representation, options);
    EXPECT_EQ(unsatisfiable.status(), ruvia::http_status::range_not_satisfiable);
}

TEST(RuviaHttpPublicApi, if_unmodified_since_rejects_range_for_newer_representation) {
    const std::array headers{
        ruvia::http_header_view{"Range", "bytes=3-5"},
        ruvia::http_header_view{"If-Unmodified-Since", "Sun, 06 Nov 1994 08:49:37 GMT"},
    };
    const auto request = ruvia::make_http_request("GET", "/", headers, {}).value();
    constexpr ruvia::http_representation_response_options options{.range_policy_ = ruvia::http_range_request_policy::honor_byte_ranges};
    ruvia::http_selected_representation_metadata representation{.length_ = 10, .last_modified_ = std::time_t{784111777}};

    // Unlike If-Range, If-Unmodified-Since can permit the range without a strong date validator.
    const auto unchanged = ruvia::plan_http_representation_response(request, representation, options);
    EXPECT_EQ(unchanged.status(), ruvia::http_status::partial_content);
    ASSERT_NE(unchanged.partial(), nullptr);
    EXPECT_EQ(unchanged.partial()->offset_, std::uint64_t{3});
    EXPECT_EQ(unchanged.partial()->length_, std::uint64_t{3});

    // A newer representation fails the precondition rather than returning partial or full content.
    ++*representation.last_modified_;
    const auto changed = ruvia::plan_http_representation_response(request, representation, options);
    EXPECT_EQ(changed.status(), ruvia::http_status::precondition_failed);
}

TEST(Ruvia, http_etag_preconditions_fold_repeated_field_lines) {
    using ruvia::http_etag_preconditions;
    using ruvia::http_header_view;

    const http_header_view fields[]{{"If-None-Match", R"("current")"}, {"If-None-Match", R"("stale")"}};
    const auto request = ruvia::make_http_request("GET", "/", fields, {}).value();

    const auto matched = get_http_etag_preconditions(request, R"("current")");
    EXPECT_TRUE(matched.if_none_match_.present_);
    EXPECT_TRUE(matched.if_none_match_.matches());

    const http_header_view wildcard_fields[]{{"If-Match", "*"}};
    const auto wildcard = ruvia::make_http_request("GET", "/", wildcard_fields, {}).value();
    const auto existence = get_http_etag_preconditions(wildcard, R"("unused")");
    EXPECT_TRUE(existence.if_match_.present_);
    EXPECT_TRUE(existence.if_match_.matches());
    EXPECT_TRUE(existence.if_match_.wildcard_);
}

TEST(RuviaHttpPublicApi, conditional_entity_tags_compare_weak_matches_across_field_lines) {
    using ruvia::http_header_view;
    namespace http_status = ruvia::http_status;
    constexpr ruvia::http_selected_representation_metadata representation{.length_ = 10, .etag_ = R"("chapter,2")"};
    const std::array none_match{
        http_header_view{"If-None-Match", R"("stale", W/"chapter,1")"},
        http_header_view{"if-none-match", R"(W/"chapter,2")"},
    };
    const auto get = ruvia::make_http_request("GET", "/", none_match, {}).value();
    const auto put = ruvia::make_http_request("PUT", "/", none_match, {}).value();
    EXPECT_EQ(ruvia::plan_http_representation_response(get, representation).status(), http_status::not_modified);
    EXPECT_EQ(ruvia::plan_http_representation_response(put, representation).status(), http_status::precondition_failed);

    auto different = representation;
    different.etag_ = R"("Chapter,2")";
    EXPECT_EQ(ruvia::plan_http_representation_response(get, different).status(), http_status::ok);

    for (const auto& [tag, status] : {std::pair{R"(W/"chapter,2")", http_status::precondition_failed}, std::pair{R"("chapter,2")", http_status::ok}}) {
        const std::array if_match{
            http_header_view{"If-Match", none_match[0].value()},
            http_header_view{"If-Match", tag},
        };
        const auto request = ruvia::make_http_request("PUT", "/", if_match, {}).value();
        EXPECT_EQ(ruvia::plan_http_representation_response(request, representation).status(), status) << tag;
    }
}

TEST(RuviaHttpPublicApi, entity_tag_scanning_preserves_opaque_bytes_and_checks_the_full_field) {
    constexpr std::string_view empty_tag = R"("")";
    constexpr std::string_view opaque_tag = "\"a,\x80\\\"";
    EXPECT_TRUE(ruvia::is_valid_http_entity_tag(empty_tag));
    EXPECT_TRUE(ruvia::is_valid_http_entity_tag(opaque_tag));
    EXPECT_FALSE(ruvia::is_valid_http_entity_tag(R"("" )"));

    for (const auto& [field, matches] : {
             std::pair{" \t\"\" , W/\"a,\x80\\\" \t", true},
             std::pair{"W/\"a,\x80\\\", \"unfinished", false},
         }) {
        const std::array headers{ruvia::http_header_view{"If-None-Match", field}};
        const auto conditions = ruvia::get_http_etag_preconditions(std::span<const ruvia::http_header_view>(headers), opaque_tag);
        EXPECT_EQ(conditions.if_none_match_.matches(), matches);
    }
}

TEST(RuviaHttpPublicApi, weak_current_entity_tag_is_checked_after_if_unmodified_since) {
    using ruvia::http_header_view;
    namespace http_status = ruvia::http_status;
    constexpr std::array headers{
        http_header_view{"If-None-Match", R"("current")"},
        http_header_view{"If-Unmodified-Since", "Sun, 06 Nov 1994 08:49:36 GMT"},
        http_header_view{"If-Match", "*"},
    };
    const auto without_if_match = std::span(headers).first<2>();
    ruvia::http_selected_representation_metadata representation{.length_ = 10, .etag_ = R"(W/"current")"};

    // A missing Last-Modified does not prevent a strong request tag from
    // matching the weak current tag.
    for (const auto& [method, status] : {std::pair{"GET", http_status::not_modified}, std::pair{"HEAD", http_status::not_modified}, std::pair{"PUT", http_status::precondition_failed}}) {
        const auto request = ruvia::make_http_request(method, "/", without_if_match, {}).value();
        EXPECT_EQ(ruvia::plan_http_representation_response(request, representation).status(), status) << method;
    }

    representation.last_modified_ = std::time_t{784111777};
    const auto stale_date = ruvia::make_http_request("GET", "/", without_if_match, {}).value();
    EXPECT_EQ(ruvia::plan_http_representation_response(stale_date, representation).status(), http_status::precondition_failed);

    const auto date_overridden = ruvia::make_http_request("GET", "/", headers, {}).value();
    EXPECT_EQ(ruvia::plan_http_representation_response(date_overridden, representation).status(), http_status::not_modified);
}

TEST(RuviaHttpPublicApi, conditional_put_prioritizes_if_match_over_if_unmodified_since) {
    using ruvia::http_header_view;
    namespace http_status = ruvia::http_status;
    constexpr ruvia::http_selected_representation_metadata representation{
        .length_ = 10,
        .etag_ = R"("current")",
        .last_modified_ = std::time_t{784111777},
    };
    const auto planned_status = [&](std::span<const http_header_view> headers) {
        const auto request = ruvia::make_http_request("PUT", "/", headers, {}).value();
        return ruvia::plan_http_representation_response(request, representation, {.normal_status_ = http_status::no_content}).status();
    };

    constexpr std::array matching_headers{
        http_header_view{"If-Unmodified-Since", "Sun, 06 Nov 1994 08:49:36 GMT"},
        http_header_view{"If-Match", R"("current")"},
        http_header_view{"If-None-Match", R"(W/"current")"},
    };
    const auto headers = std::span(matching_headers);
    EXPECT_EQ(planned_status(headers.first<1>()), http_status::precondition_failed);
    // A matching If-Match suppresses the stale date, but not If-None-Match.
    EXPECT_EQ(planned_status(headers.first<2>()), http_status::no_content);
    EXPECT_EQ(planned_status(headers), http_status::precondition_failed);

    constexpr std::array weak_headers{
        http_header_view{"If-Unmodified-Since", "Sun, 06 Nov 1994 08:49:38 GMT"},
        http_header_view{"If-Match", R"(W/"current")"},
    };
    EXPECT_EQ(planned_status(std::span(weak_headers).first<1>()), http_status::no_content);
    EXPECT_EQ(planned_status(weak_headers), http_status::precondition_failed);
}

namespace {

template <typename request_type>
concept conditional_headers_accepts_request = requires(request_type&& request) { ruvia::get_http_conditional_headers(std::forward<request_type>(request)); };

static_assert(conditional_headers_accepts_request<const ruvia::http_request&>);
static_assert(!conditional_headers_accepts_request<ruvia::http_request>);
static_assert(conditional_headers_accepts_request<std::span<const ruvia::http_header_view>>);
static_assert(conditional_headers_accepts_request<const std::vector<ruvia::http_header>&>);
static_assert(!conditional_headers_accepts_request<std::vector<ruvia::http_header>>);

}  // namespace

TEST(Ruvia, conditional_headers_and_etag_preconditions_accept_header_range_views) {
    using ruvia::http_header_view;

    const std::array fields{
        http_header_view{"If-Unmodified-Since", "Sun, 06 Nov 1994 08:49:37 GMT"},
        http_header_view{"If-Modified-Since", "Sun, 06 Nov 1994 08:49:37 GMT"},
        http_header_view{"Range", "bytes=0-9"},
        http_header_view{"If-Range", ""},
        http_header_view{"If-Match", R"("a", "b")"},
        http_header_view{"If-None-Match", R"(W/"x")"},
        http_header_view{"if-none-match", R"("b")"},
    };
    const auto span = std::span<const http_header_view>(fields);
    const auto headers = ruvia::get_http_conditional_headers(span);
    EXPECT_EQ(headers.if_unmodified_since_, "Sun, 06 Nov 1994 08:49:37 GMT");
    EXPECT_EQ(headers.if_modified_since_, "Sun, 06 Nov 1994 08:49:37 GMT");
    EXPECT_EQ(headers.range_, "bytes=0-9");
    EXPECT_TRUE(headers.has_if_range_);
    EXPECT_TRUE(headers.if_range_.empty());

    const auto etags = ruvia::get_http_etag_preconditions(span, R"("b")");
    EXPECT_TRUE(etags.if_match_.present_);
    EXPECT_TRUE(etags.if_match_.matches());
    EXPECT_TRUE(etags.if_none_match_.present_);
    EXPECT_TRUE(etags.if_none_match_.matches());

    // Repeated date preconditions collapse to empty views per RFC 9110 §13.1.3-13.1.4.
    const std::array repeated{
        http_header_view{"If-Modified-Since", "Sun, 06 Nov 1994 08:49:37 GMT"},
        http_header_view{"If-Modified-Since", "Mon, 07 Nov 1994 08:49:37 GMT"},
        http_header_view{"If-Unmodified-Since", "Sun, 06 Nov 1994 08:49:37 GMT"},
        http_header_view{"If-Unmodified-Since", "Mon, 07 Nov 1994 08:49:37 GMT"},
    };
    const auto collapsed = ruvia::get_http_conditional_headers(std::span<const http_header_view>(repeated));
    EXPECT_TRUE(collapsed.if_modified_since_.empty());
    EXPECT_TRUE(collapsed.if_unmodified_since_.empty());
    EXPECT_FALSE(collapsed.has_if_range_);
}
