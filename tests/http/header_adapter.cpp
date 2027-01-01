#include <algorithm>
#include <array>
#include <cstddef>
#include <deque>
#include <iterator>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "content_decoding_fixture.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http1_server_response.h"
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
struct header_accessors final {
    name_type name() const;
    value_type value() const;
};
static_assert(!ruvia::http_header_field_range<std::vector<header_accessors<std::string, std::string_view>>> && !ruvia::http_header_field_range<std::vector<header_accessors<std::string_view, std::string>>> && ruvia::http_header_field_range<std::vector<header_accessors<const std::string&, const std::string&>>>);
constexpr auto copy_header = [](int) {
    return ruvia::http_header("X-Test", "value");
};
using copied_range = decltype(std::views::transform(std::array{1}, copy_header));
static_assert(std::ranges::forward_range<const copied_range> && std::ranges::sized_range<const copied_range> && !std::is_constructible_v<ruvia::http_header_range_view, const copied_range&>);

// Forward-only, non-contiguous, by-value range over stable storage.
struct packed_fields final {
    struct const_iterator final {
        using iterator_category = std::forward_iterator_tag;
        using value_type = ruvia::http_header_view;
        using difference_type = std::ptrdiff_t;
        const std::deque<ruvia::http_header>* rows_{};
        std::size_t index_{};
        value_type operator*() const noexcept {
            return {(*rows_)[index_].name(), (*rows_)[index_].value()};
        }
        const_iterator& operator++() noexcept {
            ++index_;
            return *this;
        }
        const_iterator operator++(int) noexcept {
            auto prev = *this;
            ++index_;
            return prev;
        }
        bool operator==(const const_iterator&) const noexcept = default;
    };
    std::deque<ruvia::http_header> rows_;
    std::size_t size() const noexcept {
        return rows_.size();
    }
    const_iterator begin() const noexcept {
        return {&rows_, 0};
    }
    const_iterator end() const noexcept {
        return {&rows_, rows_.size()};
    }
};

static_assert(ruvia::http_header_field_range<packed_fields> && !std::ranges::contiguous_range<packed_fields> && !std::is_constructible_v<ruvia::editable_http_headers, packed_fields&>);
static_assert(ruvia::http_header_field_range<ruvia::http_header_block> && std::ranges::random_access_range<ruvia::http_header_block> && std::is_constructible_v<ruvia::http_header_range_view, const ruvia::http_header_block&>);

constexpr std::array localized_fields{ruvia::http_header_view{"content-language", "fr-CA,\t en-GB"}, ruvia::http_header_view{"content-type", R"(text/plain ; charset="utf-8")"}, ruvia::http_header_view{"content-language", "es-419, zh-Hant-TW"}};

void expect_localized_fields(const ruvia::http_client_response_head& head) {
    std::size_t index = 0;
    for (const auto& f : head.headers()) {
        if (!ruvia::http_ascii_equals_ignore_case(f.name(), "content-language") && !ruvia::http_ascii_equals_ignore_case(f.name(), "content-type")) {
            continue;
        }
        ASSERT_LT(index, localized_fields.size());
        const auto& exp = localized_fields[index++];
        EXPECT_TRUE(ruvia::http_ascii_equals_ignore_case(f.name(), exp.name()) && f.value() == exp.value());
    }
    EXPECT_EQ(index, localized_fields.size());
}

}  // namespace

TEST(RuviaHttpPublicApi, packed_range_view_lookups_null_view_and_editable_transactions) {
    const char* null_ptr = nullptr;
    const ruvia::http_header_view null_view(null_ptr, null_ptr);
    EXPECT_TRUE(null_view.name().empty() && null_view.value().empty());

    packed_fields storage{{{"Vary", "Accept-Encoding, Accept-Language"}, {"Allow", ""}, {"vary", "Origin"}}};
    const ruvia::http_header_range_view view(storage);
    ASSERT_EQ(view.size(), 3U);
    auto cur = view.begin();
    EXPECT_EQ((*cur++).value(), "Accept-Encoding, Accept-Language");
    auto copied = cur;
    EXPECT_TRUE((*cur++).name() == "Allow" && (*copied).name() == "Allow" && (*cur++).value() == "Origin" && cur == view.end() && view[1].name() == "Allow");
    const auto empty = ruvia::find_unique_http_header(view, "ALLOW");
    EXPECT_TRUE(ruvia::find_first_http_header(view, "VARY") == "Accept-Encoding, Accept-Language" && ruvia::find_unique_http_header(view, "VARY").status_ == ruvia::unique_lookup_status::repeated && ruvia::find_unique_http_header(view, "Server").status_ == ruvia::unique_lookup_status::absent && empty.status_ == ruvia::unique_lookup_status::found && empty.value_.empty());

    // Packed non-contiguous range drives CORS preflight shared budget & comma-flood defense.
    const ruvia::http_cors_policy pf_pol({.allowed_origins_ = ruvia::cors_origins{}.any(), .allowed_methods_ = {"GET"}, .allowed_headers_ = ruvia::cors_request_headers::reflect()});
    packed_fields pf{{{"Origin", "https://app.test"}, {"Access-Control-Request-Method", "GET"}, {"Access-Control-Request-Headers", "X-One, X-Two"}, {"access-control-request-headers", "X-Three"}}};
    const auto ok = pf_pol.evaluate_preflight("OPTIONS", pf, 3);
    EXPECT_TRUE(ok && ruvia::find_first_http_header(ok.headers(), "Access-Control-Allow-Headers") == "X-One, X-Two, X-Three" && !pf_pol.evaluate_preflight("OPTIONS", pf, 2));
    packed_fields flood{{{"Origin", "https://app.test"}, {"Access-Control-Request-Method", "GET"}, {"Access-Control-Request-Headers", ", , , X-One"}}};
    EXPECT_TRUE(pf_pol.evaluate_preflight("OPTIONS", flood, 4) && !pf_pol.evaluate_preflight("OPTIONS", flood, 3));
    flood.rows_.back() = {"Access-Control-Request-Headers", std::string(128, ',') + "X-One"};
    EXPECT_FALSE(pf_pol.evaluate_preflight("OPTIONS", flood, 64));

    // Atomic transact rollback across vector, http_response_headers, and http_response.
    const auto verify_rollback = [](auto& owner) {
        EXPECT_THROW(ruvia::editable_http_headers(owner).transact([](ruvia::editable_http_headers d) {
            d.set("X-Keep", "mutated");
            d.append("X-Added", "partial");
            throw std::runtime_error("abort");
        }),
            std::runtime_error);
        EXPECT_TRUE(ruvia::find_first_http_header(owner, "X-Keep") == "original" && !ruvia::find_first_http_header(owner, "X-Added"));
    };
    std::vector<ruvia::http_header> vec{{"X-Keep", "original"}};
    const auto* const orig_ptr = vec[0].value().data();
    verify_rollback(vec);
    EXPECT_EQ(vec[0].value().data(), orig_ptr);
    ruvia::http_response_headers hdrs;
    hdrs.header("X-Keep", "original");
    hdrs.header("X-Drop-1", "a", ruvia::http_response_header_mode::append);
    hdrs.header("X-Drop-2", "b", ruvia::http_response_header_mode::append);
    verify_rollback(hdrs);
    ruvia::editable_http_headers(hdrs).remove_if([](std::string_view n) noexcept {
        return n.size() >= 7 && ruvia::http_ascii_equals_ignore_case(n.substr(0, 7), "x-drop-");
    });
    EXPECT_EQ(hdrs.size(), 1U);
    ruvia::http_response resp;
    resp.header("X-Keep", "original");
    verify_rollback(resp);
}

TEST(RuviaHttpPublicApi, header_lookups_projection_and_self_aliasing_edits) {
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
    EXPECT_TRUE(first == value && first->data() == value.data() && ruvia::find_unique_http_header(head, "VARY").value_ == value && ruvia::find_first_http_header(message{rows}, "vary") == value && ruvia::find_unique_http_header(message{rows}, "VARY").value_ == value);

    const auto edit = [](ruvia::editable_http_headers fields) {
        fields.append("Vary", "Accept-Encoding");
        fields.set("X-Legacy", "a\tb-opaque-\xE9");
        fields.append("vary", "Origin, Accept-Language");
        fields.set("X-Custom-Long-Header-Name-Exceeding-SSO", "first");
        fields.append("x-custom-long-header-name-exceeding-sso", "second");
        fields.set("X-Trace", "last");
        fields.set(fields.headers()[0].name(), fields.headers()[2].value());
        ASSERT_TRUE(fields.headers().size() == 5U && fields.headers()[0].value() == "Origin, Accept-Language" && fields.headers()[1].value() == "a\tb-opaque-\xE9");
        fields.append(fields.headers()[0].name(), fields.headers()[0].value());
        fields.remove(fields.headers()[2].name());  // >SSO self-aliased remove.
        fields.remove(fields.headers()[3].name());
        const auto retained = fields.headers();
        EXPECT_TRUE(retained.size() == 2U && retained[0].name() == "X-Legacy" && retained[1].name() == "X-Trace" && !ruvia::find_first_http_header(retained, "Vary"));
    };
    std::vector<ruvia::http_header> lines;
    ruvia::http_response_headers block;
    edit(lines);
    edit(block);
}

TEST(RuviaHttpPublicApi, response_headers_clone_move_spill_and_transfer_preserve_independence) {
    ruvia::http_response_headers headers, dst;
    headers.content_type(ruvia::http_content_type::application_json);
    for (const auto name : {"X-A", "X-B", "X-C", "X-D", "X-E", "X-F", "X-G", "x-a"}) {
        headers.header(name, {});
    }
    auto copy = headers.clone();
    ruvia::http_response_headers moved(std::move(copy));
    copy.header("Content-Type", "text/custom");
    moved.header("X-H", {}, ruvia::http_response_header_mode::append);
    ruvia::http_response_headers spilled(std::move(moved));
    headers.header("X-B", "changed");
    EXPECT_TRUE(moved.empty() && copy.header("Content-Type") == "text/custom" && spilled.header("Content-Type") == "application/json" && spilled.end() - spilled.begin() == 9 && spilled.begin()[1].name() == "x-a" && spilled.begin()[8].name() == "X-H" && spilled.header("X-B") == "" && !headers.header("X-H"));

    dst.header("Vary", "Accept-Encoding");
    {
        ruvia::http_response_headers src;
        ruvia::editable_http_headers fields(src);
        fields.set("Vary", "Origin");
        fields.append("vary", "Accept-Language");
        fields.append("Set-Cookie", "sid=1; Expires=Wed, 09 Jun 2027 10:18:14 GMT");
        fields.append("Set-Cookie", "theme=light");
        fields.set("X-Legacy", "a\tb-opaque-\xE9");
        ruvia::http_response_headers moved_src(std::move(src));
        fields.set("Vary", "User-Agent");
        EXPECT_EQ(src.header("Vary"), "User-Agent");
        dst.transfer_from(moved_src, ruvia::http_response_header_transfer::apply);
        moved_src.remove_header("Set-Cookie");
    }
    const ruvia::http_header_range_view view(dst);
    ASSERT_EQ(view.size(), 6U);
    EXPECT_TRUE(view[0].value() == "Accept-Encoding" && view[1].value() == "Origin" && view[2].value() == "Accept-Language" && view[3].value() == "sid=1; Expires=Wed, 09 Jun 2027 10:18:14 GMT" && view[4].value() == "theme=light" && ruvia::find_unique_http_header(view, "set-cookie").status_ == ruvia::unique_lookup_status::repeated && dst.header("X-Legacy") == "a\tb-opaque-\xE9");
}

TEST(RuviaHttpPublicApi, http1_wire_preserves_set_cookie_and_list_field_lines_in_order) {
    // RFC 9110 §5.3: Set-Cookie is not a comma-separated list field.
    constexpr std::array<std::string_view, 2> prefs{"theme=dark; Expires=Wed, 09 Jun 2027 10:18:14 GMT", "density=compact"};
    ruvia::http_response resp;
    ruvia::editable_http_headers fields(resp);
    fields.append("Set-Cookie", prefs[0]);
    fields.append("X-Preferences", "display");
    fields.append("set-cookie", prefs[1]);

    const auto wp = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, resp);
    const auto cp = ruvia::plan_http1_request_connection(ruvia::http_protocol_version::http11, {.close_ = false, .keep_alive_ = false});
    ruvia::http_response_head_buffer wire;
    ASSERT_TRUE(ruvia::append_http1_response_head(resp, wire, ruvia::plan_http1_buffered_response_head(wp, cp)).has_value());
    const auto pos0 = wire.view().find("\r\nSet-Cookie: " + std::string(prefs[0]) + "\r\n");
    const auto pos1 = wire.view().find("\r\nSet-Cookie: " + std::string(prefs[1]) + "\r\n");
    EXPECT_TRUE(pos0 != std::string_view::npos && pos1 != std::string_view::npos && pos0 < pos1);

    const auto parsed = ruvia::test::parse_wire("GET", wire.view());
    const auto* recv = parsed.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_NE(recv, nullptr);
    std::vector<std::string_view> parsed_vals;
    for (const auto& f : recv->head().headers()) {
        if (ruvia::http_ascii_equals_ignore_case(f.name(), "Set-Cookie")) {
            parsed_vals.push_back(f.value());
        }
    }
    EXPECT_TRUE(std::ranges::equal(parsed_vals, prefs) && recv->head().header("sEt-CoOkIe") == prefs.front() && recv->head().unique_header("SET-COOKIE").status_ == ruvia::unique_lookup_status::repeated);

    const auto loc = ruvia::test::parse_wire("HEAD", "HTTP/1.1 200 OK\r\nDate: Wed, 21 Oct 2015 07:28:00 GMT\r\nContent-Language: \tfr-CA,\t en-GB \t\r\nContent-Type: text/plain ; charset=\"utf-8\"\r\ncontent-language:\tes-419, zh-Hant-TW\r\n\r\n");
    ASSERT_NE(loc.get_if<ruvia::http1_parsed_client_response_head>(), nullptr);
    expect_localized_fields(loc.get_if<ruvia::http1_parsed_client_response_head>()->head());
}

#if defined(RUVIA_ENABLE_HTTP2)
TEST(RuviaHttpPublicApi, http2_client_preserves_content_language_list_lines_in_wire_order) {
    ruvia::test::output_relay relay;
    auto client = ruvia::http2_connection::client({}), server = ruvia::http2_connection::server({});
    relay.transfer(client, server);
    relay.transfer(server, client);
    const auto req = client.submit_request_head({.method_ = "HEAD", .scheme_ = "https", .authority_ = "example.test", .target_ = "/"});
    ASSERT_TRUE(req.has_value());
    relay.transfer(client, server);
    ruvia::http_response resp;
    resp.header("Content-Language", localized_fields[0].value());
    resp.header("Content-Type", localized_fields[1].value());
    resp.header("content-language", localized_fields[2].value(), ruvia::http_response_header_mode::append);
    ASSERT_TRUE(server.submit_response_head(*req, resp).has_value());
    relay.transfer(server, client);
    const auto ev = client.next_event();
    ASSERT_TRUE(ev && ev->response_head());
    expect_localized_fields(ev->response_head()->head());
}
#endif

TEST(RuviaHttpPublicApi, response_field_origin_survives_projection_ownership_and_compaction) {
    ruvia::response_headers fields;
    fields.forward("Expires", "@");
    fields.append("Set-Cookie", "local=1");
    fields.append(fields.front());
    const ruvia::http_header_range_view view(fields);
    ASSERT_TRUE(view[0].forwarded() && !view[1].forwarded() && view[2].forwarded());
    std::vector<ruvia::http_header> owned(view.begin(), view.end());
    auto copy = fields;
    fields.clear();
    auto moved = std::move(copy);
    moved.erase_if([](ruvia::http_header_view field) noexcept {
        return !field.forwarded();
    });
    ASSERT_EQ(moved.size(), 2U);
    EXPECT_TRUE(moved.front().forwarded() && moved.back().forwarded());
    const ruvia::http_header_range_view projected(owned);
    EXPECT_TRUE(projected[0].forwarded() && !projected[1].forwarded() && projected[2].forwarded());
    const auto forwarded = ruvia::http_header::forward("Expires", "@");
    owned[1] = forwarded;
    owned[0] = std::move(owned[1]);
    EXPECT_TRUE(owned[0].view().forwarded());
    EXPECT_EQ(owned[0], ruvia::http_header("Expires", "@"));
    fields.append("Expires", "@");
    fields.append("Expires", "@");
    EXPECT_EQ(moved.front(), fields.front());
    EXPECT_EQ(moved, fields);
}

TEST(RuviaHttpPublicApi, response_field_rewrites_are_local_generated_and_alias_safe) {
    ruvia::response_headers fields;
    fields.forward("Set-Cookie", "first=1");
    fields.forward("X-Test", "old");
    fields.forward("Set-Cookie", "b=2");
    fields.append("x-test", "replacement");
    fields.forward("Set-Cookie", "third=3; Secure; HttpOnly");
    fields.replace_at(2, fields[2].name(), fields.back().value());
    EXPECT_TRUE(fields[2].value() == "third=3; Secure; HttpOnly" && !fields[2].forwarded());
    fields.replace_at(2, "Set-Cookie", "b=3");
    fields.set(fields[3].name(), fields[3].value());
    ASSERT_EQ(fields.size(), 4U);
    EXPECT_TRUE(fields[1].name() == "x-test" && fields[1].value() == "replacement" && !fields[1].forwarded());
    EXPECT_TRUE(fields[0].forwarded() && fields[0].value() == "first=1" && !fields[2].forwarded() && fields[2].value() == "b=3" && fields[3].forwarded() && fields[3].value() == "third=3; Secure; HttpOnly");
    EXPECT_THROW(fields.replace_at(fields.size(), "X", "invalid"), std::out_of_range);
    fields.set("X-New", fields[0].value());
    fields.erase(fields.front().name());
    ASSERT_EQ(fields.size(), 2U);
    EXPECT_TRUE(fields.front().name() == "x-test" && fields.back().name() == "X-New" && fields.back().value() == "first=1" && !fields.back().forwarded());
}

TEST(RuviaHttpPublicApi, http_field_block_arena_aliasing_lookups_and_compaction) {
    ruvia::http_header_block block, compact, other;
    block.reserve(4, 64);
    block.append_lowercase("X-Custom", "first");
    block.append(ruvia::http_header_view{"Cache-Control", "no-store"});
    block.append("X-Alias", std::string(128, 'a'));
    ASSERT_TRUE(block.size() == 3U && block[0].name() == "x-custom" && block.front().value() == "first" && block.back().name() == "X-Alias");
    for (int i = 0; i < 8; ++i) {
        block.append(block[0].name(), block.back().value());
    }
    EXPECT_TRUE(block.size() == 11U && block.back().name() == "x-custom" && block.back().value() == std::string(128, 'a'));
    block.append_lowercase(block[2].name(), block[2].value());
    const auto storage = block.storage_view();
    block.append_lowercase(block[2].name(), std::string_view(storage.data() + storage.size(), 1));
    EXPECT_TRUE(block.back().name() == "x-alias" && block.back().value() == std::string_view("\0", 1));
    EXPECT_TRUE(block.find("X-CUSTOM") == "first" && block.find_unique("cache-control").status_ == ruvia::unique_lookup_status::found && block.find_unique("x-custom").status_ == ruvia::unique_lookup_status::repeated && block.find_unique("missing").status_ == ruvia::unique_lookup_status::absent);
    EXPECT_EQ(ruvia::http_header_block(block), block);
    const char* const moved_ptr = block[2].value().data();
    const auto moved = std::move(block);
    EXPECT_TRUE(moved[2].value().data() == moved_ptr && block.empty());

    for (const auto& [k, v] : std::array<std::pair<std::string_view, std::string_view>, 6>{{{"drop", "first"}, {"ab", ""}, {"", ""}, {"drop", "middle"}, {"", "cd"}, {"drop", "last"}}}) {
        compact.append(k, v);
    }
    const auto charge = compact.heap_bytes();
    compact.erase_if([](ruvia::http_header_view f) noexcept {
        return f.name() == "drop";
    });
    ASSERT_TRUE(compact.size() == 3U && compact.heap_bytes() == charge && compact.storage_view() == "abcd" && compact.front().name() == "ab" && compact.front().value().empty() && compact[1].name().empty() && compact[1].value().empty() && compact.back().name().empty() && compact.back().value() == "cd");
    for (const auto& [k, v] : std::array<std::pair<std::string_view, std::string_view>, 3>{{{"a", "b"}, {"", ""}, {"", "cd"}}}) {
        other.append(k, v);
    }
    EXPECT_NE(compact, other);
    compact.erase_if([](ruvia::http_header_view f) noexcept {
        return f.name().empty() && f.value().empty();
    });
    compact.append(compact.front().name(), compact.back().value());
    EXPECT_TRUE(compact.size() == 3U && compact.back().name() == "ab" && compact.back().value() == "cd");
}
