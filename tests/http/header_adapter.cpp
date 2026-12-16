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

#include <gtest/gtest.h>

#include "content_decoding_fixture.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_cache.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_cors.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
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

    static_assert(!std::is_constructible_v<ruvia::editable_http_headers, packed_fields&>);
    std::vector<ruvia::http_header> editable_fields;
    editable_fields.reserve(view.size());
    for (const auto field : view) {
        editable_fields.emplace_back(field.name(), field.value());
    }
    editable_fields[1] = ruvia::http_header("X-Unchanged", "payload");
    const auto* const original_editable = editable_fields[1].value().data();
    EXPECT_THROW(ruvia::editable_http_headers(editable_fields).transact([](ruvia::editable_http_headers staged) {
        staged.set("Access-Control-Allow-Origin", "https://partial.test");
        staged.remove("X-Unchanged");
        throw std::runtime_error("abort transaction");
    }),
        std::runtime_error);
    EXPECT_EQ(editable_fields[1].value().data(), original_editable);
    EXPECT_EQ(ruvia::find_first_http_header(editable_fields, "Access-Control-Allow-Origin"), "*");

    ruvia::http_cors_policy_options config;
    config.allowed_origins_.emplace_back("https://app.test");
    config.expose_headers_.emplace_back("X-Trace");
    const ruvia::http_cors_policy policy(config);
    ASSERT_TRUE(policy.rewrite_response_headers("https://app.test", editable_fields));
    EXPECT_EQ(ruvia::find_first_http_header(editable_fields, "Access-Control-Allow-Origin"), "https://app.test");
    EXPECT_EQ(ruvia::find_first_http_header(editable_fields, "Vary"), "Accept-Encoding, Origin");
    EXPECT_EQ(ruvia::find_first_http_header(editable_fields, "Access-Control-Expose-Headers"), "X-Trace");
    const auto unchanged = ruvia::find_first_http_header(editable_fields, "X-Unchanged");
    ASSERT_TRUE(unchanged);
    EXPECT_EQ(*unchanged, "payload");
    EXPECT_FALSE(policy.rewrite_response_headers("https://denied.test", editable_fields));
    EXPECT_FALSE(ruvia::find_first_http_header(editable_fields, "Access-Control-Allow-Origin"));
    EXPECT_EQ(ruvia::find_first_http_header(editable_fields, "X-Unchanged"), "payload");
    EXPECT_EQ(ruvia::find_first_http_header(fields, "X-Unchanged")->data(), original->data());

    ruvia::http_response_headers independent;
    independent.header("Vary", "Accept-Encoding");
    ruvia::merge_http_vary_token(independent, "Origin");
    EXPECT_EQ(independent.header("Vary"), "Accept-Encoding, Origin");
}

TEST(RuviaHttpPublicApi, packed_cache_field_stripping_keeps_unlisted_lines_in_order) {
    std::vector<ruvia::http_header> fields{
        {"Vary", "Origin"},
        {"X-User", "alice"},
        {"ETag", R"("v2")"},
        {"x-user", "bob"},
        {"X-Refresh", "stale"},
        {"Content-Language", "en"},
    };
    const auto control = ruvia::parse_cache_control(R"(private="X-User", no-cache="X-Refresh")");

    ASSERT_TRUE(ruvia::strip_http_cache_private_headers(fields, control));
    EXPECT_FALSE(ruvia::find_first_http_header(fields, "X-User").has_value());
    EXPECT_EQ(ruvia::find_first_http_header(fields, "X-Refresh"), "stale");
    ASSERT_TRUE(ruvia::strip_http_cache_no_cache_headers(fields, control));
    ASSERT_EQ(fields.size(), 3U);
    EXPECT_EQ(fields[0].name(), "Vary");
    EXPECT_EQ(fields[1].value(), R"("v2")");
    EXPECT_EQ(fields[2].name(), "Content-Language");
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
    storage.append("Vary", "Accept-Encoding, Accept-Language");
    storage.append("Allow", "");
    storage.append("vary", "Origin");

    const ruvia::http_header_range_view view(storage);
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

    std::vector<ruvia::http_header> editable;
    editable.reserve(view.size());
    for (const auto field : view) {
        editable.emplace_back(field.name(), field.value());
    }
    const ruvia::editable_http_headers fields(editable);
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
    moved.header("X-H", {}, ruvia::http_response_header_mode::append);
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
    const auto connection_plan = ruvia::plan_http1_request_connection(ruvia::http_protocol_version::http11, {.close_ = false, .keep_alive_ = false});
    ruvia::http_response_head_buffer wire;
    ASSERT_TRUE(ruvia::append_http1_response_head(response, wire, ruvia::plan_http1_buffered_response_head(write_plan, connection_plan)).has_value());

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

#if defined(RUVIA_ENABLE_HTTP2)
TEST(RuviaHttpPublicApi, http2_client_preserves_content_language_list_lines_in_wire_order) {
    ruvia::test::output_relay relay;
    auto client = ruvia::http2_connection::client({});
    auto server = ruvia::http2_connection::server({});
    relay.transfer(client, server);
    relay.transfer(server, client);

    const auto request = client.submit_request_head({.method_ = "HEAD", .scheme_ = "https", .authority_ = "example.test", .target_ = "/"});
    ASSERT_TRUE(request.has_value());
    relay.transfer(client, server);

    ruvia::http_response response;
    response.header("Content-Language", localized_response_fields[0].value());
    response.header("Content-Type", localized_response_fields[1].value());
    response.header("content-language", localized_response_fields[2].value(), ruvia::http_response_header_mode::append);
    const auto submitted = server.submit_response_head(*request, response, ruvia::plan_buffered_http_response_write(ruvia::http_known_method::head, response));
    ASSERT_TRUE(submitted.has_value());
    relay.transfer(server, client);

    const auto event = client.next_event();
    ASSERT_TRUE(event && event->response_head());
    expect_localized_response_fields(event->response_head()->head());
}
#endif

static_assert(ruvia::http_header_field_range<ruvia::http_header_block>);
static_assert(std::ranges::random_access_range<ruvia::http_header_block>);
static_assert(std::is_constructible_v<ruvia::http_header_range_view, const ruvia::http_header_block&>);

TEST(RuviaHttpPublicApi, http_field_block_stores_contiguous_arena_and_handles_aliasing) {
    ruvia::http_header_block block;
    EXPECT_TRUE(block.empty());
    block.reserve(4, 64);
    block.append_lowercase("X-Custom", "first");
    block.append(ruvia::http_header_view{"Cache-Control", "no-store"});
    block.append("X-Alias", std::string(128, 'a'));
    ASSERT_EQ(block.size(), std::size_t{3});
    EXPECT_EQ(block[0].name(), "x-custom");
    EXPECT_EQ(block.front().value(), "first");
    EXPECT_EQ(block.back().name(), "X-Alias");

    // Self-aliased append forcing arena growth keeps valid copied bytes.
    for (int i = 0; i < 8; ++i) {
        block.append(block[0].name(), block.back().value());
    }
    EXPECT_EQ(block.size(), std::size_t{11});
    EXPECT_EQ(block[0].name(), "x-custom");
    EXPECT_EQ(block.back().name(), "x-custom");
    EXPECT_EQ(block.back().value(), std::string(128, 'a'));

    block.append_lowercase(block[2].name(), block[2].value());
    EXPECT_EQ(block.back().name(), "x-alias");
    EXPECT_EQ(block.back().value(), std::string(128, 'a'));
    const auto storage = block.storage_view();
    const std::string_view nul(storage.data() + storage.size(), 1);
    block.append_lowercase(block[2].name(), nul);
    EXPECT_EQ(block.back().value(), std::string_view("\0", 1));

    EXPECT_EQ(block.find("X-CUSTOM"), std::optional<std::string_view>("first"));
    EXPECT_EQ(block.find_unique("cache-control").status_, ruvia::unique_lookup_status::found);
    EXPECT_EQ(block.find_unique("x-custom").status_, ruvia::unique_lookup_status::repeated);
    EXPECT_EQ(block.find_unique("missing").status_, ruvia::unique_lookup_status::absent);

    const auto copied = block;
    EXPECT_EQ(copied, block);
    const char* const moved_ptr = block[2].value().data();
    const auto moved = std::move(block);
    EXPECT_EQ(moved[2].value().data(), moved_ptr);
    EXPECT_TRUE(block.empty());
}

TEST(RuviaHttpPublicApi, http_field_block_compaction_preserves_empty_fields_and_distinct_boundaries) {
    ruvia::http_header_block block;
    block.append("drop", "first");
    block.append("ab", "");
    block.append("", "");
    block.append("drop", "middle");
    block.append("", "cd");
    block.append("drop", "last");
    const auto charge = block.heap_bytes();
    block.erase_if([](ruvia::http_header_view field) noexcept {
        return field.name() == "drop";
    });
    ASSERT_EQ(block.size(), 3U);
    EXPECT_EQ(block.heap_bytes(), charge);
    EXPECT_EQ(block.storage_view(), "abcd");
    EXPECT_EQ(block.front().name(), "ab");
    EXPECT_TRUE(block.front().value().empty());
    EXPECT_TRUE(block[1].name().empty());
    EXPECT_TRUE(block[1].value().empty());
    EXPECT_TRUE(block.back().name().empty());
    EXPECT_EQ(block.back().value(), "cd");

    ruvia::http_header_block other;
    other.append("a", "b");
    other.append("", "");
    other.append("", "cd");
    EXPECT_NE(block, other);
    block.erase_if([](ruvia::http_header_view field) noexcept {
        return field.name().empty() && field.value().empty();
    });
    block.append(block.front().name(), block.back().value());
    ASSERT_EQ(block.size(), 3U);
    EXPECT_EQ(block.back().name(), "ab");
    EXPECT_EQ(block.back().value(), "cd");
}

TEST(RuviaHttpPublicApi, header_view_normalizes_typed_null_pointers_and_editable_headers_transact_atomically) {
    const char* null_name = nullptr;
    const char* null_value = nullptr;
    const ruvia::http_header_view null_view(null_name, null_value);
    EXPECT_TRUE(null_view.name().empty());
    EXPECT_TRUE(null_view.value().empty());

    ruvia::http_response_headers response_headers;
    response_headers.header("X-Keep", "original");
    response_headers.header("X-Drop-1", "a", ruvia::http_response_header_mode::append);
    response_headers.header("X-Drop-2", "b", ruvia::http_response_header_mode::append);
    EXPECT_THROW(
        ruvia::editable_http_headers(response_headers).transact([](ruvia::editable_http_headers draft) {
        draft.set("X-Keep", "mutated");
        draft.append("X-Added", "partial");
        throw std::runtime_error("abort transaction");
    }),
        std::runtime_error);
    EXPECT_EQ(response_headers.header("X-Keep"), std::optional<std::string_view>("original"));
    EXPECT_FALSE(response_headers.header("X-Added").has_value());

    const std::string_view drop_prefix = "x-drop-";
    ruvia::editable_http_headers(response_headers).remove_if([drop_prefix](std::string_view name) noexcept {
        return name.size() >= drop_prefix.size() && ruvia::http_ascii_equals_ignore_case(name.substr(0, drop_prefix.size()), drop_prefix);
    });
    EXPECT_EQ(response_headers.size(), std::size_t{1});
    EXPECT_EQ(response_headers.header("X-Keep"), std::optional<std::string_view>("original"));

    ruvia::http_response response;
    response.header("X-Keep", "before");
    EXPECT_THROW(
        ruvia::editable_http_headers(response).transact([](ruvia::editable_http_headers draft) {
        draft.set("X-Keep", "after");
        throw std::runtime_error("abort response transaction");
    }),
        std::runtime_error);
    EXPECT_EQ(response.header("X-Keep"), std::optional<std::string_view>("before"));
}
