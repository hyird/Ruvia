#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <initializer_list>
#include <iterator>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include <asio.hpp>
#include <asio/io_context.hpp>
#include <gtest/gtest.h>

#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/context.h"
#include "ruvia/controller.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/http_error.h"
#include "ruvia/http_header.h"
#include "ruvia/http_representation.h"
#include "ruvia/http_response.h"
#include "ruvia/middleware.h"
#include "ruvia/model_json.h"
#include "ruvia/session.h"
#include "ruvia/task.h"
#include "ruvia/test_app.h"
#include "worker_task_fixture.h"

namespace context_request_lookups_tests {

using ruvia::default_error_code;
using ruvia::http_error_value;
using ruvia::http_header_view;

template <typename offer_type>
concept negotiates_braced_offer = requires(const ruvia::context_request& request, offer_type&& offer) {
    request.negotiate(ruvia::context_request::negotiable_field::media_type, {std::forward<offer_type>(offer)});
};

template <typename offers_type>
concept negotiates_offer_range = requires(const ruvia::context_request& request, offers_type&& offers) {
    request.negotiate(ruvia::context_request::negotiable_field::media_type, std::forward<offers_type>(offers));
};

static_assert(negotiates_braced_offer<const char (&)[10]>);
static_assert(negotiates_braced_offer<std::string&>);
static_assert(negotiates_braced_offer<const std::string&>);
static_assert(negotiates_offer_range<std::vector<std::string_view>&>);
static_assert(negotiates_offer_range<const std::vector<std::string_view>&>);
static_assert(negotiates_offer_range<std::array<std::string_view, 1>&>);
static_assert(negotiates_offer_range<const std::array<std::string_view, 1>&>);
static_assert(negotiates_offer_range<std::array<std::string_view, 1>>);
static_assert(negotiates_offer_range<std::span<const std::string_view>>);
static_assert(negotiates_offer_range<std::initializer_list<std::string_view>&>);
static_assert(negotiates_offer_range<std::initializer_list<std::string_view>>);
static_assert(!negotiates_offer_range<std::vector<std::string>&>);
static_assert(!negotiates_offer_range<std::vector<std::string>>);
static_assert(!negotiates_offer_range<std::array<std::string, 1>&>);
static_assert(!negotiates_offer_range<std::array<std::string, 1>>);

template <typename headers_type = std::initializer_list<http_header_view>>
ruvia::test_request make_request(std::string_view target, const headers_type& headers = {}, std::string_view method = "GET") {
    auto request = ruvia::test_request::method(method, target);
    for (const auto& header : headers) {
        request.append_header(header.name(), header.value());
    }
    return request;
}

std::optional<std::string_view> negotiate_encoding(std::initializer_list<http_header_view> headers, std::initializer_list<std::string_view> supported) {
    auto request = make_request("/", headers);
    std::optional<std::string_view> chosen;
    (void)ruvia::test::with_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
        chosen = context_value.request().negotiate(ruvia::context_request::negotiable_field::encoding, supported);
        co_return;
    });
    return chosen;
}

TEST(Ruvia, context_negotiate_borrows_the_selected_offer_after_dispatch) {
    const std::string selected_offer = "application/problem+json";
    const std::vector<std::string_view> vector_offers{"text/html", selected_offer};
    const std::array<std::string_view, 2> array_offers{"text/html", selected_offer};
    auto request = make_request("/", {http_header_view{"Accept", selected_offer}});
    std::optional<std::string_view> selected;
    std::optional<std::string_view> vector_selected;
    std::optional<std::string_view> array_selected;
    const auto response = ruvia::test::with_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
        EXPECT_FALSE(context_value.request().negotiate(ruvia::context_request::negotiable_field::media_type, {}).has_value());
        selected = context_value.request().negotiate(ruvia::context_request::negotiable_field::media_type, {"text/html", selected_offer});
        vector_selected = context_value.request().negotiate(ruvia::context_request::negotiable_field::media_type, vector_offers);
        array_selected = context_value.request().negotiate(ruvia::context_request::negotiable_field::media_type, array_offers);
        context_value.respond(context_value.response_body({.status_ = ruvia::http_status::no_content}));
        co_return;
    });
    EXPECT_EQ(response.status(), ruvia::http_status::no_content);
    ASSERT_TRUE(selected.has_value());
    EXPECT_EQ(*selected, selected_offer);
    EXPECT_EQ(selected->data(), selected_offer.data());
    ASSERT_TRUE(vector_selected.has_value());
    EXPECT_EQ(*vector_selected, selected_offer);
    EXPECT_EQ(vector_selected->data(), selected_offer.data());
    ASSERT_TRUE(array_selected.has_value());
    EXPECT_EQ(*array_selected, selected_offer);
    EXPECT_EQ(array_selected->data(), selected_offer.data());
}

TEST(Ruvia, context_request_priority_combines_repeated_field_values_before_parsing) {
    auto request = make_request("/", {http_header_view{"Priority", "extra=\"alpha"}, http_header_view{"X-Other", "ignored"}, http_header_view{"priority", "beta\", u=1, i"}});

    (void)ruvia::test::with_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
        EXPECT_TRUE(context_value.request().priority().urgency_ == 1);
        EXPECT_TRUE(context_value.request().priority().incremental_);
        co_return;
    });
}

TEST(Ruvia, context_request_cookie_fields_preserve_literal_syntax_and_case_sensitive_names) {
    auto request = make_request("/", {http_header_view{"Cookie", "x=first; ignored; = unnamed; q=\"a;b\""}, http_header_view{"X-Other", "unrelated=value"}, http_header_view{"cOoKiE", "X=upper; x = last ; empty=; token = a=b=c ;"}});
    const auto response = ruvia::test::with_context(request, [](ruvia::context& context) -> ruvia::task<void> {
        EXPECT_EQ(context.request().cookie("x").value_or("missing"), "first");
        EXPECT_EQ(context.request().cookie("X").value_or("missing"), "upper");
        const auto duplicate = context.request().unique_cookie("x");
        EXPECT_EQ(duplicate.status_, ruvia::unique_lookup_status::repeated);
        EXPECT_TRUE(duplicate.value_.empty());
        EXPECT_EQ(context.request().unique_cookie("X").value_, "upper");
        EXPECT_EQ(context.request().unique_cookie("empty").status_, ruvia::unique_lookup_status::found);
        const auto& fields = context.request().cookie_fields();
        const http_header_view expected[] = {{"x", "first"}, {"", "unnamed"}, {"q", "\"a"}, {"X", "upper"}, {"x", "last"}, {"empty", ""}, {"token", "a=b=c"}};
        EXPECT_EQ(fields.size(), std::size(expected));
        if (fields.size() == std::size(expected)) {
            for (std::size_t i = 0; i != fields.size(); ++i) {
                EXPECT_EQ(fields[i].name(), expected[i].name());
                EXPECT_EQ(fields[i].value(), expected[i].value());
            }
        }
        EXPECT_EQ(fields.count("x"), std::size_t{2});
        EXPECT_EQ(context.request().unique_cookie("x").status_, ruvia::unique_lookup_status::repeated);
        EXPECT_EQ(fields.get("x").value_or("missing"), "first");
        EXPECT_EQ(fields.get("X").value_or("missing"), "upper");
        EXPECT_EQ(fields.get("").value_or("missing"), "unnamed");
        EXPECT_EQ(context.request().cookie("q").value_or("missing"), "\"a");
        EXPECT_EQ(context.request().cookie("empty").value_or("missing"), "");
        EXPECT_EQ(context.request().cookie("token").value_or("missing"), "a=b=c");
        context.respond(context.text(ruvia::static_text("ok")));
        co_return;
    });
    EXPECT_EQ(response.status(), ruvia::http_status::ok);
}

TEST(Ruvia, context_request_cookie_fields_keep_all_values_across_growth_and_cache_reads) {
    std::string value{};
    for (std::size_t i = 0; i != 128; ++i) {
        if (!value.empty()) {
            value.append("; ");
        }
        value.append(std::move(std::string("c").append(std::to_string(i))) + std::move(std::string("=v").append(std::to_string(i))));
    }
    auto request = make_request("/", {http_header_view{"Cookie", value}, http_header_view{"Cookie", "c0=latest; tail=end"}});
    const auto response = ruvia::test::with_context(request, [](ruvia::context& context) -> ruvia::task<void> {
        {
            const auto before = context.request().cookie("c0");
            const auto& fields = context.request().cookie_fields();
            EXPECT_EQ(fields.size(), std::size_t{130});
            if (fields.size() == 130) {
                for (std::size_t i = 0; i != 128; ++i) {
                    EXPECT_EQ(fields[i].name(), std::move(std::string("c").append(std::to_string(i))));
                    EXPECT_EQ(fields[i].value(), std::move(std::string("v").append(std::to_string(i))));
                }
                EXPECT_EQ(fields[128].name(), "c0");
                EXPECT_EQ(fields[128].value(), "latest");
                EXPECT_EQ(fields[129].name(), "tail");
                EXPECT_EQ(fields[129].value(), "end");
                const auto first = fields[0].value();
                EXPECT_EQ(context.request().cookie("c0"), before);
                EXPECT_EQ(context.request().cookie_fields().get("tail").value_or("missing"), "end");
                EXPECT_EQ(first, "v0");
            }
            EXPECT_EQ(fields.count("c0"), std::size_t{2});
            EXPECT_EQ(fields.get("c0").value_or("missing"), "v0");
        }
        context.respond(context.text(ruvia::static_text("ok")));
        co_return;
    });
    EXPECT_EQ(response.status(), ruvia::http_status::ok);
}

TEST(Ruvia, context_request_cookie_fields_distinguish_no_pairs_from_missing_values) {
    for (const bool include_header : {false, true}) {
        auto request = ruvia::test_request::get("/");
        if (include_header) {
            request.set_header("Cookie", "; ignored ; flag ;");
        }
        const auto response = ruvia::test::with_context(request, [](ruvia::context& context) -> ruvia::task<void> {
            EXPECT_TRUE(context.request().cookie_fields().empty());
            EXPECT_FALSE(context.request().cookie("missing").has_value());
            EXPECT_FALSE(context.request().cookie_fields().get("flag").has_value());
            context.respond(context.text(ruvia::static_text("empty")));
            co_return;
        });
        EXPECT_EQ(response.status(), ruvia::http_status::ok);
        EXPECT_EQ(response.body(), "empty");
    }
}

TEST(Ruvia, context_request_query_views_survive_multivalue_lookups) {
    auto request = make_request("/?z=first&%61=one+two&z=last&a=three&empty=&=unnamed");
    (void)ruvia::test::with_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
        const auto scalar = context_value.request().query("a");
        const auto& fields = context_value.request().query_fields();
        const auto decoded = fields[1].value();
        const auto z = context_value.request().queries("z");
        const auto a = context_value.request().queries("a");
        EXPECT_TRUE(context_value.request().queries("missing").empty());
        const auto empty = context_value.request().queries("empty");
        const auto unnamed = context_value.request().queries("");
        EXPECT_EQ(scalar.value_or("missing"), "one two");
        EXPECT_EQ(decoded, "one two");
        EXPECT_EQ(fields.size(), std::size_t{6});
        EXPECT_EQ(fields[0].name(), "z");
        EXPECT_EQ(fields[1].name(), "a");
        EXPECT_EQ(z.size(), std::size_t{2});
        EXPECT_EQ(a.size(), std::size_t{2});
        if (z.size() == 2 && a.size() == 2) {
            EXPECT_EQ(z[0], "first");
            EXPECT_EQ(z[1], "last");
            EXPECT_EQ(a[0], "one two");
            EXPECT_EQ(a[1], "three");
        }
        EXPECT_EQ(empty.size(), std::size_t{1});
        EXPECT_EQ(unnamed.size(), std::size_t{1});
        if (!empty.empty() && !unnamed.empty()) {
            EXPECT_TRUE(empty.front().empty());
            EXPECT_EQ(unnamed.front(), "unnamed");
        }
        co_return;
    });
}

TEST(Ruvia, context_request_query_list_uses_first_duplicate_like_single_lookup) {
    auto request = make_request("/?a=1&b=2&a=3");

    (void)ruvia::test::with_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
        // Single-value lookup resolves a duplicate name to its FIRST value.
        EXPECT_EQ(*context_value.request().query("a"), std::string_view("1"));

        // The query field list (used by controller field binding) preserves every
        // decoded occurrence, while its scalar get() agrees with query("a") by
        // taking the first value.
        const auto& list = context_value.request().query_fields();
        EXPECT_EQ(list.size(), std::size_t{3});
        EXPECT_EQ(list[0].name(), std::string_view("a"));
        EXPECT_EQ(list[0].value(), std::string_view("1"));
        EXPECT_EQ(list[1].name(), std::string_view("b"));
        EXPECT_EQ(list[1].value(), std::string_view("2"));
        EXPECT_EQ(list[2].name(), std::string_view("a"));
        EXPECT_EQ(list[2].value(), std::string_view("3"));
        const auto via_list = list.get("a");
        EXPECT_TRUE(via_list.has_value());
        EXPECT_EQ(*via_list, std::string_view("1"));
        EXPECT_EQ(*list.get("b"), std::string_view("2"));

        // queries() still exposes every value in order (getAll semantics).
        const auto all = context_value.request().queries("a");
        EXPECT_EQ(all.size(), std::size_t{2});
        EXPECT_EQ(all[0], std::string_view("1"));
        EXPECT_EQ(all[1], std::string_view("3"));
        co_return;
    });
}

TEST(Ruvia, context_request_scalar_query_matches_decoded_names_in_wire_order) {
    const auto request = make_request("/?a+b=first&plain=raw&%61%20b=second&a%2Bb=plus&%2520=percent&%00=nul&encoded=v+1");
    (void)ruvia::test::with_context(request, [](ruvia::context& context_value) -> ruvia::task<void> {
        const auto query = context_value.request();
        EXPECT_EQ(query.query("plain"), "raw");
        EXPECT_EQ(query.query("a b"), "first");
        EXPECT_EQ(query.unique_query("a b").status_, ruvia::unique_lookup_status::repeated);
        EXPECT_EQ(query.unique_query("a+b").value_, "plus");
        EXPECT_EQ(query.query("%20"), "percent");
        EXPECT_FALSE(query.query(" ").has_value());
        EXPECT_EQ(query.query(std::string_view("\0", 1)), "nul");
        EXPECT_EQ(query.query("encoded"), "v 1");
        EXPECT_EQ(query.query("a b"), "first");
        co_return;
    });
}

TEST(Ruvia, context_request_missing_query_preserves_encoded_and_unnamed_keys) {
    std::string target = "/?";
    for (unsigned i = 0; i < 128; ++i) {
        target.append("a&");
    }
    target.append("a+=first&+b=second&=unnamed");
    const auto request = make_request(target);
    (void)ruvia::test::with_context(request, [](ruvia::context& context_value) -> ruvia::task<void> {
        const auto query = context_value.request();
        EXPECT_FALSE(query.query("away"));
        EXPECT_EQ(query.unique_query("missing").status_, ruvia::unique_lookup_status::absent);
        EXPECT_TRUE(query.queries("away").empty());
        EXPECT_EQ(query.query("a "), "first");
        EXPECT_EQ(query.unique_query(" b").value_, "second");
        EXPECT_EQ(query.query(""), "unnamed");
        const auto values = query.queries("a ");
        EXPECT_TRUE(values.size() == 1 && values.front() == "first");
        EXPECT_EQ(query.queries("a").size(), 128U);
        co_return;
    });
}

TEST(Ruvia, context_request_query_matches_escaped_key_bytes_absent_from_raw_text) {
    const auto request = make_request("/?a=1&%7A=first&%7a=second");
    (void)ruvia::test::with_context(request, [](ruvia::context& context_value) -> ruvia::task<void> {
        const auto values = context_value.request().queries("z");
        EXPECT_TRUE(values.size() == 2 && values[0] == "first" && values[1] == "second");
        co_return;
    });
}

TEST(Ruvia, context_request_encoded_query_duplicates_never_select_a_unique_value) {
    const auto request = make_request("/?&&z&%74ag=first+value&&tag=second%2Bvalue&a=last&");
    (void)ruvia::test::with_context(request, [](ruvia::context& context_value) -> ruvia::task<void> {
        const auto query = context_value.request();
        const auto unique = query.unique_query("tag");
        EXPECT_EQ(unique.status_, ruvia::unique_lookup_status::repeated);
        EXPECT_TRUE(unique.value_.empty());
        const auto first = query.query("tag");
        const auto tags = query.queries("tag");
        EXPECT_EQ(query.unique_query("tag").status_, ruvia::unique_lookup_status::repeated);
        const auto last = query.queries("a");
        EXPECT_EQ(last.size(), 1U);
        if (!last.empty()) {
            EXPECT_EQ(last.front(), "last");
        }
        EXPECT_TRUE(query.queries("missing").empty());
        EXPECT_EQ(first, "first value");
        EXPECT_EQ(tags.size(), 2U);
        if (tags.size() == 2) {
            EXPECT_EQ(tags[0], "first value");
            EXPECT_EQ(tags[1], "second+value");
        }
        co_return;
    });
}

TEST(Ruvia, context_request_keeps_decoded_scalar_and_singleton_views_when_expanding_the_query) {
    for (const std::size_t length : {3U, 96U}) {
        const std::string prefix(length, 'x');
        const auto request = make_request("/?&&a=before+one&&%62=" + prefix + "%2520%2B%00&flag&%61=after%26two&c=last+value&");
        (void)ruvia::test::with_context(request, [&prefix](ruvia::context& context_value) -> ruvia::task<void> {
            const auto query = context_value.request();
            const auto scalar = query.unique_query("b");
            const auto only = query.queries("b");
            EXPECT_EQ(query.unique_query("a").status_, ruvia::unique_lookup_status::repeated);
            EXPECT_EQ(query.query("c"), "last value");
            const auto& fields = query.query_fields();
            const auto repeated = query.queries("a");
            const auto expected = prefix + std::string("%20+\0", 5);
            EXPECT_EQ(scalar.status_, ruvia::unique_lookup_status::found);
            EXPECT_EQ(scalar.value_, expected);
            EXPECT_TRUE(only.size() == 1 && only.front() == expected);
            EXPECT_TRUE(fields.size() == 5 && fields[1].name() == "b" && fields[1].value() == expected);
            EXPECT_TRUE(repeated.size() == 2 && repeated.front() == "before one" && repeated.back() == "after&two");
            co_return;
        });
    }
}

TEST(Ruvia, context_request_reuses_decoded_groups_without_decoding_their_values_twice) {
    const std::string prefix(80, 'x');
    const auto request = make_request("/?left=" + prefix + "%2520&%74ag=first&other=one+two&&tag=%252B&%74%61g=" + prefix + "%2B%00&tag&last=%26");
    (void)ruvia::test::with_context(request, [&prefix](ruvia::context& context_value) -> ruvia::task<void> {
        const auto query = context_value.request();
        const auto left = query.query("left");
        std::string key = "tag";
        const auto tags = query.queries(key);
        key.assign("other");
        EXPECT_TRUE(query.queries("not-here").empty());
        EXPECT_EQ(query.unique_query("tag").status_, ruvia::unique_lookup_status::repeated);
        const auto other = query.queries(key);
        const auto& fields = query.query_fields();
        const auto expected = prefix + std::string("+\0", 2);
        EXPECT_EQ(left, prefix + "%20");
        EXPECT_TRUE(other.size() == 1 && other.front() == "one two");
        EXPECT_TRUE(tags.size() == 4 && tags[0] == "first" && tags[1] == "%2B" && tags[2] == expected && tags[3].empty());
        EXPECT_TRUE(fields.size() == 7 && fields[3].value() == "%2B" && fields[4].value() == expected && fields[6].value() == "&");
        co_return;
    });
}

TEST(Ruvia, context_request_query_groups_survive_interleaved_expansion_and_indexed_scalar_reads) {
    const std::string prefix(80, 'x');
    const auto request = make_request("/?a=plain&%62=" + prefix + "%252B&&z=one+two&%61=%2B&b=%00&y=only&%7A=last");
    (void)ruvia::test::with_context(request, [&prefix](ruvia::context& context_value) -> ruvia::task<void> {
        const auto query = context_value.request();
        const auto scalar = query.query("b");
        const auto a = query.queries("a");
        std::string key = "b";
        const auto b = query.queries(key);
        key.assign("z");
        EXPECT_EQ(query.unique_query("b").status_, ruvia::unique_lookup_status::repeated);
        EXPECT_EQ(query.query("a"), "plain");
        const auto z = query.queries(key);
        EXPECT_TRUE(z.size() == 2 && z.front() == "one two" && z.back() == "last");
        EXPECT_EQ(query.query("z"), "one two");
        EXPECT_EQ(query.unique_query("z").status_, ruvia::unique_lookup_status::repeated);
        EXPECT_EQ(query.unique_query("y").value_, "only");
        EXPECT_EQ(query.unique_query("absent").status_, ruvia::unique_lookup_status::absent);
        const auto& fields = query.query_fields();
        EXPECT_EQ(scalar, prefix + "%2B");
        EXPECT_TRUE(a.size() == 2 && a.front() == "plain" && a.back() == "+");
        EXPECT_TRUE(b.size() == 2 && b.front() == scalar && b.back() == std::string_view("\0", 1));
        EXPECT_TRUE(fields.size() == 7 && fields[1].value() == scalar && fields[3].value() == "+" && fields[4].value() == std::string_view("\0", 1));
        co_return;
    });
}

TEST(Ruvia, context_request_singleton_borrows_the_wire_name_not_the_lookup_argument) {
    const auto request = make_request("/?%61+b=plain&other=one+two&third=%2B");
    (void)ruvia::test::with_context(request, [](ruvia::context& context_value) -> ruvia::task<void> {
        const auto query = context_value.request();
        std::string name = "a b";
        const auto first = query.queries(name);
        name[0] = 'x';
        const auto other = query.query("other");
        const auto again = query.queries("a b");
        EXPECT_TRUE(query.queries(name).empty());
        EXPECT_EQ(query.query("third"), "+");
        EXPECT_EQ(other, "one two");
        EXPECT_TRUE(first.size() == 1 && first.front() == "plain");
        EXPECT_TRUE(again.size() == 1 && again.front() == "plain");
        co_return;
    });
}

TEST(Ruvia, context_request_queries_keep_a_middle_group_when_reading_both_neighbors) {
    const auto request = make_request("/?a=first&%62=one&b=two&c=last");
    (void)ruvia::test::with_context(request, [](ruvia::context& context_value) -> ruvia::task<void> {
        const auto query = context_value.request();
        const auto middle = query.queries("b");
        const auto last = query.queries("c");
        const auto first = query.queries("a");
        const auto again = query.queries("b");
        EXPECT_EQ(query.unique_query("a").value_, "first");
        EXPECT_FALSE(query.query("absent"));
        EXPECT_TRUE(query.queries("absent").empty());
        EXPECT_TRUE(first.size() == 1 && first.front() == "first");
        EXPECT_TRUE(last.size() == 1 && last.front() == "last");
        EXPECT_TRUE(middle.size() == 2 && middle[0] == "one" && middle[1] == "two");
        EXPECT_TRUE(again.size() == 2 && again[0] == "one" && again[1] == "two");
        co_return;
    });
}

TEST(Ruvia, context_request_queries_preserve_sorted_runs_on_both_sides_of_cached_groups) {
    const auto request = make_request("/?a=first&b=left&%62=right&c=one&c=two&d=four&e=last");
    (void)ruvia::test::with_context(request, [](ruvia::context& context_value) -> ruvia::task<void> {
        const auto query = context_value.request();
        const auto d = query.queries("d");
        const auto b = query.queries("b");
        EXPECT_TRUE(query.queries("absent").empty());
        const auto c = query.queries("c");
        EXPECT_EQ(query.query("a"), "first");
        EXPECT_EQ(query.unique_query("c").status_, ruvia::unique_lookup_status::repeated);
        EXPECT_EQ(query.unique_query("e").value_, "last");
        EXPECT_TRUE(query.queries("cc").empty());
        EXPECT_TRUE(c.size() == 2 && c.front() == "one" && c.back() == "two");
        EXPECT_TRUE(b.size() == 2 && b.front() == "left" && b.back() == "right");
        EXPECT_TRUE(d.size() == 1 && d.front() == "four");
        co_return;
    });
}

TEST(Ruvia, context_request_queries_find_interleaved_values_after_a_miss) {
    const auto request = make_request("/?z=first&=unnamed&%7a=last");
    (void)ruvia::test::with_context(request, [](ruvia::context& context_value) -> ruvia::task<void> {
        const auto query = context_value.request();
        EXPECT_TRUE(query.queries("absent").empty());
        const auto values = query.queries("z");
        const auto unnamed = query.queries("");
        EXPECT_TRUE(unnamed.size() == 1 && unnamed.front() == "unnamed");
        EXPECT_TRUE(values.size() == 2 && values[0] == "first" && values[1] == "last");
        co_return;
    });
}

TEST(Ruvia, context_request_queries_use_empty_span_only_for_missing_name) {
    auto request = make_request("/?empty=&flag&value=x");

    (void)ruvia::test::with_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
        const auto empty_value = context_value.request().queries("empty");
        EXPECT_EQ(empty_value.size(), std::size_t{1});
        EXPECT_TRUE(empty_value.front().empty());

        const auto valueless = context_value.request().queries("flag");
        EXPECT_EQ(valueless.size(), std::size_t{1});
        EXPECT_TRUE(valueless.front().empty());

        EXPECT_TRUE(context_value.request().queries("missing").empty());
        co_return;
    });
}

TEST(Ruvia, context_request_negotiate_merges_multiple_accept_field_lines) {
    const auto accepts = [](std::initializer_list<std::string_view> accept_lines, std::string_view media_type) {
        std::vector<http_header_view> headers{};
        headers.reserve(accept_lines.size());
        for (const auto line : accept_lines) {
            headers.emplace_back("Accept", line);
        }
        auto request = make_request("/", headers);
        bool accepted = false;
        (void)ruvia::test::with_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
            accepted = context_value.request().negotiate(ruvia::context_request::negotiable_field::media_type, {media_type}).has_value();
            co_return;
        });
        return accepted;
    };

    // No Accept header -> the client accepts anything.
    EXPECT_TRUE(accepts({}, "text/html"));
    // A present but empty Accept list is distinct from an absent field: it has
    // no matching media range. Empty members remain harmless when another field
    // line supplies an actual range.
    EXPECT_TRUE(!accepts({""}, "text/html"));
    EXPECT_TRUE(accepts({"", "text/html"}, "text/html"));
    // A single line behaves as before.
    EXPECT_TRUE(accepts({"text/html"}, "text/html"));
    EXPECT_TRUE(!accepts({"text/html"}, "application/json"));

    // RFC 9110 5.3: two Accept lines are equivalent to their comma-join. A type
    // offered only on the SECOND line must be accepted -- previously the stored
    // known-header slot held one line and the other was ignored.
    EXPECT_TRUE(accepts({"text/html", "application/json"}, "application/json"));
    EXPECT_TRUE(accepts({"text/html", "application/json"}, "text/html"));
    EXPECT_TRUE(!accepts({"text/html", "application/json"}, "image/png"));

    // A q=0 exclusion whose range is more specific than an accepting range on
    // another line must win, exactly as if joined "text/*, text/html;q=0" -- which
    // a naive per-line OR would get wrong.
    EXPECT_TRUE(!accepts({"text/*", "text/html;q=0"}, "text/html"));
    EXPECT_TRUE(accepts({"text/*", "text/html;q=0"}, "text/plain"));

    // The exclusions match media type defaults as well as explicit parameters.
    EXPECT_FALSE(accepts({"text/*", "text/plain;charset=us-ascii;format=fixed;q=0"}, "text/plain"));
    EXPECT_TRUE(accepts({"text/*", "text/plain;charset=us-ascii;format=fixed;q=0"}, "text/plain;charset=utf-8"));
    EXPECT_TRUE(accepts({"text/plain;format=flowed;delsp=no"}, "text/plain;format=flowed"));
}

TEST(Ruvia, context_request_header_fields_enumerate_every_field_in_order) {
    auto request = make_request("/", {http_header_view{"X-Trace", "a"}, http_header_view{"X-Trace", "b"}, http_header_view{"X-Other", "c"}});

    (void)ruvia::test::with_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
        const auto& headers = context_value.request().header_fields();
        // Enumeration preserves spelling; both lookup surfaces ignore ASCII case.
        EXPECT_EQ(headers.count("x-trace"), std::size_t(2));
        EXPECT_EQ(headers.count("X-Trace"), std::size_t(2));
        EXPECT_EQ(headers[0].name(), std::string_view("X-Trace"));
        EXPECT_EQ(headers[0].value(), std::string_view("a"));
        EXPECT_EQ(headers[1].value(), std::string_view("b"));
        EXPECT_EQ(headers[2].name(), std::string_view("X-Other"));
        // Scalar lookup keeps first-occurrence semantics across the same list.
        EXPECT_EQ(*headers.get("x-trace"), std::string_view("a"));
        // ...while the named lookup still accepts the sent spelling, and both paths
        // agree on first-occurrence-wins for a repeated name.
        EXPECT_EQ(*context_value.request().header("X-Trace"), std::string_view("a"));
        co_return;
    });
}

TEST(Ruvia, context_request_negotiate_encoding_preserves_identity_defaults) {
    EXPECT_EQ(negotiate_encoding({}, {"gzip", "identity"}).value_or("missing"), std::string_view("gzip"));
    EXPECT_EQ(negotiate_encoding({{"Accept-Encoding", ""}}, {"gzip", "identity"}).value_or("missing"), std::string_view("identity"));
    EXPECT_EQ(negotiate_encoding({{"Accept-Encoding", "gzip"}}, {"identity"}).value_or("missing"), std::string_view("identity"));
    EXPECT_EQ(negotiate_encoding({{"Accept-Encoding", "gzip;q=0.5, *;q=0.2"}}, {"gzip", "identity"}).value_or("missing"), std::string_view("identity"));
    EXPECT_EQ(negotiate_encoding({{"Accept-Encoding", "gzip;q=0.5, identity;q=0.1"}}, {"identity", "gzip"}).value_or("missing"), std::string_view("gzip"));
    EXPECT_EQ(negotiate_encoding({{"Accept-Encoding", "gzip;q=0.5"}, {"accept-encoding", "identity;q=0"}}, {"identity", "gzip"}).value_or("missing"), std::string_view("gzip"));
    EXPECT_EQ(negotiate_encoding({{"Accept-Encoding", "*;q=0"}, {"Accept-Encoding", "identity;q=0.7"}}, {"gzip", "identity"}).value_or("missing"), std::string_view("identity"));
    EXPECT_TRUE(!negotiate_encoding({{"Accept-Encoding", "*;q=0"}}, {"identity"}).has_value());
    EXPECT_TRUE(!negotiate_encoding({{"Accept-Encoding", ""}}, {"gzip"}).has_value());
    EXPECT_EQ(negotiate_encoding({{"Accept-Encoding", "extension;q=0.8, identity;q=0.2"}}, {"identity", "extension"}).value_or("missing"), std::string_view("extension"));
    EXPECT_EQ(negotiate_encoding({{"Accept-Encoding", "gzip, identity"}}, {"identity", "gzip"}).value_or("missing"), std::string_view("identity"));
}

TEST(Ruvia, context_request_negotiate_picks_the_client_preferred_media_type) {
    auto request = make_request("/", {http_header_view{"Accept", "text/html;q=0.3, application/json;q=0.9"}});

    (void)ruvia::test::with_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
        // Server order lists html first, but the client prefers json.
        const std::string_view supported[] = {"text/html", "application/json"};
        const auto chosen = context_value.request().negotiate(ruvia::context_request::negotiable_field::media_type, supported);
        EXPECT_TRUE(chosen.has_value());
        EXPECT_EQ(*chosen, std::string_view("application/json"));

        // A first-acceptable-offer check would have taken html; negotiation
        // ranks the offers by the client's weights instead.
        EXPECT_TRUE(context_value.request().negotiate(ruvia::context_request::negotiable_field::media_type, {"text/html"}).has_value());
        co_return;
    });
}

TEST(Ruvia, context_request_negotiate_applies_a_late_media_range_to_only_its_variant) {
    std::vector<http_header_view> headers(9, http_header_view{"Accept", "text/*;q=0.9"});
    headers.emplace_back("aCcEpT", "text/plain;q=0;format=flowed");
    headers.emplace_back("Accept", "application/json;q=0.6");
    auto request = make_request("/", headers);

    (void)ruvia::test::with_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
        constexpr auto field = ruvia::context_request::negotiable_field::media_type;
        const auto request_view = context_value.request();
        EXPECT_EQ(request_view.negotiate(field, {"text/plain;format=flowed", "application/json", "text/plain"}), "text/plain");
        EXPECT_EQ(request_view.negotiate(field, {"text/plain;format=flowed", "application/json"}), "application/json");
        EXPECT_EQ(request_view.negotiate(field, {"text/plain;format=flowed"}), std::nullopt);
        co_return;
    });
}

TEST(Ruvia, context_request_negotiate_applies_the_parameter_limit_per_offer) {
    std::string full = "text/plain";
    for (int i = 0; i < 64; ++i) {
        full.append(";p").append(std::to_string(i)).append("=v");
    }
    const auto excessive = full + ";extra=v";
    auto request = make_request("/", {http_header_view{"Accept", "text/plain;p63=v, */*;q=0.2"}});
    (void)ruvia::test::with_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
        constexpr auto field = ruvia::context_request::negotiable_field::media_type;
        EXPECT_EQ(context_value.request().negotiate(field, {"text/plain;a=b", excessive, full}), full);
        EXPECT_EQ(context_value.request().negotiate(field, {excessive, "text/plain;a=b", full}), full);
        co_return;
    });
}

TEST(Ruvia, context_request_negotiate_ranks_late_offers_after_explicit_exclusions) {
    auto request = make_request("/", {
                                         http_header_view{"Accept-Encoding", "*;q=0.9, br;q=0.4, zstd;q=0.8"},
                                         http_header_view{"Accept-Encoding", "x-gzip;q=0, compress;q=0, identity;q=0"},
                                         http_header_view{"Accept-Language", "en;q=0.9, fr;q=0.7, de;q=0.7"},
                                         http_header_view{"Accept-Language", "en-GB;q=0"},
                                     });
    (void)ruvia::test::with_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
        using field = ruvia::context_request::negotiable_field;
        const auto view = context_value.request();
        EXPECT_EQ(view.negotiate(field::encoding, {"GZIP", "br", "x-compress", "identity", "x-gzip", "compress", "gzip", "BR", "ZSTD"}), "ZSTD");
        EXPECT_EQ(view.negotiate(field::language, {"en-GB", "en-GB-x-local", "it", "nl", "zh", "pl", "sv", "fr-CA", "de-DE"}), "fr-CA");
        EXPECT_EQ(view.negotiate(field::language, {"en-GB", "en-GB-x-local", "it", "nl", "zh", "pl", "sv", "fr-CA", "en-US"}), "en-US");
        co_return;
    });
}

TEST(Ruvia, context_request_negotiate_reports_no_acceptable_representation) {
    auto request = make_request("/", {http_header_view{"Accept", "image/png"}});

    (void)ruvia::test::with_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
        const std::string_view supported[] = {"text/html", "application/json"};
        // nullopt is the 406 signal, which is why this cannot fall back to front().
        EXPECT_TRUE(!context_value.request().negotiate(ruvia::context_request::negotiable_field::media_type, supported).has_value());
        co_return;
    });
}

TEST(Ruvia, context_request_negotiate_without_the_field_takes_server_preference) {
    auto request = make_request("/");

    (void)ruvia::test::with_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
        const std::string_view supported[] = {"application/json", "text/html"};
        const auto chosen = context_value.request().negotiate(ruvia::context_request::negotiable_field::media_type, supported);
        EXPECT_TRUE(chosen.has_value());
        EXPECT_EQ(*chosen, std::string_view("application/json"));
        co_return;
    });
}

TEST(Ruvia, context_request_negotiate_language_uses_subtag_boundaries_and_server_ties) {
    auto request = make_request("/", {http_header_view{"Accept-Language", "de-DE, ES-419;q=1."}});

    (void)ruvia::test::with_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
        constexpr auto field = ruvia::context_request::negotiable_field::language;
        EXPECT_EQ(context_value.request().negotiate(field, {"de-Deva", "de-Latn-DE", "es-419", "de-DE-1996"}), "es-419");
        EXPECT_EQ(context_value.request().negotiate(field, {"de-DE-1996", "es-419"}), "de-DE-1996");
        co_return;
    });
}

TEST(Ruvia, context_request_negotiate_charset_honours_exclusions_through_aliases) {
    auto request = make_request("/", {http_header_view{"Accept-Charset", "*;q=0.8"}, http_header_view{"Accept-Charset", "latin1;q=0, csUTF8;q=0.5"}});

    (void)ruvia::test::with_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
        constexpr auto field = ruvia::context_request::negotiable_field::charset;
        EXPECT_EQ(context_value.request().negotiate(field, {"ISO-8859-1", "UTF-8", "US-ASCII"}), "US-ASCII");
        EXPECT_EQ(context_value.request().negotiate(field, {"ISO-8859-1", "UTF-8"}), "UTF-8");
        EXPECT_FALSE(context_value.request().negotiate(field, {"ISO-8859-1"}).has_value());
        co_return;
    });
}

TEST(Ruvia, context_request_query_decodes_names_and_values_in_wire_order) {
    auto request = make_request("/?%61=one+two&%62=three%20four&%61=five+six&plain=borrowed");

    (void)ruvia::test::with_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
        const auto& fields_value = context_value.request().query_fields();
        EXPECT_EQ(fields_value.size(), std::size_t{4});
        EXPECT_EQ(fields_value[0].name(), std::string_view("a"));
        EXPECT_EQ(fields_value[0].value(), std::string_view("one two"));
        EXPECT_EQ(fields_value[1].name(), std::string_view("b"));
        EXPECT_EQ(fields_value[1].value(), std::string_view("three four"));
        EXPECT_EQ(fields_value[2].name(), std::string_view("a"));
        EXPECT_EQ(fields_value[2].value(), std::string_view("five six"));
        EXPECT_EQ(fields_value[3].value(), std::string_view("borrowed"));

        const auto values = context_value.request().queries("a");
        EXPECT_EQ(values.size(), std::size_t{2});
        if (values.size() == 2) {
            EXPECT_EQ(values[0], std::string_view("one two"));
            EXPECT_EQ(values[1], std::string_view("five six"));
        }
        const auto value = context_value.request().query("a");
        EXPECT_TRUE(value.has_value());
        if (value) {
            EXPECT_EQ(*value, std::string_view("one two"));
        }
        co_return;
    });
}

TEST(Ruvia, context_request_query_preserves_many_decoded_values) {
    static constexpr std::size_t count = 257;
    std::string target{"/?"};
    for (std::size_t i = 0; i < count; ++i) {
        if (i != 0) {
            target += '&';
        }
        target += std::move(std::string("%74ag=v+").append(std::to_string(i)));
    }

    auto request = make_request(target);

    for (const bool enumerate_first : {false, true}) {
        (void)ruvia::test::with_context(request, [enumerate_first](ruvia::context& context_value) -> ruvia::task<void> {
            const auto query = context_value.request();
            if (enumerate_first) {
                (void)query.query_fields();
            }
            const auto values = query.queries("tag");
            EXPECT_TRUE(query.queries("other").empty());
            const auto& fields_value = query.query_fields();
            EXPECT_EQ(fields_value.size(), count);
            EXPECT_EQ(values.size(), count);
            if (fields_value.size() == count && values.size() == count) {
                for (std::size_t i = 0; i < count; ++i) {
                    const auto expected = std::move(std::string("v ").append(std::to_string(i)));
                    EXPECT_EQ(fields_value[i].name(), std::string_view("tag"));
                    EXPECT_EQ(fields_value[i].value(), std::string_view(expected));
                    EXPECT_EQ(values[i], std::string_view(expected));
                }
            }
            co_return;
        });
    }
}

TEST(Ruvia, context_request_queries_preserve_interleaved_wire_order_across_many_names) {
    std::string target = "/?z=start&tag=first&mid=x&%74ag=second";
    for (unsigned i = 0; i < 255; ++i) {
        target.append("&key").append(std::to_string(i)).append("=x");
    }
    target.append("&%74ag=third&tag=last&a=end");
    const auto request = make_request(target);
    (void)ruvia::test::with_context(request, [](ruvia::context& context_value) -> ruvia::task<void> {
        const auto query = context_value.request();
        const auto tags = query.queries("tag");
        const auto first = query.queries("a");
        const auto last = query.queries("z");
        EXPECT_TRUE(query.queries("unknown").empty());
        EXPECT_EQ(tags.size(), 4U);
        if (tags.size() == 4) {
            EXPECT_EQ(tags[0], "first");
            EXPECT_EQ(tags[1], "second");
            EXPECT_EQ(tags[2], "third");
            EXPECT_EQ(tags[3], "last");
        }
        EXPECT_TRUE(first.size() == 1 && first.front() == "end");
        EXPECT_TRUE(last.size() == 1 && last.front() == "start");
        EXPECT_EQ(query.query_fields()[0].name(), "z");
        co_return;
    });
}

TEST(Ruvia, context_session_capability_requires_explicit_middleware_binding) {
    const auto response = ruvia::test::with_context(ruvia::test_request::get("/capabilities"), [&](ruvia::context& context_value) -> ruvia::task<void> {
        bool rejected = false;
        try {
            static_cast<void>(ruvia::session(context_value));
        } catch (const std::logic_error&) {
            rejected = true;
        }
        EXPECT_TRUE(rejected);

        co_return;
    });
    (void)response;
}

// Setting response cookies, including prefixes and signatures.

TEST(Ruvia, context_set_cookie_serializes_all_attributes) {
    auto request = ruvia::test_request::get("/");
    (void)ruvia::test::with_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
        const ruvia::cookie_options host{
            .path_ = "/",
            .same_site_ = ruvia::cookie_same_site::strict,
            .priority_ = ruvia::cookie_priority::high,
            .max_age_ = std::chrono::seconds(3600),
            .prefix_ = ruvia::cookie_prefix::host,
            .http_only_ = ruvia::cookie_attribute_policy::emit,
            .secure_ = ruvia::cookie_attribute_policy::emit,
            .partitioned_ = ruvia::cookie_attribute_policy::emit,
        };
        const std::array cookies{ruvia::set_cookie_options{.name_ = "id", .value_ = "abc", .attributes_ = host}};
        const auto host_response = context_value.text("ok", {.cookies_ = cookies});
        EXPECT_EQ(host_response.header("Set-Cookie"),
            std::string_view("__Host-id=abc; Path=/; Max-Age=3600; HttpOnly; Secure; "
                             "SameSite=Strict; Priority=High; Partitioned"));

        co_return;
    });

    // Case B: __Secure- prefix carrying Domain and a fixed Expires (the well-known
    // instant 1234567890 = Fri 13 Feb 2009 23:31:30 UTC, formatted as a
    // locale-independent IMF-fixdate) plus SameSite=None. Covers the Domain and
    // Expires branches Case A omits.
    const ruvia::cookie_options secure{
        .path_ = "/app",
        .domain_ = "example.com",
        .same_site_ = ruvia::cookie_same_site::none,
        .expires_ = std::chrono::system_clock::time_point(std::chrono::seconds(1234567890)),
        .prefix_ = ruvia::cookie_prefix::secure,
        .secure_ = ruvia::cookie_attribute_policy::emit,
    };
    auto secure_request = ruvia::test_request::get("/");
    (void)ruvia::test::with_context(secure_request, [&](ruvia::context& secure_context) -> ruvia::task<void> {
        const std::array cookies{ruvia::set_cookie_options{.name_ = "sess", .value_ = "xyz", .attributes_ = secure}};
        const auto secure_response = secure_context.text("ok", {.cookies_ = cookies});
        EXPECT_EQ(secure_response.header("Set-Cookie"),
            std::string_view("__Secure-sess=xyz; Path=/app; Domain=example.com; "
                             "Expires=Fri, 13 Feb 2009 23:31:30 GMT; Secure; SameSite=None"));
        co_return;
    });
}

TEST(Ruvia, context_signed_cookie_handles_large_values_in_request_storage) {
    const std::string value(2048, 'v');
    std::string cookie{};
    const auto request = ruvia::test_request::get("/");
    (void)ruvia::test::with_context(request, [&](ruvia::context& context) -> ruvia::task<void> {
        const std::array cookies{ruvia::set_cookie_options{.name_ = "session", .value_ = value, .secret_ = "secret"}};
        bool signed_value = false;
        try {
            const auto response = context.text("ok", {.cookies_ = cookies});
            const auto header = response.header("Set-Cookie").value_or("");
            cookie.assign(header.substr(0, header.find(';')));
            signed_value = true;
        } catch (const std::bad_alloc&) {
        }
        EXPECT_TRUE(signed_value);
        co_return;
    });
    EXPECT_TRUE(!cookie.empty());
    if (cookie.empty()) {
        return;
    }
    const auto read = ruvia::test_request::get("/").set_header("Cookie", cookie);
    (void)ruvia::test::with_context(read, [&](ruvia::context& context) -> ruvia::task<void> {
        std::optional<std::string_view> verified;
        try {
            verified = context.request().signed_cookie({.name_ = "session", .secret_ = "secret"});
        } catch (const std::bad_alloc&) {
        }
        EXPECT_TRUE(verified.has_value());
        if (verified) {
            EXPECT_EQ(*verified, std::string_view(value));
        }
        co_return;
    });
}

TEST(Ruvia, context_signed_cookie_with_prefix_verifies_round_trip) {
    std::string set_cookie{};
    std::string bare{};
    auto write_request = ruvia::test_request::get("/");
    (void)ruvia::test::with_context(write_request, [&](ruvia::context& write_context) -> ruvia::task<void> {
        const ruvia::cookie_options options{
            .path_ = "/",
            .prefix_ = ruvia::cookie_prefix::host,
            .secure_ = ruvia::cookie_attribute_policy::emit,
        };
        const std::array cookies{ruvia::set_cookie_options{.name_ = "session", .value_ = "user-1", .secret_ = "secret", .attributes_ = options}};
        const auto write_response = write_context.text("ok", {.cookies_ = cookies});
        set_cookie = write_response.header("Set-Cookie").value_or(std::string_view{});
        co_return;
    });
    const std::string_view line(set_cookie);
    const auto pair = line.substr(0, line.find(';'));
    EXPECT_TRUE(pair.starts_with("__Host-session="));

    // Present the cookie exactly as a browser sends it back.
    const std::string cookie_field(pair);
    auto read_request = ruvia::test_request::get("/").set_header("Cookie", cookie_field);

    (void)ruvia::test::with_context(read_request, [&](ruvia::context& read_context) -> ruvia::task<void> {
        const auto verified = read_context.request().signed_cookie({.name_ = "__Host-session", .secret_ = "secret"});
        EXPECT_TRUE(verified.has_value());
        EXPECT_EQ(*verified, std::string_view("user-1"));

        co_return;
    });

    // An unprefixed signed cookie keeps verifying under its own name.
    auto bare_write_request = ruvia::test_request::get("/");
    (void)ruvia::test::with_context(bare_write_request, [&](ruvia::context& bare_write_context) -> ruvia::task<void> {
        const std::array cookies{ruvia::set_cookie_options{.name_ = "plain", .value_ = "user-2", .secret_ = "secret"}};
        const auto bare_write_response = bare_write_context.text("ok", {.cookies_ = cookies});
        bare = bare_write_response.header("Set-Cookie").value_or(std::string_view{});
        co_return;
    });
    const std::string_view bare_line(bare);
    const std::string bare_field(bare_line.substr(0, bare_line.find(';')));
    auto bare_request = ruvia::test_request::get("/").set_header("Cookie", bare_field);

    (void)ruvia::test::with_context(bare_request, [&](ruvia::context& bare_context) -> ruvia::task<void> {
        const auto bare_verified = bare_context.request().signed_cookie({.name_ = "plain", .secret_ = "secret"});
        EXPECT_TRUE(bare_verified.has_value());
        EXPECT_EQ(*bare_verified, std::string_view("user-2"));
        co_return;
    });
}

TEST(Ruvia, context_signed_cookie_rejects_a_repeated_name) {
    std::string set_cookie{};
    auto write_request = ruvia::test_request::get("/");
    (void)ruvia::test::with_context(write_request, [&](ruvia::context& write_context) -> ruvia::task<void> {
        const std::array cookies{ruvia::set_cookie_options{.name_ = "session", .value_ = "user-1", .secret_ = "secret"}};
        const auto write_response = write_context.text("ok", {.cookies_ = cookies});
        set_cookie = write_response.header("Set-Cookie").value_or(std::string_view{});
        co_return;
    });
    const std::string_view line(set_cookie);
    const std::string pair(line.substr(0, line.find(';')));

    auto single_request = ruvia::test_request::get("/").set_header("Cookie", pair);
    (void)ruvia::test::with_context(single_request, [&](ruvia::context& context_value) -> ruvia::task<void> {
        EXPECT_EQ(context_value.request().signed_cookie({.name_ = "session", .secret_ = "secret"}), std::optional<std::string_view>("user-1"));
        co_return;
    });

    // Even identical, individually valid occurrences are ambiguous about which
    // one the signature vouches for.
    auto same_field_request = ruvia::test_request::get("/").set_header("Cookie", pair + "; " + pair);
    (void)ruvia::test::with_context(same_field_request, [&](ruvia::context& context_value) -> ruvia::task<void> {
        EXPECT_FALSE(context_value.request().signed_cookie({.name_ = "session", .secret_ = "secret"}).has_value());
        co_return;
    });

    // A first- or last-wins lookup would have verified one of the occurrences.
    auto split_fields_request = ruvia::test_request::get("/").append_header("Cookie", "session=forged").append_header("Cookie", pair);
    (void)ruvia::test::with_context(split_fields_request, [&](ruvia::context& context_value) -> ruvia::task<void> {
        EXPECT_FALSE(context_value.request().signed_cookie({.name_ = "session", .secret_ = "secret"}).has_value());
        co_return;
    });
}

TEST(Ruvia, context_signed_cookie_validates_configuration_on_missing_and_repeated_names) {
    const auto check = [](ruvia::context& context) -> ruvia::task<void> {
        const auto request = context.request();
        EXPECT_FALSE(request.signed_cookie({.name_ = "session", .secret_ = "secret"}));
        EXPECT_THROW((void)request.signed_cookie({.name_ = "session", .secret_ = ""}), std::invalid_argument);
        EXPECT_THROW((void)request.signed_cookie({.name_ = "bad name", .secret_ = "secret"}), std::invalid_argument);
        co_return;
    };
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), check);
    (void)ruvia::test::with_context(ruvia::test_request::get("/").set_header("Cookie", "session=one; session=two"), check);
}

RUVIA_MODEL(context_json_response, RUVIA_REQUIRED_FIELD(number, std::int64_t), RUVIA_REQUIRED_FIELD(boolean, bool), RUVIA_REQUIRED_FIELD(real, double));

using ruvia::test::throws_on;

TEST(Ruvia, context_redirect_sets_verbatim_ascii_location_and_status) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& context) -> ruvia::task<void> {
        const auto response = context.redirect({.location_ = "https://example.com/path?q=1"});
        EXPECT_EQ(response.status(), ruvia::http_status::found);
        EXPECT_EQ(response.header("Location"), std::string_view("https://example.com/path?q=1"));
        co_return;
    });
}

TEST(Ruvia, context_redirect_accepts_only_redirect_statuses) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& context) -> ruvia::task<void> {
        for (const auto status : {ruvia::http_status::moved_permanently, ruvia::http_status::found, ruvia::http_status::see_other, ruvia::http_status::temporary_redirect, ruvia::http_status::permanent_redirect}) {
            EXPECT_EQ(context.redirect({.location_ = "/next", .status_ = status}).status(), status);
        }

        EXPECT_TRUE(throws_on([&] {
            (void)context.redirect({.location_ = "/next", .status_ = ruvia::http_status::ok});
        }));
        EXPECT_TRUE(throws_on([&] {
            (void)context.redirect({.location_ = "/next", .status_ = ruvia::http_status::not_modified});
        }));
        EXPECT_TRUE(throws_on([&] {
            (void)context.redirect({.location_ = "/next", .status_ = ruvia::http_status::not_found});
        }));
        co_return;
    });
}

TEST(Ruvia, context_redirect_percent_encodes_non_ascii_location) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& context) -> ruvia::task<void> {
        // A UTF-8 'é' (0xC3 0xA9) is percent-encoded while the URI structure
        // (scheme, host, path separators) is preserved.
        const auto response = context.redirect({.location_ = std::string_view("https://example.com/caf\xC3\xA9"), .status_ = ruvia::http_status::temporary_redirect});
        EXPECT_EQ(response.status(), ruvia::http_status::temporary_redirect);
        EXPECT_EQ(response.header("Location"), std::string_view("https://example.com/caf%C3%A9"));
        co_return;
    });
}

TEST(Ruvia, context_redirect_percent_encodes_invalid_ascii_uri_bytes) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& context) -> ruvia::task<void> {
        const auto response = context.redirect({.location_ = "/a b/100%off?q=\"x y\"\\z"});
        EXPECT_EQ(response.header("Location"), std::string_view("/a%20b/100%25off?q=%22x%20y%22%5Cz"));
        co_return;
    });
}

TEST(Ruvia, context_redirect_preserves_existing_percent_escapes_when_encoding) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& context) -> ruvia::task<void> {
        // The location mixes already-encoded escapes ("%20", "%2F") with a raw UTF-8
        // 'é' (0xC3 0xA9) that triggers the whole-string encoding pass. The 'é' must
        // become %C3%A9, but the existing escapes must survive intact -- not be
        // double-encoded to "%2520"/"%252F", which would corrupt the target.
        const auto response = context.redirect({.location_ = std::string_view("https://example.com/a%20b/caf\xC3\xA9?x=%2F")});
        EXPECT_EQ(response.header("Location"), std::string_view("https://example.com/a%20b/caf%C3%A9?x=%2F"));

        // A lone or malformed '%' (not followed by two hex digits) is not a valid
        // escape, so it IS percent-encoded to %25 -- the trailing 'é' forces the pass.
        const auto malformed = context.redirect({.location_ = std::string_view("https://example.com/100%off/caf\xC3\xA9")});
        EXPECT_EQ(malformed.header("Location"), std::string_view("https://example.com/100%25off/caf%C3%A9"));
        co_return;
    });
}

TEST(Ruvia, context_redirect_preserves_ipv6_literal_brackets_when_encoding) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& context) -> ruvia::task<void> {
        const auto response = context.redirect({.location_ = std::string_view("https://[2001:db8::1]/caf\xC3\xA9")});
        EXPECT_EQ(response.header("Location"), std::string_view("https://[2001:db8::1]/caf%C3%A9"));
        co_return;
    });
}

TEST(Ruvia, context_redirect_percent_encodes_square_brackets_outside_ip_literal) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& context) -> ruvia::task<void> {
        const auto response = context.redirect({.location_ = "/items[0]?filter=[x]#section[1]"});
        EXPECT_EQ(response.header("Location"), std::string_view("/items%5B0%5D?filter=%5Bx%5D#section%5B1%5D"));

        const auto absolute = context.redirect({.location_ = std::string_view("https://[2001:db8::1]/items[0]?filter=[x]")});
        EXPECT_EQ(absolute.header("Location"), std::string_view("https://[2001:db8::1]/items%5B0%5D?filter=%5Bx%5D"));
        co_return;
    });
}

TEST(Ruvia, context_redirect_preserves_fragment_separator_and_escapes_fragment_hashes) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& context) -> ruvia::task<void> {
        constexpr std::pair<std::string_view, std::string_view> cases[]{
            {"/page#part#nested", "/page#part%23nested"},
            {"/page?x=1#part##nested", "/page?x=1#part%23%23nested"},
            {"https://[::1]/x%20y#part#nested", "https://[::1]/x%20y#part%23nested"},
            {"/目标#片#段", "/%E7%9B%AE%E6%A0%87#%E7%89%87%23%E6%AE%B5"},
            {"#part/nested?x=1", "#part/nested?x=1"},
            {"/page#part%23nested", "/page#part%23nested"},
            {"/page%23part?x=%23#part", "/page%23part?x=%23#part"},
            {"/page#", "/page#"},
        };
        for (const auto& [location, expected] : cases) {
            const auto response = context.redirect({.location_ = location});
            EXPECT_EQ(response.header("Location").value_or(""), expected);
        }
        co_return;
    });
}

TEST(Ruvia, context_redirect_escapes_colons_that_would_read_as_a_scheme) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& context) -> ruvia::task<void> {
        constexpr std::pair<std::string_view, std::string_view> cases[]{
            {"1foo:bar", "1foo%3Abar"},
            {"a b:c/d:e", "a%20b%3Ac/d:e"},
            {"page:1?q=a:b#x:y", "page:1?q=a:b#x:y"},
            {"mailto:user@example.com", "mailto:user@example.com"},
            {"./a:b", "./a:b"},
            {"/a:b", "/a:b"},
            {"?a:b", "?a:b"},
        };
        for (const auto& [location, expected] : cases) {
            const auto response = context.redirect({.location_ = location});
            EXPECT_EQ(response.header("Location").value_or(""), expected);
        }
        co_return;
    });
}

TEST(Ruvia, context_redirect_escapes_at_signs_inside_userinfo) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& context) -> ruvia::task<void> {
        constexpr std::pair<std::string_view, std::string_view> cases[]{
            {"http://user@name@host.example/p@q", "http://user%40name@host.example/p@q"},
            {"//a@b@[::1]/", "//a%40b@[::1]/"},
            {"http://user@host.example/", "http://user@host.example/"},
        };
        for (const auto& [location, expected] : cases) {
            const auto response = context.redirect({.location_ = location});
            EXPECT_EQ(response.header("Location").value_or(""), expected);
        }
        co_return;
    });
}

TEST(Ruvia, context_redirect_rejects_crlf_header_injection) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& context) -> ruvia::task<void> {
        // A CRLF in the location must not split the response: header-value
        // validation rejects it (the location is ASCII, so it takes the verbatim
        // path straight into the validated header setter).
        bool threw = false;
        try {
            (void)context.redirect({.location_ = std::string_view("https://example.com/\r\nX-Injected: y")});
        } catch (const std::exception&) {
            threw = true;
        }
        EXPECT_TRUE(threw);
        co_return;
    });
}

TEST(Ruvia, context_redirect_rejects_crlf_even_when_location_needs_encoding) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& context) -> ruvia::task<void> {
        EXPECT_TRUE(throws_on([&] {
            (void)context.redirect({.location_ = std::string_view("https://example.com/caf\xC3\xA9\r\nX-Injected: y")});
        }));
        co_return;
    });
}

TEST(Ruvia, context_static_text_builders_borrow_static_storage) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& context) -> ruvia::task<void> {
        static constexpr std::string_view page = "<b>html</b>";
        constexpr ruvia::static_text body_text("bo\0dy");
        const auto body_response = context.response_body(body_text);
        const auto text_response = context.text(ruvia::static_text("text"));
        const auto html_response = context.html(ruvia::static_text(page));

        EXPECT_TRUE(body_response.body() == std::string_view("bo\0dy", 5));
        EXPECT_TRUE(body_response.body().data() == body_text.view().data());
        EXPECT_TRUE(text_response.body() == std::string_view("text"));
        EXPECT_EQ(text_response.header("Content-Type"), std::string_view("text/plain; charset=UTF-8"));
        EXPECT_TRUE(html_response.body() == page);
        EXPECT_TRUE(html_response.body().data() == page.data());
        EXPECT_EQ(html_response.header("Content-Type"), std::string_view("text/html; charset=UTF-8"));
        co_return;
    });
}

TEST(Ruvia, context_character_array_builders_copy_until_terminator) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& context) -> ruvia::task<void> {
        char buffer[64] = {};
        const auto written = std::snprintf(buffer, sizeof(buffer), "count=%d", 7);
        EXPECT_TRUE(written > 0);
        const auto text_response = context.text(buffer);
        const auto html_response = context.html(buffer);
        std::string owned_string = "abc";
        const auto body_response = context.response_body(owned_string);
        owned_string[0] = 'Z';
        buffer[0] = 'X';

        EXPECT_EQ(text_response.body(), std::string_view("count=7"));
        EXPECT_TRUE(text_response.body().data() != buffer);
        EXPECT_EQ(html_response.body(), std::string_view("count=7"));
        EXPECT_EQ(body_response.body(), std::string_view("abc"));
        EXPECT_TRUE(body_response.body().data() != owned_string.data());

        const auto literal_response = context.text("literal");
        EXPECT_EQ(literal_response.body(), std::string_view("literal"));
        co_return;
    });
}

TEST(Ruvia, context_rejects_informational_final_status) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& context) -> ruvia::task<void> {
        bool threw = false;
        try {
            (void)context.text("hint", {.status_ = ruvia::http_status::early_hints});
        } catch (const std::invalid_argument&) {
            threw = true;
        }
        EXPECT_TRUE(threw);
        co_return;
    });
}

TEST(Ruvia, context_error_normalizes_non_error_status_before_response_state) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& context) -> ruvia::task<void> {
        const auto ok = context.error_response({.status_ = ruvia::http_status::ok, .code_ = "bad", .message_ = "not an error"});
        EXPECT_EQ(ok.status(), ruvia::http_status::internal_server_error);

        const auto redirect = context.error_response({.status_ = ruvia::http_status::temporary_redirect, .code_ = "bad", .message_ = "not an error"});
        EXPECT_EQ(redirect.status(), ruvia::http_status::internal_server_error);
        co_return;
    });
}

TEST(Ruvia, context_response_metadata_uses_http_response_validation) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& context) -> ruvia::task<void> {
        const std::array connection{http_header_view{"Connection", "close,"}};
        bool threw = false;
        try {
            (void)context.response_body("rejected", {.headers_ = connection});
        } catch (const std::invalid_argument&) {
            threw = true;
        }
        EXPECT_TRUE(threw);
        const auto response = context.response_body("unchanged");
        EXPECT_TRUE(!response.header("Connection").has_value());
        co_return;
    });
}

TEST(Ruvia, context_body_applies_context_headers) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& context) -> ruvia::task<void> {
        const std::array headers{
            http_header_view{"Content-Type", "text/plain"},
            http_header_view{"X-Custom", "v"},
        };
        const auto response = context.response_body("data", {.status_ = ruvia::http_status::ok, .headers_ = headers});
        EXPECT_EQ(response.status(), ruvia::http_status::ok);
        EXPECT_EQ(response.body(), std::string_view("data"));
        EXPECT_EQ(response.header("Content-Type"), std::string_view("text/plain"));
        EXPECT_EQ(response.header("X-Custom"), std::string_view("v"));
        co_return;
    });
}

TEST(Ruvia, context_text_responses_send_nosniff_unless_the_application_set_it) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& context) -> ruvia::task<void> {
        const auto borrowed = context.text("plain");
        EXPECT_EQ(borrowed.header("Content-Type"), std::string_view("text/plain; charset=UTF-8"));
        EXPECT_EQ(borrowed.header("X-Content-Type-Options"), std::string_view("nosniff"));
        const auto owned = context.text(std::string("plain"));
        EXPECT_EQ(owned.header("X-Content-Type-Options"), std::string_view("nosniff"));
        const std::array nosniff{http_header_view{"X-Content-Type-Options", "application-value"}};
        const auto configured = context.text("plain", {.headers_ = nosniff});
        EXPECT_EQ(configured.header("X-Content-Type-Options"), std::string_view("application-value"));
        EXPECT_EQ(configured.header("Content-Type"), std::string_view("text/plain; charset=UTF-8"));
        const std::array csv{http_header_view{"Content-Type", "text/csv"}};
        const auto typed = context.text("a,b", {.headers_ = csv});
        EXPECT_EQ(typed.header("Content-Type"), std::string_view("text/csv"));
        EXPECT_EQ(typed.header("X-Content-Type-Options"), std::string_view("nosniff"));
        co_return;
    });
}

TEST(Ruvia, context_response_header_transactions_preserve_owned_body_storage) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& context) -> ruvia::task<void> {
        ruvia::http_response response;
        response.header("Content-Type", "application/octet-stream");
        response.header("X-Tag", "same", ruvia::http_response_header_mode::append);
        response.body(std::string(4096, 'x'));
        context.respond(std::move(response));
        context.edit_response().header("X-Added", "context");
        context.edit_response().header("X-Tag", "same", ruvia::http_response_header_mode::append);
        EXPECT_EQ(context.response()->body(), std::string(4096, 'x'));
        EXPECT_EQ(context.response()->header("X-Added"), std::string_view("context"));
        EXPECT_EQ(context.response()->headers().size(), std::size_t{4});
        co_return;
    });
}

TEST(Ruvia, context_response_header_transactions_preserve_cookie_policy_and_spilled_headers) {
    const auto delivered = ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& context) -> ruvia::task<void> {
        context.response_overrides().header("Set-Cookie", "session=new; Path=/");
        context.response_overrides().header("Cache-Control", "no-store");
        ruvia::http_response response;
        response.header("Set-Cookie", "session=old; Path=/");
        response.header("Set-Cookie", "other=kept; Path=/", ruvia::http_response_header_mode::append);
        response.header("Content-Type", "application/octet-stream");
        response.header("Cache-Control", "private");
        for (int i = 0; i < 12; ++i) {
            response.header(std::move(std::string("X-Field-").append(std::to_string(i))), "value");
        }
        response.body(std::string(4096, 'x'));
        context.respond(std::move(response));
        const auto& result_value = *context.response();
        EXPECT_EQ(result_value.header("Content-Type"), std::string_view("application/octet-stream"));
        EXPECT_EQ(result_value.header("Cache-Control"), std::string_view("private"));
        EXPECT_EQ(result_value.header("Set-Cookie"), std::string_view("session=old; Path=/"));
        std::size_t cookies = 0;
        for (const auto& header : result_value.headers()) {
            if (header.name() == "Set-Cookie") {
                ++cookies;
            }
        }
        EXPECT_EQ(cookies, std::size_t{2});
        for (int i = 0; i < 12; ++i) {
            EXPECT_EQ(result_value.header(std::move(std::string("X-Field-").append(std::to_string(i)))), std::string_view("value"));
        }
        co_return;
    });
    EXPECT_EQ(delivered.header("Cache-Control"), std::string_view("no-store"));
    EXPECT_EQ(delivered.header("X-Field-11"), std::string_view("value"));
}

// edit_response() edits only the selected response: it needs one, and a
// replacement drops its fields. response_overrides() survives replacement and covers
// error() answers and thrown errors.
TEST(Ruvia, context_edit_response_is_per_response_and_policy_crosses_replacement) {
    const auto delivered = ruvia::test::with_context(ruvia::test_request::get("/"), [](ruvia::context& context) -> ruvia::task<void> {
        bool missing_rejected = false;
        try {
            context.edit_response().header("X-Invalid", "value");
        } catch (const std::logic_error&) {
            missing_rejected = true;
        }
        EXPECT_TRUE(missing_rejected);
        context.response_overrides().header("X-Policy", "kept");
        context.respond(context.response_body("abc"));
        context.edit_response().header("ETag", "\"first\"");
        context.edit_response().set_cookie({.name_ = "edited", .value_ = "first"});
        context.respond(context.text("second"));
        EXPECT_TRUE(!context.response()->header("ETag").has_value());
        EXPECT_TRUE(!context.response()->header("Set-Cookie").has_value());
        co_return;
    });
    EXPECT_EQ(delivered.status(), ruvia::http_status::ok);
    EXPECT_EQ(delivered.body(), std::string_view("second"));
    EXPECT_EQ(delivered.header("X-Policy"), std::string_view("kept"));
    EXPECT_TRUE(!delivered.header("ETag").has_value());
    EXPECT_TRUE(!delivered.header("Set-Cookie").has_value());

    const auto error = ruvia::test::with_context(ruvia::test_request::get("/"), [](ruvia::context& context) -> ruvia::task<void> {
        context.response_overrides().header("X-Policy", "kept");
        context.respond(context.error_response({.status_ = ruvia::http_status::conflict}));
        co_return;
    });
    EXPECT_EQ(error.status(), ruvia::http_status::conflict);
    EXPECT_EQ(error.header("X-Policy"), std::string_view("kept"));

    const auto responded_error = ruvia::test::with_context(ruvia::test_request::get("/"), [](ruvia::context& context) -> ruvia::task<void> {
        context.response_overrides().header("X-Policy", "kept");
        if (!context.committed()) {
            co_await context.respond_error({.status_ = ruvia::http_status::conflict});
        }
        co_return;
    });
    EXPECT_EQ(responded_error.status(), ruvia::http_status::conflict);
    EXPECT_EQ(responded_error.header("X-Policy"), std::string_view("kept"));
}

TEST(Ruvia, context_policy_is_explicit_and_independent_of_response_selection_time) {
    for (const bool after : {false, true}) {
        const auto delivered = ruvia::test::with_context(ruvia::test_request::get("/"), [after](ruvia::context& context) -> ruvia::task<void> {
            if (!after) {
                context.response_overrides().header("X-Policy", "retained");
                context.response_overrides().set_cookie({.name_ = "session", .value_ = "policy"});
            }
            context.respond(context.text("first"));
            if (after) {
                context.response_overrides().header("X-Policy", "retained");
                context.response_overrides().set_cookie({.name_ = "session", .value_ = "policy"});
            }
            context.edit_response().header("X-Discarded", "first-only");
            context.respond(context.error_response({.status_ = ruvia::http_status::conflict}));
            EXPECT_TRUE(!context.response()->header("X-Policy").has_value());
            co_return;
        });
        EXPECT_EQ(delivered.status(), ruvia::http_status::conflict);
        EXPECT_EQ(delivered.header("X-Policy"), std::string_view("retained"));
        EXPECT_TRUE(!delivered.header("X-Discarded").has_value());
        EXPECT_TRUE(delivered.header("Set-Cookie").value_or("").starts_with("session=policy"));
        std::size_t cookies = 0;
        for (const auto& header : delivered.headers()) {
            if (header.name() == "Set-Cookie") {
                ++cookies;
            }
        }
        EXPECT_EQ(cookies, std::size_t{1});
    }
}

// headers_: the first line of a name replaces, later lines of it append in order.
TEST(Ruvia, context_response_options_keep_repeated_header_lines_in_order) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& context) -> ruvia::task<void> {
        const std::array headers{
            http_header_view{"Link", "</style.css>; rel=preload; as=style"},
            http_header_view{"Link", "</app.js>; rel=preload; as=script"},
        };
        for (const bool error_response : {false, true}) {
            const auto response = error_response ? context.error_response({.status_ = ruvia::http_status::conflict}, {.headers_ = headers}) : context.text("linked", {.headers_ = headers});
            std::vector<std::string_view> links;
            for (const auto& header : response.headers()) {
                if (header.name() == std::string_view("Link")) {
                    links.push_back(header.value());
                }
            }
            EXPECT_EQ(links.size(), std::size_t{2});
            if (links.size() != 2) {
                co_return;
            }
            EXPECT_EQ(links[0], std::string_view("</style.css>; rel=preload; as=style"));
            EXPECT_EQ(links[1], std::string_view("</app.js>; rel=preload; as=script"));
        }
        co_return;
    });
}

TEST(Ruvia, response_options_own_interleaved_fields_after_cookie_replacement) {
    auto response = [] {
        const std::string name = "X-Custom";
        const std::string value = "borrowed application value";
        const std::array headers{
            http_header_view{name, value},
            http_header_view{"Set-Cookie", "sid=old; Path=/"},
            http_header_view{"Cache-Control", "no-store"},
            http_header_view{"Vary", "Origin"},
            http_header_view{"X-Empty", ""},
            http_header_view{"set-cookie", "sid=other; Path=/other"},
            http_header_view{"x-CUSTOM", "second"},
            http_header_view{"SET-COOKIE", "sid=new; Path=/"},
            http_header_view{"vary", "X-Region"},
            http_header_view{"X-Last", value},
        };
        return ruvia::make_health_response({.headers_ = headers});
    }();
    const auto& fields = response.headers();
    ASSERT_EQ(fields.size(), 10U);
    EXPECT_EQ(fields.begin()[0].name(), "X-Custom");
    EXPECT_EQ(fields.begin()[0].value(), "borrowed application value");
    EXPECT_EQ(fields.begin()[1].value(), "sid=new; Path=/");
    EXPECT_EQ(fields.begin()[2].value(), "no-store");
    EXPECT_EQ(fields.begin()[3].value(), "Origin");
    EXPECT_EQ(fields.begin()[4].value(), "");
    EXPECT_EQ(fields.begin()[5].value(), "sid=other; Path=/other");
    EXPECT_EQ(fields.begin()[6].value(), "second");
    EXPECT_EQ(fields.begin()[7].value(), "X-Region");
    EXPECT_EQ(fields.begin()[8].value(), "borrowed application value");

    response.header("X-CUSTOM", "updated");
    response.header("Vary", "Accept");
    EXPECT_EQ(fields.size(), 8U);
    EXPECT_EQ(response.header("x-custom"), "updated");
    EXPECT_EQ(response.header("vary"), "Accept");
    EXPECT_EQ(response.header("X-Last"), "borrowed application value");
}

TEST(Ruvia, response_options_reject_repeated_singletons_across_other_fields) {
    const std::array headers{
        http_header_view{"Content-Type", "application/json"},
        http_header_view{"X-Request", "first"},
        http_header_view{"content-TYPE", "text/plain"},
    };
    EXPECT_THROW((void)ruvia::make_health_response({.headers_ = headers}), std::invalid_argument);
}

TEST(Ruvia, context_body_null_gives_empty_body_with_status) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& context) -> ruvia::task<void> {
        const auto response = context.response_body({.status_ = ruvia::http_status::no_content});
        EXPECT_EQ(response.status(), ruvia::http_status::no_content);
        EXPECT_TRUE(response.body().empty());
        co_return;
    });
}

TEST(Ruvia, context_body_byte_span_copies_into_response_storage) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& context) -> ruvia::task<void> {
        const std::byte bytes_value[] = {
            std::byte{0x00},
            std::byte{0x41},
            std::byte{0xff},
        };
        const auto response = context.response_body(std::span<const std::byte>(bytes_value));
        const auto body = response.body();

        EXPECT_EQ(body.size(), std::size(bytes_value));
        EXPECT_EQ(body[0], '\0');
        EXPECT_EQ(body[1], 'A');
        EXPECT_EQ(static_cast<unsigned char>(body[2]), 0xff);
        co_return;
    });
}

TEST(Ruvia, context_json_serializes_response_model_with_json_content_type) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& context) -> ruvia::task<void> {
        context_json_response model;
        model.set<"number">(42);
        model.set<"boolean">(true);
        model.set<"real">(3.5);
        const auto response = context.json(model);
        EXPECT_EQ(response.status(), ruvia::http_status::ok);
        EXPECT_EQ(response.header("Content-Type"), std::string_view("application/json"));
        EXPECT_EQ(response.body(), std::string_view(R"({"number":42,"boolean":true,"real":3.5})"));
        co_return;
    });
}

TEST(Ruvia, context_redirect_rejects_backslash_inside_authority) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& context) -> ruvia::task<void> {
        // Browsers end the host at '\'; "%5C" would send them to evil.example.
        EXPECT_TRUE(throws_on([&] {
            (void)context.redirect({.location_ = "http://good.example\\@evil.example/"});
        }));
        EXPECT_TRUE(throws_on([&] {
            (void)context.redirect({.location_ = "//good.example\\@evil.example/"});
        }));
        // Outside the authority the backslash is encoded, which only narrows it.
        const auto relative = context.redirect({.location_ = "/\\evil.example"});
        EXPECT_EQ(relative.header("Location"), std::string_view("/%5Cevil.example"));
        const auto in_path = context.redirect({.location_ = "https://good.example/a\\b"});
        EXPECT_EQ(in_path.header("Location"), std::string_view("https://good.example/a%5Cb"));
        co_return;
    });
}

TEST(Ruvia, health_responses_apply_response_options) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context&) -> ruvia::task<void> {
        const std::array headers{http_header_view{"X-Trace", "health"}};
        const std::array cookies{ruvia::set_cookie_options{.name_ = "probe", .value_ = "ok"}};

        const auto response = ruvia::make_health_response({.headers_ = headers, .cookies_ = cookies});
        EXPECT_EQ(response.status(), ruvia::http_status::ok);
        EXPECT_EQ(response.header("Content-Type"), std::string_view("application/json"));
        EXPECT_EQ(response.header("X-Trace"), std::string_view("health"));
        EXPECT_TRUE(response.header("Set-Cookie").value_or(std::string_view{}).starts_with("probe=ok;"));
        EXPECT_EQ(response.body(), std::string_view("{\"status\":\"ok\"}"));
        co_return;
    });
}

TEST(Ruvia, readiness_response_defaults_to_ready) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context&) -> ruvia::task<void> {
        const auto response = ruvia::make_readiness_response();
        EXPECT_EQ(response.status(), ruvia::http_status::ok);
        EXPECT_EQ(response.header("Content-Type"), std::string_view("application/json"));
        EXPECT_EQ(response.body(), std::string_view("{\"status\":\"ready\"}"));
        co_return;
    });
}

TEST(Ruvia, readiness_response_owns_its_failure_status) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context&) -> ruvia::task<void> {
        const ruvia::readiness_response_options unavailable{
            .state_ = ruvia::readiness_state::unavailable,
            .unavailable_reason_ = "database is unavailable",
        };
        bool rejected = false;
        try {
            (void)ruvia::make_readiness_response(unavailable, {.status_ = ruvia::http_status::created});
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        EXPECT_TRUE(rejected);

        const auto response = ruvia::make_readiness_response(unavailable);
        EXPECT_EQ(response.status(), ruvia::http_status::service_unavailable);
        EXPECT_EQ(response.header("Content-Type"), std::string_view("application/json"));
        EXPECT_EQ(response.body(), std::string_view("{\"status\":\"not_ready\",\"reason\":\"database is unavailable\"}"));
        co_return;
    });
}

// A builder that decides a field itself rejects that field in its options
// instead of silently dropping one side; the same call without it succeeds.
TEST(Ruvia, response_builders_reject_options_for_fields_they_own) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& context_value) -> ruvia::task<void> {
        const std::array content_type{http_header_view{"Content-Type", "text/plain"}};
        const std::array location{http_header_view{"Location", "/elsewhere"}};
        const std::array trace{http_header_view{"X-Trace", "allowed"}};
        using builder_type = ruvia::http_response (*)(ruvia::context&, ruvia::response_options);
        struct rule final {
            std::string_view name_;
            builder_type build_;
            ruvia::response_options rejected_;
        };
        const std::array rules{
            rule{"error status", [](ruvia::context& c, ruvia::response_options extra) {
            return c.error_response({.status_ = ruvia::http_status::conflict}, extra);
        }, {.status_ = ruvia::http_status::accepted}},
            rule{"error content type", [](ruvia::context& c, ruvia::response_options extra) {
            return c.error_response({.status_ = ruvia::http_status::conflict}, extra);
        }, {.headers_ = content_type}},
            rule{"redirect status", [](ruvia::context& c, ruvia::response_options extra) {
            return c.redirect({.location_ = "/next"}, extra);
        }, {.status_ = ruvia::http_status::see_other}},
            rule{"redirect location", [](ruvia::context& c, ruvia::response_options extra) {
            return c.redirect({.location_ = "/next"}, extra);
        }, {.headers_ = location}},
            rule{"health status", [](ruvia::context&, ruvia::response_options extra) {
            return ruvia::make_health_response(extra);
        }, {.status_ = ruvia::http_status::accepted}},
            rule{"readiness status", [](ruvia::context&, ruvia::response_options extra) {
            return ruvia::make_readiness_response({}, extra);
        }, {.status_ = ruvia::http_status::accepted}},
        };
        for (const auto& item : rules) {
            SCOPED_TRACE(item.name_);
            bool rejected = false;
            try {
                (void)item.build_(context_value, item.rejected_);
            } catch (const std::invalid_argument&) {
                rejected = true;
            }
            EXPECT_TRUE(rejected);
            const auto response = item.build_(context_value, {.headers_ = trace});
            EXPECT_EQ(response.header("X-Trace"), std::string_view("allowed"));
        }
        co_return;
    });
}

TEST(Ruvia, readiness_response_rejects_invalid_state) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context&) -> ruvia::task<void> {
        bool rejected = false;
        try {
            (void)ruvia::make_readiness_response({.state_ = static_cast<ruvia::readiness_state>(std::uint8_t{0xFF})});
        } catch (const std::invalid_argument& exception) {
            rejected = std::string_view(exception.what()) == "readiness state is invalid";
        }
        EXPECT_TRUE(rejected);
        co_return;
    });
}

TEST(Ruvia, default_error_code_mapping) {
    EXPECT_EQ(default_error_code(ruvia::http_status::bad_request), std::string_view("bad_request"));
    EXPECT_EQ(default_error_code(ruvia::http_status::not_found), std::string_view("not_found"));
    EXPECT_EQ(default_error_code(ruvia::http_status::method_not_allowed), std::string_view("method_not_allowed"));
    EXPECT_EQ(default_error_code(ruvia::http_status::content_too_large), std::string_view("content_too_large"));
}

TEST(Ruvia, exception_text_describes_any_exception) {
    EXPECT_TRUE(ruvia::exception_text(nullptr).empty());
    EXPECT_EQ(ruvia::exception_text(std::make_exception_ptr(std::runtime_error("plain failure"))), std::string("plain failure"));
    EXPECT_EQ(ruvia::exception_text(std::make_exception_ptr(42)), std::string("non-standard exception"));

    const std::system_error generic(std::make_error_code(std::errc::timed_out), "upstream");
    EXPECT_EQ(ruvia::exception_text(std::make_exception_ptr(generic)), std::string(generic.what()));

    // A system-category message is the OS text (UTF-8 on Windows, where what()
    // uses the ANSI code page); the context before it is kept.
    const std::system_error system(std::error_code(1, std::system_category()), "bind");
    const auto text = ruvia::exception_text(std::make_exception_ptr(system));
    EXPECT_TRUE(text.starts_with("bind: "));
    EXPECT_TRUE(text.size() > std::string_view("bind: ").size());
}

TEST(Ruvia, http_error_preserves_all_validation_issues_beyond_64) {
    ruvia::validator validator_value;
    constexpr std::size_t issue_count = 80;
    for (std::size_t index = 0; index < issue_count; ++index) {
        validator_value.add(std::move(std::string("field_").append(std::to_string(index))), "invalid", std::move(std::string("msg_").append(std::to_string(index))));
    }
    EXPECT_EQ(validator_value.issues().size(), issue_count);

    const http_error_value error({.status_ = ruvia::http_status::bad_request, .code_ = "validation_failed", .message_ = "request validation failed", .validation_issues_ = validator_value.issues()});
    EXPECT_EQ(error.validation_issues().size(), issue_count);
    EXPECT_EQ(error.view().validation_issues().size(), issue_count);
    if (error.validation_issues().size() == issue_count) {
        EXPECT_EQ(error.validation_issues().front().field(), std::string_view("field_0"));
        EXPECT_EQ(error.validation_issues().back().field(), std::string_view("field_79"));
    }
}

TEST(Ruvia, web_exception_types_are_nothrow_copyable_and_movable) {
    static_assert(std::is_copy_constructible_v<ruvia::http_error_value>);
    static_assert(std::is_nothrow_move_constructible_v<ruvia::http_error_value>);
    static_assert(std::is_copy_assignable_v<ruvia::http_error_value>);
    static_assert(std::is_nothrow_move_assignable_v<ruvia::http_error_value>);

    static_assert(std::is_nothrow_copy_constructible_v<ruvia::http_client_error>);
    static_assert(std::is_nothrow_move_constructible_v<ruvia::http_client_error>);
    static_assert(std::is_nothrow_copy_assignable_v<ruvia::http_client_error>);
    static_assert(std::is_nothrow_move_assignable_v<ruvia::http_client_error>);

    const ruvia::http_error_value empty_error({.status_ = ruvia::http_status::internal_server_error, .message_ = ""});
    EXPECT_EQ(empty_error.status(), ruvia::http_status::internal_server_error);
    EXPECT_TRUE(empty_error.message().empty());

    const ruvia::http_error_value detailed({.status_ = ruvia::http_status::bad_request, .message_ = "invalid input"});
    const ruvia::http_error_value copied(detailed);
    EXPECT_EQ(copied.status(), ruvia::http_status::bad_request);
    EXPECT_EQ(copied.message(), "invalid input");
}

}  // namespace context_request_lookups_tests

namespace final_response_commit_test {

class invalid_final_response_routes final {
    RUVIA_ROUTES_BEGIN(invalid_final_response_routes)
    RUVIA_GET("/server-upgrade-required-without-upgrade", upgrade_required);
    RUVIA_ROUTES_END

    // 426 must name the required protocol in Upgrade (RFC 9110 15.5.22).
    ruvia::task<ruvia::http_response> upgrade_required(ruvia::context& context_value) {
        co_return context_value.text("upgrade", {.status_ = ruvia::http_status::upgrade_required});
    }
};

}  // namespace final_response_commit_test

namespace context_request_lookups_tests {

TEST(Ruvia, server_answers_an_uncommittable_route_response_with_a_closing_error) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::http_server_fixture server;
    asio::ip::tcp::socket client(io);
    client.connect(server.endpoint());
    std::exception_ptr failure;
    std::string response{};
    auto run = [&]() -> ruvia::task<void> {
        asio::steady_timer watchdog(io, std::chrono::seconds(5));
        watchdog.async_wait([&](std::error_code error) {
            if (!error) {
                ruvia::close_socket(client);
            }
        });
        try {
            // Keep-alive request: only the server's close verdict ends the read.
            const std::string request{"GET /server-upgrade-required-without-upgrade HTTP/1.1\r\nHost: localhost\r\n\r\n"};
            const auto sent = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                asio::async_write(client, asio::buffer(request), std::move(handler));
            });
            if (sent.code()) {
                throw std::system_error(sent.code());
            }
            std::array<char, 1024> buffer;
            for (;;) {
                const auto received = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                    client.async_read_some(asio::buffer(buffer), std::move(handler));
                });
                if (received.code() == asio::error::eof) {
                    break;
                }
                if (received.code()) {
                    throw std::system_error(received.code());
                }
                response.append(buffer.data(), received.value());
            }
        } catch (...) {
            failure = std::current_exception();
        }
        static_cast<void>(watchdog.cancel());
        ruvia::close_socket(client);
        attachment.request_stop();
    };
    auto done = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(done).take_value();
    server.finish();
    if (failure) {
        std::rethrow_exception(failure);
    }
    EXPECT_TRUE(response.starts_with("HTTP/1.1 500 "));
    EXPECT_TRUE(response.find("\r\nConnection: close\r\n") != std::string::npos);
}

TEST(Ruvia, context_request_header_fields_work_with_conditional_request_evaluation) {
    auto request = make_request("/", {
                                         http_header_view{"If-None-Match", R"("v1")"},
                                         http_header_view{"If-None-Match", R"("v2")"},
                                         http_header_view{"If-Modified-Since", "Sun, 06 Nov 1994 08:49:37 GMT"},
                                         http_header_view{"Range", "bytes=0-15"},
                                     });
    const auto response = ruvia::test::with_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
        const auto conditional = ruvia::get_http_conditional_headers(context_value.request().header_fields());
        EXPECT_EQ(conditional.if_modified_since_, "Sun, 06 Nov 1994 08:49:37 GMT");
        EXPECT_EQ(conditional.range_, "bytes=0-15");
        EXPECT_FALSE(conditional.has_if_range_);
        const auto etags = ruvia::get_http_etag_preconditions(context_value.request().header_fields(), R"("v2")");
        EXPECT_TRUE(etags.if_none_match_.present_);
        EXPECT_TRUE(etags.if_none_match_.matches());
        EXPECT_FALSE(etags.if_match_.present_);
        context_value.respond(context_value.text(ruvia::static_text("ok")));
        co_return;
    });
    EXPECT_EQ(response.status(), ruvia::http_status::ok);
}

}  // namespace context_request_lookups_tests
