#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <iterator>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "content_decoding_fixture.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_cache.h"
#include "ruvia/http_client_redirect.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_cors.h"
#include "ruvia/http_header.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_body.h"
#include "ruvia/http_response_headers.h"

#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http2_connection.h"
#endif

namespace {

template <typename name_type, typename value_type>
struct header_field_with_accessors final {
    name_type name() const;
    value_type value() const;
};

static_assert(!ruvia::http_header_field_range<std::vector<header_field_with_accessors<std::string, std::string_view>>>);
static_assert(!ruvia::http_header_field_range<std::vector<header_field_with_accessors<std::string_view, std::string>>>);
static_assert(ruvia::http_header_field_range<std::vector<header_field_with_accessors<const std::string&, const std::string&>>>);

constexpr auto copy_header = [](int) {
    return ruvia::http_header("X-Test", "value");
};
using copied_header_range = decltype(std::views::transform(std::array{1}, copy_header));
static_assert(std::ranges::forward_range<const copied_header_range>);
static_assert(std::ranges::sized_range<const copied_header_range>);
static_assert(!std::is_constructible_v<ruvia::http_header_range_view, const copied_header_range&>);

// A forward-only, by-value range over a single text block and offset table.
class packed_fields final {
    struct entry final {
        std::size_t offset_;
        std::size_t name_size_;
        std::size_t value_size_;
    };

public:
    class const_iterator final {
    public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = ruvia::http_header_view;
        using difference_type = std::ptrdiff_t;
        const_iterator() noexcept = default;
        const_iterator(const packed_fields* owner, std::size_t index) noexcept :
            owner_(owner),
            index_(index) {}
        value_type operator*() const noexcept {
            return owner_->at(index_);
        }
        const_iterator& operator++() noexcept {
            ++index_;
            return *this;
        }
        const_iterator operator++(int) noexcept {
            auto previous = *this;
            ++*this;
            return previous;
        }
        bool operator==(const const_iterator&) const noexcept = default;

    private:
        const packed_fields* owner_{};
        std::size_t index_{};
    };

    packed_fields() {
        text_.reserve(4096);
        entries_.reserve(32);
    }
    std::size_t size() const noexcept {
        return entries_.size();
    }
    const_iterator begin() const noexcept {
        return {this, 0};
    }
    const_iterator end() const noexcept {
        return {this, size()};
    }
    ruvia::http_header_view at(std::size_t index) const noexcept {
        const auto& item = entries_[index];
        return {std::string_view(text_).substr(item.offset_, item.name_size_), std::string_view(text_).substr(item.offset_ + item.name_size_, item.value_size_)};
    }
    void append(std::string_view name, std::string_view value) {
        const std::string bytes = std::string(name) + std::string(value);
        entries_.reserve(size() + 1);
        const auto start = text_.size();
        text_.append(bytes);
        entries_.push_back({start, name.size(), value.size()});
    }
    void set(std::string_view name, std::string_view value) {
        append(name, value);
        const auto retained_name = at(size() - 1).name();
        entries_.erase(std::remove_if(entries_.begin(), entries_.end() - 1, [&](const entry& item) noexcept {
            return ruvia::http_ascii_equals_ignore_case(std::string_view(text_).substr(item.offset_, item.name_size_), retained_name);
        }),
            entries_.end() - 1);
    }
    void remove(std::string_view name) noexcept {
        std::erase_if(entries_, [&](const entry& item) noexcept {
            return ruvia::http_ascii_equals_ignore_case(std::string_view(text_).substr(item.offset_, item.name_size_), name);
        });
    }

private:
    std::string text_;
    std::vector<entry> entries_;
};

static_assert(ruvia::http_header_field_range<packed_fields>);
static_assert(!std::ranges::contiguous_range<packed_fields>);

constexpr std::array localized_response_fields{
    ruvia::http_header_view{"content-language", "fr-CA,\t en-GB"},
    ruvia::http_header_view{"content-type", R"(text/plain ; charset="utf-8")"},
    ruvia::http_header_view{"content-language", "es-419, zh-Hant-TW"},
};

void expect_localized_response_fields(const ruvia::http_client_response_head& head) {
    std::size_t index = 0;
    for (const auto& field : head.headers()) {
        if (!ruvia::http_ascii_equals_ignore_case(field.name(), "content-language") && !ruvia::http_ascii_equals_ignore_case(field.name(), "content-type")) {
            continue;
        }
        ASSERT_LT(index, localized_response_fields.size());
        const auto& expected = localized_response_fields[index++];
        EXPECT_TRUE(ruvia::http_ascii_equals_ignore_case(field.name(), expected.name()));
        EXPECT_EQ(field.value(), expected.value());
    }
    EXPECT_EQ(index, localized_response_fields.size());
}

}  // namespace

TEST(RuviaHttpPublicApi, packed_header_range_and_cors_edit_preserve_unrelated_storage) {
    packed_fields fields;
    fields.append("Content-Type", "text/plain");
    fields.append("X-Unchanged", "payload");
    fields.append("Access-Control-Allow-Origin", "*");
    fields.append("Vary", "Accept-Encoding");
    const auto original = ruvia::find_first_http_header(fields, "X-Unchanged");
    ASSERT_TRUE(original);
    const ruvia::http_header_range_view view(fields);
    EXPECT_EQ(view[1].value(), "payload");
    auto cursor = view.begin();
    ++cursor;
    auto copied = cursor;
    ++cursor;
    EXPECT_EQ((*copied).name(), "X-Unchanged");
    EXPECT_EQ((*cursor).name(), "Access-Control-Allow-Origin");

    ruvia::http_cors_policy_options config;
    config.allowed_origins_.emplace_back("https://app.test");
    config.expose_headers_.emplace_back("X-Trace");
    const ruvia::http_cors_policy policy(config);
    ASSERT_TRUE(policy.rewrite_response_headers("https://app.test", fields));
    EXPECT_EQ(ruvia::find_first_http_header(fields, "Access-Control-Allow-Origin"), "https://app.test");
    EXPECT_EQ(ruvia::find_first_http_header(fields, "Vary"), "Accept-Encoding, Origin");
    EXPECT_EQ(ruvia::find_first_http_header(fields, "Access-Control-Expose-Headers"), "X-Trace");
    const auto unchanged = ruvia::find_first_http_header(fields, "X-Unchanged");
    ASSERT_TRUE(unchanged);
    EXPECT_EQ(unchanged->data(), original->data());
    EXPECT_FALSE(policy.rewrite_response_headers("https://denied.test", fields));
    EXPECT_FALSE(ruvia::find_first_http_header(fields, "Access-Control-Allow-Origin"));
    EXPECT_EQ(ruvia::find_first_http_header(fields, "X-Unchanged"), "payload");

    ruvia::http_response_headers independent;
    independent.header("Vary", "Accept-Encoding");
    ruvia::merge_http_vary_token(independent, "Origin");
    EXPECT_EQ(independent.header("Vary"), "Accept-Encoding, Origin");
}

TEST(RuviaHttpPublicApi, preflight_scans_packed_field_lines_with_one_shared_budget) {
    ruvia::http_cors_policy_options config;
    config.allow_any_origin_ = true;
    config.allowed_methods_.emplace_back("GET");
    config.reflect_request_headers_ = true;
    const ruvia::http_cors_policy policy(config);
    packed_fields fields;
    fields.append("Origin", "https://app.test");
    fields.append("Access-Control-Request-Method", "GET");
    fields.append("Access-Control-Request-Headers", "X-One, X-Two");
    fields.append("access-control-request-headers", "X-Three");
    const auto allowed = policy.evaluate_preflight("OPTIONS", fields, 3);
    ASSERT_TRUE(allowed);
    EXPECT_EQ(ruvia::find_first_http_header(allowed.headers(), "Access-Control-Allow-Headers"), "X-One, X-Two, X-Three");
    EXPECT_FALSE(policy.evaluate_preflight("OPTIONS", fields, 2));
    fields.set("Access-Control-Request-Headers", "X-One, *");
    EXPECT_FALSE(policy.evaluate_preflight("OPTIONS", fields));
    fields.set("Access-Control-Request-Headers", "X-One");
    fields.append("Origin", "https://other.test");
    EXPECT_FALSE(policy.evaluate_preflight("OPTIONS", fields));
    fields.set("Origin", "https://app.test");
    fields.append("Access-Control-Request-Method", "GET");
    EXPECT_FALSE(policy.evaluate_preflight("OPTIONS", fields));

    // Empty comma-separated elements count toward max_requested_headers so a
    // comma flood cannot bypass the bound.
    packed_fields empty_items;
    empty_items.append("Origin", "https://app.test");
    empty_items.append("Access-Control-Request-Method", "GET");
    empty_items.append("Access-Control-Request-Headers", ", , , X-One");
    const auto within_budget = policy.evaluate_preflight("OPTIONS", empty_items, 4);
    ASSERT_TRUE(within_budget);
    EXPECT_EQ(ruvia::find_first_http_header(within_budget.headers(), "Access-Control-Allow-Headers"), "X-One");
    EXPECT_FALSE(policy.evaluate_preflight("OPTIONS", empty_items, 3));

    std::string comma_flood(128, ',');
    comma_flood.append("X-One");
    empty_items.set("Access-Control-Request-Headers", comma_flood);
    EXPECT_FALSE(policy.evaluate_preflight("OPTIONS", empty_items, 64));

    empty_items.set("Access-Control-Request-Headers", ", , ,");
    EXPECT_FALSE(policy.evaluate_preflight("OPTIONS", empty_items, 64));
}

TEST(RuviaHttpPublicApi, editable_packed_view_preserves_field_line_order_and_lookup_states) {
    packed_fields storage;
    const ruvia::editable_http_headers fields(storage);
    storage.append("Vary", "Accept-Encoding, Accept-Language");
    storage.append("Allow", "");
    storage.append("vary", "Origin");

    const ruvia::http_header_range_view view(fields);
    auto line = view.begin();
    ASSERT_EQ(view.size(), 3U);
    EXPECT_EQ((*line++).value(), "Accept-Encoding, Accept-Language");
    EXPECT_EQ((*line++).name(), "Allow");
    EXPECT_EQ((*line++).value(), "Origin");
    EXPECT_EQ(line, view.end());
    EXPECT_EQ(ruvia::find_first_http_header(view, "VARY"), "Accept-Encoding, Accept-Language");
    EXPECT_EQ(ruvia::find_unique_http_header(view, "VARY").status_, ruvia::unique_lookup_status::repeated);
    EXPECT_EQ(ruvia::find_unique_http_header(view, "Server").status_, ruvia::unique_lookup_status::absent);
    const auto empty = ruvia::find_unique_http_header(view, "ALLOW");
    ASSERT_EQ(empty.status_, ruvia::unique_lookup_status::found);
    EXPECT_TRUE(empty.value_.empty());

    ruvia::merge_http_vary_token(fields, "User-Agent");
    const auto folded = ruvia::find_unique_http_header(fields, "Vary");
    ASSERT_EQ(folded.status_, ruvia::unique_lookup_status::found);
    EXPECT_EQ(folded.value_, "Accept-Encoding, Accept-Language, Origin, User-Agent");
    EXPECT_EQ(ruvia::find_first_http_header(fields, "Allow"), "");
}

TEST(RuviaHttpPublicApi, header_lookups_use_read_projection_and_borrowed_temporary_projection) {
    struct message final {
        std::span<const ruvia::http_header_view> fields_;

        auto headers() & {
            return std::vector<ruvia::http_header_view>(fields_.begin(), fields_.end());
        }
        auto headers() const& noexcept {
            return fields_;
        }
        auto headers() && noexcept {
            return fields_;
        }
    };
    const std::string value = "Accept-Encoding";
    const std::array rows{ruvia::http_header_view("Vary", value)};
    message head{rows};

    const auto first = ruvia::find_first_http_header(head, "vary");
    ASSERT_EQ(first, value);
    EXPECT_EQ(first->data(), value.data());
    const auto unique = ruvia::find_unique_http_header(head, "VARY");
    ASSERT_EQ(unique.status_, ruvia::unique_lookup_status::found);
    EXPECT_EQ(unique.value_, value);
    EXPECT_EQ(ruvia::find_first_http_header(message{rows}, "vary"), value);
    EXPECT_EQ(ruvia::find_unique_http_header(message{rows}, "VARY").value_, value);
}

TEST(RuviaHttpPublicApi, editable_headers_collapse_and_remove_with_borrowed_field_text) {
    const auto edit = [](ruvia::editable_http_headers fields) {
        fields.append("Vary", "Accept-Encoding");
        fields.set("X-Legacy", "a\tb-opaque-\xE9");
        fields.append("vary", "Origin, Accept-Language");
        fields.set("X-Trace", "last");

        {
            const auto view = fields.headers();
            fields.set(view[0].name(), view[2].value());
        }
        {
            const auto view = fields.headers();
            ASSERT_EQ(view.size(), 3U);
            EXPECT_EQ(view[0].name(), "Vary");
            EXPECT_EQ(view[0].value(), "Origin, Accept-Language");
            EXPECT_EQ(view[1].name(), "X-Legacy");
            EXPECT_EQ(view[1].value(), "a\tb-opaque-\xE9");
            EXPECT_EQ(view[2].name(), "X-Trace");
            EXPECT_EQ(view[2].value(), "last");
            fields.append(view[0].name(), view[0].value());
        }
        {
            const auto view = fields.headers();
            ASSERT_EQ(view.size(), 4U);
            EXPECT_EQ(view[3].value(), "Origin, Accept-Language");
            fields.remove(view[3].name());
        }
        const auto retained = fields.headers();
        ASSERT_EQ(retained.size(), 2U);
        EXPECT_EQ(retained[0].name(), "X-Legacy");
        EXPECT_EQ(retained[1].name(), "X-Trace");
        EXPECT_FALSE(ruvia::find_first_http_header(retained, "Vary"));
    };
    std::vector<ruvia::http_header> lines;
    edit(lines);
    ruvia::http_response_headers block;
    edit(block);
}

TEST(RuviaHttpPublicApi, response_header_clone_and_move_preserve_fields_across_spill) {
    constexpr std::array<std::string_view, 7> names{"X-A", "X-B", "X-C", "X-D", "X-E", "X-F", "X-G"};
    ruvia::http_response_headers headers;
    headers.content_type(ruvia::http_content_type::application_json);
    for (const auto name : names) {
        headers.header(name, {});
    }
    headers.header("x-a", {});
    auto copy = headers.clone();
    ruvia::http_response_headers moved(std::move(copy));
    EXPECT_TRUE(copy.empty());
    copy.header("Content-Type", "text/custom");
    moved.header("X-H", {}, {.mode_ = ruvia::http_response_header_mode::append});
    ruvia::http_response_headers spilled(std::move(moved));
    EXPECT_TRUE(moved.empty());
    EXPECT_EQ(copy.header("Content-Type"), "text/custom");
    EXPECT_EQ(spilled.header("Content-Type"), "application/json");
    ASSERT_EQ(spilled.end() - spilled.begin(), 9);
    EXPECT_EQ(spilled.begin()[1].name(), "x-a");
    EXPECT_EQ(spilled.begin()[8].name(), "X-H");
    for (const auto& field : std::span(spilled.begin() + 1, spilled.end())) {
        EXPECT_TRUE(field.value().empty());
    }
    headers.header("X-B", "changed");
    EXPECT_EQ(spilled.header("X-B"), "");
    EXPECT_FALSE(headers.header("X-H"));
}

TEST(RuviaHttpPublicApi, transferred_header_block_keeps_list_and_cookie_lines_independent) {
    ruvia::http_response_headers destination;
    destination.header("Vary", "Accept-Encoding");
    {
        ruvia::http_response_headers source;
        ruvia::editable_http_headers fields(source);
        fields.set("Vary", "Origin");
        fields.append("vary", "Accept-Language");
        fields.append("Set-Cookie", "sid=1; Expires=Wed, 09 Jun 2027 10:18:14 GMT");
        fields.append("Set-Cookie", "theme=light");
        fields.set("X-Legacy", "a\tb-opaque-\xE9");
        ruvia::http_response_headers moved(std::move(source));
        fields.set("Vary", "User-Agent");
        EXPECT_EQ(source.header("Vary"), "User-Agent");
        destination.transfer_from(moved, ruvia::http_response_header_transfer::apply);
        moved.remove_header("Set-Cookie");
    }

    const ruvia::http_header_range_view view(destination);
    ASSERT_EQ(view.size(), 6U);
    EXPECT_EQ(view[0].value(), "Accept-Encoding");
    EXPECT_EQ(view[1].value(), "Origin");
    EXPECT_EQ(view[2].value(), "Accept-Language");
    EXPECT_EQ(view[3].name(), "Set-Cookie");
    EXPECT_EQ(view[3].value(), "sid=1; Expires=Wed, 09 Jun 2027 10:18:14 GMT");
    EXPECT_EQ(view[4].name(), "Set-Cookie");
    EXPECT_EQ(view[4].value(), "theme=light");
    EXPECT_EQ(ruvia::find_unique_http_header(view, "set-cookie").status_, ruvia::unique_lookup_status::repeated);
    EXPECT_EQ(destination.header("Vary"), "Accept-Encoding");
    EXPECT_EQ(destination.header("X-Legacy"), "a\tb-opaque-\xE9");
}

TEST(RuviaHttpPublicApi, http1_round_trips_separate_set_cookie_lines_in_order) {
    // RFC 9110 §5.3: Set-Cookie is not a comma-separated list field.
    constexpr std::array<std::string_view, 2> preferences{
        "theme=dark; Expires=Wed, 09 Jun 2027 10:18:14 GMT",
        "density=compact",
    };
    ruvia::http_response response;
    ruvia::editable_http_headers fields(response);
    fields.append("Set-Cookie", preferences[0]);
    fields.append("X-Preferences", "display");
    fields.append("set-cookie", preferences[1]);

    const auto write_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    const auto connection_plan = ruvia::plan_http1_request_connection(ruvia::http_protocol_version::http11, false, false);
    ruvia::http_response_head_buffer wire;
    ASSERT_TRUE(std::holds_alternative<std::monostate>(ruvia::append_http1_response_head(response, wire, ruvia::plan_http1_buffered_response_head(write_plan, connection_plan))));

    // Check the serialized field lines independently of the client parser.
    std::vector<std::string_view> wire_values;
    auto remaining = wire.view();
    while (true) {
        const auto end = remaining.find("\r\n");
        ASSERT_NE(end, std::string_view::npos);
        if (end == 0) {
            break;
        }
        const auto line = remaining.substr(0, end);
        const auto colon = line.find(':');
        if (colon != std::string_view::npos && ruvia::http_ascii_equals_ignore_case(line.substr(0, colon), "Set-Cookie")) {
            auto value = line.substr(colon + 1);
            const auto start = value.find_first_not_of(" \t");
            ASSERT_NE(start, std::string_view::npos);
            wire_values.push_back(value.substr(start, value.find_last_not_of(" \t") - start + 1));
        }
        remaining.remove_prefix(end + 2);
    }
    EXPECT_TRUE(std::ranges::equal(wire_values, preferences));

    const auto parsed = ruvia::test::parse_wire("GET", wire.view());
    const auto* received = parsed.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_NE(received, nullptr);
    const auto& head = received->head();
    std::vector<std::string_view> parsed_values;
    for (const auto& field : head.headers()) {
        if (ruvia::http_ascii_equals_ignore_case(field.name(), "Set-Cookie")) {
            parsed_values.push_back(field.value());
        }
    }
    EXPECT_TRUE(std::ranges::equal(parsed_values, preferences));
    EXPECT_EQ(head.header("sEt-CoOkIe"), preferences.front());
    EXPECT_EQ(head.unique_header("SET-COOKIE").status_, ruvia::unique_lookup_status::repeated);
}

TEST(RuviaHttpPublicApi, http1_client_preserves_content_language_list_lines_in_wire_order) {
    const auto parsed = ruvia::test::parse_wire("HEAD",
        "HTTP/1.1 200 OK\r\n"
        "Date: Wed, 21 Oct 2015 07:28:00 GMT\r\n"
        "Content-Language: \tfr-CA,\t en-GB \t\r\n"
        "Content-Type: text/plain ; charset=\"utf-8\"\r\n"
        "content-language:\tes-419, zh-Hant-TW\r\n\r\n");
    const auto* head = parsed.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_NE(head, nullptr);
    expect_localized_response_fields(head->head());
}

TEST(RuviaHttpPublicApi, http1_round_trips_equivalent_content_type_spellings) {
    // RFC 9110 §8.3.1: type, subtype, and charset are case-insensitive, and
    // quoting a token-valued parameter does not change its meaning.
    for (const std::string_view value : {"text/html; charset=utf-8", R"(Text/HTML; Charset="UTF-8")"}) {
        SCOPED_TRACE(value);
        ruvia::http_response response;
        response.body("<p>Hello</p>");
        ruvia::editable_http_headers(response).set("Content-Type", value);

        const auto write_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
        const auto connection_plan = ruvia::plan_http1_request_connection(ruvia::http_protocol_version::http11, false, false);
        ruvia::http_response_head_buffer wire;
        ASSERT_TRUE(std::holds_alternative<std::monostate>(ruvia::append_http1_response_head(response, wire, ruvia::plan_http1_buffered_response_head(write_plan, connection_plan))));
        wire.append(response.body());
        const auto parsed = ruvia::test::parse_wire("GET", wire.view());
        const auto* received = parsed.get_if<ruvia::http1_parsed_client_response_head>();
        ASSERT_NE(received, nullptr);
        const auto content_type = received->head().unique_header("content-type");
        ASSERT_EQ(content_type.status_, ruvia::unique_lookup_status::found);
        EXPECT_EQ(content_type.value_, value);
    }
}

TEST(RuviaHttpPublicApi, http1_relay_keeps_content_location_separate_from_relative_redirect) {
    const auto upstream = ruvia::test::parse_wire("HEAD",
        "HTTP/1.1 303 See Other\r\n"
        "Date: Wed, 21 Oct 2015 07:28:00 GMT\r\n"
        "content-location: receipts/173?format=html\r\n"
        "Location: orders/173?details=price,quantity#summary\r\n\r\n");
    const auto* source = upstream.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_NE(source, nullptr);

    // Relay the metadata for the same request target without resolving either URI.
    ruvia::http_response response;
    response.status(source->head().status());
    ruvia::editable_http_headers headers(response);
    for (const auto& field : source->head().headers()) {
        headers.set(field.name(), field.value());
    }

    const auto write_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::head, response);
    const auto connection_plan = ruvia::plan_http1_request_connection(ruvia::http_protocol_version::http11, false, false);
    ruvia::http_response_head_buffer wire;
    ASSERT_TRUE(std::holds_alternative<std::monostate>(ruvia::append_http1_response_head(response, wire, ruvia::plan_http1_buffered_response_head(write_plan, connection_plan))));
    const auto downstream = ruvia::test::parse_wire("HEAD", wire.view());
    const auto* received = downstream.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_NE(received, nullptr);
    ASSERT_EQ(received->head().status(), ruvia::http_status::see_other);

    const auto content_location = received->head().unique_header("Content-Location");
    EXPECT_EQ(content_location.status_, ruvia::unique_lookup_status::found);
    EXPECT_EQ(content_location.value_, "receipts/173?format=html");
    const auto location = received->head().unique_header("location");
    ASSERT_EQ(location.status_, ruvia::unique_lookup_status::found);
    EXPECT_EQ(location.value_, "orders/173?details=price,quantity#summary");

    // The redirect uses the request URI as its base, not the receipt URI.
    // Its fragment remains in the field but is not sent as part of a request target.
    const auto origin = ruvia::http_origin_view::https({.host_ = "example.test"});
    const auto resolved = ruvia::resolve_http_client_redirect_target(origin, {.current_target_ = "/checkout/submit", .location_ = location.value_});
    const auto* redirect = std::get_if<ruvia::http_client_resolved_redirect>(&resolved);
    ASSERT_NE(redirect, nullptr);
    EXPECT_EQ(redirect->target(), "/checkout/orders/173?details=price,quantity");
}

TEST(RuviaHttpPublicApi, http1_replaces_content_language_without_losing_cache_variant_metadata) {
    ruvia::http_response response;
    response.body("Bonjour / Hello");
    response.header("Date", "Wed, 21 Oct 2015 07:28:00 GMT");
    response.header("Cache-Control", "public, max-age=120");
    response.header("Vary", "Accept-Language");
    ruvia::editable_http_headers headers(response);
    headers.set("Content-Language", "de");
    headers.append("content-language", "it");
    headers.set("CONTENT-LANGUAGE", "fr-CA");
    headers.append("Content-Language", "en-GB, en-US");

    const auto write_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    const auto connection_plan = ruvia::plan_http1_request_connection(ruvia::http_protocol_version::http11, false, false);
    ruvia::http_response_head_buffer wire;
    ASSERT_TRUE(std::holds_alternative<std::monostate>(ruvia::append_http1_response_head(response, wire, ruvia::plan_http1_buffered_response_head(write_plan, connection_plan))));
    wire.append(response.body());
    const auto parsed = ruvia::test::parse_wire("GET", wire.view());
    const auto* received = parsed.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_NE(received, nullptr);
    const auto fields = received->head().headers();

    std::vector<std::string_view> languages;
    for (const auto& field : fields) {
        if (ruvia::http_ascii_equals_ignore_case(field.name(), "Content-Language")) {
            languages.push_back(field.value());
        }
    }
    EXPECT_EQ(languages, (std::vector<std::string_view>{"fr-CA", "en-GB, en-US"}));
    const auto cache_control = ruvia::parse_cache_control(fields);
    EXPECT_TRUE(cache_control.is_public());
    EXPECT_EQ(cache_control.max_age(), 120U);

    const auto vary = ruvia::parse_http_vary(fields);
    const std::array original{
        ruvia::http_header_view{"Accept-Language", "fr-CA"},
        ruvia::http_header_view{"Accept-Language", "en-GB;q=0.8"},
    };
    const std::array equivalent{ruvia::http_header_view{"Accept-Language", "fr-CA,en-GB;q=0.8"}};
    const std::array different{ruvia::http_header_view{"Accept-Language", "fr-CA,en-GB;q=0.5"}};
    const auto key = ruvia::format_http_vary_cache_key(vary, original);
    ASSERT_TRUE(key.has_value());
    EXPECT_TRUE(ruvia::http_vary_requests_match(vary, original, equivalent));
    EXPECT_EQ(key, ruvia::format_http_vary_cache_key(vary, equivalent));
    EXPECT_FALSE(ruvia::http_vary_requests_match(vary, original, different));
    EXPECT_NE(key, ruvia::format_http_vary_cache_key(vary, different));
}

#if defined(RUVIA_ENABLE_HTTP2)
TEST(RuviaHttpPublicApi, http2_client_preserves_content_language_list_lines_in_wire_order) {
    ruvia::test::output_relay relay;
    auto client = ruvia::http2_connection::client({});
    auto server = ruvia::http2_connection::server({});
    relay.transfer(client, server);
    relay.transfer(server, client);

    const auto request = client.submit_request_head({.method_ = "HEAD", .scheme_ = "https", .authority_ = "example.test", .target_ = "/"});
    const auto* stream_id = std::get_if<ruvia::http_stream_id>(&request);
    ASSERT_NE(stream_id, nullptr);
    relay.transfer(client, server);

    ruvia::http_response response;
    response.header("Content-Language", localized_response_fields[0].value());
    response.header("Content-Type", localized_response_fields[1].value());
    response.header("content-language", localized_response_fields[2].value(), {.mode_ = ruvia::http_response_header_mode::append});
    const auto submitted = server.submit_response_head(*stream_id, response, ruvia::plan_buffered_http_response_write(ruvia::http_known_method::head, response));
    ASSERT_TRUE(std::holds_alternative<ruvia::http_buffered_response_write_plan>(submitted));
    relay.transfer(server, client);

    const auto event = client.next_event();
    ASSERT_TRUE(event && event->response_head());
    expect_localized_response_fields(event->response_head()->head());
}
#endif
