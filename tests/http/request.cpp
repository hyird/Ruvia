#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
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
#include <vector>

#include <gtest/gtest.h>

#include "content_decoding_fixture.h"
#include "request_fixture.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http1_chunked_body.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_cache.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_date.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_representation.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "ruvia/http_target_origin.h"
#include "ruvia/http_uri.h"

namespace {

using namespace ruvia;
using ruvia::test::parse_http1_request_message;

// Compile-time borrow guards, method bits, and civil date invariants.
template <typename method_type, typename target_type, typename body_type>
concept make_parsed_request_accepts = requires(method_type&& method, target_type&& target, body_type&& body) { make_http_request(std::forward<method_type>(method), std::forward<target_type>(target), std::span<const http_header_view>{}, std::forward<body_type>(body)); };

template <typename req_type>
concept req_rvalue_borrows_any = requires(const req_type req) { std::move(req).body(); } || requires(const req_type req) { std::move(req).method(); } || requires(const req_type req) { std::move(req).target(); } || requires(const req_type req) { std::move(req).scheme(); } || requires(const req_type req) { std::move(req).authority(); } || requires(const req_type req) { std::move(req).protocol(); } || requires(const req_type req) { std::move(req).path(); } || requires(const req_type req) { std::move(req).raw_query(); } || requires(const req_type req) { std::move(req).header("host"); } || requires(const req_type req) { std::move(req).unique_header("host"); } || requires(const req_type req) { std::move(req).last_raw_query_value("a"); } || requires(const req_type req) { std::move(req).cookie("sid"); };

template <typename origin_type>
concept origin_rvalue_borrows_any = requires(const origin_type origin) { std::move(origin).host(); } || requires(const origin_type origin) { std::move(origin).address(); };

static_assert(make_parsed_request_accepts<const std::string&, const std::string&, const std::vector<std::byte>&>);
static_assert(!make_parsed_request_accepts<std::string, const std::string&, const std::vector<std::byte>&>);
static_assert(!make_parsed_request_accepts<const std::string&, std::string, const std::vector<std::byte>&>);
static_assert(!make_parsed_request_accepts<const std::string&, const std::string&, std::vector<std::byte>>);
static_assert(!make_parsed_request_accepts<const std::string&, const std::string&, std::array<std::byte, 1>>);
static_assert(requires(const http_request& req) { req.body(); } && !req_rvalue_borrows_any<http_request>);
static_assert(requires(const http_target_origin& origin) { origin.host(); origin.address(); } && !origin_rvalue_borrows_any<http_target_origin>);
static_assert(std::is_constructible_v<http_quoted_string_cursor, const std::string&> && std::is_constructible_v<http_quoted_string_cursor, std::string_view> && !std::is_constructible_v<http_quoted_string_cursor, std::string>);
static_assert(http_known_method_bit(http_known_method::unknown) == 0U && http_known_method_bit(static_cast<http_known_method>(255)) == 0U);
static_assert(civil_date_wire_size == 10 && try_parse_civil_date("2024-02-29") == std::chrono::year_month_day{std::chrono::year{2024}, std::chrono::month{2}, std::chrono::day{29}} && !try_parse_civil_date("2023-02-29").has_value());

http_header_block make_block(std::initializer_list<http_header_view> fields) {
    http_header_block block;
    for (const auto& f : fields) {
        block.append(f.name(), f.value());
    }
    return block;
}

http_request_trailer_status append_received_http1(http_request_trailers& trailers, std::string_view wire) {
    http1_chunked_body_decoder decoder;
    const auto decoded = decoder.decode(wire);
    const bool complete = decoded.holds<http1_chunk_decode_complete>();
    EXPECT_TRUE(complete);
    return complete ? trailers.append_received(decoder.extract_trailers()) : http_request_trailer_status::invalid_field;
}

bool rejects_response_trailers(std::span<const http_header_view> fields) {
    try {
        (void)validate_http_response_trailers(fields);
        return false;
    } catch (const std::invalid_argument&) {
        return true;
    }
}

struct target_origin_snapshot final {
    http_target_origin_action action_{};
    http_target_host_kind host_kind_{};
    std::string host_{};
    std::vector<std::uint8_t> address_{};
};

target_origin_snapshot decide_origin(std::string_view method, std::string_view target, std::string_view host, http_target_origin_connection connection) {
    const std::array headers{http_header_view("Host", host)};
    const auto request = ruvia::test::unwrap_request(make_http_request(method, target, headers));
    const auto origin = plan_http_target_origin(request, connection);
    const auto addr = origin.address();
    return {origin.action(), origin.host_kind(), std::string(origin.host()), std::vector<std::uint8_t>(addr.begin(), addr.end())};
}

std::string media_type_with_parameters(int count, std::string_view val = "\"a;b\"") {
    std::string value = "text/plain";
    for (int i = 0; i < count; ++i) {
        value.append(";p").append(std::to_string(i)).append("=").append(val);
    }
    return value;
}

int media_quality(std::initializer_list<std::string_view> lines, std::string_view offered) {
    http_accept_match match;
    for (const auto line : lines) {
        match.update_media_type(line, offered);
    }
    return match.quality();
}

int token_quality(std::initializer_list<std::string_view> lines, std::string_view offered, http_accept_token_match_mode mode) {
    http_accept_match match;
    for (const auto line : lines) {
        match.update_token(line, offered, mode);
    }
    return match.quality();
}

int wire_media_quality(const http_request& req, std::string_view offered) {
    http_accept_match match;
    for (const auto& h : req.headers()) {
        if (http_ascii_equals_ignore_case(h.name(), "Accept")) {
            match.update_media_type(h.value(), offered);
        }
    }
    return match.quality();
}

int wire_token_quality(const http_request& req, std::string_view header_name, std::string_view offered, http_accept_token_match_mode mode) {
    http_accept_match match;
    for (const auto& h : req.headers()) {
        if (http_ascii_equals_ignore_case(h.name(), header_name)) {
            match.update_token(h.value(), offered, mode);
        }
    }
    return match.quality();
}

std::vector<std::string_view> collect_comma_items(std::string_view input, std::size_t stop_at = 0) {
    std::vector<std::string_view> out;
    http_visit_comma_separated_quoted_field_items(input, [&](std::string_view item) {
        out.push_back(item);
        return stop_at == 0 || out.size() != stop_at;
    });
    return out;
}

std::vector<std::pair<std::string_view, std::string_view>> collect_semicolon_params(std::string_view input, std::size_t stop_at = 0) {
    std::vector<std::pair<std::string_view, std::string_view>> out;
    http_visit_semicolon_parameters_quoted_field(input, [&](std::string_view n, std::string_view v) {
        out.emplace_back(n, v);
        return stop_at == 0 || out.size() != stop_at;
    });
    return out;
}

std::string format_date(std::time_t time) {
    const auto out = format_http_date(time).value();
    return std::string(out.data(), out.size());
}

}  // namespace

// --- Trailers ---

TEST(Ruvia, request_trailers_append_received_atomic_order_and_zero_copy) {
    http_request_trailers trailers;
    EXPECT_EQ(trailers.append("X-First", "1"), http_request_trailer_status::accepted);
    EXPECT_EQ(trailers.append("Content-Length", "3"), http_request_trailer_status::forbidden_field);

    // RFC 9112 §7.1.2: recipients may discard received forbidden trailers without failing the section.
    EXPECT_EQ(append_received_http1(trailers, "0\r\nX-Second: 2\r\nContent-Length: 3\r\nCache-Control: no-cache\r\n\r\n"), http_request_trailer_status::accepted);
    EXPECT_EQ(trailers.append_received(make_block({{"x-third", "3"}, {"content-length", "3"}})), http_request_trailer_status::accepted);
    EXPECT_TRUE(trailers.fields().size() == 3U && trailers.field("X-Second") == "2" && trailers.field("X-Third") == "3" && !trailers.field("Content-Length") && !trailers.field("Cache-Control"));

    // Invalid wire names (even discarded ones) and invalid values roll back both source and target.
    for (const auto name : {":path", "content-Length"}) {
        auto invalid = make_block({{"x-fourth", "4"}, {name, "3"}});
        EXPECT_EQ(trailers.append_received(std::move(invalid)), http_request_trailer_status::invalid_field);
        EXPECT_TRUE(invalid.size() == 2U && invalid[0].value() == "4" && trailers.fields().size() == 3U);
    }
    EXPECT_EQ(trailers.append_received(make_block({{"x-extra", "bad\r\nvalue"}})), http_request_trailer_status::invalid_field);
    const std::string oversized_val(max_http_header_bytes, 'x');
    EXPECT_EQ(trailers.append_received(make_block({{"x-fill", "v"}, {"x-oversize", oversized_val}})), http_request_trailer_status::section_too_large);
    EXPECT_EQ(trailers.fields().size(), 3U);
    // Exact remaining normalized budget proves failed sections rolled back completely.
    EXPECT_EQ(trailers.append("X-Last", std::string(max_http_header_bytes - 67, 'z')), http_request_trailer_status::section_too_large);
    EXPECT_EQ(trailers.append("X-Last", std::string(max_http_header_bytes - 68, 'z')), http_request_trailer_status::accepted);

    // Discarded fields spend field-count budget until extraction resets it.
    http_request_trailers budget_trailers;
    http_header_block forbidden;
    for (std::size_t i = 0; i < max_http_header_fields; ++i) {
        forbidden.append("content-length", "0");
    }
    ASSERT_EQ(budget_trailers.append_received(std::move(forbidden)), http_request_trailer_status::accepted);
    EXPECT_TRUE(budget_trailers.fields().empty() && budget_trailers.append("x-result", "v") == http_request_trailer_status::section_too_large);
    EXPECT_TRUE(std::move(budget_trailers).take_fields().empty() && budget_trailers.append("x-result", "v") == http_request_trailer_status::accepted);

    // Order is preserved across discarded fields; singular lookup uses first match.
    http_request_trailers ordered;
    for (const auto& [first, second] : {std::pair{"one", "two"}, std::pair{"three", "four"}}) {
        ASSERT_EQ(ordered.append_received(make_block({{"content-length", "3"}, {"x-result", first}, {"cache-control", "no-cache"}, {"x-result", second}, {"accept-ranges", "bytes"}})), http_request_trailer_status::accepted);
    }
    ASSERT_EQ(ordered.fields().size(), 4U);
    EXPECT_TRUE(ordered.fields()[0].value() == "one" && ordered.fields()[1].value() == "two" && ordered.fields()[2].value() == "three" && ordered.fields()[3].value() == "four");
    EXPECT_TRUE(ordered.field("X-Result") == "one" && find_unique_http_header(ordered.fields(), "x-result").status_ == unique_lookup_status::repeated);

    // Zero-copy pointer preservation from chunk decoder through append_received and take_fields.
    http1_chunked_body_decoder decoder;
    const std::string wire = "0\r\nX-Trace: " + std::string(160, 'v') + "\r\n\r\n";
    const auto decoded = decoder.decode(wire);
    const auto* complete = decoded.get_if<http1_chunk_decode_complete>();
    ASSERT_TRUE(complete != nullptr && complete->trailers().size() == 1U);
    const char* const raw_ptr = complete->trailers()[0].value().data();
    http_request_trailers moved;
    ASSERT_EQ(moved.append_received(decoder.extract_trailers()), http_request_trailer_status::accepted);
    ASSERT_TRUE(moved.fields().size() == 1U && moved.fields()[0].value().data() == raw_ptr);
    const auto taken = std::move(moved).take_fields();
    EXPECT_TRUE(taken.size() == 1U && taken[0].value().data() == raw_ptr && moved.fields().empty());
}

TEST(Ruvia, trailer_sections_enforce_representation_and_negotiation_field_rules) {
    for (const auto name : {"Content-Language", "content-location", "Accept", "Accept-Charset", "Accept-Encoding", "accept-language", "Date", "Max-Forwards", "User-Agent", "From", "fOrWaRdEd", "referer", "Capsule-Protocol", "vIa", "alt-svc", "Alt-Used", "Origin", "Access-Control-Request-Method", "Access-Control-Request-Headers", "Access-Control-Allow-Origin", "Sec-WebSocket-Key", "Sec-WebSocket-Accept", "Sec-WebSocket-Protocol", "Sec-WebSocket-Extensions", "Sec-WebSocket-Version", "Age", "Expires", "Retry-After", "Vary", "Allow", "Server", "Location", "Last-Modified", "www-authenticate", "Pragma", "Warning", "Content-Disposition"}) {
        SCOPED_TRACE(name);
        http_request_trailers request;
        EXPECT_EQ(request.append(name, "value"), http_request_trailer_status::forbidden_field);
        const std::array fields{http_header_view{name, "value"}};
        EXPECT_TRUE(rejects_response_trailers(fields));
        EXPECT_FALSE(is_valid_http_response_field("Trailer", name));
    }
    http_request_trailers received;
    ASSERT_EQ(received.append_received(make_block({{"age", "42"}, {"x-result", "ok"}, {"sec-websocket-key", "key"}})), http_request_trailer_status::accepted);
    ASSERT_EQ(received.fields().size(), 1U);
    EXPECT_EQ(received.fields()[0].name(), "x-result");
    const std::array duplicate{http_header_view{"ETag", "\"one\""}, http_header_view{"X-Trace", "ok"}, http_header_view{"etag", "W/\"two\""}};
    EXPECT_TRUE(rejects_response_trailers(duplicate));
    for (const auto field : {http_header_view{"ETag", "unquoted"}, http_header_view{"etag", "\"a\", \"b\""}, http_header_view{"Accept-Ranges", ""}, http_header_view{"Accept-Ranges", "bytes,"}}) {
        const std::array fields{field};
        EXPECT_TRUE(rejects_response_trailers(fields)) << field.value();
    }
    const std::array conflicting{http_header_view{"Accept-Ranges", "NoNe"}, http_header_view{"accept-ranges", "bytes"}};
    EXPECT_TRUE(rejects_response_trailers(conflicting));
    const std::array valid{http_header_view{"ETag", "W/\"one,two\""}, http_header_view{"Accept-Ranges", "bytes"}, http_header_view{"accept-ranges", "pages, items"}};
    const auto checked = validate_http_response_trailers(valid);
    EXPECT_EQ(checked.fields()[0].value(), "W/\"one,two\"");
    EXPECT_EQ(checked.fields()[2].value(), "pages, items");
}

TEST(Ruvia, generated_request_trailers_accept_one_entity_tag_atomically) {
    http_request_trailers trailers;
    for (const auto value : {"", "unquoted", "w/\"tag\"", "\"one\", \"two\""}) {
        EXPECT_EQ(trailers.append("ETag", value), http_request_trailer_status::invalid_field) << value;
    }
    const std::array batch{http_header_view{"eTag", "\"one\""}, http_header_view{"X-Trace", "ok"}, http_header_view{"ETag", "W/\"two\""}};
    EXPECT_EQ(trailers.append(batch), http_request_trailer_status::invalid_field);
    EXPECT_TRUE(trailers.fields().empty());
    ASSERT_EQ(trailers.append("ETag", "W/\"one,two\""), http_request_trailer_status::accepted);
    EXPECT_EQ(trailers.append(std::span(batch).last(2)), http_request_trailer_status::invalid_field);
    EXPECT_FALSE(trailers.field("X-Trace"));
    EXPECT_EQ(trailers.field("etag"), "W/\"one,two\"");
    const auto field = std::move(trailers).take_fields();
    EXPECT_EQ(trailers.append(field), http_request_trailer_status::accepted);
    EXPECT_EQ(trailers.append(trailers.fields()), http_request_trailer_status::invalid_field);

    http_request_trailers received;
    ASSERT_EQ(received.append_received(make_block({{"etag", "unquoted"}})), http_request_trailer_status::accepted);
    EXPECT_EQ(received.append("ETag", "\"new\""), http_request_trailer_status::invalid_field);
    EXPECT_EQ(received.field("etag"), "unquoted");
}

TEST(Ruvia, early_data_and_end_to_end_controls_are_header_only) {
    EXPECT_TRUE(is_valid_http_request_application_field("Early-Data", "1"));
    for (const auto value : {"", "0", "01", "1, 1", "?1"}) {
        EXPECT_FALSE(is_valid_http_request_application_field("early-data", value)) << value;
    }
    EXPECT_FALSE(is_valid_http_response_field("EARLY-DATA", "1"));
    http_response response;
    EXPECT_THROW(response.header("Early-Data", "1"), std::invalid_argument);
    for (const auto field : {http_header_view{"early-data", "1"}, {"Priority", "u=2"}, {"CDN-Cache-Control", "public"}, {"Want-Content-Digest", "sha-256=1"}, {"want-repr-digest", "sha-512=10"}, {"Accept-Patch", "text/patch"}, {"accept-query", "application/sql"}, {"Link", "</a>; rel=next"}}) {
        SCOPED_TRACE(field.name());
        http_request_trailers request;
        EXPECT_EQ(request.append(field.name(), field.value()), http_request_trailer_status::forbidden_field);
        const std::array trailers{field};
        EXPECT_TRUE(rejects_response_trailers(trailers));
        EXPECT_FALSE(is_valid_http_response_field("Trailer", field.name()));
        EXPECT_THROW(response.header("Connection", field.name()), std::invalid_argument);
    }
}

TEST(Ruvia, generated_links_validate_each_target_and_its_own_relation_and_attributes) {
    for (const auto value : {
             "", "<>; rel=self", "</a,b;c?p=1,2#x>; REL=next; flag; ext=one; ext=two",
             R"(</terms>; rel="copyright"; anchor="#foo"; hreflang=en; HREFLANG="fr-CA", </b>; rel=next; anchor="")",
             R"(</>; rel="start  https://example.net/relation/other;a,b"; rev=prev; type="application/ld+json")",
             R"(</a>; rel="next"; title="one\", two; three\\"; title*=UTF-8'de'n%c3%a4chstes, </b>; rel=prev; title=two)",
             R"(</style.css> ; rel=preload; as=style; media="screen, print"; crossorigin)"
         }) {
        SCOPED_TRACE(value);
        EXPECT_TRUE(is_valid_http_request_application_field("Link", value));
        EXPECT_TRUE(is_valid_http_response_field("lInK", value));
    }
    for (const auto value : {
             "a; rel=next", "</a; rel=next", "</bad%>; rel=next", "<https:///a>; rel=next", ",</a>; rel=next", "</a>; rel=next,",
             "</a>", "</a>; rel", "</a>; rel=\"\"", "</a>; rel=next; ReL=prev", "</a>; rel=next, </b>; title=missing",
             "</a>; rel =next", "</a>; rel= next", "</a>; rel=/relative", "</a>; rel=bad_name", "</a>; rel=\"next \"",
             "</a>; rel=\"next\tprev\"", "</a>; rel=\"https:///bad\"", "</a>; rel=next; anchor=\"bad escape\"",
             R"(</a>; anchor=""; rel=next; ANCHOR="#other")", "</a>; rel=next; anchor=one; anchor=one",
             "</a>; rel=next; hreflang=*", "</a>; rel=next; title*=UTF-8''%FF", "</a>; rel=next; type=\"text/*\"",
             "</a>; rel=next; title=x; TITLE=y", "</a>; rel=next; media=print; media=screen", "</a>; rel=next; type=\"a/b\"; type=\"c/d\"",
             R"(</a>; rel="n\ext")", R"(</a>; rel=next; title="one\, two")", R"(</a>; rel=next; ext="\\\a")",
             "</a>; rel=next; ext=", "</a>; rel=next; ext=\"open", "</a>; rel=next;; flag"
         }) {
        SCOPED_TRACE(value);
        EXPECT_FALSE(is_valid_http_request_application_field("link", value));
        EXPECT_FALSE(is_valid_http_response_field("LINK", value));
    }
}

TEST(Ruvia, patch_and_query_advertisements_use_distinct_response_grammars) {
    EXPECT_FALSE(is_valid_http_request_application_field("ACCEPT-PATCH", "text/patch"));
    EXPECT_FALSE(is_valid_http_request_application_field("Accept-Query", "application/sql"));
    EXPECT_TRUE(is_valid_http_response_field("accept-patch", R"(application/json-patch+json, text/example;Charset="a,b")"));
    for (const auto value : {"", "text/*", "*/*", "\"text/example\"", "text/example;flag", "text/example,,text/plain", "text/example,"}) {
        EXPECT_FALSE(is_valid_http_response_field("Accept-Patch", value)) << value;
    }
    for (const auto value : {R"("application/jsonpath", application/sql;charset="UTF-8")", R"("1example/query";profile="a,b\"c";charset=utf-8)", "text/*, */*", R"("*/*";version="2")", "text/plain;query=q"}) {
        EXPECT_TRUE(is_valid_http_response_field("aCcEpT-QuErY", value)) << value;
    }
    for (const auto value : {"", "1example/query", "*/json", "application", "text/a/b", "\" text/plain\"", "\"text/plain;charset=utf-8\"", "text/plain;flag", "text/plain;q=0.5", "text/plain;q=low", R"(application/sql, "text/*";charset=utf-8;q="0.5")", "text/plain;v=?1", "text/plain;Charset=utf-8", "text/plain;x=\"bad\\q\"", "(text/plain)", "?1", "text/*,,*/*", "text/*,"}) {
        EXPECT_FALSE(is_valid_http_response_field("Accept-Query", value)) << value;
    }
}

TEST(Ruvia, accept_query_validates_media_constraints_in_both_structured_text_forms) {
    for (const auto value : {"text/csv;header=present", R"("TEXT/CSV";header="absent")", "multipart/related;type=text/html", R"(multipart/related;type="text/html")", "multipart/*;boundary=a:b", R"(multipart/signed;micalg="a,b")", "multipart/encrypted;protocol=application/example", "multipart/report;report-type=delivery-status", "text/plain;header=yes, multipart/mixed"}) {
        EXPECT_TRUE(is_valid_http_response_field("Accept-Query", value)) << value;
    }
    for (const auto value : {"text/csv;header=yes", R"(text/plain, "text/csv";header="")", "multipart/related;type=text", R"(multipart/related;type="text/*")", "multipart/*;boundary=wrong!", R"(multipart/mixed;boundary="bad ")", R"(multipart/signed;micalg="a,,b")", "multipart/encrypted;protocol=a/*", "multipart/report;report-type=message/status"}) {
        EXPECT_FALSE(is_valid_http_response_field("Accept-Query", value)) << value;
    }
}

TEST(Ruvia, authentication_info_is_a_response_parameter_list_including_in_trailers) {
    for (const auto name : {"Authentication-Info", "proxy-authentication-info"}) {
        SCOPED_TRACE(name);
        EXPECT_FALSE(is_valid_http_request_application_field(name, "a=b"));
        http_request_trailers request;
        EXPECT_EQ(request.append(name, "a=b"), http_request_trailer_status::forbidden_field);
        EXPECT_TRUE(is_valid_http_response_field(name, ""));
        EXPECT_TRUE(is_valid_http_response_field("Trailer", name));
        for (const auto value : {"Basic", "Digest nextnonce=x", "abc==", "=bad", "a=", "a =b", "a=\tb", "a=\"unfinished", "a=b,,c=d", ",a=b", "a=b,"}) {
            SCOPED_TRACE(value);
            EXPECT_FALSE(is_valid_http_response_field(name, value));
            const std::array fields{http_header_view{name, value}};
            EXPECT_TRUE(rejects_response_trailers(fields));
        }
        constexpr std::string_view params = R"(nextnonce="x,\"y", qop=auth)";
        const std::array fields{http_header_view{name, params}, http_header_view{name, "nc=00000001"}};
        EXPECT_TRUE(is_valid_http_response_field(name, params));
        EXPECT_EQ(validate_http_response_trailers(fields).fields()[0].value(), params);
        const std::array conflict{fields[0], http_header_view{name, ""}};
        EXPECT_TRUE(rejects_response_trailers(conflict));
    }
    const std::array forwarded{http_header_view{"Authentication-Info", ", nextnonce = abc,,"}, http_header_view{"Accept-Ranges", ", bytes,"}};
    const auto received = validate_http_response_trailers(forwarded, http_field_list_role::recipient);
    EXPECT_EQ(received.fields()[0].value(), ", nextnonce = abc,,");
    EXPECT_EQ(received.fields()[1].value(), ", bytes,");
    for (const auto field : {http_header_view{"Accept-Ranges", ",,,"}, http_header_view{"Content-Length", "1"}, http_header_view{"Authentication-Info", "a=b\r\n"}}) {
        const std::array bad{field};
        EXPECT_THROW((void)validate_http_response_trailers(bad, http_field_list_role::recipient), std::invalid_argument);
    }
    EXPECT_THROW((void)validate_http_response_trailers(forwarded, static_cast<http_field_list_role>(99)), std::invalid_argument);
}

TEST(Ruvia, request_trailers_budget_caps_and_response_trailer_parity) {
    // Field-count cap during HTTP/1 chunk decoding and subsequent appends.
    for (const std::size_t excess : {std::size_t{0}, std::size_t{1}}) {
        std::string block;
        for (std::size_t i = 0; i < max_http_header_fields + excess; ++i) {
            block.append("X:a\r\n");
        }
        const std::string wire = "0\r\n" + block + "\r\n";
        http1_chunked_body_decoder decoder;
        const auto decoded = decoder.decode(wire);
        if (excess == 0) {
            ASSERT_TRUE(decoded.holds<http1_chunk_decode_complete>());
            http_request_trailers trailers;
            EXPECT_EQ(trailers.append_received(decoder.extract_trailers()), http_request_trailer_status::accepted);
            EXPECT_EQ(trailers.fields().size(), max_http_header_fields);
            EXPECT_EQ(trailers.append("X", "b"), http_request_trailer_status::section_too_large);
            EXPECT_EQ(trailers.append_received(make_block({{"x", "b"}})), http_request_trailer_status::section_too_large);
            EXPECT_EQ(trailers.fields().size(), max_http_header_fields);
        } else {
            const auto* failure = decoded.get_if<http1_chunk_decode_failure>();
            EXPECT_TRUE(failure != nullptr && failure->error() == http1_chunk_decode_error::framing_limit_exceeded);
        }
    }
    // Normalized byte limit during chunk decoding across small and large field counts.
    for (const std::size_t field_count : {std::size_t{3}, std::size_t{80}}) {
        for (const std::size_t excess : {std::size_t{0}, std::size_t{1}}) {
            const auto value_size = max_http_header_bytes - 6 * (field_count - 1) - 5 - 2 + excess;
            std::string block;
            for (std::size_t i = 1; i < field_count; ++i) {
                block.append("X:a\r\n");
            }
            block.append("X:").append(value_size, 'z');
            const std::string wire = "0\r\n" + block + "\r\n\r\n";
            http1_chunked_body_decoder decoder;
            const auto decoded = decoder.decode(wire);
            if (excess == 0) {
                ASSERT_TRUE(decoded.holds<http1_chunk_decode_complete>());
                http_request_trailers trailers;
                EXPECT_EQ(trailers.append_received(decoder.extract_trailers()), http_request_trailer_status::accepted);
                EXPECT_TRUE(trailers.fields().size() == field_count && trailers.field("X") == "a" && trailers.fields().back().value() == std::string(value_size, 'z'));
            } else {
                const auto* failure = decoded.get_if<http1_chunk_decode_failure>();
                EXPECT_TRUE(failure != nullptr && failure->error() == http1_chunk_decode_error::framing_limit_exceeded);
            }
        }
    }
    // Request and response trailers share the exact same normalized byte limit, and the largest section decodes.
    for (const std::size_t excess : {std::size_t{0}, std::size_t{1}}) {
        const std::string first(1000, 'a');
        const std::string second(max_http_header_bytes - 2 * (3 + 4) - 2 - first.size() + excess, 'b');
        http_request_trailers received;
        EXPECT_EQ(received.append("X-A", first), http_request_trailer_status::accepted);
        EXPECT_EQ(received.append("X-A", second), excess == 0 ? http_request_trailer_status::accepted : http_request_trailer_status::section_too_large);
        const std::array forwarded{http_header_view{"X-A", first}, http_header_view{"X-A", second}};
        EXPECT_EQ(rejects_response_trailers(forwarded), excess != 0);

        const std::string single(max_http_header_bytes - 1 - 4 - 2 + excess, 'v');
        const std::array single_arr{http_header_view{"X", single}};
        EXPECT_EQ(rejects_response_trailers(single_arr), excess != 0);
        if (excess == 0) {
            const std::string wire = "0\r\nX: " + single + "\r\n\r\n";
            http1_chunked_body_decoder decoder;
            const auto decoded = decoder.decode(wire);
            const auto* complete = decoded.get_if<http1_chunk_decode_complete>();
            ASSERT_TRUE(complete != nullptr && complete->trailers().size() == 1U);
            EXPECT_TRUE(complete->trailers()[0].name() == "x" && complete->trailers()[0].value() == single);
        }
    }
}

TEST(Ruvia, request_trailers_self_aliasing_and_borrowed_slices) {
    http_request_trailers trailers;
    ASSERT_TRUE(trailers.append("X-One", "first-value") == http_request_trailer_status::accepted && trailers.append("X-Two", "second-value") == http_request_trailer_status::accepted);
    for (int round = 0; round < 3; ++round) {
        EXPECT_EQ(trailers.append(trailers.fields()), http_request_trailer_status::accepted);
    }
    ASSERT_EQ(trailers.fields().size(), 16U);
    EXPECT_TRUE(trailers.fields()[0].name() == "x-one" && trailers.fields()[0].value() == "first-value" && trailers.fields()[15].name() == "x-two" && trailers.fields()[15].value() == "second-value");

    const std::string value = "Mixed-" + std::string(300, 'Q');
    for (const bool batch : {false, true}) {
        http_request_trailers aliased;
        ASSERT_EQ(aliased.append("X-Source", value), http_request_trailer_status::accepted);
        const auto source = aliased.fields()[0].value();
        if (batch) {
            const std::array fields{http_header_view{source.substr(0, 5), source.substr(6)}, http_header_view{"X-Other", source}};
            ASSERT_EQ(aliased.append(fields), http_request_trailer_status::accepted);
            EXPECT_EQ(aliased.field("x-other"), value);
        } else {
            ASSERT_EQ(aliased.append(source.substr(0, 5), source.substr(6)), http_request_trailer_status::accepted);
        }
        EXPECT_TRUE(aliased.fields()[1].name() == "mixed" && aliased.fields()[1].value() == std::string_view(value).substr(6) && aliased.field("x-source") == value);
    }
}

// --- Request lifecycle, lookup, status, and errors ---

TEST(Ruvia, request_lifecycle_parsing_and_recipient_field_rules) {
    auto retained = parse_http1_request_message("GET /saved HTTP/1.1\r\nHost: example\r\nX-Data: saved\r\n\r\n");
    ASSERT_TRUE(retained.complete());
    for (int i = 0; i < 64; ++i) {
        auto parsed = parse_http1_request_message("GET / HTTP/1.1\r\nHost: second\r\n\r\n");
        ASSERT_TRUE(parsed.complete());
        auto moved = std::move(parsed);
        EXPECT_TRUE(moved.state_.request().header("Host") == "second" && retained.state_.request().header("X-Data") == "saved");
        EXPECT_TRUE(parse_http1_request_message("POST / HTTP/1.1\r\nHost: example\r\nContent-Length: 3\r\n\r\nx").need_body());
    }
    EXPECT_EQ(retained.state_.request().path(), "/saved");

    const http_header_view host_hdr[]{{"Host", "example.test"}};
    const auto request = make_http_request("GET", "https://example.test/path?key=value", host_hdr);
    ASSERT_TRUE(request);
    EXPECT_EQ(request->raw_query(), "key=value");
    const http_header_view conflicting_host[]{{"Host", "conflicting.example"}};
    const auto rebound = make_http_request("GET", "https://example.test/path", conflicting_host);
    ASSERT_TRUE(rebound);
    EXPECT_EQ(rebound->header("Host"), "example.test");
    http_request_options options{.method_ = "GET", .target_ = "/", .protocol_version_ = http_protocol_version::http2, .scheme_ = "https", .authority_ = "example.test:443", .headers_ = host_hdr};
    const auto normalized = make_http_request(options);
    ASSERT_TRUE(normalized);
    EXPECT_EQ(normalized->header("Host"), "example.test:443");
    options.protocol_version_ = http_protocol_version::http3;
    const auto mismatch = make_http_request(options);
    EXPECT_TRUE(!mismatch && mismatch.error() == http_parse_error::invalid_host);
    const auto bad_ver = make_http_request({.method_ = "GET", .target_ = "/", .protocol_version_ = static_cast<http_protocol_version>(255)});
    EXPECT_TRUE(!bad_ver && bad_ver.error() == http_parse_error::unsupported_http_version);

    // Encoded NUL in path is rejected; other percent-encodings remain valid.
    EXPECT_TRUE(is_valid_http_origin_form_target("/a%41b") && is_valid_http_origin_form_target("/a%01b"));
    for (const std::string_view target : {"/a%00b", "/%00", "/a/%00/b?q=1"}) {
        const auto rejected = make_http_request("GET", target, {}, {});
        EXPECT_TRUE(!is_valid_http_origin_form_target(target) && !rejected && make_http_protocol_error(rejected.error()).status() == http_status::bad_request) << target;
    }
    const auto abs_nul = make_http_request("GET", "http://example.com/a%00b", {}, {});
    const auto encoded_ok = make_http_request("GET", "/a%41b");
    ASSERT_TRUE(encoded_ok);
    EXPECT_TRUE(!abs_nul && make_http_protocol_error(abs_nul.error()).status() == http_status::bad_request && encoded_ok->path() == "/a%41b");

    // RFC 9110 §5.3: duplicate singleton fields (Range, If-Range, Host) fail closed; list fields combine.
    const http_header_view dup_range[]{{"Range", "bytes=0-0"}, {"Range", "bytes=5-5"}};
    const http_header_view dup_if_range[]{{"If-Range", "\"y\""}, {"If-Range", "\"x\""}};
    const http_header_view dup_host[]{{"Host", "a.example"}, {"Host", "b.example"}};
    for (const auto hdrs : {std::span<const http_header_view>(dup_range), std::span<const http_header_view>(dup_if_range), std::span<const http_header_view>(dup_host)}) {
        const auto rejected = make_http_request("GET", "/", hdrs, {});
        EXPECT_TRUE(!rejected && make_http_protocol_error(rejected.error()).status() == http_status::bad_request);
    }
    const http_header_view repeated[]{{"Accept", "text/plain"}, {"Accept", "text/html"}, {"User-Agent", "first/1"}, {"User-Agent", "second/2"}};
    const auto repeated_req = make_http_request("GET", "/", repeated);
    ASSERT_TRUE(repeated_req);
    EXPECT_EQ(repeated_req->headers().size(), 4U);
    const http_header_view markers[]{{"Early-Data", ""}, {"early-data", "0"}};
    const auto marked = make_http_request("GET", "/", markers);
    ASSERT_TRUE(marked);
    EXPECT_EQ(marked->header("early-data"), "");
    EXPECT_EQ(marked->unique_header("Early-Data").status_, unique_lookup_status::repeated);
    const http_header_view ce_headers[]{{"Content-Encoding", ","}, {"Content-Encoding", "gzip"}};
    const auto coded = make_http_request("POST", "/", ce_headers);
    ASSERT_TRUE(coded);
    const auto coding = parse_http_request_content_coding(*coded);
    EXPECT_TRUE(coding.invalid() == nullptr && coding.unsupported() == nullptr && coding.codings().size() == 1U && coding.codings().front() == http_content_coding::gzip);
}

TEST(Ruvia, request_factory_combines_http1_control_fields_without_relaxing_binary_te) {
    const http_header_view fields[]{{"te", "custom; note=\"x"}, {"te", "y\""}, {"expect", "opt=\"x"}, {"expect", "y\""}};
    const auto request = make_http_request("GET", "/", fields);
    ASSERT_TRUE(request);
    EXPECT_EQ(request->headers()[1].value(), "y\"");
    const auto unclosed = make_http_request("GET", "/", std::span(fields).first(3));
    ASSERT_FALSE(unclosed);
    EXPECT_EQ(unclosed.error(), http_parse_error::invalid_header);
    for (const auto version : {http_protocol_version::http2, http_protocol_version::http3}) {
        const auto binary = make_http_request({.method_ = "GET", .target_ = "/", .protocol_version_ = version, .headers_ = fields});
        ASSERT_FALSE(binary);
        EXPECT_EQ(binary.error(), http_parse_error::invalid_header);
    }
}

TEST(Ruvia, websocket_extended_connect_uses_http_schemes_in_semantic_requests) {
    for (const auto version : {http_protocol_version::http2, http_protocol_version::http3}) {
        http_request_options options{.method_ = "CONNECT", .target_ = "/chat", .protocol_version_ = version, .scheme_ = "HTTPS", .authority_ = "example.test", .protocol_ = "WebSocket"};
        const auto valid = make_http_request(options);
        ASSERT_TRUE(valid);
        EXPECT_EQ(valid->protocol(), "websocket");
        for (const std::string_view scheme : {"ws", "WSS", "ftp"}) {
            options.scheme_ = scheme;
            const auto invalid = make_http_request(options);
            EXPECT_TRUE(!invalid && invalid.error() == http_parse_error::invalid_request_target) << scheme;
        }
    }
}

TEST(Ruvia, request_authority_uses_scheme_defaults_only_for_http2_host_comparison) {
    const std::array headers{http_header_view{"Host", "EXAMPLE.test"}};
    for (const auto& [scheme, authority] : std::array<std::pair<std::string_view, std::string_view>, 3>{{{"wS", "example.test:80"}, {"WSS", "example.test:00443"}, {"ftp", "example.test:21"}}}) {
        SCOPED_TRACE(scheme);
        http_request_options options{.method_ = "GET", .target_ = "/", .protocol_version_ = http_protocol_version::http2, .scheme_ = scheme, .authority_ = authority, .headers_ = headers};
        const auto request = make_http_request(options);
        ASSERT_TRUE(request);
        EXPECT_EQ(request->header("Host"), authority);
        options.protocol_version_ = http_protocol_version::http3;
        const auto mismatch = make_http_request(options);
        EXPECT_TRUE(!mismatch && mismatch.error() == http_parse_error::invalid_host);
    }
    const auto userinfo = make_http_request({.method_ = "GET", .target_ = "/", .protocol_version_ = http_protocol_version::http2, .scheme_ = "Ws", .authority_ = "user@example.test"});
    EXPECT_TRUE(!userinfo && userinfo.error() == http_parse_error::invalid_host);
    const auto ftp = make_http_request({.method_ = "GET", .target_ = "/", .protocol_version_ = http_protocol_version::http2, .scheme_ = "ftp", .authority_ = "user@example.test"});
    ASSERT_TRUE(ftp);
    EXPECT_EQ(ftp->authority(), "user@example.test");
    EXPECT_FALSE(ftp->header("Host"));
    const auto projected = make_http_request({.method_ = "GET", .target_ = "/", .protocol_version_ = http_protocol_version::http11, .scheme_ = "ftp", .authority_ = "user@host.test:21", .headers_ = headers});
    ASSERT_TRUE(projected);
    EXPECT_EQ(projected->authority(), "user@host.test:21");
    EXPECT_EQ(projected->header("Host"), "host.test:21");
    const auto invalid_port = make_http_request({.method_ = "GET", .target_ = "/", .protocol_version_ = http_protocol_version::http11, .scheme_ = "ftp", .authority_ = "user@host.test:99999", .headers_ = headers});
    EXPECT_TRUE(!invalid_port && invalid_port.error() == http_parse_error::invalid_host);
    for (const std::string_view authority : {":21", "user@", "user@:21"}) {
        const auto invalid = make_http_request({.method_ = "GET", .target_ = "/", .protocol_version_ = http_protocol_version::http3, .scheme_ = "FtP", .authority_ = authority});
        EXPECT_TRUE(!invalid && invalid.error() == http_parse_error::invalid_host) << authority;
    }
    for (const std::string_view scheme : {"wss", "ftp", "custom"}) {
        const auto mismatch = make_http_request({.method_ = "GET", .target_ = "/", .protocol_version_ = http_protocol_version::http2, .scheme_ = scheme, .authority_ = "example.test:80", .headers_ = headers});
        EXPECT_TRUE(!mismatch && mismatch.error() == http_parse_error::invalid_host) << scheme;
    }
}

TEST(Ruvia, request_raw_query_borrows_the_undecoded_target_suffix) {
    for (const std::string_view target : {"/a%3Fb?x=a+b%26c%3Dd?&&x=%2B&", "https://example.test?x=a+b%26c%3Dd?&&x=%2B&"}) {
        const auto request = make_http_request("GET", target);
        ASSERT_TRUE(request);
        EXPECT_EQ(request->raw_query(), "x=a+b%26c%3Dd?&&x=%2B&");
        EXPECT_EQ(request->raw_query().data(), target.data() + target.find('?') + 1);
    }
    for (const std::string_view target : {"/a%3Fb", "/a?", "https://example.test?"}) {
        const auto request = make_http_request("GET", target);
        ASSERT_TRUE(request);
        EXPECT_TRUE(request->raw_query().empty());
    }
}

TEST(Ruvia, request_lookups_body_status_and_protocol_errors) {
    const http_header_view headers[]{{"User-Agent", "first/1"}, {"Accept", "text/plain"}, {"X-Custom", "one"}, {"Accept", "text/html"}, {"User-Agent", "second/2"}, {"x-custom", "two"}, {"X-Empty", ""}, {"Host", ""}, {"Content-Type", "text/plain"}};
    const std::array<std::byte, 4> payload{std::byte{'d'}, std::byte{'a'}, std::byte{'t'}, std::byte{'a'}};
    const auto request = ruvia::test::unwrap_request(make_http_request("POST", "/?a=first&b=2&a=second+value&encoded%20key=raw%2Fvalue", headers, payload));

    EXPECT_TRUE(!request.header("X-Missing").has_value() && request.header("x-empty") == "" && request.header("HOST") == "");
    EXPECT_TRUE(request.unique_header("user-agent").status_ == unique_lookup_status::repeated && request.unique_header("User-Agent").value_.empty());
    EXPECT_TRUE(request.unique_header("Accept").status_ == unique_lookup_status::repeated && request.unique_header("X-CUSTOM").status_ == unique_lookup_status::repeated);
    EXPECT_TRUE(request.unique_header("X-Missing").status_ == unique_lookup_status::absent && request.unique_header("Authorization").status_ == unique_lookup_status::absent);
    EXPECT_TRUE(request.unique_header("x-empty").status_ == unique_lookup_status::found && request.unique_header("x-empty").value_.empty());
    EXPECT_TRUE(request.unique_header("content-type").status_ == unique_lookup_status::found && request.unique_header("content-type").value_ == "text/plain");
    EXPECT_TRUE(request.header("User-Agent") == "first/1" && request.header("accept") == "text/plain" && request.header("X-Custom") == "one");
    EXPECT_TRUE(request.last_raw_query_value("a") == "second+value" && !request.last_raw_query_value("encoded key") && request.last_raw_query_value("encoded%20key") == "raw%2Fvalue");
    EXPECT_TRUE(request.body() == "data" && request.body_bytes().size() == 4U);

    // Cookies across repeated fields and distinct fields sharing backing storage.
    const http_header_view multi_cookie[]{{"Cookie", "a=1"}, {"Cookie", "b=2"}};
    const auto cookie_req = ruvia::test::unwrap_request(make_http_request("GET", "/", multi_cookie));
    EXPECT_TRUE(cookie_req.cookie("a") == "1" && cookie_req.cookie("b") == "2");
    constexpr std::string_view shared = "sid=old; sid=new; token=present";
    const http_header_view shared_cookie[]{{"Cookie", shared}, {"Cookie", shared.substr(0, 7)}};
    const auto shared_req = ruvia::test::unwrap_request(make_http_request("GET", "/", shared_cookie));
    EXPECT_TRUE(shared_req.headers().size() == 2U && shared_req.header("Cookie") == shared && shared_req.cookie("sid") == "old" && shared_req.cookie("token") == "present" && !shared_req.cookie("absent"));

    // http_received_status & http_protocol_error contracts.
    const http_received_status ok(200);
    const http_received_status mapped(999);
    EXPECT_TRUE(ok.status() == http_status::ok && ok.value() == 200U && mapped.status() == http_status::internal_server_error && mapped.value() == 999U && http_received_status("999") == mapped);
    EXPECT_THROW((void)http_received_status(-1), std::invalid_argument);
    EXPECT_THROW((void)http_received_status(1000), std::invalid_argument);
    EXPECT_THROW((void)http_received_status("99"), std::invalid_argument);
    EXPECT_THROW((void)http_received_status("abc"), std::invalid_argument);

    for (const auto& [err, code, msg] : std::array<std::tuple<http_parse_error, std::string_view, std::string_view>, 3>{{{http_parse_error::missing_host, "missing_host", "missing Host header"}, {http_parse_error::header_too_large, "header_too_large", "request header is too large"}, {http_parse_error::unsupported_http_version, "unsupported_http_version", "unsupported HTTP version"}}}) {
        const auto pe = make_http_protocol_error(err);
        EXPECT_TRUE(pe.code() == code && std::string_view(pe.what()) == msg);
    }
    const auto inv_cl = make_http_protocol_error(http_parse_error::invalid_content_length);
    const auto conf_cl = make_http_protocol_error(http_parse_error::conflicting_content_length);
    EXPECT_TRUE(inv_cl.code() == "invalid_content_length" && conf_cl.code() == "conflicting_content_length" && inv_cl.status() == conf_cl.status());
    for (const auto err : {http_parse_error::invalid_transfer_encoding, http_parse_error::invalid_connection, http_parse_error::invalid_upgrade}) {
        EXPECT_FALSE(std::string_view(make_http_protocol_error(err).what()).empty());
    }
    const http_protocol_error custom(http_status::bad_request, static_text{"invalid_request"}, std::string("invalid request"));
    EXPECT_TRUE(custom.code() == "invalid_request" && std::string_view(custom.what()) == "invalid request");
}

// --- Target origin planning ---

TEST(Ruvia, target_origin_copies_and_dns_boundaries) {
    constexpr auto origin = http_target_origin::dns_name("a.example");
    constexpr auto constant_copy = origin;
    static_assert(constant_copy.host() == "a.example");

    auto original = http_target_origin::dns_name("b.example");
    auto copy = original;
    original = http_target_origin::misdirected();
    auto assigned = http_target_origin::accepted();
    assigned = copy;
    constexpr std::array<std::uint8_t, 4> ipv4{192, 0, 2, 1};
    copy = http_target_origin::from_ip_address(http_target_host_kind::ipv4, ipv4);
    EXPECT_TRUE(assigned.host() == "b.example" && copy.host().empty());
    assigned = copy;
    copy = http_target_origin::accepted();
    EXPECT_TRUE(assigned.host().empty() && std::ranges::equal(assigned.address(), ipv4));

    constexpr http_target_origin_connection secured{.secured_ = true};
    const std::string maximal = std::string(63, 'a') + "." + std::string(63, 'b') + "." + std::string(63, 'c') + "." + std::string(61, 'd');
    for (const std::string_view host : {std::string_view(maximal), std::string_view("7.example"), std::string_view("xn--bcher-kva.example")}) {
        const auto dec = decide_origin("GET", "/", host, secured);
        EXPECT_TRUE(dec.action_ == http_target_origin_action::verify_certificate && dec.host_kind_ == http_target_host_kind::dns_name && dec.host_ == host);
    }
    const auto rooted = decide_origin("GET", "/", maximal + ".", secured);
    EXPECT_TRUE(rooted.action_ == http_target_origin_action::verify_certificate && rooted.host_ == maximal);
    for (const auto& bad : {maximal + "d", std::string(64, 'a') + ".example"}) {
        EXPECT_EQ(decide_origin("GET", "/", bad, secured).action_, http_target_origin_action::misdirected);
    }
}

TEST(Ruvia, target_origin_scheme_transport_host_classification_and_rejection) {
    constexpr http_target_origin_connection cleartext{};
    constexpr http_target_origin_connection secured{.secured_ = true};
    constexpr http_target_origin_connection gateway{.trusted_gateway_ = true};

    // RFC 9110 §7.4 & RFC 9112 §3.3: scheme, transport, gateway trust, tunnel, and empty authority decisions.
    for (const auto& [method, target, host, conn, action] : std::array<std::tuple<std::string_view, std::string_view, std::string_view, http_target_origin_connection, http_target_origin_action>, 8>{{{"GET", "https://a.example/x", "x", cleartext, http_target_origin_action::misdirected}, {"GET", "HTTPS://a.example/x", "x", cleartext, http_target_origin_action::misdirected}, {"GET", "https://a.example/x", "x", gateway, http_target_origin_action::accept}, {"GET", "http://a.example/x", "x", cleartext, http_target_origin_action::accept}, {"GET", "/x", "a.example", cleartext, http_target_origin_action::accept}, {"GET", "http://a.example/x", "x", secured, http_target_origin_action::accept}, {"CONNECT", "a.example:443", "a.example:443", secured, http_target_origin_action::accept}, {"GET", "/x", "", secured, http_target_origin_action::accept}}}) {
        EXPECT_EQ(decide_origin(method, target, host, conn).action_, action) << target << " " << host;
    }
    const auto ftp_req = ruvia::test::unwrap_request(make_http_request({.method_ = "GET", .target_ = "/x", .protocol_version_ = http_protocol_version::http2, .scheme_ = "ftp", .authority_ = "a.example"}));
    EXPECT_TRUE(plan_http_target_origin(ftp_req, cleartext).action() == http_target_origin_action::misdirected && plan_http_target_origin(ftp_req, secured).action() == http_target_origin_action::misdirected && plan_http_target_origin(ftp_req, gateway).action() == http_target_origin_action::accept);

    // DNS reference names (including absolute-form precedence, OPTIONS *, and RFC 3986 percent-decoding).
    for (const auto& [method, target, host, expected_host] : std::array<std::tuple<std::string_view, std::string_view, std::string_view, std::string_view>, 5>{{{"GET", "/x", "Example.COM.:8443", "Example.COM"}, {"GET", "https://b.example/x", "a.example", "b.example"}, {"OPTIONS", "*", "a.example", "a.example"}, {"GET", "/x", "%6Cocalhost%2E:8443", "localhost"}, {"GET", "https://%6Cocalhost/x", "localhost", "localhost"}}}) {
        const auto dec = decide_origin(method, target, host, secured);
        EXPECT_TRUE(dec.action_ == http_target_origin_action::verify_certificate && dec.host_kind_ == http_target_host_kind::dns_name && dec.host_ == expected_host && dec.address_.empty()) << host;
    }
    constexpr std::array<std::uint8_t, 4> ipv4_bytes{192, 0, 2, 7};
    for (const std::string_view host : {"192.0.2.%37:443", "192.0.2.7:443"}) {
        const auto dec = decide_origin("GET", "/x", host, secured);
        EXPECT_TRUE(dec.action_ == http_target_origin_action::verify_certificate && dec.host_kind_ == http_target_host_kind::ipv4 && std::ranges::equal(dec.address_, ipv4_bytes)) << host;
    }
    constexpr std::array<std::uint8_t, 16> ipv6_bytes{0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    const auto ipv6 = decide_origin("GET", "/x", "[2001:db8::1]", secured);
    EXPECT_TRUE(ipv6.action_ == http_target_origin_action::verify_certificate && ipv6.host_kind_ == http_target_host_kind::ipv6 && std::ranges::equal(ipv6.address_, ipv6_bytes) && ipv6.host_.empty());

    // IPvFuture and invalid DNS reference identifiers (RFC 1034/1123, RFC 9525 §6.2) fail closed as misdirected.
    for (const std::string_view bad : {"[v1.x]", ".example.com", "%2Eexample.com", "*.wild.test", "Example.COM..", "example..com", "-example.com", "example-.com", "192.0.2.7.", "192.0.2.7%2E"}) {
        EXPECT_EQ(decide_origin("GET", "/x", bad, secured).action_, http_target_origin_action::misdirected) << bad;
    }
}

// --- Field syntax, outbound admission, methods, expectations, and quoted strings ---

TEST(Ruvia, http_header_and_outbound_field_validation) {
    for (const std::string_view name : {"Content-Type", "X-Custom-Header", "a"}) {
        EXPECT_TRUE(is_valid_http_header_name(name));
    }
    for (const std::string_view bad : std::array<std::string_view, 6>{"", "X Y", "X:Y", "(comment)", "a@b", std::string_view("a\rb", 3)}) {
        EXPECT_FALSE(is_valid_http_header_name(bad));
    }
    for (const std::string_view val : {"text/html; charset=utf-8", "a b", ""}) {
        EXPECT_TRUE(is_valid_http_header_value(val));
    }
    for (const std::string_view bad : std::array<std::string_view, 8>{" leading", "trailing ", "\ttab", "tab\t", std::string_view("a\rb", 3), std::string_view("a\nb", 3), std::string_view("a\r\nInjected: x", 14), std::string_view("a\0b", 3)}) {
        EXPECT_FALSE(is_valid_http_header_value(bad));
    }
    EXPECT_TRUE(http_trim_ows(" \t text/plain \t") == "text/plain" && http_trim_ows("\ntext/plain\n") == "\ntext/plain\n");
    EXPECT_FALSE(is_valid_http_serialized_origin("null") || is_valid_http_serialized_origin("https://example.com http://other.example"));

    for (const std::string_view bad : std::array<std::string_view, 7>{"", "X Y", "X:Y", ":authority", "X-Name ", "\tX-Name", std::string_view("X\0Name", 6)}) {
        EXPECT_FALSE(is_valid_http_request_application_field(bad, "value") || is_valid_http_response_field(bad, "value"));
    }
    for (const std::string_view bad : {" leading", "trailing ", "\tleading", "trailing\t", " ", "\t"}) {
        EXPECT_FALSE(is_valid_http_request_application_field("X-Extension", bad) || is_valid_http_response_field("X-Extension", bad));
    }
    // Exhaustive byte scan for short and long values: HTAB, SP, VCHAR, and obs-text allowed; CTLs and DEL rejected.
    for (const std::size_t size : {std::size_t{3}, std::size_t{40}}) {
        std::string value(size, 'a');
        for (unsigned byte = 0; byte < 256; ++byte) {
            value[size / 2] = static_cast<char>(byte);
            const bool allowed = byte == '\t' || (byte >= 0x20 && byte != 0x7f);
            EXPECT_TRUE(is_valid_http_request_application_field("X-Extension", value) == allowed && is_valid_http_response_field("X-Extension", value) == allowed);
        }
    }
    EXPECT_TRUE(is_valid_http_request_application_field("X-Extension", "") && is_valid_http_response_field("X-Extension", "") && is_valid_http_request_application_field("X-!#$%&'*+-.^_`|~", "a b\tc") && is_valid_http_response_field("X-!#$%&'*+-.^_`|~", "a b\tc"));

    // Protocol-owned names cannot be injected via request application fields (even with valid values).
    for (const std::string_view name : {"Host", "hOsT", "Content-Length", "cOnTeNt-LeNgTh", "Transfer-Encoding", "tRaNsFeR-EnCoDiNg", "Trailer", "tRaIlEr", "Expect", "eXpEcT", "Connection", "cOnNeCtIoN", "Keep-Alive", "kEeP-aLiVe", "Proxy-Connection", "pRoXy-CoNnEcTiOn", "TE", "tE", "Upgrade", "uPgRaDe"}) {
        EXPECT_FALSE(is_valid_http_request_application_field(name, "value") || is_valid_http_request_application_field(name, ""));
    }
    for (const auto& f : std::array<http_header_view, 10>{{{"Host", "example.test"}, {"Content-Length", "0"}, {"Transfer-Encoding", "chunked"}, {"Trailer", "Digest"}, {"Expect", "100-continue"}, {"Connection", "close"}, {"Keep-Alive", "timeout=5"}, {"Proxy-Connection", "keep-alive"}, {"TE", "trailers"}, {"Upgrade", "websocket"}}}) {
        EXPECT_FALSE(is_valid_http_request_application_field(f.name(), f.value()));
    }
    EXPECT_TRUE(is_valid_http_request_application_field("X-Host", "example.test") && is_valid_http_request_application_field("Expect-Extension", "100-continue"));

    // Known sender semantics for request application fields and response fields.
    for (const auto& f : std::array<http_header_view, 19>{{{"Content-Type", ""}, {"cOnTeNt-TyPe", "text plain"}, {"Content-Type", "*/plain"}, {"Content-Type", "text/plain; charset"}, {"Content-Type", "text/plain; charset="}, {"Content-Type", "text/plain; charset =utf-8"}, {"Content-Type", "text/plain; charset=utf-8; CHARSET=latin1"}, {"Content-Type", "text/plain; charset=\"unfinished"}, {"Origin", ""}, {"oRiGiN", "https://example.test/path"}, {"Origin", "null https://example.test"}, {"Origin", "https://first.test\thttps://second.test"}, {"Access-Control-Request-Method", ""}, {"aCcEsS-cOnTrOl-ReQuEsT-mEtHoD", "GET, POST"}, {"Access-Control-Request-Headers", ""}, {"aCcEsS-cOnTrOl-ReQuEsT-hEaDeRs", "X-Good, Bad Header"}, {"cOnTeNt-EnCoDiNg", "gzip;level=9"}, {"Content-Encoding", ",gzip"}, {"Content-Encoding", "gzip,"}}}) {
        EXPECT_FALSE(is_valid_http_request_application_field(f.name(), f.value())) << f.name() << ": " << f.value();
    }
    for (const auto& f : std::array<http_header_view, 10>{{{"Content-Type", "text/plain; charset=\"utf-8\""}, {"content-type", "application/x-example"}, {"Content-Type", "application/example; extension=\"\""}, {"Origin", "null"}, {"origin", "https://first.test https://second.test"}, {"Access-Control-Request-Method", "CUSTOM"}, {"Access-Control-Request-Headers", "X-First, X-Second"}, {"Content-Encoding", "gzip, br"}, {"content-encoding", "example-extension"}, {"X-Extension", "not a media type"}}}) {
        EXPECT_TRUE(is_valid_http_request_application_field(f.name(), f.value())) << f.name() << ": " << f.value();
    }
    EXPECT_TRUE(is_valid_http_request_application_field("Content-Encoding", ""));
    EXPECT_TRUE(is_valid_http_response_field("Content-Encoding", ""));
    for (const auto& f : std::array<http_header_view, 11>{{{"Content-Type", ""}, {"cOnTeNt-TyPe", "text plain"}, {"Content-Type", "*/plain"}, {"Content-Type", "text/plain; charset="}, {"Content-Type", "text/plain; charset=utf-8; CHARSET=latin1"}, {"Content-Type", "text/plain; charset=\"unfinished"}, {"cOnTeNt-EnCoDiNg", "gzip;level=9"}, {"Content-Encoding", ",gzip"}, {"Content-Encoding", "gzip,"}, {"Trailer", "Content-Length"}, {"tRaIlEr", "bad name"}}}) {
        EXPECT_FALSE(is_valid_http_response_field(f.name(), f.value())) << f.name() << ": " << f.value();
    }
    for (const auto& f : std::array<http_header_view, 7>{{{"Content-Type", "text/plain; charset=\"utf-8\""}, {"content-type", "application/x-example"}, {"Content-Type", "application/example; extension=\"\""}, {"Content-Encoding", "gzip, br"}, {"content-encoding", "example-extension"}, {"Trailer", "ETag, X-Checksum"}, {"X-Extension", "not a media type"}}}) {
        EXPECT_TRUE(is_valid_http_response_field(f.name(), f.value())) << f.name() << ": " << f.value();
    }
    for (const auto& f : std::array<http_header_view, 6>{{{"ETag", "unquoted"}, {"ETag", R"("a", "b")"}, {"Vary", "\"Origin\""}, {"Accept-Ranges", ""}, {"Accept-Ranges", "bytes,"}, {"Allow", "GET,,HEAD"}}}) {
        EXPECT_FALSE(is_valid_http_response_field(f.name(), f.value())) << f.name() << ": " << f.value();
    }
    EXPECT_TRUE(is_valid_http_response_field("ETag", "W/\"\""));
    EXPECT_TRUE(is_valid_http_response_field("Vary", ""));
    EXPECT_TRUE(is_valid_http_response_field("Accept-Ranges", "bytes, exampleunit"));
    EXPECT_TRUE(is_valid_http_response_field("Accept-Ranges", "NoNe"));
    EXPECT_FALSE(is_valid_http_response_field("Accept-Ranges", "bytes, NONE"));
    EXPECT_FALSE(is_valid_http_response_field("Accept-Ranges", "none, exampleunit"));
    // Fields owned by the request writer can still have response semantics.
    for (const auto& f : {http_header_view{"Content-Length", "0"}, {"Connection", "close"}, {"Upgrade", "websocket"}}) {
        EXPECT_TRUE(is_valid_http_response_field(f.name(), f.value()) && !is_valid_http_request_application_field(f.name(), f.value())) << f.name();
    }
}

TEST(Ruvia, generated_fields_respect_request_and_response_roles) {
    http_response response;
    for (const auto field : {http_header_view{"Host", "example.test"}, {"From", "robot@example.test"}, {"TE", "trailers"}, {"Expect", "100-continue"}, {"cOoKiE", "a=b"}, {"Authorization", "Basic YTpi"}, {"Proxy-Authorization", "Basic YTpi"}, {"User-Agent", "client/1"}, {"Origin", "https://example.test"}, {"Access-Control-Request-Method", "GET"}, {"Access-Control-Request-Headers", "X-Mode"}, {"Referer", "/"}, {"If-None-Match", "*"}, {"Range", "bytes=0-1"}, {"Accept-Language", "en"}, {"Accept-Charset", "utf-8"}, {"Max-Forwards", "1"}, {"Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ=="}}) {
        SCOPED_TRACE(field.name());
        EXPECT_FALSE(is_valid_http_response_field(field.name(), field.value()));
        EXPECT_THROW(response.header(field.name(), field.value()), std::invalid_argument);
    }
    for (const auto field : {http_header_view{"Age", "60"}, {"Server", "origin/1"}, {"Expires", "Sun, 06 Nov 1994 08:49:37 GMT"}, {"Allow", "GET"}, {"Location", "/"}, {"Vary", "Origin"}, {"Retry-After", "120"}, {"Accept-Ranges", "bytes"}, {"cOntEnt-DisPosition", "attachment"}, {"sEt-CoOkIe", "a=b"}, {"WWW-Authenticate", "Basic realm=\"test\""}, {"Proxy-Authenticate", "Basic realm=\"test\""}, {"Access-Control-Allow-Origin", "*"}, {"Sec-WebSocket-Accept", "s3pPLMBiTxaQ9kYGzzhZRbK+xOo="}}) {
        SCOPED_TRACE(field.name());
        EXPECT_FALSE(is_valid_http_request_application_field(field.name(), field.value()));
        EXPECT_TRUE(is_valid_http_response_field(field.name(), field.value()));
    }
    for (const auto field : {http_header_view{"Accept", "text/plain"}, {"Accept-Encoding", "gzip"}, {"Content-Range", "bytes 0-1/4"}, {"Last-Modified", "Sun, 06 Nov 1994 08:49:37 GMT"}, {"Via", "1.1 proxy"}}) {
        SCOPED_TRACE(field.name());
        EXPECT_TRUE(is_valid_http_request_application_field(field.name(), field.value()));
        EXPECT_TRUE(is_valid_http_response_field(field.name(), field.value()));
    }
}

TEST(Ruvia, generated_from_contains_one_rfc5322_mailbox) {
    EXPECT_TRUE(is_valid_http_request_application_field("From", R"(a@b (east\, west))"));
    for (const auto value : {"spider-admin@example.org", "a.b+c/=?{}@sub.example", "<robot@example.org>", "Web Robot <bot@[IPv6:2001:db8::1]>", R"("Last, First" <"a@b\"c"@example.org>)", R"((owner) a (b(c\))) @ [127.0.0.1] (team))", "\"\"@example", "Bot\t(comment) <user@host>"}) {
        EXPECT_TRUE(is_valid_http_request_application_field("fRoM", value)) << value;
    }
    for (const auto value : {"", "robot", "@example.org", "robot@", "x@y.", ".a@b", "x..y@host", "x@a..b", "a@b@c", "a@b, c@d", "Bot: a@b;", "a b@host", "Bot <x@y", "<x@y> z", "<@relay:a@b>", "A. Bot <x@y>", "a.\"b\"@c", "x@[a[b]", "x@[a\\b]", "x@[a", "x@y(open", "x@y)", "\"open@host", "a@\x80", "\"\x80\"@host", "a@host(\x80)"}) {
        EXPECT_FALSE(is_valid_http_request_application_field("From", value)) << value;
    }
}

TEST(Ruvia, request_validator_fields_use_sender_grammar_only_on_generation) {
    EXPECT_TRUE(is_valid_http_request_application_field("eTaG", "W/\"a,b\""));
    EXPECT_FALSE(is_valid_http_request_application_field("ETag", "\"a\", \"b\""));
    EXPECT_FALSE(is_valid_http_request_application_field("Last-Modified", "Sunday, 06-Nov-94 08:49:37 GMT"));
    constexpr http_header_view received[]{{"From", "old"}, {"from", "user@example.org"}, {"ETag", "first"}, {"etag", "second"}, {"Last-Modified", "unknown"}, {"last-modified", "again"}};
    const auto request = make_http_request("GET", "/", received);
    ASSERT_TRUE(request.has_value());
    for (const auto name : {"From", "ETag", "Last-Modified"}) {
        EXPECT_EQ(request->unique_header(name).status_, unique_lookup_status::repeated);
    }
}

TEST(Ruvia, origin_field_requires_uri_host_syntax_beyond_whatwg_serialization) {
    for (const auto origin : {"https://a\"b.test", "https://a`b.test", "https://a{b}.test", "https://a}b.test:8443"}) {
        EXPECT_TRUE(is_valid_http_serialized_origin(origin)) << origin;
        EXPECT_FALSE(is_valid_http_request_application_field("Origin", origin)) << origin;
    }
    EXPECT_FALSE(is_valid_http_request_application_field("Origin", "https://a.test https://b{c}.test"));
    EXPECT_TRUE(is_valid_http_request_application_field("Origin", "https://a_b.test http://127.0.0.1 https://[::1]:8443"));
}

TEST(Ruvia, generated_products_require_a_first_product_and_separated_comments) {
    for (const auto value : {"tool", "tool/1.0 lib/2.1", "tool\t()  name", "tool (outer (nested) \\(a\\) \\\\) lib", "tool (\x80\t\xff)"}) {
        SCOPED_TRACE(value);
        EXPECT_TRUE(is_valid_http_request_application_field("User-Agent", value));
        EXPECT_TRUE(is_valid_http_response_field("Server", value));
    }
    for (const auto value : {"", "(comment)", "tool/", "tool/1/2", "tool(v1)", "tool (v1)lib", "tool (a)(b)", "tool (nested (b)", "tool (a\\)", "tool (a\\", "tool () )", "tool, lib", R"(tool (outer (a\,b)))", R"(tool (\"note\"))"}) {
        SCOPED_TRACE(value);
        EXPECT_FALSE(is_valid_http_request_application_field("user-agent", value));
        EXPECT_FALSE(is_valid_http_response_field("sErVeR", value));
    }
}

TEST(Ruvia, generated_via_parses_protocol_received_by_and_nested_comments) {
    for (const auto value : {"", "1.1 edge", "HTTP/1.0 edge:00080, 2 192.0.2.7:8080 (a,b)", "relay/v1-beta\tgw_1\t(east, (build \\) 7)), 3 regional", "1.1 proxy:", "1.1 gw:999999"}) {
        SCOPED_TRACE(value);
        EXPECT_TRUE(is_valid_http_request_application_field("vIa", value));
        EXPECT_TRUE(is_valid_http_response_field("Via", value));
    }
    for (const auto value : {",", "1.1", "/1.1 gw", "HTTP/ gw", "a/b/c gw", "1.1 :80", "1.1 gw:abc", "1.1 [bad]", "1.1 [2001:db8::7]:8080", "1.1 gw:80:90", "1.1 gw(extra)", "1.1 gw () ()", "1.1 gw (a,b", R"(1.1 gw (a\,b))", ",1.1 gw", "1.1 gw,", "1.1 gw,, 2 second"}) {
        SCOPED_TRACE(value);
        EXPECT_FALSE(is_valid_http_request_application_field("Via", value));
        EXPECT_FALSE(is_valid_http_response_field("via", value));
    }
}

TEST(Ruvia, generated_origin_rejects_only_consecutive_duplicates) {
    EXPECT_FALSE(is_valid_http_request_application_field("Origin", "https://a.test https://b.test https://b.test"));
    EXPECT_TRUE(is_valid_http_request_application_field("Origin", "https://a.test https://b.test https://a.test"));
}

TEST(Ruvia, generated_uri_fields_distinguish_fragments_schemes_and_userinfo) {
    for (const auto value : {"", "about:blank", "?p=1", "../a@b,c?q=a%23b", "//[::1]:8443", "HTTP://example.test/path@x", "mailto:user@example.test", "WS://example.test", "wss://[::1]:443/chat?room=%23a"}) {
        SCOPED_TRACE(value);
        EXPECT_TRUE(is_valid_http_request_application_field("Referer", value));
        EXPECT_TRUE(is_valid_http_request_application_field("Content-Location", value));
        EXPECT_TRUE(is_valid_http_response_field("Content-Location", value));
        EXPECT_TRUE(is_valid_http_response_field("Location", value));
    }
    for (const auto value : {"#part", "/page#", "https://example.test/a#fragment"}) {
        SCOPED_TRACE(value);
        EXPECT_TRUE(is_valid_http_response_field("Location", value));
        EXPECT_FALSE(is_valid_http_request_application_field("Referer", value));
        EXPECT_FALSE(is_valid_http_request_application_field("Content-Location", value));
        EXPECT_FALSE(is_valid_http_response_field("Content-Location", value));
    }
    for (const auto value : {"http:user@host", "https:///a", "HTtp://user@host/", "//@host", "//user:pass@[::1]/", "https://[::1]x/", "1x:a", "/a b", "/x%2", "/bad#frag#more", "ws:path", "wss:///chat", "ws://user@host/", "WsS://host/#", "ws://host/chat#part", "ftp:/file", "FTP:///file", "ftp://:21/file", "ftp://user@/file"}) {
        SCOPED_TRACE(value);
        EXPECT_FALSE(is_valid_http_request_application_field("rEfErEr", value));
        EXPECT_FALSE(is_valid_http_request_application_field("Content-Location", value));
        EXPECT_FALSE(is_valid_http_response_field("cONTENT-location", value));
        EXPECT_FALSE(is_valid_http_response_field("location", value));
    }
    EXPECT_TRUE(is_valid_http_response_field("Location", "ftp://user@host:99999/path"));
    EXPECT_FALSE(is_valid_http_request_application_field("Referer", "ftp://user@host/path"));
}

TEST(Ruvia, generated_forwarded_fields_validate_each_element_after_unescaping) {
    EXPECT_FALSE(is_valid_http_response_field("Forwarded", "for=unknown"));
    // Forwarded host imports Host syntax; only node-port has a five-digit limit.
    EXPECT_TRUE(is_valid_http_request_application_field("Forwarded", R"(host="example.test:123456";for="unknown:99999")"));
    EXPECT_FALSE(is_valid_http_request_application_field("Forwarded", R"(host="example.test:123456";for="unknown:123456")"));
    for (const auto value : {"for=192.0.2.43;proto=http;by=203.0.113.43", R"(FoR="\[2001:db8::1\]\:8443";By="_edge:_tls";proto="ht\tps")", R"(;for=unknown;;host="[::1]:443";,  for="_a-b.C_0:00001";host=example.test)", R"(for="UNKNOWN:_p";proto=coap+tcp;ext="a,b;ext=x";other="")"}) {
        EXPECT_TRUE(is_valid_http_request_application_field("Forwarded", value)) << value;
    }
    for (const auto value : {"", "for=unknown,", ",for=unknown", "for=unknown,,by=_edge", "for=unknown; proto=https", "for =unknown", "flag", "for=", "for=unknown;FOR=192.0.2.1", "ext=a;for=unknown;EXT=b", R"(by=unknown;By="unknown")", "for=proxy", "by=_", "for=_bad+", "for=192.0.2.1:443", R"(for="[192.0.2.1]")", R"(by="[fe80::1%0]")", R"(for="unknown:123456")", R"(by="_edge:_")", R"(proto="ht\/tp")", "proto=1http", R"(host="user\@example.test")", R"(host="example.test:bad")", R"(for=unknown;ext="unfinished)"}) {
        EXPECT_FALSE(is_valid_http_request_application_field("fOrWaRdEd", value)) << value;
    }
}

TEST(Ruvia, generated_alternative_service_fields_enforce_direction_and_whole_lists) {
    EXPECT_FALSE(is_valid_http_request_application_field("Alt-Svc", "clear"));
    EXPECT_FALSE(is_valid_http_response_field("Alt-Used", "alt.example"));
    for (const auto value : {"alt.example", "[::1]:8443", "alt%2Eexample:443"}) {
        EXPECT_TRUE(is_valid_http_request_application_field("aLt-uSeD", value)) << value;
    }
    for (const auto value : {"", ":443", "user@alt.example", "alt.example/path", "[::1", "alt.example:http"}) {
        EXPECT_FALSE(is_valid_http_request_application_field("Alt-Used", value)) << value;
    }
    for (const auto value : {"clear", R"(h3=":1", h2="alt.example:65535"; ma=0; persist=1)", R"(http%2F1.1="[::1]:80"; x="a,b;c\"d\\e")", R"(h3=":443"; ma="360"; persist="1")", R"(clear=":80")"}) {
        EXPECT_TRUE(is_valid_http_response_field("aLt-SvC", value)) << value;
    }
    for (const auto value : {"", "CLEAR", "clear, clear", "h3", R"(clear, h3=":443")", R"(h3=":443",)", R"(h3=":443", , h2=":80")", R"(%68%33=":443")", R"(http%2f1.1=":80")", R"(h3 =":443")", "h3=:443", R"(h3="host")", R"(h3=":0")", R"(h3=":65536")", R"(h3="a@b:443")", R"(h3="al%tx:443")", R"(h3="[1:2]:443")", R"(h3="[v2.]:443")", R"(h3="[vF.a:443")", R"(h3="[::1]x:443")", R"(h3=":443"; ma=-1)", R"(h3=":443"; ma=1; MA=2)", R"(h3=":443"; persist=2)", R"(h3=":443"; flag)", R"(h3=":443"; ext="unfinished)"}) {
        EXPECT_FALSE(is_valid_http_response_field("Alt-Svc", value)) << value;
    }
}

TEST(Ruvia, generated_capsule_indications_require_a_boolean_item) {
    for (const auto value : {"?0", "?1", "?1;ext=\"a,b\""}) {
        EXPECT_TRUE(is_valid_http_request_application_field("Capsule-Protocol", value));
        EXPECT_TRUE(is_valid_http_response_field("Capsule-Protocol", value));
    }
    for (const auto value : {"1", "true", "?2", "?1, ?1", "?0;key=", "?1;flag=?1", "?1;bytes=:YQ:", "?1;at=@0", R"(?0;label=%"demo")"}) {
        EXPECT_FALSE(is_valid_http_request_application_field("capsule-protocol", value));
        EXPECT_FALSE(is_valid_http_response_field("CAPSULE-PROTOCOL", value));
    }
}

TEST(Ruvia, generated_priority_and_digest_preferences_check_dictionary_member_types) {
    for (const auto field : {http_header_view{"Priority", "u=0, i"}, {"priority", "u=7;flag, i=?0, ext=(?1 :YQ==:);v=1"}, {"Want-Content-Digest", "sha-256=0, sha-512=10"}, {"want-repr-digest", "custom=5;flag"}}) {
        SCOPED_TRACE(field.value());
        EXPECT_TRUE(is_valid_http_request_application_field(field.name(), field.value()));
        EXPECT_TRUE(is_valid_http_response_field(field.name(), field.value()));
    }
    for (const auto field : {http_header_view{"Priority", ""}, {"Priority", "u=-1"}, {"Priority", "u=8"}, {"Priority", "u=1.0"}, {"Priority", "i=1"}, {"Priority", "i=?1"}, {"Priority", "u=2, x=(token;flag=?1)"}, {"Priority", "ext=:YWJ=:"}, {"Priority", "i,"}, {"Want-Content-Digest", "sha-256=-1"}, {"want-content-digest", "sha-256=1.0"}, {"Want-Repr-Digest", "sha-512=11"}, {"want-repr-digest", "custom"}}) {
        SCOPED_TRACE(field.value());
        EXPECT_FALSE(is_valid_http_request_application_field(field.name(), field.value()));
        EXPECT_FALSE(is_valid_http_response_field(field.name(), field.value()));
    }
}

TEST(Ruvia, generated_structured_keys_are_unique_per_dictionary_and_parameter_scope) {
    for (const auto value : {"u=2, i, u=6", "x, x=?0", "x;tag=1;flag;tag=2", "x=(a;p=1;p=2)", "x=(a;p b;p);p;p=2"}) {
        EXPECT_FALSE(is_valid_http_request_application_field("Priority", value)) << value;
        EXPECT_FALSE(is_valid_http_response_field("Priority", value)) << value;
    }
    EXPECT_TRUE(is_valid_http_request_application_field("Priority", R"(x=(a;p b;p);p, y="x, y";p)"));
    EXPECT_FALSE(is_valid_http_request_application_field("Capsule-Protocol", "?1;a;b;a"));
    EXPECT_FALSE(is_valid_http_response_field("Accept-Query", "application/sql;v=one;v=two"));
    EXPECT_TRUE(is_valid_http_response_field("Accept-Query", "application/sql;v=one, text/plain;v=two"));
    EXPECT_FALSE(is_valid_http_response_field("CDN-Cache-Control", "max-age=30, max-age=60"));

    http_response response;
    response.header("Priority", R"(u=3, note="x, i")");
    response.header("priority", "i", http_response_header_mode::append);
    EXPECT_THROW(response.header("PRIORITY", "x, u=1", http_response_header_mode::append), std::invalid_argument);
    EXPECT_EQ(response.headers().size(), 2U);
    EXPECT_EQ(response.header("priority"), R"(u=3, note="x, i")");
}

TEST(Ruvia, generated_structured_maps_support_the_rfc_minimum_capacities) {
    std::string value = "ext";
    for (unsigned i = 0; i < 256; ++i) {
        value.append(";p").append(std::to_string(i));
    }
    for (unsigned i = 1; i < 1024; ++i) {
        value.append(", k").append(std::to_string(i));
    }
    EXPECT_TRUE(is_valid_http_request_application_field("Priority", value));
    value.replace(value.rfind("k1023"), 5, "k1");
    EXPECT_FALSE(is_valid_http_request_application_field("Priority", value));
}

TEST(Ruvia, generated_digest_trailers_check_keys_across_lines_and_appends) {
    http_request_trailers received_empty;
    ASSERT_EQ(received_empty.append_received(make_block({{"content-digest", ""}})), http_request_trailer_status::accepted);
    EXPECT_EQ(received_empty.append("Content-Digest", "a=:YQ==:"), http_request_trailer_status::invalid_field);
    ASSERT_EQ(received_empty.append("Repr-Digest", "a=:YQ==:"), http_request_trailer_status::accepted);
    ASSERT_EQ(received_empty.fields().size(), 2U);
    EXPECT_TRUE(received_empty.fields()[0].value().empty());
    EXPECT_EQ(received_empty.fields()[1].name(), "repr-digest");

    constexpr std::array fields{http_header_view{"Content-Digest", "a=:YQ==:"}, http_header_view{"Repr-Digest", "a=:Yg==:"}, http_header_view{"content-digest", "b=:Yg==:, a=:Yw==:"}};
    http_request_trailers trailers;
    EXPECT_EQ(trailers.append(fields), http_request_trailer_status::invalid_field);
    EXPECT_TRUE(trailers.fields().empty());
    ASSERT_EQ(trailers.append(std::span(fields).first(2)), http_request_trailer_status::accepted);
    EXPECT_EQ(trailers.append(std::span(fields).last(1)), http_request_trailer_status::invalid_field);
    EXPECT_EQ(trailers.append("Content-Digest", "b=:Yg==:"), http_request_trailer_status::accepted);
    EXPECT_EQ(trailers.fields().back().value(), "b=:Yg==:");
    EXPECT_TRUE(rejects_response_trailers(fields));
    const auto received = validate_http_response_trailers(fields, http_field_list_role::recipient);
    EXPECT_EQ(received.fields().back().value(), "b=:Yg==:, a=:Yw==:");
}

TEST(Ruvia, structured_field_generation_uses_canonical_separators) {
    for (const auto value : {"u=2,i", "u=2 , i", "u=2,  i", "i; flag", "x=( a)", "x=(a  b)", "x=(a )", "x=( )"}) {
        EXPECT_FALSE(is_valid_http_request_application_field("Priority", value)) << value;
        EXPECT_FALSE(is_valid_http_response_field("Priority", value)) << value;
    }
    EXPECT_TRUE(is_valid_http_response_field("Priority", R"(x=(), y=(a "b  c");flag)"));
    EXPECT_FALSE(is_valid_http_response_field("Accept-Query", "text/*,\t*/*"));
    EXPECT_FALSE(is_valid_http_request_application_field("Capsule-Protocol", "?1; flag"));
}

TEST(Ruvia, generated_structured_fields_use_canonical_numbers) {
    for (const auto value : {"u=-0", "u=02", "ext=-0.0", "ext=(1.00)", "i;weight=0.120", "ext=00.1"}) {
        EXPECT_FALSE(is_valid_http_request_application_field("Priority", value)) << value;
        EXPECT_FALSE(is_valid_http_response_field("Priority", value)) << value;
    }
    EXPECT_TRUE(is_valid_http_response_field("Priority", "u=0, ext=(-0.001 0.0 1.01);weight=0.12"));
}

TEST(Ruvia, generated_structured_fields_use_the_types_of_their_defining_rfc) {
    for (const auto value : {"u=3, ext=@123", R"(ext=%"demo")", "ext=(token @-1)", R"(ext=(token;label=%"demo"))", "ext=(token);at=@0"}) {
        SCOPED_TRACE(value);
        EXPECT_FALSE(is_valid_http_request_application_field("Priority", value));
        EXPECT_FALSE(is_valid_http_response_field("Priority", value));
    }
    EXPECT_FALSE(is_valid_http_response_field("CDN-Cache-Control", "max-age=60;at=@0"));
    EXPECT_FALSE(is_valid_http_request_application_field("Want-Content-Digest", R"(custom=5;label=%"demo")"));
    EXPECT_TRUE(is_valid_http_response_field("Priority", R"(ext="@123";label="100%")"));
}

TEST(Ruvia, generated_integrity_fields_require_byte_sequences_in_headers_and_trailers) {
    for (const auto name : {"Content-Digest", "rEpR-DiGeSt"}) {
        SCOPED_TRACE(name);
        http_request_trailers trailers;
        for (const auto value : {"", "SHA-256=:YWJj:", "sha-256", "sha-256=YWJj", "sha-256=:AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA==:", "sha-256=:AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA:", "sha-512=:YWJj:", "a=(:YWJj:)", "a=:YQ:", "a=:YQ=:", "a=:YR==:", "a=:YWJ=:", "a=:YQ==:, b=1", "a=:YQ==:;x=?1", "a=:YQ==:;at=@0", R"(a=:YQ==:;label=%"demo")"}) {
            SCOPED_TRACE(value);
            EXPECT_FALSE(is_valid_http_request_application_field(name, value));
            EXPECT_FALSE(is_valid_http_response_field(name, value));
            EXPECT_EQ(trailers.append(name, value), http_request_trailer_status::invalid_field);
            const std::array fields{http_header_view{name, value}};
            EXPECT_TRUE(rejects_response_trailers(fields));
        }
        constexpr std::string_view valid = "custom=:YQ==:;v=1, other=:YWI=:, third=:YWJj:";
        EXPECT_TRUE(is_valid_http_request_application_field(name, valid));
        EXPECT_TRUE(is_valid_http_response_field(name, valid));
        ASSERT_EQ(trailers.append(name, valid), http_request_trailer_status::accepted);
        ASSERT_EQ(trailers.fields().size(), 1U);
        EXPECT_EQ(trailers.fields()[0].value(), valid);
        const std::array fields{http_header_view{name, valid}};
        EXPECT_EQ(validate_http_response_trailers(fields).fields()[0].value(), valid);
    }
    const std::array received{http_header_view{"content-digest", "custom=:YQ:, sha-256=:YWJj:"}};
    http_request_trailers trailers;
    ASSERT_EQ(trailers.append_received(make_block({received[0]})), http_request_trailer_status::accepted);
    ASSERT_EQ(trailers.fields().size(), 1U);
    EXPECT_EQ(trailers.fields()[0].value(), received[0].value());
    EXPECT_EQ(validate_http_response_trailers(received, http_field_list_role::recipient).fields()[0].value(), received[0].value());
}

TEST(Ruvia, accept_weights_are_generated_last_but_received_in_any_position) {
    constexpr std::string_view ordered = R"(text/*;profile="a;q=0";Q=0.5, */*;q=0.1)";
    constexpr std::string_view reordered = R"(text/*;Q=0.5;profile="a;q=0", */*;q=0.1)";
    EXPECT_TRUE(is_valid_http_request_application_field("Accept", ordered));
    EXPECT_TRUE(is_valid_http_response_field("Accept", ordered));
    EXPECT_FALSE(is_valid_http_request_application_field("Accept", reordered));
    EXPECT_FALSE(is_valid_http_response_field("Accept", reordered));
    EXPECT_FALSE(is_valid_http_response_field("Accept", "text/plain;q=0.5;"));

    http_accept_match matching;
    matching.update_media_type(reordered, R"(text/plain;profile="a;q=0")");
    EXPECT_EQ(matching.quality(), 500);
    http_accept_match other;
    other.update_media_type(reordered, "text/plain");
    EXPECT_EQ(other.quality(), 100);
}

TEST(Ruvia, delsp_cannot_select_unrelated_text_representations) {
    EXPECT_EQ(media_quality({"text/*;delsp=yes;q=0, */*;q=0.4"}, "Text/CSV;DelSp=yes"), 400);
    EXPECT_EQ(media_quality({R"(text/html;delsp="a)", R"(b";q=0.9, text/*;q=0.2)"}, R"(text/html;delsp="a, b")"), 200);
    EXPECT_EQ(media_quality({"*/*;delsp=yes"}, "application/example;delsp=yes"), 1000);
}

TEST(Ruvia, accept_distinguishes_explicit_format_from_the_plain_text_default) {
    // RFC 9110 §12.5.1, Table 5 (verified erratum 7138).
    constexpr std::string_view field = "text/*;q=0.3, text/plain;q=0.7, text/plain;format=flowed, text/plain;format=fixed;q=0.4, */*;q=0.5";
    EXPECT_EQ(media_quality({field}, "text/plain;format=flowed"), 1000);
    EXPECT_EQ(media_quality({field}, "text/plain"), 700);
    EXPECT_EQ(media_quality({field}, "text/html"), 300);
    EXPECT_EQ(media_quality({field}, "image/jpeg"), 500);
    EXPECT_EQ(media_quality({field}, "text/plain;format=fixed"), 400);
    EXPECT_EQ(media_quality({field}, "text/html;level=3"), 300);

    EXPECT_EQ(media_quality({"text/plain;format=fixed", "text/plain;q=0"}, "text/plain"), 0);
    EXPECT_EQ(media_quality({"text/plain;q=0", "text/plain;format=fixed"}, "text/plain"), 0);
    EXPECT_EQ(media_quality({R"(text/plain;profile="a, b";q=0.2, text/plain;format=fixed;profile="a)", R"(b")"}, R"(text/plain;profile="a, b")"), 200);
}

TEST(Ruvia, outbound_negotiation_and_preconditions_validate_single_field_grammar) {
    for (const auto& field : {http_header_view{"Accept", ""}, {"Accept", R"(text/plain;profile="a,b";q=0.125, */*;q=0)"}, {"Accept-Encoding", ""}, {"Accept-Encoding", "gzip; Q=1., br, *;q=0"}, {"If-Match", ""}, {"If-None-Match", "*"}, {"If-Match", R"("a,b\", W/"v2")"}, {"If-Range", R"("v1")"}, {"If-Range", "Sat, 31 Dec 2016 23:59:60 GMT"}, {"If-Modified-Since", "Sun, 06 Nov 1994 08:49:37 GMT"}, {"If-Unmodified-Since", "Thu, 01 Jan 1970 00:00:00 GMT"}}) {
        EXPECT_TRUE(is_valid_http_request_application_field(field.name(), field.value())) << field.name() << ": " << field.value();
    }
    for (const auto& field : {http_header_view{"Accept", "text/html,,text/plain"}, {"Accept", "text/plain;q=0.1234"}, {"Accept", "text/plain;q=0;q=1"}, {"Accept-Encoding", "gzip; q=1.001"}, {"Accept-Encoding", "gzip;level=9"}, {"Accept-Encoding", "br,"}, {"If-Match", R"(,"v1")"}, {"If-None-Match", R"("v1",)"}, {"If-Match", R"("v1",, "v2")"}, {"If-None-Match", R"("v1", *)"}, {"If-Match", R"("v1" "v2")"}, {"If-None-Match", "unquoted"}, {"If-Range", R"(W/"weak")"}, {"If-Range", "*"}, {"If-Range", "Sun Nov  6 08:49:37 1994"}, {"If-Modified-Since", "Sunday, 06-Nov-94 08:49:37 GMT"}, {"If-Unmodified-Since", "Mon, 06 Nov 1994 08:49:37 GMT"}}) {
        EXPECT_FALSE(is_valid_http_request_application_field(field.name(), field.value())) << field.name() << ": " << field.value();
    }
}

TEST(Ruvia, outbound_language_ranges_charsets_and_forwarding_limits) {
    for (const auto value : {"", "*", "en, es-419; q=0.75, *;Q=0", "zh-Hant-TW", "abcdefgh-01234567-X"}) {
        EXPECT_TRUE(is_valid_http_request_application_field("Accept-Language", value)) << value;
    }
    for (const auto value : {"1en", "en1", "abcdefghi", "en-123456789", "en-", "-it", "de--DE", "en_US", "en-*", "*-US", "fr-\xE9", "en, ,de", "en; q=.5", "fr; q=1.001"}) {
        EXPECT_FALSE(is_valid_http_request_application_field("accept-language", value)) << value;
    }
    EXPECT_TRUE(is_valid_http_request_application_field("Accept-Charset", "utf-8, iso-8859-5;q=0.875, *;q=0"));
    for (const auto value : {"utf-8,", "us ascii", "utf-8;level=1", "utf-8;q=0.1234", "utf-8;q=1;q=0"}) {
        EXPECT_FALSE(is_valid_http_request_application_field("Accept-Charset", value)) << value;
    }
    for (const auto value : {"0", "007", "184467440737095516160"}) {
        EXPECT_TRUE(is_valid_http_request_application_field("Max-Forwards", value)) << value;
    }
    for (const auto value : {"", "+1", "-1", "1, 2", "184467440737095516160x"}) {
        EXPECT_FALSE(is_valid_http_request_application_field("max-forwards", value)) << value;
    }
}

TEST(Ruvia, generated_content_range_checks_bounds_without_limiting_positions_to_uint64) {
    for (const auto value : {"bytes 0-0/1", "ByTeS 42-43/*", "bytes */0", "bytes 18446744073709551616-18446744073709551617/18446744073709551618", "exampleunit 1.2-4.3/25", "pages 1-2/*", "pages */42"}) {
        EXPECT_TRUE(is_valid_http_request_application_field("Content-Range", value)) << value;
        EXPECT_TRUE(is_valid_http_response_field("Content-Range", value)) << value;
    }
    for (const auto value : {"", "none 0-1/2", "bytes=0-1", "bytes  0-1/2", "bytes 2-1/*", "bytes 0-1/1", "bytes */*", "bytes */-1", "bytes 0-1/2, bytes 2-3/4", "bytes 18446744073709551617-18446744073709551616/*", "pages 3-2/4", "pages 1-2/2", "pages abc", "pages a-b/total", "pages a, b-c/3"}) {
        EXPECT_FALSE(is_valid_http_request_application_field("cONTENT-rANGE", value)) << value;
        EXPECT_FALSE(is_valid_http_response_field("cONTENT-rANGE", value)) << value;
    }
}

TEST(Ruvia, generated_content_language_requires_tags_not_language_ranges) {
    for (const auto value : {"", "mi, en", "az-Arab,\tes-419, man-Nkoo-GN", "zh-cmn-Hans-CN", "de-CH-1901", "sl-rozaj-biske-1994", "en-a-abc-0-123-x-a-b", "en-0-abc-P-def", "de-u-ca-gregory-5-abc-x-5", "x-pig-latin", "X-a", "i-KLINGON", "en-GB-oed", "sgn-BE-FR", "zh-min-nan"}) {
        SCOPED_TRACE(value);
        EXPECT_TRUE(is_valid_http_request_application_field("Content-Language", value));
        EXPECT_TRUE(is_valid_http_response_field("content-language", value));
    }
    for (const auto value : {"*", "a", "x", "i-never", "en_US", "en;q=0.5", "en,,fr", ",en", "en,", "en-", "en-abcdefghi", "en-12", "en-a1b", "en-GB-Latn", "zh-cmn-gan", "de-CH-1901-1901", "sl-rozaj-biske-ROZAJ", "en-a", "en-a-b-abc", "en-a-bb-A-cc", "en-5-ab-u-ca-5-cd", "en-a-bb-x", "en-x-!"}) {
        SCOPED_TRACE(value);
        EXPECT_FALSE(is_valid_http_request_application_field("content-language", value));
        EXPECT_FALSE(is_valid_http_response_field("Content-Language", value));
    }
    EXPECT_TRUE(is_valid_http_request_application_field("Accept-Language", "*, a, en-12"));
}

TEST(Ruvia, outbound_dates_durations_and_response_negotiation_use_sender_grammar) {
    for (const auto name : {"Content-Encoding", "Accept-Encoding"}) {
        EXPECT_FALSE(is_valid_http_response_field(name, "X-GZIP"));
        EXPECT_FALSE(is_valid_http_response_field(name, "br, x-compress"));
        EXPECT_TRUE(is_valid_http_response_field(name, "gzip, compress, x-gzip2, x-compress2"));
    }
    constexpr std::string_view date = "Sun, 06 Nov 1994 08:49:37 GMT";
    EXPECT_TRUE(is_valid_http_request_application_field("Date", date));
    EXPECT_FALSE(is_valid_http_request_application_field("Date", "Mon, 06 Nov 1994 08:49:37 GMT"));
    EXPECT_FALSE(is_valid_http_request_application_field("Date", "Sunday, 06-Nov-94 08:49:37 GMT"));
    for (const auto name : {"Date", "Last-Modified", "Expires", "Retry-After"}) {
        EXPECT_TRUE(is_valid_http_response_field(name, date)) << name;
        EXPECT_FALSE(is_valid_http_response_field(name, "Sun, 6 Nov 1994 08:49:37 GMT")) << name;
        EXPECT_FALSE(is_valid_http_response_field(name, "Sun Nov  6 08:49:37 1994")) << name;
        EXPECT_FALSE(is_valid_http_response_field(name, "Sunday, 06-Nov-94 08:49:37 GMT")) << name;
    }
    for (const auto name : {"Age", "Retry-After"}) {
        EXPECT_TRUE(is_valid_http_response_field(name, "000184467440737095516160")) << name;
        EXPECT_FALSE(is_valid_http_response_field(name, "1, 2")) << name;
        EXPECT_FALSE(is_valid_http_response_field(name, "-1")) << name;
    }
    EXPECT_FALSE(is_valid_http_response_field("Expires", "0"));
    EXPECT_TRUE(is_valid_http_response_field("Accept", R"(application/json;profile="v1,v2";q=0.5, text/*)"));
    EXPECT_FALSE(is_valid_http_response_field("Accept", "text/plain, application"));
    EXPECT_TRUE(is_valid_http_response_field("Accept-Encoding", "identity, gzip;q=1.000"));
    EXPECT_FALSE(is_valid_http_response_field("Accept-Encoding", "br; q=0.1234"));
}

TEST(Ruvia, outbound_range_checks_bounds_without_a_representation_length) {
    for (const auto value : {"bytes=0-0, 2- \t, -0", "bytes= 0-999, 4500-5499, -1000", "ByTeS=00018446744073709551616-18446744073709551617", "bytes=-184467440737095516160", "exampleunit=1.2-4.3, segment:abc", "none-other=\t first"}) {
        EXPECT_TRUE(is_valid_http_request_application_field("rAnGe", value)) << value;
    }
    for (const auto value : {"", "bytes=", "bytes =0-1", "bytes=-", "bytes=-2,", "bytes=,0-", "bytes=\t,0-", "bytes=1-2,,4-5", "bytes=0 -2", "bytes=0-\t2", "bytes=- 2", "bytes=1--2", "bytes=2-1", "bytes=18446744073709551617-00018446744073709551616", "bytes=0-1x", "NoNe=0-1", "=0-1", "items =first", "items=bad name", "items=a,\x80", "items=a, ,b"}) {
        EXPECT_FALSE(is_valid_http_request_application_field("Range", value)) << value;
    }
}

TEST(Ruvia, generated_credentials_allow_one_scheme_with_token68_or_parameters) {
    for (const auto name : {"Authorization", "pRoXy-Authorization"}) {
        SCOPED_TRACE(name);
        for (const auto value : {"Negotiate", "Basic  YQ==", "Custom abc+/~", R"(Digest username="a,b", realm="a\"b", qop=auth)", "Custom a=1\t,\tb=\"\""}) {
            EXPECT_TRUE(is_valid_http_request_application_field(name, value)) << value;
        }
        for (const auto value : {"", "@scheme", "Basic\tYQ==", "Digest \ta=b", "Basic ==", "Basic YQ==, a=b", "Digest a =b", "Digest a= b", "Digest a=b,", "Digest a=b,,c=d", "Digest a=\"open", "Digest a=b, Bearer xyz"}) {
            EXPECT_FALSE(is_valid_http_request_application_field(name, value)) << value;
        }
    }
}

TEST(Ruvia, http_token68_distinguishes_data_and_padding) {
    for (const auto value : {"a", "09AZaz-._~+/", "a=", "A.b/9+===="}) {
        EXPECT_TRUE(is_valid_http_token68(value)) << value;
    }
    for (const std::string_view value : std::array<std::string_view, 8>{"", "==", "a=b", "a b", "a,b", "a%", "a\x80", std::string_view("a\0", 2)}) {
        EXPECT_FALSE(is_valid_http_token68(value)) << value;
    }
}

TEST(Ruvia, message_content_types_require_parameters_only_for_representations) {
    for (const auto value : {"message/partial;id=x;number=1", R"(Message/Partial; TOTAL="012"; ID="a@b"; Number="1\2")", "message/partial;id=x;number=18446744073709551616;total=18446744073709551617", "message/external-body;Access-Type=local-file;name=x"}) {
        EXPECT_TRUE(is_valid_http_content_type_field_value(value)) << value;
    }
    for (const auto value : {"message/partial;number=1", "message/partial;id=x", "message/partial;id=\"\";number=1", "message/partial;id=x;number=0", "message/partial;id=x;number=1;total=\"\"", "message/partial;id=x;number=18446744073709551617;total=18446744073709551616", "message/external-body", "message/external-body;access-type=\"\""}) {
        EXPECT_FALSE(is_valid_http_request_application_field("Content-Type", value)) << value;
        EXPECT_FALSE(is_valid_http_response_field("Content-Type", value)) << value;
    }
    EXPECT_TRUE(is_valid_http_request_application_field("Accept", "message/partial, message/external-body"));
    EXPECT_TRUE(is_valid_http_response_field("Accept-Patch", "message/partial, message/external-body"));
}

TEST(Ruvia, advertised_message_counts_are_optional_but_must_be_consistent) {
    for (const auto value : {R"(message/partial;total="02")", R"(message/partial;number="1")", R"(message/external-body;size="0")", R"(application/example;number="0")"}) {
        EXPECT_TRUE(is_valid_http_request_application_field("Accept", value)) << value;
        EXPECT_TRUE(is_valid_http_response_field("Accept-Patch", value)) << value;
        EXPECT_TRUE(is_valid_http_response_field("Accept-Query", value)) << value;
    }
    for (const auto value : {R"(message/partial;total="2";number="03")", R"(message/partial;number="0")", R"(message/partial;total="")", R"(message/external-body;size="-1")"}) {
        EXPECT_FALSE(is_valid_http_request_application_field("Accept", value)) << value;
        EXPECT_FALSE(is_valid_http_response_field("Accept-Patch", value)) << value;
        EXPECT_FALSE(is_valid_http_response_field("Accept-Query", value)) << value;
    }
}

TEST(Ruvia, advertised_message_parameters_validate_only_supplied_constraints_in_any_order) {
    for (const auto value : {"message/external-body;permission=READ-WRITE", "message/external-body;mode=octet;access-type=TFTP", R"(message/external-body;access-type="FTP";site=example.org)", "message/external-body;mode=custom;access-type=x-custom", "message/partial;id=x", R"(application/example;id="")"}) {
        EXPECT_TRUE(is_valid_http_request_application_field("Accept", value)) << value;
        EXPECT_TRUE(is_valid_http_response_field("Accept-Patch", value)) << value;
        EXPECT_TRUE(is_valid_http_response_field("Accept-Query", value)) << value;
    }
    for (const auto value : {R"(message/partial;id="")", R"(message/external-body;access-type="")", "message/external-body;permission=write", "message/external-body;mode=octet;access-type=ftp", R"(message/external-body;access-type="TFTP";mode=image)", "message/external-body;site=nickname;access-type=anon-ftp", R"(message/external-body;access-type=local-file;name="")", "message/external-body;url=relative;access-type=url"}) {
        EXPECT_FALSE(is_valid_http_request_application_field("Accept", value)) << value;
        EXPECT_FALSE(is_valid_http_response_field("Accept-Patch", value)) << value;
        EXPECT_FALSE(is_valid_http_response_field("Accept-Query", value)) << value;
    }
    EXPECT_TRUE(is_valid_http_response_field("Accept-Query", "message/external-body;access-type=ftp, message/external-body;mode=octet"));
    EXPECT_FALSE(is_valid_http_response_field("Accept-Query", "message/external-body;q=low"));
}

TEST(Ruvia, accept_message_counts_match_decoded_integers_without_overflow) {
    constexpr auto fragment = R"(message/partial;id=02;number="0\2";total=18446744073709551617)";
    EXPECT_EQ(media_quality({"*/*, message/*;number=2;q=0"}, fragment), 0);
    EXPECT_EQ(media_quality({R"(message/partial;number=002;total="01844674407370955161\7";q=0.4)"}, fragment), 400);
    EXPECT_EQ(media_quality({"message/partial;total=18446744073709551616"}, fragment), 0);
    EXPECT_EQ(media_quality({"message/partial;id=2"}, fragment), 0);
    EXPECT_EQ(media_quality({"message/*;size=000"}, "message/external-body;access-type=x-custom;size=0"), 1000);
    EXPECT_EQ(media_quality({"message/*;size=0"}, "message/external-body;access-type=x-custom"), 0);
    EXPECT_EQ(media_quality({"*/*;number=2"}, "application/example;number=02"), 0);
}

TEST(Ruvia, external_body_permission_and_transfer_mode_depend_on_access_type) {
    for (const auto parameters : {
             "ftp;mode=binary", "anon-ftp;mode=TENEX", "ftp;mode=local", "ftp;mode=local8x", "ftp;mode=octet",
             "tftp;mode=image", "tftp;mode=\"\"", "x-custom;permission=write", "ftp;permission=\"\""
         }) {
        const auto value = std::string("message/external-body;site=example.org;name=x;access-type=") + parameters;
        EXPECT_FALSE(is_valid_http_request_application_field("Content-Type", value)) << value;
        EXPECT_FALSE(is_valid_http_response_field("Content-Type", value)) << value;
    }
    for (const auto parameters : {
             R"(ftp;permission="Read\-Write";mode="Lo\cal8")", "anon-ftp;mode=ebcdic", "ftp;mode=ASCII",
             "tftp;mode=NetASCII", "tftp;mode=octet", "tftp;mode=MAIL", "x-custom;mode=custom;permission=read"
         }) {
        const auto value = std::string("message/external-body;site=example.org;name=x;access-type=") + parameters;
        EXPECT_TRUE(is_valid_http_content_type_field_value(value)) << value;
    }
}

TEST(Ruvia, external_body_size_is_an_optional_decimal_octet_count) {
    for (const auto size : {"0", "18446744073709551616", R"("0\1")"}) {
        EXPECT_TRUE(is_valid_http_content_type_field_value(std::string("message/external-body;access-type=x-custom;size=") + size));
    }
    for (const auto size : {"-1", "+2", "1.5", "12KB", R"("")", R"("1 2")"}) {
        const auto value = std::string("message/external-body;access-type=local-file;name=x;size=") + size;
        EXPECT_FALSE(is_valid_http_request_application_field("Content-Type", value)) << value;
        EXPECT_FALSE(is_valid_http_response_field("Content-Type", value)) << value;
    }
}

TEST(Ruvia, external_body_accept_uses_access_specific_defaults) {
    constexpr std::string_view ftp = R"(message/external-body;access-type="F\TP";site=example.org;name=x)";
    EXPECT_EQ(media_quality({"message/*;permission=READ;mode=ASCII;q=0.3, message/*;q=0.8"}, ftp), 300);
    EXPECT_EQ(media_quality({"*/*, message/external-body;mode=ascii;q=0"}, "message/external-body;access-type=anon-ftp;name=x;site=example.org"), 0);
    EXPECT_EQ(media_quality({"message/*;mode=netascii"}, "message/external-body;access-type=tftp;name=x;site=example.org"), 1000);
    EXPECT_EQ(media_quality({"message/*;mode=ascii"}, "message/external-body;access-type=ftp;name=x;site=example.org;mode=image"), 0);
    EXPECT_EQ(media_quality({"message/*;permission=read"}, "message/external-body;access-type=x-custom;permission=read-write"), 0);
    EXPECT_EQ(media_quality({"message/*;mode=ascii"}, "message/external-body;access-type=x-custom"), 0);
    EXPECT_EQ(media_quality({"message/*;mode=Blue"}, "message/external-body;access-type=x-custom;mode=blue"), 0);
    EXPECT_EQ(media_quality({"message/*;mode=Blue"}, "message/external-body;access-type=x-custom;mode=Blue"), 1000);
    EXPECT_EQ(media_quality({"message/*;mode=IMAGE"}, "message/external-body;mode=image;access-type=ftp"), 1000);
    EXPECT_EQ(media_quality({"message/*;mode=ascii"}, "message/external-body"), 0);
    EXPECT_EQ(media_quality({"message/*;permission=read;PERMISSION=read"}, ftp), 0);
}

TEST(Ruvia, external_body_url_requires_a_retrieval_scheme_and_encoded_octets) {
    for (const auto url : {"relative", R"("/path")", R"("1http:x")", R"("Ma ilto:user@example.org")", R"("https://example.org/%2")", R"("https://example.org/\"x")", R"("https://example.org/ ")"}) {
        const auto type = std::string("message/external-body;access-type=URL;url=") + url;
        EXPECT_FALSE(is_valid_http_content_type_field_value(type)) << type;
        EXPECT_FALSE(is_valid_http_response_field("Content-Type", type)) << type;
    }
    const std::string prefix = "message/external-body;access-type=url;url=\"https://example.org/";
    const auto full = prefix + std::string(20, 'x');
    EXPECT_TRUE(is_valid_http_request_application_field("Content-Type", full + "\""));
    EXPECT_FALSE(is_valid_http_request_application_field("Content-Type", full + "x\""));
    EXPECT_TRUE(is_valid_http_response_field("Content-Type", full + " %2 0\""));
    EXPECT_TRUE(is_valid_http_content_type_field_value(full + "x\""));
}

TEST(Ruvia, external_body_accept_compares_url_words_after_decoding) {
    constexpr std::string_view offer = R"(message/external-body;url="https://example.org/A,%2 0B";access-type="U\RL")";
    EXPECT_EQ(media_quality({"*/*, message/*;url=\"https://exa\tmple.org/A,%20B\";q=0"}, offer), 0);
    EXPECT_EQ(media_quality({R"(message/external-body;url="https://example.org/A)", R"(%20\ B";q=0.4)"}, offer), 400);
    EXPECT_EQ(media_quality({R"(message/*;url="https://example.org/a,%20B")"}, offer), 0);
    EXPECT_EQ(media_quality({R"(message/*;url="https://example.org/A, B")"}, offer), 0);
    EXPECT_EQ(media_quality({R"(message/*;url="ab")"}, R"(message/external-body;access-type=x-custom;url="a b")"), 0);
}

TEST(Ruvia, mail_server_locator_is_one_addr_spec_without_a_display_name) {
    for (const auto type : {R"(message/external-body;server="list@example.org";access-type=MAIL-SERVER)", R"(message/external-body;access-type=mail-server;server="\"a@b\"@[127.0.0.1]")"}) {
        EXPECT_TRUE(is_valid_http_content_type_field_value(type)) << type;
        EXPECT_TRUE(is_valid_http_response_field("Accept-Query", type)) << type;
    }
    for (const auto type : {"message/external-body;access-type=mail-server;server=list", R"(message/external-body;server="List <a@b>";access-type=mail-server)", R"(message/external-body;access-type=mail-server;server="a@b,c@d")"}) {
        EXPECT_FALSE(is_valid_http_content_type_field_value(type)) << type;
        EXPECT_FALSE(is_valid_http_request_application_field("Accept", type)) << type;
        EXPECT_FALSE(is_valid_http_response_field("Accept-Patch", type)) << type;
        EXPECT_FALSE(is_valid_http_response_field("Accept-Query", type)) << type;
    }
    EXPECT_TRUE(is_valid_http_response_field("Accept", "message/external-body;access-type=mail-server"));
    EXPECT_TRUE(is_valid_http_content_type_field_value("message/external-body;access-type=x-custom;server=list"));
}

TEST(Ruvia, external_body_requires_the_locator_for_its_access_type) {
    for (const auto value : {"message/external-body;access-type=ftp;name=x", "message/external-body;access-type=anon-ftp;site=example.org", R"(message/external-body;access-type="T\FTP";site="";name=x)", "message/external-body;access-type=local-file", "message/external-body;access-type=mail-server;subject=x", "message/external-body;access-type=url"}) {
        EXPECT_FALSE(is_valid_http_request_application_field("Content-Type", value)) << value;
        EXPECT_FALSE(is_valid_http_response_field("Content-Type", value)) << value;
    }
    for (const auto value : {"message/external-body;NAME=x;Site=example.org;access-type=FTP", R"(message/external-body;access-type=mail-server;server="list@example.org")", R"(message/external-body;access-type=URL;url="https://example.org/x")", "message/external-body;access-type=x-custom"}) {
        EXPECT_TRUE(is_valid_http_content_type_field_value(value)) << value;
    }
    EXPECT_TRUE(is_valid_http_request_application_field("Accept", "message/external-body;access-type=ftp"));
    EXPECT_TRUE(is_valid_http_response_field("Accept-Patch", "message/external-body;access-type=ftp"));

    constexpr std::string_view offer = "message/external-body;access-type=ftp;site=example.org;name=File;permission=read;mode=image";
    EXPECT_EQ(media_quality({R"(message/*;access-type="F\TP";permission=READ;mode=IMAGE)"}, offer), 1000);
    EXPECT_EQ(media_quality({"message/external-body;name=file"}, offer), 0);
    EXPECT_EQ(media_quality({R"(message/*;site="EXAMPLE\.ORG";q=0, */*)"}, offer), 0);
    EXPECT_EQ(media_quality({"message/*;site=EXAMPLE.ORG"}, "message/external-body;access-type=x-custom;site=example.org"), 0);
    EXPECT_EQ(media_quality({"application/example;access-type=FTP"}, "application/example;access-type=ftp"), 0);
}

TEST(Ruvia, external_body_transfer_site_requires_a_dns_host) {
    for (const auto site : {"nickname", "192.0.2.1", "bad..example", "example.org..", "-bad.example", R"("bad host.example")", R"("host.example:21")"}) {
        const auto type = std::string("message/external-body;access-type=anon-ftp;name=x;site=") + site;
        EXPECT_FALSE(is_valid_http_content_type_field_value(type)) << type;
        EXPECT_FALSE(is_valid_http_response_field("Content-Type", type)) << type;
    }
    EXPECT_TRUE(is_valid_http_request_application_field("Content-Type", R"(message/external-body;site="EXAMPLE\.org.";name=x;access-type=tftp)"));
    const std::string label(63, 'a');
    const auto prefix = "message/external-body;access-type=ftp;name=x;site=\"" + label + "." + label + "." + label + "\\.";
    EXPECT_TRUE(is_valid_http_content_type_field_value(prefix + label.substr(0, 61) + ".\""));
    EXPECT_FALSE(is_valid_http_content_type_field_value(prefix + label.substr(0, 62) + ".\""));
}

TEST(Ruvia, multipart_content_types_require_a_boundary_but_capability_lists_do_not) {
    for (const auto value : {"multipart/mixed", "MULTIPART/related; type=\"text/html\"", "multipart/form-data; boundary=wrong!", "multipart/x-custom; boundary=a; BOUNDARY=b", R"(multipart/mixed; boundary="bad ")"}) {
        SCOPED_TRACE(value);
        EXPECT_FALSE(is_valid_http_content_type_field_value(value));
        EXPECT_FALSE(is_valid_http_request_application_field("Content-Type", value));
        EXPECT_FALSE(is_valid_http_response_field("Content-Type", value));
    }
    constexpr std::string_view related = R"(Multipart/Related; type="text/html";; BOUNDARY="a\: b")";
    EXPECT_TRUE(is_valid_http_request_application_field("Content-Type", related));
    EXPECT_TRUE(is_valid_http_response_field("Content-Type", related));
    EXPECT_TRUE(is_valid_http_response_field("Content-Type", R"(multipart/related;boundary=B;TYPE="Application/Vnd.Example+Json")"));
    for (const auto value : {"multipart/related;boundary=B", "multipart/related;boundary=B;type=text", R"(multipart/related;boundary=B;type="text/*")", R"(multipart/related;boundary=B;type="text/html;charset=utf-8")"}) {
        EXPECT_FALSE(is_valid_http_request_application_field("Content-Type", value)) << value;
        EXPECT_FALSE(is_valid_http_response_field("Content-Type", value)) << value;
    }
    EXPECT_TRUE(is_valid_http_request_application_field("Accept", "multipart/related"));
    EXPECT_TRUE(is_valid_http_request_application_field("Accept", "multipart/mixed, multipart/*;q=0.5"));
    EXPECT_TRUE(is_valid_http_response_field("Accept-Patch", "multipart/mixed, text/plain"));
    EXPECT_FALSE(is_valid_http_response_field("Accept-Patch", "multipart/*"));
}

TEST(Ruvia, multipart_advertisements_validate_only_supplied_constraints) {
    for (const auto value : {R"(multipart/related;type="text/html")", "multipart/report;report-type=delivery-status", R"(multipart/signed;micalg="a,b")", R"(multipart/encrypted;protocol="application\/example")", R"(multipart/mixed;boundary="a\: b")"}) {
        EXPECT_TRUE(is_valid_http_request_application_field("Accept", value)) << value;
        EXPECT_TRUE(is_valid_http_response_field("Accept-Patch", value)) << value;
    }
    for (const auto value : {"multipart/related;type=text", "multipart/report;report-type=*", R"(multipart/signed;micalg="a,,b")", R"(multipart/encrypted;protocol="a/*")", "multipart/mixed;boundary=wrong!", "multipart/mixed;boundary=a;BOUNDARY=b"}) {
        EXPECT_FALSE(is_valid_http_request_application_field("Accept", value)) << value;
        EXPECT_FALSE(is_valid_http_response_field("Accept", value)) << value;
        EXPECT_FALSE(is_valid_http_response_field("Accept-Patch", value)) << value;
    }
    EXPECT_TRUE(is_valid_http_request_application_field("Accept", "multipart/*;boundary=B;q=0.5"));
    EXPECT_FALSE(is_valid_http_request_application_field("Accept", "multipart/*;boundary=wrong!;q=0.5"));
    EXPECT_FALSE(is_valid_http_request_application_field("Accept", "multipart/*;q=0.5;boundary=B"));
}

TEST(Ruvia, multipart_report_identifies_the_second_part_by_subtype) {
    constexpr std::string_view report = R"(Multipart/Report; boundary=B; REPORT-TYPE="Delivery-Status")";
    EXPECT_TRUE(is_valid_http_request_application_field("Content-Type", report));
    EXPECT_TRUE(is_valid_http_response_field("Content-Type", "multipart/report;boundary=B;report-type=global-delivery-status"));
    for (const auto value : {"multipart/report;boundary=B", "multipart/report;boundary=B;report-type=*", R"(multipart/report;boundary=B;report-type="message/delivery-status")", R"(multipart/report;boundary=B;report-type="")"}) {
        EXPECT_FALSE(is_valid_http_request_application_field("Content-Type", value)) << value;
        EXPECT_FALSE(is_valid_http_response_field("Content-Type", value)) << value;
    }
    EXPECT_TRUE(is_valid_http_request_application_field("Accept", "multipart/report"));
    EXPECT_EQ(media_quality({"multipart/*, multipart/report;report-type=delivery-status;q=0"}, report), 0);
    EXPECT_EQ(media_quality({"multipart/report;boundary=b"}, report), 0);
}

TEST(Ruvia, security_multipart_requires_control_parameters_only_for_representations) {
    constexpr std::string_view signed_type = R"(Multipart/Signed; micalg="a,b"; boundary=B; PROTOCOL="application/example")";
    constexpr std::string_view encrypted = R"(multipart/encrypted; protocol="application\/example"; boundary=B)";
    EXPECT_TRUE(is_valid_http_request_application_field("Content-Type", signed_type));
    EXPECT_TRUE(is_valid_http_response_field("Content-Type", encrypted));
    for (const auto value : {"multipart/encrypted;boundary=B", "multipart/signed;boundary=B;micalg=a", R"(multipart/signed;boundary=B;protocol="a/b")", R"(multipart/signed;boundary=B;protocol="a/b";micalg="a,,b")", R"(multipart/encrypted;boundary=B;protocol="a/b/c")", R"(multipart/encrypted;boundary=B;protocol="a/")", R"(multipart/encrypted;boundary=B;protocol="*/b")", "multipart/encrypted;boundary=B;protocol=app"}) {
        EXPECT_FALSE(is_valid_http_content_type_field_value(value)) << value;
    }
    EXPECT_TRUE(is_valid_http_request_application_field("Accept", "multipart/signed, multipart/encrypted"));
    constexpr std::string_view exclude = R"(multipart/*;protocol="APPLICATION/Example";q=0, */*)";
    EXPECT_EQ(media_quality({exclude}, signed_type), 0);
    EXPECT_EQ(media_quality({exclude}, encrypted), 0);
    EXPECT_EQ(media_quality({exclude}, R"(multipart/mixed;protocol="application/example";boundary=B)"), 1000);
    EXPECT_EQ(media_quality({"multipart/signed;boundary=b"}, signed_type), 0);
}

TEST(Ruvia, http_field_name_list_and_content_type_syntax) {
    http_field_name_list skipped(" , X-One,\tX-Two\t, ");
    EXPECT_TRUE(skipped.next() == "X-One" && skipped.next() == "X-Two" && !skipped.next() && skipped.valid());
    constexpr std::string_view borrowed = "\tX-One , X-Two";
    http_field_name_list names(borrowed);
    EXPECT_FALSE(names.valid());
    const auto first = names.next();
    ASSERT_TRUE(first && first->data() == borrowed.data() + 1 && !names.valid());
    const auto second = names.next();
    EXPECT_TRUE(second && second->data() == borrowed.data() + 9 && names.valid() && !names.next() && !names.next() && names.valid());
    http_field_name_list empty(" , \t, ");
    http_field_name_list invalid("X-Ok, bad name");
    EXPECT_TRUE(!empty.next() && empty.valid() && invalid.next() == "X-Ok" && !invalid.next() && !invalid.valid() && !invalid.next() && !invalid.valid());

    for (const auto& [in, out] : std::array<std::pair<std::string_view, std::string_view>, 4>{{{"application/json", "application/json"}, {"application/json; charset=utf-8", "application/json"}, {"application/json ; charset=utf-8", "application/json"}, {"", ""}}}) {
        EXPECT_EQ(http_media_type_only(in), out);
    }
    for (const std::string_view valid : {"text/plain;", "text/plain;;", "text/plain; \t; charset=utf-8; ;", R"(text/plain;;note="a;b";;charset="utf-8";)", R"(text/plain;;note="";)", "text/plain;q=invalid", R"(text/plain;q="0.5")"}) {
        EXPECT_TRUE(is_valid_http_content_type_field_value(valid)) << valid;
    }
    for (const std::string_view bad : {"text/plain;;charset;", "text/plain;;charset=;", "text/plain;;=utf-8;", "text/plain;;charset =utf-8;", "text/plain;;charset= utf-8;", "text/plain;;charset=utf-8;;CHARSET=utf-8;", "text/plain;;note=\"unterminated;", R"(text/plain;note="closed"suffix)", "text/plain;note=a/b"}) {
        EXPECT_FALSE(is_valid_http_content_type_field_value(bad)) << bad;
    }
    constexpr std::string_view cal = R"(text/calendar;component=VEVENT;Component="VTODO";optinfo=accepted;optinfo=declined)";
    http_response resp;
    resp.header("Content-Type", cal);
    EXPECT_TRUE(is_valid_http_content_type_field_value(cal) && resp.header("Content-Type") == cal);
    EXPECT_FALSE(is_valid_http_content_type_field_value("text/calendar;method=REQUEST;Method=REPLY") || is_valid_http_content_type_field_value("text/plain;component=VEVENT;Component=VTODO"));
}

TEST(Ruvia, calendar_parameters_validate_each_decoded_identifier) {
    for (const auto type : {R"(Text/Calendar;METHOD="RE\QUEST";component=X-2;component="VTODO";optinfo=busy-1)", "text/calendar;note=\"a b\"", "application/example;method=a_b"}) {
        EXPECT_TRUE(is_valid_http_content_type_field_value(type)) << type;
    }
    for (const auto type : {"text/calendar;method=R_EPLY", R"(text/calendar;component="")", R"(text/calendar;optinfo="a b")", "text/calendar;component=VTODO;component=V.EVENT"}) {
        EXPECT_FALSE(is_valid_http_content_type_field_value(type)) << type;
        EXPECT_FALSE(is_valid_http_request_application_field("Accept", type)) << type;
        EXPECT_FALSE(is_valid_http_response_field("Accept-Patch", type)) << type;
    }
    EXPECT_TRUE(is_valid_http_response_field("Accept-Query", R"(text/calendar;method=REQUEST;component="X-2")"));
    EXPECT_FALSE(is_valid_http_response_field("Accept-Query", R"(text/calendar;method="R EPLY")"));
    EXPECT_FALSE(is_valid_http_response_field("Accept-Query", "text/calendar;optinfo=a/b"));
}

TEST(Ruvia, generated_text_delsp_requires_flowed_plain_text) {
    for (const auto type : {"text/plain;delsp=yes", "text/plain;format=fixed;delsp=no", "text/plain;format=flowed;delsp=maybe", "text/csv;format=flowed;DelSp=yes"}) {
        EXPECT_FALSE(is_valid_http_request_application_field("Content-Type", type)) << type;
        EXPECT_FALSE(is_valid_http_response_field("Content-Type", type)) << type;
        EXPECT_TRUE(is_valid_http_content_type_field_value(type)) << type;
    }
    EXPECT_TRUE(is_valid_http_response_field("Content-Type", R"(Text/Plain;DelSp=Yes;FORMAT="Flowed")"));
    EXPECT_TRUE(is_valid_http_request_application_field("Content-Type", "text/plain;format=flowed;delsp=no"));
    for (const auto type : {"text/plain;delsp=yes", "text/*;delsp=no", R"(text/plain;delsp=Yes;format="Flowed")", "application/example;delsp=custom"}) {
        EXPECT_TRUE(is_valid_http_request_application_field("Accept", type)) << type;
        EXPECT_TRUE(is_valid_http_response_field("Accept-Query", type)) << type;
    }
    for (const auto type : {"text/plain;delsp=no;format=fixed", R"(text/plain;format="FiXeD";delsp=Yes)", "text/csv;delsp=yes"}) {
        EXPECT_FALSE(is_valid_http_request_application_field("Accept", type)) << type;
        EXPECT_FALSE(is_valid_http_response_field("Accept-Patch", type)) << type;
        EXPECT_FALSE(is_valid_http_response_field("Accept-Query", type)) << type;
    }
    for (const auto type : {"text/*;delsp=maybe", "text/*;format=fixed;delsp=yes"}) {
        EXPECT_FALSE(is_valid_http_request_application_field("Accept", type)) << type;
        EXPECT_FALSE(is_valid_http_response_field("Accept-Query", type)) << type;
    }
    for (const auto type : {"text/plain;format=unknown", R"(text/plain;format="")", "text/plain;delsp=maybe"}) {
        EXPECT_TRUE(is_valid_http_content_type_field_value(type)) << type;
        EXPECT_FALSE(is_valid_http_request_application_field("Content-Type", type)) << type;
        EXPECT_FALSE(is_valid_http_response_field("Content-Type", type)) << type;
        EXPECT_FALSE(is_valid_http_request_application_field("Accept", type)) << type;
        EXPECT_FALSE(is_valid_http_response_field("Accept-Patch", type)) << type;
        EXPECT_FALSE(is_valid_http_response_field("Accept-Query", type)) << type;
    }
    EXPECT_TRUE(is_valid_http_response_field("Accept-Query", R"(text/plain;format="FiXeD", text/plain;delsp=No)"));
    EXPECT_TRUE(is_valid_http_response_field("Content-Type", R"(text/plain;format="F\ixed")"));
    EXPECT_TRUE(is_valid_http_response_field("Content-Type", "application/example;delsp=yes"));
}

TEST(Ruvia, encapsulated_http_parameters_describe_version_and_message_kind) {
    for (const auto type : {"message/http", R"(Application/HTTP;version="1.1";msgtype=request)", R"(message/http;msgtype="response";version="9.0")", "application/example;msgtype=other"}) {
        EXPECT_TRUE(is_valid_http_content_type_field_value(type)) << type;
        EXPECT_TRUE(is_valid_http_response_field("Accept-Query", type)) << type;
    }
    EXPECT_TRUE(is_valid_http_response_field("Content-Type", R"(message/http;VERSION="1\.0";MsgType="re\quest")"));
    for (const auto type : {"message/http;msgtype=reply", R"(application/http;msgtype="")", "message/http;version=1.10", R"(application/http;version="HTTP/1.1")", R"(message/http;version="1.a")"}) {
        SCOPED_TRACE(type);
        EXPECT_FALSE(is_valid_http_content_type_field_value(type));
        EXPECT_FALSE(is_valid_http_response_field("Content-Type", type));
        EXPECT_FALSE(is_valid_http_request_application_field("Accept", type));
        EXPECT_FALSE(is_valid_http_response_field("Accept-Patch", type));
        EXPECT_FALSE(is_valid_http_response_field("Accept-Query", type));
    }
}

TEST(Ruvia, sip_media_versions_default_to_literal_two_dot_zero) {
    for (const auto type : {"message/sip", "Message/SipFrag;VERSION=12.34", R"(message/sip;version="2\.0")", "application/example;version=v1"}) {
        EXPECT_TRUE(is_valid_http_content_type_field_value(type)) << type;
    }
    for (const auto type : {"message/sip;version=.0", "message/sipfrag;version=2.", "message/sip;version=2.0.1", R"(Message/SIPFrag;version="SIP/2.0")"}) {
        SCOPED_TRACE(type);
        EXPECT_FALSE(is_valid_http_content_type_field_value(type));
        EXPECT_FALSE(is_valid_http_request_application_field("Accept", type));
        EXPECT_FALSE(is_valid_http_response_field("Accept-Patch", type));
        EXPECT_FALSE(is_valid_http_response_field("Accept-Query", type));
    }
    EXPECT_TRUE(is_valid_http_response_field("Accept-Query", R"(message/sip;version="2.0")"));
    constexpr auto range = R"(message/*;version="2.0";q=0, */*)";
    EXPECT_EQ(media_quality({range}, "Message/SIP"), 0);
    EXPECT_EQ(media_quality({range}, "message/sipfrag"), 0);
    EXPECT_EQ(media_quality({range}, "message/sip;version=02.0"), 1000);
    EXPECT_EQ(media_quality({range}, "message/http"), 1000);
}

TEST(Ruvia, global_headers_forbids_explicit_charset_even_for_utf8) {
    EXPECT_TRUE(is_valid_http_content_type_field_value("message/global-headers"));
    EXPECT_TRUE(is_valid_http_request_application_field("Accept", "message/*;charset=utf-8"));
    for (const auto type : {"message/global-headers;charset=UTF-8", R"(Message/Global-Headers;CharSet="us-ascii")"}) {
        EXPECT_FALSE(is_valid_http_content_type_field_value(type));
        EXPECT_FALSE(is_valid_http_request_application_field("Accept", type));
        EXPECT_FALSE(is_valid_http_response_field("Accept-Patch", type));
    }
    EXPECT_FALSE(is_valid_http_response_field("Accept-Query", R"("Message/Global-Headers";charset="UTF-8")"));
}

TEST(Ruvia, csv_header_is_optional_and_uses_registered_values) {
    for (const auto type : {"text/csv", "text/csv;header=present", R"(Text/CSV;HEADER="ab\sent")"}) {
        EXPECT_TRUE(is_valid_http_content_type_field_value(type)) << type;
        EXPECT_TRUE(is_valid_http_request_application_field("Accept", type)) << type;
    }
    for (const auto type : {"text/csv;header=yes", R"(text/csv;header="")", "text/csv;header=presently", "text/csv;header=absen"}) {
        EXPECT_FALSE(is_valid_http_request_application_field("Content-Type", type)) << type;
        EXPECT_FALSE(is_valid_http_response_field("Content-Type", type)) << type;
        EXPECT_FALSE(is_valid_http_request_application_field("Accept", type)) << type;
        EXPECT_FALSE(is_valid_http_response_field("Accept-Patch", type)) << type;
    }
    EXPECT_TRUE(is_valid_http_content_type_field_value("text/plain;header=yes"));
}

TEST(Ruvia, atom_document_type_is_optional_and_case_insensitive) {
    for (const auto type : {"application/atom+xml", "Application/Atom+XML;type=ENTRY", R"(application/atom+xml;type="FeEd")", "application/example;type=other"}) {
        EXPECT_TRUE(is_valid_http_content_type_field_value(type)) << type;
        EXPECT_TRUE(is_valid_http_request_application_field("Accept", type)) << type;
        EXPECT_TRUE(is_valid_http_response_field("Accept-Patch", type)) << type;
        EXPECT_TRUE(is_valid_http_response_field("Accept-Query", type)) << type;
    }
    EXPECT_TRUE(is_valid_http_response_field("Content-Type", R"(application/atom+xml;TYPE="en\try")"));
    for (const auto type : {"application/atom+xml;type=entries", R"(application/atom+xml;type="")", R"(application/atom+xml;type="feed ")"}) {
        EXPECT_FALSE(is_valid_http_content_type_field_value(type)) << type;
        EXPECT_FALSE(is_valid_http_request_application_field("Accept", type)) << type;
        EXPECT_FALSE(is_valid_http_response_field("Accept-Patch", type)) << type;
        EXPECT_FALSE(is_valid_http_response_field("Accept-Query", type)) << type;
    }
}

TEST(Ruvia, text_charset_requires_a_name_when_present) {
    for (const auto type : {R"(text/plain;charset="")", R"(text/csv;CHARSET="utf 8")", R"(text/calendar;charset="utf\ 8")", R"(text/markdown;charset=" ")"}) {
        EXPECT_FALSE(is_valid_http_content_type_field_value(type)) << type;
        EXPECT_FALSE(is_valid_http_request_application_field("Accept", type)) << type;
        EXPECT_FALSE(is_valid_http_response_field("Accept-Patch", type)) << type;
    }
    EXPECT_FALSE(is_valid_http_response_field("Accept-Query", R"(text/plain;charset="")"));
    EXPECT_TRUE(is_valid_http_content_type_field_value(R"(text/plain;charset="ISO_8859-1\:1987")"));
    EXPECT_TRUE(is_valid_http_request_application_field("Accept", "text/*;charset=x-private"));
}

TEST(Ruvia, vcard_content_and_advertisements_cannot_override_utf8) {
    for (const auto type : {"text/vcard", "text/vcard;version=4.0;charset=UTF-8", R"(Text/VCard;Charset="Ut\F-8")"}) {
        EXPECT_TRUE(is_valid_http_content_type_field_value(type)) << type;
        EXPECT_TRUE(is_valid_http_request_application_field("Accept", type)) << type;
        EXPECT_TRUE(is_valid_http_response_field("Accept-Patch", type)) << type;
    }
    for (const auto type : {"text/vcard;charset=us-ascii", R"(text/vcard;charset="")", R"(TEXT/VCARD;CHARSET="utf-16")"}) {
        EXPECT_FALSE(is_valid_http_request_application_field("Accept", type)) << type;
        EXPECT_FALSE(is_valid_http_response_field("Accept", type)) << type;
        EXPECT_FALSE(is_valid_http_response_field("Accept-Patch", type)) << type;
        EXPECT_FALSE(is_valid_http_request_application_field("Content-Type", type)) << type;
        EXPECT_FALSE(is_valid_http_response_field("Content-Type", type)) << type;
    }
    for (const auto type : {"text/vcard;charset=us-ascii", R"(text/vcard;charset="")", R"("TEXT/VCARD";charset="utf-16")"}) {
        EXPECT_FALSE(is_valid_http_response_field("Accept-Query", type)) << type;
    }
    EXPECT_TRUE(is_valid_http_response_field("Accept-Query", R"("Text/VCard";charset="UtF-8", text/vcard;charset=UTF-8)"));
    EXPECT_TRUE(is_valid_http_request_application_field("Accept", "text/*;charset=us-ascii, text/vcard;q=0.8"));
}

TEST(Ruvia, markdown_requires_charset_only_for_content_and_matches_variant_without_case) {
    constexpr std::string_view offered = "Text/Markdown;Charset=UTF-8;variant=CommonMark";
    EXPECT_TRUE(is_valid_http_content_type_field_value(offered));
    EXPECT_FALSE(is_valid_http_content_type_field_value("text/markdown;variant=CommonMark"));
    EXPECT_FALSE(is_valid_http_content_type_field_value(R"(text/markdown;charset="")"));
    EXPECT_TRUE(is_valid_http_request_application_field("Accept", "text/markdown;variant=commonmark"));
    for (const auto type : {R"(text/markdown;charset=utf-8;variant="")", "text/markdown;charset=utf-8;variant=\"a\xc3\xa9\""}) {
        EXPECT_FALSE(is_valid_http_content_type_field_value(type)) << type;
        EXPECT_FALSE(is_valid_http_request_application_field("Accept", type)) << type;
        EXPECT_FALSE(is_valid_http_response_field("Accept-Patch", type)) << type;
    }
    EXPECT_FALSE(is_valid_http_response_field("Accept-Query", R"(text/markdown;variant="")"));
    EXPECT_FALSE(is_valid_http_request_application_field("Accept", R"(text/markdown;charset="")"));
    EXPECT_TRUE(is_valid_http_response_field("Accept-Query", R"(text/markdown;variant="My-Flavor")"));
    EXPECT_EQ(media_quality({R"(text/*;variant="common\mark";q=0, */*)"}, offered), 0);
    EXPECT_EQ(media_quality({"text/markdown;variant=Original, text/*;q=0.2"}, offered), 200);
}

TEST(Ruvia, http_methods_and_expectations) {
    for (const auto& [m, sem] : std::array<std::pair<std::string_view, http_request_content_semantics>, 4>{{{"CONNECT", http_request_content_semantics::forbidden}, {"TRACE", http_request_content_semantics::forbidden}, {"OPTIONS", http_request_content_semantics::content_type_required}, {"POST", http_request_content_semantics::no_additional_requirements}}}) {
        EXPECT_EQ(classify_http_request_content_semantics(m), sem);
    }
    for (const auto& [tok, known] : std::array<std::pair<std::string_view, http_known_method>, 8>{{{"GET", http_known_method::get}, {"POST", http_known_method::post}, {"PUT", http_known_method::put}, {"DELETE", http_known_method::delete_}, {"PATCH", http_known_method::patch}, {"HEAD", http_known_method::head}, {"OPTIONS", http_known_method::options}, {"CONNECT", http_known_method::connect}}}) {
        EXPECT_TRUE(classify_http_method(tok) == known && known_http_method_token(known) == tok);
    }
    for (const std::string_view unk : {"get", "Get", "FOO", "", "GETX"}) {
        EXPECT_EQ(classify_http_method(unk), http_known_method::unknown);
    }
    EXPECT_TRUE(known_http_method_token(http_known_method::unknown).empty());
    for (const std::string_view valid : {"PROPFIND", "get", "M-SEARCH"}) {
        EXPECT_TRUE(is_valid_http_method_token(valid));
    }
    for (const std::string_view bad : std::array<std::string_view, 4>{"", "BAD METHOD", "BAD(METHOD", std::string_view("BAD\x01METHOD", 10)}) {
        EXPECT_FALSE(is_valid_http_method_token(bad));
    }
    for (const auto& [m, safe, idem] : std::array<std::tuple<std::string_view, bool, bool>, 13>{{{"GET", true, true}, {"HEAD", true, true}, {"OPTIONS", true, true}, {"TRACE", true, true}, {"QUERY", true, true}, {"query", false, false}, {"PUT", false, true}, {"DELETE", false, true}, {"POST", false, false}, {"PATCH", false, false}, {"CONNECT", false, false}, {"CUSTOM", false, false}, {"get", false, false}}}) {
        EXPECT_TRUE(is_http_method_safe(m) == safe && is_http_method_idempotent(m) == idem) << m;
    }

    EXPECT_TRUE(is_valid_http_client_expectation(http_client_request_expectation::none, http_request_content_indication::no_content) && !is_valid_http_client_expectation(http_client_request_expectation::continue_, http_request_content_indication::no_content) && is_valid_http_client_expectation(http_client_request_expectation::continue_, http_request_content_indication::will_follow));
    http_request_expectations exp;
    exp.update(" , 100-continue, , 100-Continue, ");
    exp.update(" 100-CONTINUE ");
    EXPECT_TRUE(exp.has_continue() && !exp.has_unsupported());
    EXPECT_EQ(exp.server_plan(http_request_content_indication::no_content, http_unsupported_expectation_policy::reject), http_server_expectation_plan::no_action);
    EXPECT_EQ(exp.server_plan(http_request_content_indication::will_follow, http_unsupported_expectation_policy::reject), http_server_expectation_plan::send_continue);
    exp.update(R"(custom="a,b")");
    EXPECT_TRUE(exp.has_continue() && exp.has_unsupported() && make_http_unsupported_expectation_error().status() == http_status::expectation_failed);
    EXPECT_EQ(exp.server_plan(http_request_content_indication::will_follow, http_unsupported_expectation_policy::reject), http_server_expectation_plan::reject_unsupported);
    EXPECT_EQ(exp.server_plan(http_request_content_indication::will_follow, http_unsupported_expectation_policy::ignore), http_server_expectation_plan::send_continue);
    exp.ignore_continue();
    EXPECT_TRUE(!exp.has_continue() && exp.has_unsupported());

    http_request_expectations split;
    split.update("feature=\"first");
    split.update("100-continue");
    split.update("last\"");
    EXPECT_FALSE(split.continue_before_switching_protocols());
    split.update("other=\"first");
    split.update("last\", 100-continue");
    EXPECT_TRUE(split.continue_before_switching_protocols());
}

TEST(Ruvia, http_quoted_string_and_field_visitors) {
    std::string decoded;
    http_quoted_string_cursor cursor(R"("a\"b\\c";rest)");
    unsigned char byte = 0;
    while (cursor.next(byte)) {
        decoded.push_back(static_cast<char>(byte));
    }
    EXPECT_TRUE(cursor.closed() && decoded == R"(a"b\c)" && cursor.consumed() == 9U && http_quoted_string_size(R"("x" tail)") == 3U);
    EXPECT_TRUE(is_http_quoted_string(R"("")") && is_http_quoted_string("\"\t obs\x80\""));
    for (const std::string_view bad : {"", "token", R"("open)", R"("a"b")", R"("trailing\")", "\"ctl\x01\"", "\"del\x7f\""}) {
        EXPECT_FALSE(is_http_quoted_string(bad)) << bad;
    }

    EXPECT_EQ(http_find_unquoted_delimiter(R"(a="x,\",y",b)", 0, ','), 10U);
    constexpr std::string_view quoted_field = R"(p="a;b";q=x)";
    for (std::size_t start = 0; start <= 7; ++start) {
        EXPECT_EQ(http_find_unquoted_delimiter(quoted_field, start, ';'), 7U);
    }
    EXPECT_TRUE(http_find_unquoted_delimiter(quoted_field, 8, ';') == quoted_field.size() && http_find_unquoted_delimiter(quoted_field, quoted_field.size() + 1, ';') == quoted_field.size());
    for (std::size_t start = 4; start <= 9; ++start) {
        EXPECT_EQ(http_find_unquoted_delimiter(R"(p="a\";b";q=x)", start, ';'), 9U);
    }
    EXPECT_EQ(http_find_unquoted_delimiter(R"(p="a;b)", 4, ';'), 6U);

    constexpr std::string_view comma_in = R"( first , "second,\"still quoted",, last, )";
    const auto items = collect_comma_items(comma_in);
    EXPECT_EQ(items, (std::vector<std::string_view>{"first", R"("second,\"still quoted")", "", "last", ""}));
    EXPECT_EQ(items.front().data(), comma_in.data() + 1);
    EXPECT_EQ(collect_comma_items({}), (std::vector<std::string_view>{""}));
    EXPECT_EQ(collect_comma_items("first,second,third", 2), (std::vector<std::string_view>{"first", "second"}));
    EXPECT_EQ(collect_semicolon_params(R"( text/plain ; name = "a;\"still quoted" ; ignored ; empty= ;=value; )"), (std::vector<std::pair<std::string_view, std::string_view>>{{"name", R"("a;\"still quoted")"}, {"empty", ""}, {"", "value"}}));
    EXPECT_EQ(collect_semicolon_params("ignored;a=1;b=2;c=3", 1), (std::vector<std::pair<std::string_view, std::string_view>>{{"a", "1"}}));
}

// --- Content negotiation (Accept-Encoding, Accept, Accept-Language, Accept-Charset) ---

TEST(Ruvia, negotiation_has_no_match_without_offers) {
    for (const std::string_view wire : {"GET / HTTP/1.1\r\nHost: example.test\r\n\r\n", "GET / HTTP/1.1\r\nHost: example.test\r\nAccept: */*\r\nAccept-Encoding: *\r\nAccept-Language: *\r\nAccept-Charset: *\r\n\r\n"}) {
        const auto parsed = parse_http1_request_message(wire);
        ASSERT_TRUE(parsed.complete());
        const auto& request = parsed.state_.request();
        EXPECT_FALSE(ruvia::negotiate_request_media_type(request, {}));
        EXPECT_FALSE(ruvia::negotiate_request_encoding(request, {}));
        EXPECT_FALSE(ruvia::negotiate_request_token(request, {}, http_accept_token_match_mode::language_prefix));
        EXPECT_FALSE(ruvia::negotiate_request_token(request, {}, http_accept_token_match_mode::charset));
    }
}

TEST(Ruvia, negotiation_skips_invalid_media_offers_with_or_without_accept) {
    const auto over = media_type_with_parameters(65);
    const std::array<std::string_view, 7> offers{"", "*/*", "text/*", "text/plain;bad", over, "text/html", "application/json"};
    for (const std::string_view wire : {"GET / HTTP/1.1\r\nHost: example.test\r\n\r\n", "GET / HTTP/1.1\r\nHost: example.test\r\nAccept: */*\r\n\r\n"}) {
        const auto parsed = parse_http1_request_message(wire);
        ASSERT_TRUE(parsed.complete());
        const auto& request = parsed.state_.request();
        EXPECT_FALSE(negotiate_request_media_type(request, std::span(offers).first(5)));
        EXPECT_EQ(negotiate_request_media_type(request, offers), "text/html");
    }
}

TEST(Ruvia, negotiation_tolerates_spacing_around_received_parameter_equals) {
    EXPECT_EQ(media_quality({"text/plain; q = 0, */*"}, "text/plain"), 0);
    EXPECT_EQ(media_quality({"text/plain;Q\t= .5;format=flowed"}, "text/plain;format=flowed"), 500);
    constexpr auto spaced = "text/plain;format \t= flowed;q=0, */*";
    EXPECT_EQ(media_quality({spaced}, "text/plain;format=flowed"), 0);
    EXPECT_EQ(media_quality({spaced}, "text/plain;format=fixed"), 1000);
    EXPECT_FALSE(is_valid_http_request_application_field("Accept", spaced));
    EXPECT_FALSE(is_valid_http_response_field("Accept", spaced));
    EXPECT_FALSE(parse_http_media_range("text/plain;format =flowed"));
    EXPECT_EQ(token_quality({"utf-8;q =\t0.125"}, "utf-8", http_accept_token_match_mode::exact), 125);
    EXPECT_FALSE(http_accepts_encoding("gzip;q = 0, *", "gzip"));
    EXPECT_FALSE(http_accepts_encoding("gzip;q = 0. 5", "gzip"));
    EXPECT_FALSE(is_valid_http_request_application_field("Accept", "text/plain;q =0"));
    EXPECT_FALSE(is_valid_http_response_field("Accept-Encoding", "gzip;q= 1"));
}

TEST(Ruvia, negotiation_accepts_only_exact_thousandths_with_extra_decimal_places_on_receipt) {
    EXPECT_EQ(media_quality({"text/plain;q=0.125000"}, "text/plain"), 125);
    EXPECT_EQ(token_quality({"en;Q=.5000"}, "en-US", http_accept_token_match_mode::language_prefix), 500);
    EXPECT_EQ(token_quality({"utf-8;q=1.0000"}, "utf-8", http_accept_token_match_mode::exact), 1000);
    http_accepted_encoding_quality coding;
    coding.update("gzip;q=0.001000, *;q=1", "gzip");
    EXPECT_EQ(coding.quality(), 1);
    for (auto weight : {"0.0000", "0.12301", "1.00001", "0.5000x"}) {
        EXPECT_EQ(media_quality({std::string("text/plain;q=") + weight, "*/*"}, "text/plain"), 0);
    }
    EXPECT_FALSE(is_valid_http_request_application_field("Accept", "text/plain;q=0.5000"));
    EXPECT_FALSE(is_valid_http_response_field("Accept-Encoding", "gzip;q=1.0000"));
    EXPECT_FALSE(parse_http_quality_value("0.125000"));
}

TEST(Ruvia, negotiation_accepts_quoted_numeric_weights_only_on_receipt) {
    EXPECT_EQ(token_quality({R"(utf-8;Q="0.125")"}, "utf-8", http_accept_token_match_mode::charset), 125);
    EXPECT_TRUE(http_accepts_encoding(R"(gzip;q="0.5", *;q=0)", "gzip"));
    EXPECT_FALSE(http_accepts_encoding(R"(gzip;q="0", *)", "gzip"));
    EXPECT_EQ(media_quality({R"(text/plain;q="\0\.\5")"}, "text/plain"), 500);
    EXPECT_EQ(token_quality({R"(en;q="\.125\0")"}, "en-US", http_accept_token_match_mode::language_prefix), 125);
    EXPECT_TRUE(http_accepts_encoding(R"(gzip;q="0\.5")", "gzip"));
    EXPECT_FALSE(is_valid_http_response_field("Accept-Encoding", R"(gzip;q="0\.5")"));
    for (auto value : {R"(gzip;q="")", R"(gzip;q=" 1")", R"(gzip;q="0\\5")", R"(gzip;q="0.5\")", R"(gzip;q="0.5\ 0")", R"(gzip;q="0.500\1")", R"(gzip;q="0.5"x)", R"(gzip;q="0.5)", R"(gzip;q="0.1,br")"}) {
        EXPECT_FALSE(http_accepts_encoding(value, "gzip")) << value;
    }
    EXPECT_FALSE(is_valid_http_request_application_field("Accept", R"(text/plain;q="0.5")"));
    EXPECT_FALSE(is_valid_http_response_field("Accept-Encoding", R"(gzip;q="1")"));
    EXPECT_FALSE(parse_http_quality_value(R"("1")"));
}

TEST(Ruvia, negotiation_accepts_omitted_leading_zero_only_on_receipt) {
    EXPECT_EQ(media_quality({"text/*, text/plain;q=.125"}, "text/plain"), 125);
    EXPECT_EQ(token_quality({"en;Q=.5"}, "en-US", http_accept_token_match_mode::language_prefix), 500);
    http_accepted_encoding_quality coding;
    coding.update("gzip;q=.01, *;q=1", "gzip");
    EXPECT_EQ(coding.quality(), 10);
    for (auto weight : {".", ".1234", ".1x", "..5", ".0"}) {
        EXPECT_EQ(media_quality({std::string("text/plain;q=") + weight, "*/*"}, "text/plain"), 0);
    }
    EXPECT_FALSE(is_valid_http_request_application_field("Accept", "text/plain;q=.5"));
    EXPECT_FALSE(is_valid_http_response_field("Accept-Encoding", "gzip;q=.5"));
}

TEST(Ruvia, accept_encoding_skips_quoted_continuations_across_field_lines) {
    constexpr std::string_view wire =
        "GET / HTTP/1.1\r\nHost: example.test\r\n"
        "Accept-Encoding: other;note=\"start\r\n"
        "Accept-Encoding: gzip, custom, *\r\n"
        "Accept-Encoding: end\", br;q=0.5\r\n\r\n";
    const auto parsed = parse_http1_request_message(wire);
    ASSERT_TRUE(parsed.complete());
    const auto& req = parsed.state_.request();
    const auto selection = http_response_coding_selection_for(req);
    EXPECT_FALSE(selection.accepts(http_content_coding::gzip));
    EXPECT_TRUE(selection.accepts(http_content_coding::brotli));
    EXPECT_FALSE(http_accepts_encoding(req, "custom"));
    EXPECT_TRUE(http_accepts_encoding(req, "br"));
    constexpr std::array<std::string_view, 3> offers{"custom", "gzip", "br"};
    EXPECT_EQ(ruvia::negotiate_request_encoding(req, offers), "br");
}

TEST(Ruvia, negotiation_preserves_earlier_ties_and_later_exclusions_across_lines) {
    const auto parsed = parse_http1_request_message(
        "GET / HTTP/1.1\r\nHost: example.test\r\n"
        "Accept-Language: en, fr, de\r\n"
        "Accept-Language: en-US;q=0, de-DE\r\n"
        "Accept-Charset: *, utf8, ascii\r\n"
        "Accept-Charset: UTF-16LE;q=0, latin1\r\n"
        "Accept-Encoding: *, gzip;q=.4, br;q=.5\r\n\r\n");
    ASSERT_TRUE(parsed.complete());
    const auto& request = parsed.state_.request();
    constexpr std::string_view languages[]{"en-US", "de-DE", "fr"};
    constexpr std::string_view charsets[]{"UTF-16LE", "iso-8859-1", "UTF-8"};
    constexpr std::string_view encodings[]{"gzip", "x-gzip", "br"};
    EXPECT_EQ(ruvia::negotiate_request_token(request, languages, http_accept_token_match_mode::language_prefix), "de-DE");
    EXPECT_EQ(ruvia::negotiate_request_token(request, charsets, http_accept_token_match_mode::charset), "iso-8859-1");
    EXPECT_EQ(ruvia::negotiate_request_encoding(request, encodings), "br");
}

TEST(Ruvia, accept_encoding_repeated_maxima_do_not_hide_later_explicit_weights) {
    constexpr std::string_view wire =
        "GET / HTTP/1.1\r\nHost: example.test\r\n"
        "Accept-Encoding: *, gzip, X-GZIP, gzip\r\n"
        "Accept-Encoding: br;q=0, zstd;q=0.5, zstd\r\n\r\n";
    const auto parsed = parse_http1_request_message(wire);
    ASSERT_TRUE(parsed.complete());
    constexpr std::array<std::string_view, 3> offers{"br", "zstd", "gzip"};
    EXPECT_EQ(ruvia::negotiate_request_encoding(parsed.state_.request(), offers), "zstd");
    constexpr std::array<std::string_view, 4> aliases{"br", "X-GZIP", "zstd", "gzip"};
    EXPECT_EQ(ruvia::negotiate_request_encoding(parsed.state_.request(), aliases), "X-GZIP");
}

TEST(Ruvia, http_accept_encoding_negotiation_and_identity_defaults) {
    // Wire Accept-Encoding snapshot across absent, empty, wildcard, alias, and multi-line exclusion rules.
    for (const auto& [fields, identity, gzip, compress, ext] : std::array<std::tuple<std::string_view, bool, bool, bool, bool>, 9>{{{"", true, true, true, true}, {"Accept-Encoding:\r\n", true, false, false, false}, {"Accept-Encoding: identity;q=0\r\n", false, false, false, false}, {"Accept-Encoding: *;q=0\r\n", false, false, false, false}, {"Accept-Encoding: *;q=0.4\r\n", true, true, true, true}, {"Accept-Encoding: *;q=0.4\r\naccept-encoding: identity;q=0, X-GZIP;q=0, X-COMPRESS;q=0\r\n", false, false, false, true}, {"Accept-Encoding: identity;q=0, X-GZIP;q=0, X-COMPRESS;q=0, *;q=0.4\r\n", false, false, false, true}, {"Accept-Encoding: *;q=0\r\naccept-encoding: identity;q=0.4, X-GZIP;q=0.6, X-COMPRESS;q=0.8\r\n", true, true, true, false}, {"Accept-Encoding:\r\naccept-encoding: x-gzip, x-compress\r\n", true, true, true, false}}}) {
        const std::string wire = "GET / HTTP/1.1\r\nHost: example.test\r\n" + std::string(fields) + "\r\n";
        const auto parsed = parse_http1_request_message(wire);
        ASSERT_TRUE(parsed.complete()) << fields;
        const auto& req = parsed.state_.request();
        const auto sel = http_response_coding_selection_for(req);
        EXPECT_TRUE(sel.identity_accepted() == identity && sel.accepts(http_content_coding::gzip) == gzip && sel.select(http_response_coding_candidates::identity_only()).acceptable() == identity && sel.accepts("example-coding", req) == ext);
        for (const auto c : {"gzip", "x-gzip"}) {
            EXPECT_TRUE(http_accepts_encoding(req, c) == gzip && sel.accepts(c, req) == gzip);
        }
        for (const auto c : {"compress", "x-compress"}) {
            EXPECT_TRUE(http_accepts_encoding(req, c) == compress && sel.accepts(c, req) == compress);
        }
    }
    EXPECT_FALSE(http_accepts_encoding(R"(gzip;note="a,b";q=0)", "gzip"));

    // Direct http_accepted_encoding_quality numeric scores (identity defaults, explicit weights, multi-line exclusions & aliases).
    const auto enc_quality = [](std::initializer_list<std::string_view> lines, std::string_view offer) {
        http_accepted_encoding_quality q;
        for (const auto line : lines) {
            q.update(line, offer);
        }
        return q.quality(http_ascii_equals_ignore_case(offer, "identity"));
    };
    EXPECT_TRUE(enc_quality({"gzip"}, "identity") == 1000 && enc_quality({"*;q=0"}, "identity") == 0);
    EXPECT_TRUE(enc_quality({"gzip;q=0.5, *;q=0.2"}, "identity") == 1000 && enc_quality({"gzip;q=0.5, *;q=0.2"}, "gzip") == 500);
    EXPECT_TRUE(enc_quality({"gzip;q=0.5, identity;q=0.1"}, "identity") == 100 && enc_quality({"gzip;q=0.5, identity;q=0.1"}, "gzip") == 500);
    EXPECT_TRUE(enc_quality({"gzip;q=0.5", "identity;q=0"}, "identity") == 0 && enc_quality({"gzip;q=0.5", "identity;q=0"}, "gzip") == 500);
    EXPECT_TRUE(enc_quality({"*;q=0", "identity;q=0.7"}, "identity") == 700 && enc_quality({"*;q=0", "identity;q=0.7"}, "gzip") == 0);
    EXPECT_TRUE(enc_quality({"extension;q=0.8, identity;q=0.2"}, "extension") == 800 && enc_quality({"extension;q=0.8, identity;q=0.2"}, "identity") == 200);
    EXPECT_TRUE(enc_quality({"gzip, identity"}, "gzip") == 1000 && enc_quality({"gzip, identity"}, "identity") == 1000);
    for (const auto& [offer, expected] : std::array<std::pair<std::string_view, int>, 9>{{{"GZIP", 0}, {"gzip", 0}, {"x-gzip", 0}, {"compress", 0}, {"x-compress", 0}, {"identity", 0}, {"br", 400}, {"BR", 400}, {"ZSTD", 800}}}) {
        EXPECT_EQ(enc_quality({"*;q=0.9, br;q=0.4, zstd;q=0.8", "x-gzip;q=0, compress;q=0, identity;q=0"}, offer), expected) << offer;
    }
}

TEST(Ruvia, accept_tolerates_whitespace_only_around_the_received_media_separator) {
    for (const auto range : {"text /plain", "text/\tplain", "Text \t/  Plain"}) {
        SCOPED_TRACE(range);
        EXPECT_EQ(media_quality({"*/*", std::string(range) + ";q=0"}, "text/plain"), 0);
        EXPECT_EQ(media_quality({range}, "text/plain"), 1000);
        EXPECT_EQ(media_quality({"*/*"}, range), 0);
        EXPECT_FALSE(parse_http_media_range(range));
        EXPECT_FALSE(is_valid_http_request_application_field("Accept", range));
        EXPECT_FALSE(is_valid_http_response_field("Accept", range));
        EXPECT_FALSE(is_valid_http_content_type_field_value(range));
    }
    EXPECT_EQ(media_quality({"* / *;q=.2, text / *;q=.6, text / plain;format=flowed;q=0"}, "text/plain;format=flowed"), 0);
    EXPECT_EQ(media_quality({"* / *;q=.2, text / *;q=.6"}, "text/plain"), 600);
    EXPECT_EQ(media_quality({"* / *;q=.2"}, "image/png"), 200);
    for (const auto range : {"te xt/plain", "text/pl ain", "text / /plain", "* / plain", "/ plain", "text /"}) {
        EXPECT_EQ(media_quality({range}, "text/plain"), 0) << range;
    }
}

TEST(Ruvia, accept_bare_wildcard_is_only_an_inbound_media_range) {
    EXPECT_EQ(media_quality({"*;q=.4", "text/*;q=0"}, "image/png"), 400);
    EXPECT_EQ(media_quality({"text/*;q=0", "*"}, "text/plain"), 0);
    EXPECT_EQ(media_quality({"*;profile=small;q=0, */*"}, R"(text/html;profile="sm\all")"), 0);
    EXPECT_EQ(media_quality({"*;profile=small;q=0, */*"}, R"(text/html;profile="smaller")"), 1000);
    EXPECT_EQ(media_quality({"*/json, application"}, "application/json"), 0);
    EXPECT_FALSE(parse_http_media_range("*"));
    EXPECT_FALSE(is_valid_http_request_application_field("Accept", "*"));
    EXPECT_FALSE(is_valid_http_response_field("Accept", "*;q=0.4"));
}

TEST(Ruvia, http_accept_media_type_specificity_parameters_and_limits) {
    // 64-parameter cap (q included) on both offered media types and Accept ranges.
    const auto full = media_type_with_parameters(64);
    const auto full_v = media_type_with_parameters(64, "v");
    EXPECT_TRUE(is_valid_http_content_type_field_value(full) && media_quality({"*/*"}, full) == 1000 && media_quality({"text/plain;p63=\"a;b\";q=0.4"}, full) == 400);
    EXPECT_TRUE(media_quality({"text/plain;p63=v, */*;q=0.2"}, full_v) == 1000 && media_quality({"text/plain;p63=v, */*;q=0.2"}, full_v + ";extra=v") == 0 && media_quality({"text/plain;p63=v, */*;q=0.2"}, "text/plain;a=b") == 200);
    const auto offered63 = media_type_with_parameters(63);
    EXPECT_TRUE(media_quality({"text/plain;q=0.9", offered63 + ";q=0.2"}, offered63) == 200 && media_quality({"text/*;q=0.7", offered63 + ";broken="}, offered63) == 700 && media_quality({"text/*;q=0.3", full + ";q=0.9"}, full) == 300);
    EXPECT_FALSE(is_valid_http_content_type_field_value(offered63 + ";p62=v") || is_valid_http_content_type_field_value(offered63 + ";P0=v") || is_valid_http_content_type_field_value(offered63 + ";broken=\"unterminated"));
    for (const int count : {65, 512}) {
        const auto over = media_type_with_parameters(count);
        EXPECT_TRUE(!is_valid_http_content_type_field_value(over) && media_quality({"*/*"}, over) == 0);
    }

    // Specificity ordering, structured suffixes, multi-line merging, and late exclusions (including q before media params).
    constexpr std::string_view spec_field = "*/*;q=0.9, text/*;q=0.7, text/html;q=0.2";
    constexpr std::string_view vnd = "Application/Vnd.Api+Json";
    EXPECT_TRUE(media_quality({spec_field}, "text/html") == 200 && media_quality({spec_field}, "text/plain") == 700 && media_quality({spec_field}, "application/json") == 900);
    EXPECT_TRUE(media_quality({"application/*+json"}, vnd) == 0 && media_quality({"application/json"}, vnd) == 0 && media_quality({"*/*;q=0.9, application/*;q=0.7"}, vnd) == 700 && media_quality({"*/*;q=0.9, application/*;q=0.7", "application/vnd.api+json;q=0.3"}, vnd) == 300);
    EXPECT_TRUE(media_quality({"", "text/html"}, "text/html") == 1000 && media_quality({"text/html", "application/json"}, "application/json") == 1000 && media_quality({"text/html", "application/json"}, "image/png") == 0);
    EXPECT_TRUE(media_quality({"text/html;q=0.3, application/json;q=0.9"}, "text/html") == 300 && media_quality({"text/html;q=0.3, application/json;q=0.9"}, "application/json") == 900);
    EXPECT_TRUE(media_quality({"text/*;q=0.8", "text/html;q=0"}, "text/html") == 0 && media_quality({"text/*", "text/html;q=0"}, "text/plain") == 1000);
    EXPECT_TRUE(media_quality({"text/*", "text/plain;charset=us-ascii;format=fixed;q=0"}, "text/plain") == 0 && media_quality({"text/*", "text/plain;charset=us-ascii;format=fixed;q=0"}, "text/plain;charset=utf-8") == 1000);
    EXPECT_TRUE(media_quality({"text/*;q=0.9", "text/plain;q=0;format=flowed", "application/json;q=0.6"}, "text/plain;format=flowed") == 0 && media_quality({"text/*;q=0.9", "text/plain;q=0;format=flowed", "application/json;q=0.6"}, "application/json") == 600 && media_quality({"text/*;q=0.9", "text/plain;q=0;format=flowed", "application/json;q=0.6"}, "text/plain") == 900);

    // Parameter specificity across fields, order invariance, q not counting as parameter, and wire parameters on both sides of q.
    constexpr std::string_view plain_flowed = "text/plain;charset=utf-8;format=flowed";
    constexpr std::string_view less_spec = "text/plain;format=flowed;q=0.8";
    constexpr std::string_view more_spec = "text/plain;CHARSET=\"UTF-8\";format=flowed;q=0.2";
    EXPECT_TRUE(media_quality({less_spec, more_spec}, plain_flowed) == 200 && media_quality({more_spec, less_spec}, plain_flowed) == 200 && media_quality({"text/plain;format=flowed;q=0.8, text/plain;CHARSET=\"UTF-8\";format=flowed;q=0.2"}, plain_flowed) == 200);
    EXPECT_TRUE(media_quality({"text/plain;q=0.9", "text/plain"}, plain_flowed) == 1000 && media_quality({"text/plain", "text/plain;q=0.9"}, plain_flowed) == 1000);
    for (const std::string_view wire : {
             "GET / HTTP/1.1\r\nHost: example.test\r\nAccept: text/plain;q=0.9, text/plain;format=flowed;q=0.4\r\naccept: text/plain;format=flowed;q=0.2;delsp=yes, text/plain;q=0.6;charset=utf-8\r\n\r\n",
             "GET / HTTP/1.1\r\nHost: example.test\r\naccept: text/plain;format=flowed;q=0.2;delsp=yes, text/plain;q=0.6;charset=utf-8\r\nAccept: text/plain;q=0.9, text/plain;format=flowed;q=0.4\r\n\r\n",
             "GET / HTTP/1.1\r\nHost: example.test\r\nAccept: text/plain;q=0.9, text/plain;format=flowed;q=0.4, text/plain;format=flowed;q=0.2;delsp=yes, text/plain;q=0.6;charset=utf-8\r\n\r\n",
         }) {
        const auto parsed = parse_http1_request_message(wire);
        ASSERT_TRUE(parsed.complete());
        for (const auto& [off, exp_q] : std::array<std::pair<std::string_view, int>, 5>{{{"text/plain;charset=utf-8;format=flowed;delsp=yes", 200}, {"text/plain;charset=us-ascii;format=flowed;delsp=no", 400}, {"text/plain;charset=utf-8;format=flowed;delsp=no", 600}, {"text/plain;charset=utf-8;format=fixed", 600}, {"text/plain;charset=us-ascii;format=fixed", 900}}}) {
            EXPECT_EQ(wire_media_quality(parsed.state_.request(), off), exp_q) << off;
        }
    }

    // Invalid parameter suffixes preserve earlier best match; malformed offered types never match.
    for (const std::string_view bad : {"text/plain;format=flowed;FORMAT=flowed;q=1", "text/plain;format=flowed;charset=\"unterminated", "text/plain;format=flowed;charset;q=1", "text/plain;format=flowed;unknown=present;q=1"}) {
        EXPECT_EQ(media_quality({"text/plain;q=0.5", bad}, plain_flowed), 500) << bad;
    }
    for (const std::string_view bad_offered : {"text/plain;charset=utf-8;profile", "text/plain;charset=utf-8;profile=", "text/plain;charset=utf-8;profile=\"unterminated", "text/plain;charset=utf-8;CHARSET=utf-8", "text/plain;charset=utf-8;CHARSET=latin1", "text/plain;charset=utf-8;profile =example"}) {
        EXPECT_EQ(media_quality({"text/plain;charset=utf-8;q=1"}, bad_offered), 0) << bad_offered;
    }

    // Empty parameter slots & quality/parameter validation consistency across field orders.
    for (const std::string_view off : {"text/plain;charset=utf-8", "text/plain;;charset=utf-8; ;"}) {
        for (const auto& [field, exp_q] : std::array<std::pair<std::string_view, int>, 16>{{{"", 0}, {", ,", 0}, {"text/plain;", 1000}, {"text/plain; \t; charset=utf-8;;", 1000}, {"text/plain;;q=0.6; ;", 600}, {"text/plain;;q=0;;", 0}, {"text/*;;q=0.4;", 400}, {"*/*;;q=0.3;", 300}, {"text/plain;;q=;", 0}, {"text/plain;;q=\"0.6\";", 600}, {"text/plain;;q=0.6;;Q=0.8;", 0}, {"text/plain;;q=0.1234;", 0}, {"text/plain;;charset=;q=1;", 0}, {"text/plain;;charset =utf-8;q=1;", 1000}, {"text/plain;;charset= utf-8;q=1;", 1000}, {"text/plain;;charset=latin1;q=1;", 0}}}) {
            EXPECT_EQ(media_quality({field}, off), exp_q) << field;
        }
    }
    constexpr std::string_view gen_slot = "text/plain;;q=0.8;";
    constexpr std::string_view spec_slot = "text/plain; ;charset=utf-8;;q=0;";
    EXPECT_TRUE(media_quality({gen_slot, spec_slot}, "text/plain;;charset=utf-8;") == 0 && media_quality({spec_slot, gen_slot}, "text/plain;;charset=utf-8;") == 0 && media_quality({gen_slot, spec_slot}, "text/plain;;charset=latin1;") == 800 && media_quality({spec_slot, gen_slot}, "text/plain;;charset=latin1;") == 800 && media_quality({gen_slot, "text/plain;q=0.2"}, "text/plain;") == 800 && media_quality({"text/plain;q=0.2", gen_slot}, "text/plain;") == 800);

    constexpr std::string_view prof_offered = R"(text/plain;profile="a;b=c";charset=UTF-8)";
    for (const auto& [field, exp_q] : std::array<std::pair<std::string_view, int>, 11>{{{R"(text/plain;q=0.2;profile="a;b=c";charset=utf-8)", 200}, {R"(text/plain;charset="utf-8";profile="a;b=c";q=0.3)", 300}, {R"(text/plain;profile="a;b=c";q=0)", 0}, {R"(text/plain;q=invalid;profile="a;b=c")", 0}, {R"(text/plain;profile="a;b=c";q="0.5")", 500}, {R"(text/plain;q=;profile="a;b=c")", 800}, {R"(text/plain;q=0.5;Q=0.4;profile="a;b=c")", 800}, {R"(text/plain;profile="a;b=c"suffix;q=0.5)", 800}, {R"(text/plain;profile=a/b;q=0.5)", 800}, {R"(text/plain;profile = "a;b=c";charset =utf-8;q=0.5)", 500}, {R"(text/plain;profile="a;b=c";charset= utf-8;CHARSET=utf-8;q=0.5)", 800}}}) {
        EXPECT_TRUE(media_quality({"text/*;q=0.8", field}, prof_offered) == exp_q && media_quality({field, "text/*;q=0.8"}, prof_offered) == exp_q) << field;
    }
}

TEST(Ruvia, split_accept_weight_preserves_constraints_for_every_offer) {
    constexpr std::string_view wire =
        "GET / HTTP/1.1\r\nHost: example.test\r\n"
        "Accept: */*;q=0.5, text / *;q=\"0\r\n"
        "Accept: ignored;level=2\r\n"
        "Accept: end\";level=1\r\n\r\n";
    const auto parsed = parse_http1_request_message(wire);
    ASSERT_TRUE(parsed.complete());
    constexpr std::array<std::string_view, 3> offers{"text/html;level=1", "text/plain;level=1", "text/html;level=2"};
    EXPECT_EQ(negotiate_request_media_type(parsed.state_.request(), offers), offers.back());
}

TEST(Ruvia, http_accept_combines_fragmented_parameters_before_scoring) {
    constexpr std::string_view offered = R"(text/plain;profile="alpha, beta";level=2)";
    http_accept_match match;
    match.update_media_type(std::string(R"(text/*;q=0.3, text/plain;level=2;profile="alpha)"), std::string(offered));
    EXPECT_EQ(match.quality(), 300);
    match.update_media_type(R"(beta";q=0.8, text/plain;q=0.9)", offered);
    EXPECT_EQ(match.quality(), 800);

    EXPECT_EQ(media_quality({R"(text/plain;q=0;profile="alpha\)", R"(beta";level=2, */*;q=0.6)"}, offered), 0);
    EXPECT_EQ(media_quality({R"(text/plain;profile="alpha)", R"(Beta";q=0.8, text/plain;q=0.2)"}, offered), 200);
    EXPECT_EQ(media_quality({R"(text/plain;profile="alpha)", R"(beta";LEVEL=2;level=2, */*;q=0.5)"}, offered), 500);
    EXPECT_EQ(media_quality({R"(text/plain;format=fixed;profile="alpha)", R"(beta";FORMAT=fixed, */*;q=0.5)"}, offered), 500);
    EXPECT_EQ(media_quality({R"(text/plain;profile="alpha)", R"(beta";other="x)", R"(y";q=0.7)"}, R"(text/plain;other="x, y";profile="alpha, beta")"), 700);
    EXPECT_EQ(media_quality({R"(text/plain;profile="a)", "", R"(b\"c";q=0.2)"}, R"(text/plain;profile="a, , b\"c")"), 200);
    EXPECT_EQ(media_quality({R"(text/*;component="a)", "b", R"(c";component=VTODO;q=0.6)"}, R"(text/calendar;component="\A, b, x";component="a, B, C";component=vtodo)"), 600);
    EXPECT_EQ(media_quality({R"(text/plain;q="bad)", R"(weight", */*;q=0.8)"}, offered), 0);

    // The text in the middle is data even if no offer matches the first
    // fragment or if the field ends without a closing DQUOTE.
    EXPECT_EQ(media_quality({R"(text/plain;note="unfinished)", "application/json", R"(end", application/json;q=0.3)"}, "application/json"), 300);
    EXPECT_EQ(media_quality({R"(*/*;q=0.2, text/plain;profile="alpha)", "application/json"}, "application/json"), 200);
    EXPECT_EQ(token_quality({R"(fr;q="bad)", "en", R"(end", en;q=0.3)"}, "en", http_accept_token_match_mode::language_prefix), 300);

    const auto prefix = media_type_with_parameters(63) + R"(;last="a)";
    const auto full = prefix + R"(, b")";
    EXPECT_EQ(media_quality({prefix, R"(b")"}, full), 1000);
    EXPECT_EQ(media_quality({"*/*;q=0.2", prefix, R"(b";q=0.8)"}, full), 200);
}

TEST(Ruvia, http_accept_media_type_registered_parameters_charsets_and_profiles) {
    // Registered parameter case rules (atom, multipart/related, calendar, text/plain) and media-type defaults.
    constexpr std::string_view cal_comp = R"(text/*;component=vevent;Component="vtodo";q=0.8, text/*;component=vtodo;q=0.5, text/*;q=0.3)";
    constexpr std::string_view cal_charset = R"(text/calendar;component="vtimezone";COMPONENT=vevent;q=0.7, text/calendar;charset=csUTF8;component=vevent;Component=vtimezone;q=0.3, text/calendar;charset=US-ASCII;q=0.5)";
    constexpr std::string_view related_vendor = R"(multipart/related;TYPE="APPLICATION/VND.API+JSON";q=0.4, multipart/related;type="application/json";q=0.9, multipart/*;q=0.8)";
    constexpr std::string_view ordered_field = R"(text/plain;note="a;b=c";format="flowed";profile=aB;charset=utf-8;q=0.8)";
    const auto parsed_range = parse_http_media_range(R"(text/*;component=vevent;Component="vtodo";q=0.8)");
    EXPECT_TRUE(parsed_range && parsed_range->parameter_count_ == 2U);

    for (const auto& [field, offered, exp_q] : std::array<std::tuple<std::string_view, std::string_view, int>, 22>{{{"application/atom+xml;TYPE=\"ENTRY\";q=0.9, application/*;q=0.2", "application/atom+xml;type=entry", 900}, {"application/atom+xml;TYPE=\"ENTRY\";q=0.9, application/*;q=0.2", "application/atom+xml;type=feed", 200}, {"multipart/related;type=\"Application/X-FixedRecord\";q=0.9, multipart/*;q=0.2", "multipart/related;type=\"application/x-fixedrecord\";boundary=Demo", 900}, {R"(multipart/related;type="TEXT/CALENDAR";q=0.8, multipart/related;START="<Root@calendar.example>";type="TEXT/CALENDAR";q=0.4)", R"(Multipart/Related;Start="<Root@calendar.example>";TYPE="text/calendar";boundary=CalendarParts)", 400}, {"multipart/related;boundary=demo", "multipart/related;type=\"application/x-fixedrecord\";boundary=Demo", 0}, {"application/x-custom;type=ENTRY", "application/x-custom;type=entry", 0}, {related_vendor, R"(multipart/related;boundary=Parts;type="application/vnd.api+json")", 400}, {related_vendor, R"(multipart/related;type="application/vnd.example+json";boundary=Parts)", 800}, {R"(text/calendar;method="REQUEST";q=0.9, text/*;q=0.3)", "text/calendar;method=request", 900}, {R"(text/calendar;method="REQUEST";q=0.9, text/*;q=0.3)", "text/calendar;method=REPLY", 300}, {cal_comp, "text/calendar;component=VTODO;component=VEVENT", 800}, {cal_comp, "text/calendar;component=VTODO", 500}, {cal_comp, "text/calendar;component=VEVENT", 300}, {R"(text/calendar;optinfo="declined";q=0.7, text/calendar;optinfo=accepted;OptInfo="declined";q=0.4)", "text/calendar;optinfo=declined;optinfo=accepted", 400}, {"text/*;component=event;component=event;q=0, */*;q=0.6", "text/plain;component=event", 600}, {cal_charset, "Text/Calendar;component=VEVENT;COMPONENT=VTIMEZONE", 300}, {cal_charset, "text/calendar;component=VTIMEZONE;component=VEVENT;charset=US-ASCII", 700}, {"text/*;charset=UTF-8;q=0.3, text/*;q=0.7", "text/calendar", 300}, {ordered_field, R"(text/plain;FORMAT=flowed;note="a;b=c";profile="\a\B";CHARSET="UTF-8")", 800}, {ordered_field, R"(text/plain;CHARSET="UTF-8";profile="\a\B";note="a;b=c";FORMAT=flowed)", 800}, {ordered_field, R"(text/plain;profile=aB;note="a;b=c";charset=utf-8;format="flowed")", 800}, {R"(application/example;TYPED="a=b";TYPE="";q=0.3, application/example;type="a=b";q=0.9)", R"(application/example;type="";typed="a=b")", 300}}}) {
        EXPECT_EQ(media_quality({field}, offered), exp_q) << field << " -> " << offered;
    }
    for (const auto& [field, offered, exp_q] : std::array<std::tuple<std::string_view, std::string_view, int>, 22>{{{"text/plain;format=Flowed;q=0.7", "text/plain;format=flowed", 700}, {"text/plain;format=fixed;q=0.4", "TEXT/PLAIN;FORMAT=FIXED", 400}, {"text/plain;delsp=Yes;q=0.6", "text/plain;format=flowed;delsp=yes", 600}, {R"(text/plain;format="\F\L\O\W\E\D";delsp="\N\O";q=0.5)", "text/plain;format=flowed;delsp=no", 500}, {"text/plain;format=flowed;delsp=yes;q=0.3", R"(text/plain;format="\F\L\O\W\E\D";DELSP="\Y\E\S")", 300}, {"text/plain;format=fixed;q=0.5", "text/plain", 500}, {"text/plain;format=fixed", "text/plain;format=unrecognized", 1000}, {"text/plain;format=flowed", "text/plain", 0}, {"text/plain;format=flowed;DelSp=No", "text/plain;format=flowed", 1000}, {"text/plain;delsp=no", "text/plain;format=flowed;delsp=unrecognized", 1000}, {"text/plain;delsp=no", "text/plain;format=flowed;delsp=yes", 0}, {"text/plain;delsp=yes", "text/plain;format=fixed;delsp=yes", 0}, {"text/*;charset=\"ANSI_X3.4-1968\";q=0.7", "TEXT/PLAIN", 700}, {"text/plain;charset=us-ascii", "text/plain;charset=utf-8", 0}, {"text/*;charset=us-ascii", "text/example", 0}, {"*/*;format=fixed", "text/example", 0}, {"*/*;q=1, text/plain;format=fixed;charset=us-ascii;q=0", "text/plain", 0}, {"application/plain;format=Flowed", "application/plain;format=flowed", 0}, {"text/example;format=Flowed", "text/example;format=flowed", 0}, {"application/plain;delsp=Yes", "application/plain;delsp=yes", 0}, {"text/example;delsp=Yes", "text/example;delsp=yes", 0}, {"text/plain;profile=Example", "text/plain;profile=example", 0}}}) {
        EXPECT_EQ(media_quality({field}, offered), exp_q) << field << " -> " << offered;
    }
    EXPECT_FALSE(is_valid_http_content_type_field_value(R"(application/example;type="";typed="a=b";Type=other)"));

    // Media charset registered IANA aliases over wildcard fallback.
    for (const auto& [field, offered, exp_q] : std::array<std::tuple<std::string_view, std::string_view, int>, 8>{{{R"(text/html;Charset="utf-8";q=0.3)", "Text/HTML;charset=UTF-8", 300}, {"application/atom+xml;charset=UTF-8;TYPE=FEED;q=0.3", R"(application/atom+xml;type="feed";charset="csUTF8")", 300}, {"text/plain;charset=LaTiN1;q=0.3", "text/plain;charset=ISO-8859-1", 300}, {"text/plain;charset=latin1;q=0", R"(text/plain;charset="ISO_8859-1:1987")", 0}, {R"(text/plain;charset="ISO_8859-1\:1987";q=0.3)", "text/plain;charset=ISO-8859-1", 300}, {"text/plain;charset=latin1;q=0.3", "text/plain;charset=windows-1252", 800}, {"text/plain;charset=x-example;q=0.3", R"(text/plain;charset="X-Example")", 300}, {"text/plain;charset=x-example;q=0.3", "text/plain;charset=x-other", 800}}}) {
        EXPECT_EQ(media_quality({"*/*;q=0.8", field}, offered), exp_q) << field << " -> " << offered;
    }

    // text/plain exclusions and vendor profile exclusions survive field ordering.
    for (const std::string_view excl : {"text/plain;format=FLOWED;q=0", "text/*;delsp=YES;q=0", "*/*;format=FLOWED;delsp=YES;q=0"}) {
        constexpr std::string_view offered = "text/plain;format=flowed;delsp=yes";
        EXPECT_TRUE(media_quality({"*/*;q=0.8", excl}, offered) == 0 && media_quality({excl, "*/*;q=0.8"}, offered) == 0 && media_quality({"*/*;q=0.8, " + std::string(excl)}, offered) == 0);
    }
    constexpr std::string_view compat = "application/vnd.api+json;q=0.6, application/*;q=0.8";
    constexpr std::string_view excl_prof = R"(APPLICATION/VND.API+JSON;PROFILE="https://example.org/profiles/Compact;a,b";q=0)";
    constexpr std::string_view compact = R"(application/vnd.api+json;profile="https://example.org/profiles/Compact;a,b")";
    constexpr std::string_view other = R"(application/vnd.api+json;profile="https://example.org/profiles/compact;a,b")";
    for (const bool excl_first : {false, true}) {
        const auto a = excl_first ? excl_prof : compat;
        const auto b = excl_first ? compat : excl_prof;
        EXPECT_TRUE(media_quality({a, "application/vnd.api+json;q=0.6", b}, compact) == 0 && media_quality({a, "application/vnd.api+json;q=0.6", b}, other) == 600);
    }

    // Wire JSON-LD %2F vs / profile URI distinction and dynamic multipart boundary case sensitivity.
    const auto ld = parse_http1_request_message("GET / HTTP/1.1\r\nHost: example.test\r\nAccept: application/ld+json;profile=\"https://example.test/profiles/report%2Fsummary\";q=0.4, application/ld+json;profile=\"https://example.test/profiles/report/summary\";q=0.7\r\naccept: application/ld+json;q=0.9\r\n\r\n");
    ASSERT_TRUE(ld.complete());
    for (const auto& [off, exp_q] : std::array<std::pair<std::string_view, int>, 3>{{{R"(application/ld+json;profile="https://example.test/profiles/report%2Fsummary")", 400}, {R"(application/ld+json;profile="https://example.test/profiles/report/summary")", 700}, {"application/ld+json", 900}}}) {
        EXPECT_EQ(wire_media_quality(ld.state_.request(), off), exp_q);
    }
    const auto mp = parse_http1_request_message("GET / HTTP/1.1\r\nHost: example.test\r\nAccept: multipart/mixed;q=0.7\r\naccept: multipart/mixed;boundary=\"Report,2026:Part\";q=0\r\n\r\n");
    ASSERT_TRUE(mp.complete());
    EXPECT_TRUE(wire_media_quality(mp.state_.request(), R"(multipart/mixed;boundary="Report,2026\:Part")") == 0 && wire_media_quality(mp.state_.request(), R"(multipart/mixed;boundary="Report,2026\:part")") == 700);
}

TEST(Ruvia, http_accept_registered_charset_defaults_and_aliases) {
    // RFC 7111 §5.1: a CSV representation without a declared charset defaults to UTF-8.
    constexpr std::string_view csv = "text/*;q=0.2, text/csv;charset=csUTF8;q=0.6";
    EXPECT_EQ(media_quality({csv}, "Text/CSV;header=present"), 600);
    EXPECT_EQ(media_quality({csv}, "text/csv;charset=windows-1252"), 200);
    EXPECT_EQ(media_quality({"*/*, text/*;charset=utf-8;q=0"}, "text/csv"), 0);
    EXPECT_EQ(media_quality({"text/vcard;charset=utf-8"}, "text/vcard;version=4.0"), 1000);

    // IANA aliases are explicit matches, including quoted-pairs and exclusions.
    EXPECT_EQ(media_quality({R"(text/plain;charset="Extended_UNIX_Code_Packed_Format_for_Jap\anese";q=0.4)"}, "text/plain;charset=EUC-JP"), 400);
    EXPECT_EQ(media_quality({"text/html;charset=GBK;q=0, */*"}, "text/html;charset=CP936"), 0);
    constexpr auto charset = http_accept_token_match_mode::charset;
    EXPECT_EQ(token_quality({"*, UTF16LE;q=0"}, "UTF-16LE", charset), 0);
    EXPECT_EQ(token_quality({"UTF16LE"}, "UTF-16BE", charset), 0);
    EXPECT_EQ(token_quality({"utf16"}, "UTF-16LE", charset), 0);
    EXPECT_EQ(token_quality({"utf16"}, "UTF-16", charset), 1000);
    EXPECT_EQ(token_quality({"utf16be"}, "UTF-16BE", charset), 1000);
    EXPECT_EQ(token_quality({"utf32"}, "UTF-32", charset), 1000);
    EXPECT_EQ(token_quality({"utf32le"}, "UTF-32LE", charset), 1000);
    EXPECT_EQ(media_quality({R"(text/*, text/plain;charset="UTF32\BE";q=0)"}, "text/plain;charset=UTF-32BE"), 0);
    EXPECT_EQ(token_quality({"*, csUTF16LE;q=0"}, "UTF-16LE", charset), 0);
    EXPECT_EQ(token_quality({"*, csUTF16LE;q=0"}, "UTF-16BE", charset), 1000);
    EXPECT_EQ(token_quality({"MS_Kanji;q=0.3"}, "csShiftJIS", charset), 300);
    EXPECT_EQ(token_quality({"*, csWindows31J;q=0"}, "Windows-31J", charset), 0);
    EXPECT_EQ(token_quality({"*, csWindows31J;q=0"}, "Shift_JIS", charset), 1000);
    EXPECT_EQ(token_quality({"csTIS620;q=0.4"}, "ISO-8859-11", charset), 400);
    EXPECT_EQ(token_quality({"*, csISO2022JP;q=0"}, "ISO-2022-JP", charset), 0);
    EXPECT_EQ(token_quality({"*, csISO2022JP;q=0"}, "ISO-2022-JP-2", charset), 1000);
    EXPECT_EQ(media_quality({R"(text/*, text/plain;charset="csISO2022CN\EXT";q=0)"}, "text/plain;charset=ISO-2022-CN-EXT"), 0);
    EXPECT_EQ(media_quality({"text/plain;charset=csISO2022CN"}, "text/plain;charset=ISO-2022-CN-EXT"), 0);
    EXPECT_EQ(token_quality({"*", "Latin2;q=0"}, "ISO-8859-2", charset), 0);
    EXPECT_EQ(token_quality({"csISOLatin5;q=0.4"}, "ISO-8859-9", charset), 400);
    EXPECT_EQ(token_quality({"iso-ir-144;q=0.7"}, "Cyrillic", charset), 700);
    EXPECT_EQ(token_quality({"hebrew;q=0, *"}, "ISO-8859-8-I", charset), 1000);
    EXPECT_EQ(token_quality({"*, csISO88598I;q=0"}, "ISO_8859-8-I", charset), 0);
    EXPECT_EQ(token_quality({"*, csISO88598I;q=0"}, "ISO-8859-8-E", charset), 1000);
    EXPECT_EQ(media_quality({R"(text/*, text/plain;charset="csISO88596\E";q=0)"}, "text/plain;charset=ISO-8859-6-E"), 0);
    EXPECT_EQ(media_quality({"text/plain;charset=ISO_8859-6-I"}, "text/plain;charset=csISO88596E"), 0);
    EXPECT_EQ(token_quality({"*, shift-jis;q=0"}, "Shift_JIS", charset), 0);
    EXPECT_EQ(token_quality({"*, csBig5HKSCS;q=0"}, "Big5", charset), 1000);
    EXPECT_EQ(token_quality({"*, csBig5HKSCS;q=0"}, "Big5-HKSCS", charset), 0);
    EXPECT_EQ(token_quality({"csWindows874;q=0.4"}, "windows-874", charset), 400);
    EXPECT_EQ(token_quality({"csWindows874"}, "TIS-620", charset), 0);
    EXPECT_EQ(token_quality({"*, mac;q=0"}, "csMacintosh", charset), 0);
    EXPECT_EQ(token_quality({"866;q=0.6"}, "cp866", charset), 600);
    EXPECT_EQ(token_quality({"ISO_8859-16:2001;q=0, *"}, "latin10", charset), 1000);
    EXPECT_EQ(media_quality({R"(text/*, text/plain;charset="ISO_8859-16\:2001";q=0)"}, "text/plain;charset=latin10"), 0);
    EXPECT_EQ(media_quality({"text/plain;charset=Latin-9"}, "text/plain;charset=ISO-8859-15"), 1000);
    EXPECT_EQ(token_quality({"*, csWindows1250;q=0"}, "CP1250", charset), 0);
    EXPECT_EQ(token_quality({"windows-1258;q=0.7"}, "csWindows1258", charset), 700);
    EXPECT_EQ(token_quality({"windows-1259"}, "CP1259", charset), 0);
    EXPECT_EQ(token_quality({"*, csUTF32BE;q=0"}, "UTF-32BE", charset), 0);
    EXPECT_EQ(token_quality({"*, csUTF32BE;q=0"}, "UTF-32LE", charset), 1000);
    EXPECT_EQ(token_quality({"csUTF32"}, "UTF-32", charset), 1000);
    EXPECT_EQ(media_quality({R"(text/plain;charset="cp1251";q=0, text/*)"}, "text/plain;charset=windows-1251"), 0);
    EXPECT_EQ(media_quality({"text/plain;charset=csKOI8R"}, "text/plain;charset=KOI8-R"), 1000);
    EXPECT_EQ(media_quality({"text/plain;charset=csKOI8U"}, "text/plain;charset=KOI8-R"), 0);
}

TEST(Ruvia, registered_charset_exclusions_respect_code_pages_and_quoted_names) {
    constexpr auto charset = http_accept_token_match_mode::charset;
    EXPECT_EQ(token_quality({"*, cp850;q=0"}, "IBM850", charset), 0);
    EXPECT_EQ(token_quality({"*, cp850;q=0"}, "IBM852", charset), 1000);
    EXPECT_EQ(token_quality({"csPC850Multilingual;q=.4"}, "850", charset), 400);
    EXPECT_EQ(token_quality({"*, Chinese;q=0"}, "GB_2312-80", charset), 0);
    EXPECT_EQ(token_quality({"*, Chinese;q=0"}, "GB2312", charset), 1000);
    EXPECT_EQ(token_quality({"*, NF_Z_62-010_(1973);q=0"}, "ISO646-FR1", charset), 1000);
    EXPECT_EQ(media_quality({R"field(text/plain;charset="NF_Z_62-010_\(1973\)";q=0, text/*)field"}, "text/plain;charset=ISO646-FR1"), 0);
    EXPECT_EQ(media_quality({"text/plain;charset=csCP50220;q=0.4"}, "text/plain;charset=CP50220"), 400);
}

TEST(Ruvia, unicode_charset_alias_exclusions_do_not_apply_to_related_encodings) {
    constexpr auto charset = http_accept_token_match_mode::charset;
    for (const auto& [alias, name, distinct] : {
             std::tuple{"csUnicode", "ISO-10646-UCS-2", "UTF-16"},
             std::tuple{"csUCS4", "ISO-10646-UCS-4", "UTF-32"},
             std::tuple{"csUnicode11", "UNICODE-1-1", "ISO-10646-UCS-2"},
             std::tuple{"csUnicode11UTF7", "UNICODE-1-1-UTF-7", "UTF-7"},
             std::tuple{"csUTF7", "UTF-7", "UTF-7-IMAP"},
             std::tuple{"csUTF7IMAP", "UTF-7-IMAP", "UTF-7"},
             std::tuple{"csSCSU", "SCSU", "BOCU-1"},
             std::tuple{"csCESU8", "CESU-8", "UTF-8"},
             std::tuple{"CP65001", "UTF-8", "CESU-8"},
             std::tuple{"csBOCU1", "BOCU-1", "SCSU"},
         }) {
        const auto exclusion = std::string(alias) + ";q=0";
        EXPECT_EQ(token_quality({"*", exclusion}, name, charset), 0) << alias;
        EXPECT_EQ(token_quality({"*", exclusion}, distinct, charset), 1000) << alias;
    }
    EXPECT_EQ(media_quality({R"(text/plain;charset="csCESU-8";q=0, text/*)"}, "text/plain;charset=CESU-8"), 0);
    EXPECT_EQ(media_quality({"text/plain;charset=BOCU-1;q=.3"}, "text/plain;charset=csBOCU-1"), 300);
    EXPECT_EQ(media_quality({R"(text/*, text/plain;charset="Cp65001";q=0)"}, "text/plain;charset=UTF-8"), 0);
    EXPECT_EQ(media_quality({"text/plain;charset=UTF8;q=.6"}, "text/plain;charset=cp65001"), 600);
    EXPECT_EQ(token_quality({"CP65001"}, "UTF-8", http_accept_token_match_mode::exact), 0);

    const auto parsed = parse_http1_request_message("GET / HTTP/1.1\r\nHost: example.test\r\nAccept-Charset: *, cp65001;q=0, cp65002;q=0\r\n\r\n");
    ASSERT_TRUE(parsed.complete());
    constexpr std::string_view offers[]{"UTF-8", "CP65002", "UTF-16LE"};
    EXPECT_EQ(negotiate_request_token(parsed.state_.request(), offers, charset), "UTF-16LE");
}

TEST(Ruvia, http_accept_language_and_charset_token_negotiation) {
    constexpr auto lang = http_accept_token_match_mode::language_prefix;
    constexpr auto exact = http_accept_token_match_mode::exact;
    constexpr auto charset = http_accept_token_match_mode::charset;

    // Whole-subtag filtering (RFC 4647 §3.3.1), trailing-dot qvalue, longest-match & extension subtags.
    for (const auto& [off, exp_q] : std::array<std::pair<std::string_view, int>, 7>{{{"de-DE", 800}, {"de-DE-1996", 800}, {"de", 0}, {"de-Deva", 0}, {"de-Latn-DE", 0}, {"es-419", 600}, {"es-ES", 0}}}) {
        EXPECT_EQ(token_quality({"dE-dE;q=0.8, ES-419;q=0.6"}, off, lang), exp_q) << off;
    }
    EXPECT_TRUE(token_quality({"de-DE, ES-419;q=1."}, "es-419", lang) == 1000 && token_quality({"de-DE, ES-419;q=1."}, "de-DE-1996", lang) == 1000 && token_quality({"de-DE, ES-419;q=1."}, "de-Latn-DE", lang) == 0);
    for (const auto& [field, exp_q] : std::array<std::pair<std::string_view, int>, 10>{{{"zh;q=1, zh-Hant;q=0", 0}, {"zh-Hant;q=0, zh;q=1", 0}, {"zh;q=1, zh-Hant;q=0.6", 600}, {"zh-Hant;q=0.6, zh;q=1", 600}, {"zh;q=0, ZH-hant;q=0.6", 600}, {"*;q=1, zh-Hant;q=0", 0}, {"zh-Hant;q=0.3, zh-Hant;q=0.8", 800}, {"zh-Hant;q=0.8, zh-Hant;q=0.3", 800}, {"zh-Hant;q=1, zh-Hant-TW;q=0", 0}, {"zh-Hant;q=0, zh-Hant-TW;q=0.4", 400}}}) {
        EXPECT_EQ(token_quality({field}, "zh-Hant-TW", lang), exp_q) << field;
    }
    EXPECT_TRUE(token_quality({"zh-Hant;q=0.9, zh-Hant-TW-u-ca-roc; q=0.075"}, "zh-Hant-TW-u-ca-roc-nu-hanidec", lang) == 75 && token_quality({"zh-Hant;q=0.9, zh-Hant-TW-u-ca-roc; q=0.075"}, "zh-Hant-TW-u-ca-gregory-nu-hanidec", lang) == 900);
    EXPECT_TRUE(token_quality({"en;q=0.9, fr;q=0.7, de;q=0.7", "en-GB;q=0"}, "en-GB", lang) == 0 && token_quality({"en;q=0.9, fr;q=0.7, de;q=0.7", "en-GB;q=0"}, "en-GB-x-local", lang) == 0 && token_quality({"en;q=0.9, fr;q=0.7, de;q=0.7", "en-GB;q=0"}, "fr-CA", lang) == 700 && token_quality({"en;q=0.9, fr;q=0.7, de;q=0.7", "en-GB;q=0"}, "en-US", lang) == 900);

    EXPECT_EQ(token_quality({"EN_us;q=0.5, en;q=1"}, "en-US", lang), 1000);
    EXPECT_EQ(token_quality({"*, zh_Hant_TW;q=0"}, "zh-Hant-TW-x-local", lang), 1000);
    EXPECT_EQ(token_quality({"en-US;q=0", "en_US"}, "en-US", lang), 0);
    EXPECT_EQ(token_quality({"en_US"}, "en_US", lang), 0);
    EXPECT_EQ(token_quality({"en_US"}, "en-US", exact), 0);
    EXPECT_EQ(token_quality({"x_test"}, "x-test", charset), 0);

    const auto parsed_request = parse_http1_request_message("GET / HTTP/1.1\r\nHost: example.test\r\nAccept-Language: *, en_US, en, fr\r\nAccept-Language: en-US;q=0\r\nAccept-Charset: *, utf8\r\nAccept-Charset: UTF16LE;q=0\r\n\r\n");
    ASSERT_TRUE(parsed_request.complete());
    const auto& request = parsed_request.state_.request();
    constexpr std::string_view languages[]{"en-US", "fr"};
    constexpr std::string_view charsets[]{"UTF-16LE", "UTF-8"};
    EXPECT_EQ(ruvia::negotiate_request_token(request, languages, lang), "fr");
    EXPECT_EQ(ruvia::negotiate_request_token(request, charsets, charset), "UTF-8");

    // Wire multi-line Accept-Language order invariance.
    for (const std::string_view wire : {
             "GET / HTTP/1.1\r\nHost: example.test\r\nAccept-Language: *;q=0.3, de-DE;q=0, fr-CA;q=0.4, da, EN-gb;q=0.8, sr-Latn;q=0.9\r\naccept-language: de;q=0.7, fr;q=0, en;q=0.7, SR-latn;q=0.2\r\n\r\n",
             "GET / HTTP/1.1\r\nHost: example.test\r\naccept-language: de;q=0.7, fr;q=0, en;q=0.7, SR-latn;q=0.2\r\nAccept-Language: *;q=0.3, de-DE;q=0, fr-CA;q=0.4, da, EN-gb;q=0.8, sr-Latn;q=0.9\r\n\r\n",
             "GET / HTTP/1.1\r\nHost: example.test\r\nAccept-Language: *;q=0.3, de-DE;q=0, fr-CA;q=0.4, da, EN-gb;q=0.8, sr-Latn;q=0.9, de;q=0.7, fr;q=0, en;q=0.7, SR-latn;q=0.2\r\n\r\n",
         }) {
        const auto parsed = parse_http1_request_message(wire);
        ASSERT_TRUE(parsed.complete());
        for (const auto& [off, exp_q] : std::array<std::pair<std::string_view, int>, 11>{{{"de-DE-1996", 0}, {"de-Latn-DE", 700}, {"fr-FR", 0}, {"fr-CA", 400}, {"it-IT", 300}, {"da-DK", 1000}, {"en-GB", 800}, {"en-US", 700}, {"enm", 300}, {"sr-Latn-RS", 900}, {"sr-Cyrl-RS", 300}}}) {
            EXPECT_EQ(wire_token_quality(parsed.state_.request(), "Accept-Language", off, lang), exp_q) << off;
        }
    }

    // Exact mode vs language_prefix, strict weight-only parameter syntax, and invalid-line tolerance.
    EXPECT_TRUE(token_quality({"de-DE;q=1"}, "de-DE-1996", exact) == 0 && token_quality({"de-DE;q=1", "*;q=0.8"}, "de-DE-1996", exact) == 800 && token_quality({"de-DE;q=1", "*;q=0.8", "DE-de-1996;q=0.2"}, "de-DE-1996", exact) == 200);
    for (const auto mode : {exact, lang}) {
        const std::string_view off = mode == exact ? "en" : "en-US";
        for (const auto& [field, exp_q] : std::array<std::pair<std::string_view, int>, 19>{{{"en", 1000}, {"EN \t; \tQ=0.5", 500}, {"en;q=0", 0}, {"en;q=0.999", 999}, {"en;level=1", 0}, {"en;q=0.5;level=1", 0}, {"en;level=1;q=0.5", 0}, {"en;q=\"0.5\"", 500}, {"en;q=0.8;q=0.6", 0}, {"en;q =1", 1000}, {"en;q= 1", 1000}, {"en;q=0.1234", 0}, {"*;level=1", 0}, {"*;q=0.5;level=1", 0}, {"en;", 0}, {"en;;q=0.5", 0}, {"en;q=0.5;", 0}, {"*;;", 0}, {"*;q=0.4", 400}}}) {
            EXPECT_EQ(token_quality({field}, off, mode), exp_q) << field;
        }
        EXPECT_TRUE(token_quality({"en;q=0.6", "en;level=1"}, off, mode) == 600 && token_quality({"en;level=1", "en;q=0.6"}, off, mode) == 600);
    }

    // Charset IANA aliases before wildcard fallback (vs exact mode without aliasing).
    EXPECT_TRUE(token_quality({"*;q=1", "LaTiN1;q=0."}, "ISO-8859-1", charset) == 0 && token_quality({"cp819;Q=0.125"}, "latin1", charset) == 125 && token_quality({"UTF-8;q=1."}, "csUTF8", charset) == 1000);
    EXPECT_TRUE(token_quality({"latin1, *;q=0.001"}, "windows-1252", charset) == 1 && token_quality({"x-example, *;q=0"}, "X-Example", charset) == 1000 && token_quality({"ISO_8859-1:1987;q=0, *;q=0.6"}, "latin1", charset) == 600 && token_quality({"latin1, *;q=0.1"}, "ISO-8859-1", exact) == 100);
    EXPECT_TRUE(token_quality({"*;q=0.8", "latin1;q=0, csUTF8;q=0.5"}, "ISO-8859-1", charset) == 0 && token_quality({"*;q=0.8", "latin1;q=0, csUTF8;q=0.5"}, "UTF-8", charset) == 500 && token_quality({"*;q=0.8", "latin1;q=0, csUTF8;q=0.5"}, "US-ASCII", charset) == 800);
}

// --- Byte range set ---

TEST(Ruvia, byte_range_set_outcomes_ows_and_huge_numerals) {
    for (const auto& [hdr, off, len] : std::array<std::tuple<std::string_view, std::uint64_t, std::uint64_t>, 5>{{{"bytes=10-19", 10, 10}, {"bytes= \t10-19", 10, 10}, {"bytes=10-19 \t", 10, 10}, {" \tbytes=20-29\t ", 20, 10}, {"ByTeS= \t-5", 95, 5}}}) {
        const auto r = resolve_http_byte_range_set(hdr, 100);
        ASSERT_TRUE(!r.ignored() && !r.unsatisfiable() && r.size() == 1U) << hdr;
        EXPECT_TRUE(r[0].offset_ == off && r[0].length_ == len);
    }
    const auto ignored = resolve_http_byte_range_set("items=10-19", 100);
    const auto unsat = resolve_http_byte_range_set("bytes=100-", 100);
    EXPECT_TRUE(ignored.ignored() && ignored.size() == 0U && !unsat.ignored() && unsat.unsatisfiable() && unsat.size() == 0U);
    for (const auto bad : {"bytes =0-1", "bytes\t=0-1", "bytes=0 -1", "bytes=0-\t1", "bytes=0-1, - 2", "bytes=0-1, 10\t-12"}) {
        EXPECT_TRUE(resolve_http_byte_range_set(bad, 100).ignored()) << bad;
    }
    const auto spaced = resolve_http_byte_range_set("bytes= 0-1 \t, -2, \t10-12", 100);
    ASSERT_EQ(spaced.size(), 3U);
    EXPECT_TRUE(spaced[0].offset() == 0 && spaced[0].length() == 2);
    EXPECT_TRUE(spaced[1].offset() == 98 && spaced[1].length() == 2);
    EXPECT_TRUE(spaced[2].offset() == 10 && spaced[2].length() == 3);
    for (const std::string_view bad : {"items=0-99", "0-99", "bytes=500-100", "bytes=abc", "bytes=x-9", "bytes=0-x", "bytes=-x", "bytes=-", "bytes=0--1", "bytes=0 1-2", "bytes=0-1 2", "bytes=0-\r1", "bytes=0-1, 3 - 2", "bytes=0-1 \t 2-3", "bytes=", "bytes=184467440737095516160x-", "bytes=184467440737095516160-184467440737095516159", "bytes=184467440737095516160-00018446744073709551616", "bytes=18446744073709551616-18446744073709551615"}) {
        EXPECT_TRUE(resolve_http_byte_range_set(bad, 1000).ignored()) << bad;
    }
    // Huge decimal numerals (> UINT64_MAX) preserve RFC range comparison & clamping semantics.
    for (const std::string_view u : {"bytes=184467440737095516160-", "bytes=00018446744073709551616-18446744073709551617", "bytes=18446744073709551615-18446744073709551616"}) {
        EXPECT_TRUE(resolve_http_byte_range_set(u, 1000).unsatisfiable()) << u;
    }
    for (const std::string_view huge_all : {"bytes=0-184467440737095516160", "bytes=-184467440737095516160"}) {
        const auto r = resolve_http_byte_range_set(huge_all, 1000);
        EXPECT_TRUE(r.size() == 1U && r[0].offset_ == 0U && r[0].length_ == 1000U);
    }
}

TEST(Ruvia, byte_range_set_order_coalescing_and_limits) {
    const auto disjoint = resolve_http_byte_range_set("bytes=50-59,0-9,20-29,90-", 100);
    ASSERT_EQ(disjoint.size(), 4U);
    EXPECT_TRUE(disjoint[0].offset_ == 50U && disjoint[1].offset_ == 0U && disjoint[2].offset_ == 20U && disjoint[3].offset_ == 90U);

    // Coalesced parts take the slot of their earliest member and bridge transitive overlaps.
    const auto coalesced = resolve_http_byte_range_set("bytes=20-29,0-9,10-19,18-22,90-", 100);
    const auto bridged = resolve_http_byte_range_set("bytes=30-39,0-9,50-59,5-35", 100);
    ASSERT_TRUE(!coalesced.ignored() && !coalesced.unsatisfiable() && coalesced.size() == 2U && bridged.size() == 2U);
    EXPECT_TRUE(coalesced[0].offset_ == 0U && coalesced[0].length_ == 30U && coalesced[1].offset_ == 90U && coalesced[1].length_ == 10U);
    EXPECT_TRUE(bridged[0].offset_ == 0U && bridged[0].length_ == 40U && bridged[1].offset_ == 50U && bridged[1].length_ == 10U);
    EXPECT_TRUE(resolve_http_byte_range_set("bytes=0-1,900-", 100).size() == 1U && resolve_http_byte_range_set("bytes=100-,200-", 100).unsatisfiable());

    // Overlapping open-ended/suffix sets never multiply output bytes; >capacity disjoint sets are ignored.
    std::string open_ended = "bytes=", suffixes = "bytes=", over_limit = "bytes=";
    for (std::size_t i = 0; i < http_byte_range_set::capacity; ++i) {
        open_ended.append(i ? "," : "").append(std::to_string(http_byte_range_set::capacity - 1 - i)).append("-");
        suffixes.append(i ? ",-" : "-").append(std::to_string(1000 - i));
        over_limit.append(i ? "," : "").append(std::to_string(i * 2)).append("-").append(std::to_string(i * 2));
    }
    over_limit.append(",").append(std::to_string(http_byte_range_set::capacity * 2)).append("-").append(std::to_string(http_byte_range_set::capacity * 2));
    for (const auto& field : {open_ended, suffixes}) {
        const auto r = resolve_http_byte_range_set(field, 1000);
        EXPECT_TRUE(r.size() == 1U && r[0].offset_ == 0U && r[0].length_ == 1000U);
    }
    EXPECT_TRUE(resolve_http_byte_range_set(over_limit, 100).ignored());

    // Bounded empty-member tolerance (exact 32 empty-member cap).
    const auto empty_ok = resolve_http_byte_range_set("bytes=,0-1,,2-3,", 100);
    EXPECT_TRUE(empty_ok.size() == 1U && empty_ok[0].offset_ == 0U && empty_ok[0].length_ == 4U && resolve_http_byte_range_set("bytes=0-1,,3-4", 100).size() == 2U);
    EXPECT_TRUE(resolve_http_byte_range_set("bytes=,,", 100).ignored() && resolve_http_byte_range_set("bytes=0-1,,,,,,,,,,,,,,,,,,,,,,,,,,,,,,,,,,,,", 100).ignored());
    const std::string prefix = "bytes=" + std::string(32, ',');
    for (const auto tail : {"100-", "100-199", "-0"}) {
        const auto r = resolve_http_byte_range_set(prefix + tail, 100);
        EXPECT_TRUE(!r.ignored() && r.unsatisfiable());
    }
    const auto sat32 = resolve_http_byte_range_set(prefix + "0-1", 100);
    EXPECT_TRUE(sat32.size() == 1U && sat32[0].offset_ == 0U && sat32[0].length_ == 2U);
    EXPECT_TRUE(resolve_http_byte_range_set(prefix + ",100-", 100).ignored() && resolve_http_byte_range_set(prefix + ",0-1", 100).ignored());
}

TEST(Ruvia, byte_range_set_empty_representation_and_bounds) {
    for (const std::string_view u : {"bytes=0-0", "bytes=0-99", "BYTES=0-"}) {
        EXPECT_TRUE(resolve_http_byte_range_set(u, 0).unsatisfiable()) << u;
    }
    for (const std::string_view bad : {"bytes=-5", "bytes=-1", "bytes=abc", "bytes=5-2", "bytes=", "bytes=-", "bytes=0-0, invalid"}) {
        EXPECT_TRUE(resolve_http_byte_range_set(bad, 0).ignored()) << bad;
    }
    for (const auto invalid : {std::numeric_limits<std::int64_t>::min(), std::int64_t{-1}}) {
        EXPECT_THROW((void)resolve_http_byte_range_set("bytes=0-1", invalid), std::invalid_argument);
    }
    const auto resolved = resolve_http_byte_range_set("bytes=0-9", 100);
    ASSERT_EQ(resolved.size(), 1U);
    EXPECT_NO_THROW((void)resolved[0]);
    EXPECT_THROW((void)resolved[1], std::out_of_range);
    EXPECT_THROW((void)resolved[http_byte_range_set::capacity], std::out_of_range);
    const auto ignored = resolve_http_byte_range_set("items=0-9", 100);
    EXPECT_THROW((void)ignored[0], std::out_of_range);
}

// --- HTTP dates, RFC 3339 UTC, and civil dates ---

TEST(Ruvia, http_date_formatting_parsing_and_boundaries) {
    for (const auto& [seconds, imf] : std::array<std::pair<std::int64_t, std::string_view>, 14>{{{-2208988800LL, "Mon, 01 Jan 1900 00:00:00 GMT"}, {-315619200LL, "Fri, 01 Jan 1960 00:00:00 GMT"}, {-1LL, "Wed, 31 Dec 1969 23:59:59 GMT"}, {0LL, "Thu, 01 Jan 1970 00:00:00 GMT"}, {86400LL, "Fri, 02 Jan 1970 00:00:00 GMT"}, {172800LL, "Sat, 03 Jan 1970 00:00:00 GMT"}, {345600LL, "Mon, 05 Jan 1970 00:00:00 GMT"}, {432000LL, "Tue, 06 Jan 1970 00:00:00 GMT"}, {518400LL, "Wed, 07 Jan 1970 00:00:00 GMT"}, {784111777LL, "Sun, 06 Nov 1994 08:49:37 GMT"}, {946684799LL, "Fri, 31 Dec 1999 23:59:59 GMT"}, {946684800LL, "Sat, 01 Jan 2000 00:00:00 GMT"}, {951868799LL, "Tue, 29 Feb 2000 23:59:59 GMT"}, {253402300799LL, "Fri, 31 Dec 9999 23:59:59 GMT"}}}) {
        if (std::in_range<std::time_t>(seconds)) {
            const auto t = static_cast<std::time_t>(seconds);
            EXPECT_TRUE(format_date(t) == imf && parse_http_date(imf) == t) << imf;
        }
    }
    for (const auto time : {std::int64_t{-62167219201LL}, std::int64_t{-2208988801LL}, std::int64_t{253402300800LL}, std::numeric_limits<std::int64_t>::min(), std::numeric_limits<std::int64_t>::max()}) {
        if (std::in_range<std::time_t>(time)) {
            EXPECT_FALSE(format_http_date(static_cast<std::time_t>(time)));
        }
    }
    for (const auto wire : {"Sun, 06 Nov 1994 08:49:37 GMT", "Sun, 6 Nov 1994 08:49:37 GMT", "Sun Nov  6 08:49:37 1994", "Sun Nov 06 08:49:37 1994"}) {
        EXPECT_EQ(parse_http_date(wire), std::time_t{784111777}) << wire;
    }
    for (const auto wire : {"Sun Nov 6 08:49:37 1994", "Sun, 06-Nov-1994 08:49:37 GMT", "Sun, 6-Nov-1994 08:49:37 UTC", "Sun, 06 Nov 1994 08:49:37 +0000", "Sun, 6 Nov 1994 08:49:37 -0000", "Sun, 06 Nov 1994 08:49:37 UTC", "Sun, 6 Nov 1994 08:49:37 UTC", "Sun, 06 Nov 1994 08:49:37 UT", "Sun, 06 Nov 1994 08:49:37GMT", "Sun, 06 Nov 1994 08:49:37\tUT"}) {
        EXPECT_EQ(parse_http_date(wire), std::time_t{784111777}) << wire;
        EXPECT_FALSE(is_valid_http_response_field("Date", wire)) << wire;
    }
    for (const auto wire : {"Sun,  6 Nov 1994 08:49:37 GMT", "Sunday,  6-Nov-94 08:49:37 GMT", "Sun,06 Nov 1994 08:49:37 GMT", "Sun,\t06 Nov 1994 08:49:37 GMT", "Sunday,06-Nov-94 08:49:37 GMT", "Sun, \t6 Nov 1994 08:49:37 GMT", "Sunday,  06-Nov-94 08:49:37 GMT", "Sun,\t  06 Nov 1994 08:49:37 +0000", "Sun, 06 Nov 1994\t08:49:37 GMT", "Sun, 6 Nov 1994  08:49:37 GMT", "Sunday, 06-Nov-94 \t 08:49:37 GMT"}) {
        EXPECT_EQ(parse_http_date(wire, std::time_t{784111777}), std::time_t{784111777}) << wire;
        EXPECT_FALSE(is_valid_http_response_field("Date", wire)) << wire;
        EXPECT_FALSE(is_valid_http_request_application_field("If-Modified-Since", wire)) << wire;
    }
    for (const auto wire : {"Sun ,06 Nov 1994 08:49:37 GMT", "Sunday\t , 6-Nov-1994 08:49:37 GMT", "Sun, 06\tNov\t1994 08:49:37 GMT", "Sun, 06 Nov\t1994 08:49:37 GMT", "Sun, 6  Nov 1994 08:49:37 GMT", "Sun, 6 \tNov\t 1994 08:49:37 GMT"}) {
        EXPECT_EQ(parse_http_date(wire), std::time_t{784111777}) << wire;
        EXPECT_FALSE(is_valid_http_response_field("Date", wire)) << wire;
        EXPECT_FALSE(is_valid_http_request_application_field("If-Modified-Since", wire)) << wire;
    }
    for (const auto wire : {"Sun\r\n , 06 Nov 1994 08:49:37 GMT", "Su n, 06 Nov 1994 08:49:37 GMT", "Mon , 06 Nov 1994 08:49:37 GMT", "Sun, 06Nov 1994 08:49:37 GMT", "Sun, 06 Nov1994 08:49:37 GMT", "Sun, 06 Nov 94 08:49:37 GMT", "Sun, 06\r\n Nov 1994 08:49:37 GMT"}) {
        EXPECT_FALSE(parse_http_date(wire, std::time_t{784111777})) << wire;
    }
    for (const auto wire : {"Sun\tNov\t6\t08:49:37\t1994", "Sun  Nov \t06  08:49:37 \t1994", "Sun Nov 6 08:49:37               1994"}) {
        EXPECT_EQ(parse_http_date(wire), std::time_t{784111777}) << wire;
        EXPECT_FALSE(is_valid_http_response_field("Date", wire)) << wire;
        EXPECT_FALSE(is_valid_http_request_application_field("If-Modified-Since", wire)) << wire;
    }
    for (const auto wire : {"Sun Nov 006 08:49:37 1994", "Sun Nov  608:49:37 1994", "Sun Nov 6 08:49:37\r\n 1994", "Sun Nov 6 08:49:37 1994 GMT"}) {
        EXPECT_FALSE(parse_http_date(wire)) << wire;
    }
    for (const auto wire : {"6 Nov 1994 08:49UT", "Sun,6 Nov 1994 08:49UT", "Sun, 06 Nov 1994 08:49 GMT", "06 Nov 1994 08:49\t+0000", "06 Nov 1994 08:49\t-00:00"}) {
        EXPECT_EQ(parse_http_date(wire), std::time_t{784111740}) << wire;
        EXPECT_FALSE(is_valid_http_response_field("Date", wire)) << wire;
        EXPECT_FALSE(is_valid_http_request_application_field("If-Modified-Since", wire)) << wire;
    }
    for (const auto wire : {"Sun, 06 Nov 1994 08:49:", "Sun, 06 Nov 1994 08:49: GMT", "Sun, 06 Nov 1994 08:49+0000", "Sun, 06 Nov 1994 08:60 GMT", "Sunday, 06-Nov-94 08:49 GMT", "Sun Nov 6 08:49 1994"}) {
        EXPECT_FALSE(parse_http_date(wire, std::time_t{784111777})) << wire;
    }
    for (const auto wire : {"Sun, 06 Nov 1994 08:49:37+00:00", "Sun, 06 Nov 1994 08:49:37 -00:01", "Sun, 06 Nov 1994 08:49:37 +01:00", "Sun, 06 Nov 1994 08:49:37 00:00", "Sun, 06 Nov 1994 08:49:37 +0:00"}) {
        EXPECT_FALSE(parse_http_date(wire)) << wire;
    }
    for (const auto wire : {"6 Nov 1994 08:49:37UT", "06 Nov 1994 08:49:37 GMT", "6\tNov 1994 08:49:37 +0000", "Sun, 06 Nov 1994 08:49:37 +00:00", "Sun, 06 Nov 1994 08:49:37 -00:00"}) {
        EXPECT_EQ(parse_http_date(wire), std::time_t{784111777}) << wire;
        EXPECT_FALSE(is_valid_http_response_field("Date", wire)) << wire;
        EXPECT_FALSE(is_valid_http_request_application_field("If-Modified-Since", wire)) << wire;
    }
    for (const auto wire : {", 06 Nov 1994 08:49:37 GMT", "06-Nov-1994 08:49:37 GMT", "06-Nov-94 08:49:37 GMT", "06 Nov 1994 08:49:37", "31 Nov 1994 08:49:37 GMT"}) {
        EXPECT_FALSE(parse_http_date(wire, std::time_t{784111777})) << wire;
    }
    EXPECT_FALSE(parse_http_date("Sun, 06 Nov 199408:49:37 GMT"));
    EXPECT_FALSE(parse_http_date("Sun, 06 Nov 1994\r\n 08:49:37 GMT"));
    EXPECT_FALSE(parse_http_date("Sun,                    GMT"));
    EXPECT_FALSE(parse_http_date("Sun,   Nov 1994 08:49:37 GMT"));
    EXPECT_FALSE(parse_http_date("Sun,\r\n 6 Nov 1994 08:49:37 GMT"));
    EXPECT_FALSE(parse_http_date("Sun, 06-Nov 1994 08:49:37 GMT"));
    EXPECT_FALSE(parse_http_date("Sun, 06 Nov-1994 08:49:37 GMT"));
    EXPECT_FALSE(parse_http_date("Sun, 06 Nov 1994 08:49:37 +0001"));
    EXPECT_EQ(parse_http_date("Sun, 06 Nov 1994 08:49:37\t+0000"), std::time_t{784111777});
    EXPECT_FALSE(parse_http_date("Sun, 06 Nov 1994 08:49:37+0000"));
    EXPECT_FALSE(parse_http_date("Sun, 06 Nov 1994 08:49:37XUT"));
    EXPECT_FALSE(parse_http_date("Mon, 06 Nov 1994 08:49:37 -0000"));
    EXPECT_TRUE(parse_http_date("Tue Feb 29 23:59:59 2000") == std::time_t{951868799} && !parse_http_date("not a date").has_value());
    for (const auto wire : {"Sun Nov   08:49:37 1994", "Mon Nov 6 08:49:37 1994", "Sun Nov 06 8:49:37 1994", "Sun, 0 Nov 1994 08:49:37 GMT", "Mon, 6 Nov 1994 08:49:37 GMT", "Sun, 06 Nov 1994 8:49:37 GMT", "Sun, 6 Nov 1994 08:49:37 CST", "Sun, 06 Nov 1994 08:49:37XUTC"}) {
        EXPECT_FALSE(parse_http_date(wire)) << wire;
    }
    EXPECT_FALSE(parse_http_date("Sun, 31 Dec 1899 23:59:59 GMT"));
    EXPECT_FALSE(parse_http_date("Sat, 31 Dec 2016 22:59:60 GMT"));
    EXPECT_FALSE(parse_http_date("Sat, 31 Dec 2016 23:58:60 GMT"));

    // Signed 32-bit boundary (Y2038) and non-leap century 2100.
    for (const auto& [seconds, imf, asctime] : std::array<std::tuple<std::int64_t, std::string_view, std::string_view>, 3>{{{2'147'483'647, "Tue, 19 Jan 2038 03:14:07 GMT", "Tue Jan 19 03:14:07 2038"}, {2'147'483'648, "Tue, 19 Jan 2038 03:14:08 GMT", "Tue Jan 19 03:14:08 2038"}, {4'107'542'400, "Mon, 01 Mar 2100 00:00:00 GMT", "Mon Mar  1 00:00:00 2100"}}}) {
        if (!std::in_range<std::time_t>(seconds)) {
            EXPECT_FALSE(parse_http_date(imf) || parse_http_date(asctime));
            continue;
        }
        const auto expected = static_cast<std::time_t>(seconds);
        EXPECT_TRUE(parse_http_date(imf) == expected && parse_http_date(asctime) == expected && format_date(expected) == imf);
    }
}

TEST(Ruvia, http_date_rfc850_rolling_century_and_leap_seconds) {
    constexpr std::time_t sunday{784111777};
    // Exactly 50 years ahead is 2044; one second later rolls back to 1944.
    EXPECT_EQ(parse_http_date("Sunday, 6-Nov-44 08:49:37 GMT", sunday), std::time_t{2362034977});
    EXPECT_EQ(parse_http_date("Monday, 06-Nov-44 08:49:38 GMT", sunday), std::time_t{-793725022});
    // The window selects the year before calendar validation. 2100 has no February 29.
    constexpr auto leap_day = "Tuesday, 29-Feb-00 00:00:00 GMT";
    EXPECT_EQ(parse_http_date(leap_day, sunday), std::time_t{951782400});
    constexpr auto march_2050 = std::chrono::sys_days{std::chrono::year{2050} / 3 / 1};
    EXPECT_FALSE(parse_http_date(leap_day, std::chrono::system_clock::to_time_t(march_2050)));
    EXPECT_EQ(parse_http_date("Wednesday, 09-Nov-94 08:49:37 GMT", sunday), std::time_t{784370977});
    for (const auto wire : {"Sunday, 6-Nov-1994 08:49:37 GMT", "Sunday, 06 Nov 1994 08:49:37 UTC"}) {
        EXPECT_EQ(parse_http_date(wire), sunday) << wire;
        EXPECT_FALSE(is_valid_http_response_field("Date", wire)) << wire;
    }
    for (const auto wire : {"Wednesday, 09-Nov-1994 08:49:37 +0000", "Wednesday, 09-Nov-1994 08:49:37 +00:00", "Wednesday, 09 Nov 1994 08:49:37 -00:00", "Wednesday,  09 Nov 1994 08:49:37 +00:00", "Wed Nov  9 08:49:37                    1994", "Wednesday \t,  09-Nov-94  08:49:37 +00:00"}) {
        EXPECT_EQ(parse_http_date(wire, sunday), std::time_t{784370977}) << wire;
        EXPECT_FALSE(is_valid_http_response_field("Date", wire)) << wire;
        EXPECT_FALSE(is_valid_http_request_application_field("If-Modified-Since", wire)) << wire;
    }
    for (const auto wire : {"Wednesday,  09 Nov 1994 08:49:37 +00:01", "Wednesday,  09 Nov 1994\r\n 08:49:37 +00:00", "Wednesday,  10 Nov 1994 08:49:37 +00:00"}) {
        EXPECT_FALSE(parse_http_date(wire, sunday)) << wire;
    }
    for (const auto wire : {"Mon, 6-Nov-94 08:49:37 GMT", "Sunday, 06-Nov-994 08:49:37 GMT", "Sunday, 06 Nov-1994 08:49:37 GMT", "Sun, 06 Nov 94 08:49:37 GMT"}) {
        EXPECT_FALSE(parse_http_date(wire, sunday)) << wire;
    }
    for (const auto wire : {" \tSunday, 06-Nov-94 08:49:37 GMT\t ", "Sunday, 6-Nov-94 08:49:37 UTC", "Sunday, 06-Nov-94 08:49:37 +0000", "Sunday, 6-Nov-94 08:49:37 -0000", "Sun, 6-Nov-94 08:49:37 GMT", "Sun, 06-Nov-94 08:49:37 +0000", "Sun,6-Nov-94 08:49:37UT", "Sunday, 06-Nov-94 08:49:37 +00:00"}) {
        EXPECT_EQ(parse_http_date(wire, sunday), sunday) << wire;
        EXPECT_FALSE(parse_http_date(wire)) << wire;
        EXPECT_FALSE(is_valid_http_response_field("Date", wire)) << wire;
    }
    for (const std::string_view bad : {"Sunday; 06-Nov-94 08:49:37 GMT", "Sunday,  0 6-Nov-94 08:49:37 GMT", ", 06-Nov-94 08:49:37 GMT", "Sunday, 006-Nov-94 08:49:37 GMT", "Sunday, 6-Nov-94 08:49:37 +0001", "Monday, 6-Nov-94 08:49:37 UTC"}) {
        EXPECT_EQ(parse_http_date(bad, sunday), std::nullopt) << bad;
    }
    constexpr std::time_t midnight{1'483'228'800};
    for (const auto date : {"Thu, 30 Jun 2016 23:59:60 GMT", "Thursday, 30-Jun-16 23:59:60 GMT", "Thu Jun 30 23:59:60 2016"}) {
        EXPECT_FALSE(parse_http_date(date, midnight)) << date;
    }
    EXPECT_FALSE(is_valid_http_response_field("Date", "Thu, 30 Jun 2016 23:59:60 GMT"));
    EXPECT_FALSE(is_valid_http_request_application_field("If-Modified-Since", "Thu, 30 Jun 2016 23:59:60 GMT"));
    for (const auto date : {"Saturday, 31-Dec-16 23:59:60 GMT", "Sat Dec 31 23:59:60 2016"}) {
        EXPECT_TRUE(parse_http_date(date, midnight) == midnight && http_date_not_modified(date, midnight - 1, midnight) && !http_date_not_modified(date, midnight, midnight) && !http_if_range_allows(date, {}, midnight, true, midnight));
    }
}

TEST(Ruvia, rfc3339_leap_seconds_are_checked_after_applying_the_offset) {
    using namespace std::chrono;
    constexpr auto last_1990 = sys_days{year{1991} / January / 1} - microseconds{1};
    for (const auto wire : {"1990-12-31T23:59:60Z", "1990-12-31T15:59:60-08:00", "1991-01-01T05:29:60.1234567+05:30"}) {
        EXPECT_EQ(parse_rfc3339_utc(wire), last_1990) << wire;
    }
    EXPECT_EQ(parse_rfc3339_utc("1972-06-30T23:59:60Z"), sys_days{year{1972} / July / 1} - microseconds{1});
    EXPECT_EQ(parse_rfc3339_utc("2016-12-31T23:59:60.999999Z"), sys_days{year{2017} / January / 1} - microseconds{1});
    for (const auto wire : {"1971-12-31T23:59:60Z", "1990-12-31T23:59:60+00:01", "1990-12-31T23:59:61Z", "2016-06-30T23:59:60Z", "2024-12-31T23:59:60Z"}) {
        EXPECT_FALSE(parse_rfc3339_utc(wire)) << wire;
    }
}

TEST(Ruvia, rfc3339_utc_and_civil_date_parsing_formatting_and_rollovers) {
    using namespace std::chrono;
    const auto parsed_us = parse_rfc3339_utc("2024-02-29T23:59:59.123456Z");
    ASSERT_TRUE(parsed_us.has_value());
    std::array<char, rfc3339_utc_max_size> stack_buf{};
    EXPECT_TRUE(format_rfc3339_utc(*parsed_us, rfc3339_subsecond_precision::seconds) == "2024-02-29T23:59:59Z" && format_rfc3339_utc(*parsed_us, rfc3339_subsecond_precision::milliseconds) == "2024-02-29T23:59:59.123Z" && format_rfc3339_utc(*parsed_us, rfc3339_subsecond_precision::microseconds) == "2024-02-29T23:59:59.123456Z" && format_rfc3339_utc_to(*parsed_us, stack_buf, rfc3339_subsecond_precision::microseconds) == "2024-02-29T23:59:59.123456Z");
    EXPECT_TRUE(parse_rfc3339_utc("2024-03-01t07:59:59.123456789+08:00") == parsed_us && parse_rfc3339_utc("2024-03-01T07:59:59.123456789123+08:00") == parsed_us);
    EXPECT_TRUE(format_rfc3339_utc(*parse_rfc3339_utc("2024-02-29 18:29:59.12z"), rfc3339_subsecond_precision::microseconds) == "2024-02-29T18:29:59.120000Z" && format_rfc3339_utc(*parse_rfc3339_utc("2024-03-01T00:15:00-01:30")) == "2024-03-01T01:45:00Z");

    const auto pre_epoch = parse_rfc3339_utc("1969-12-31T23:59:59.500000Z");
    ASSERT_TRUE(pre_epoch.has_value());
    EXPECT_TRUE(pre_epoch->time_since_epoch().count() == -500000LL && format_rfc3339_utc(*pre_epoch, rfc3339_subsecond_precision::microseconds) == "1969-12-31T23:59:59.500000Z" && parse_rfc3339_utc("1969-12-31T23:59:59.999999999999999999Z") == sys_time<microseconds>{microseconds{-1}});

    // 4-digit year endpoints (0000/9999), offset crossings, and fail-closed formatting bounds.
    constexpr auto first = sys_days{year{0} / January / 1};
    constexpr auto end = sys_days{year{10000} / January / 1};
    const auto year_zero = parse_rfc3339_utc("0000-01-01T00:00:00Z");
    const auto year_max = parse_rfc3339_utc("9999-12-31T23:59:59.999999Z");
    ASSERT_TRUE(year_zero && year_max);
    EXPECT_TRUE(format_rfc3339_utc(*year_zero) == "0000-01-01T00:00:00Z" && format_rfc3339_utc(*year_max, rfc3339_subsecond_precision::microseconds) == "9999-12-31T23:59:59.999999Z");
    EXPECT_FALSE(format_rfc3339_utc(*year_zero - microseconds{1}) || format_rfc3339_utc(*year_max + microseconds{1}) || format_rfc3339_utc((sys_seconds::min)()) || format_rfc3339_utc((sys_seconds::max)()) || format_rfc3339_utc_to((sys_seconds::min)(), stack_buf) || format_rfc3339_utc_to((sys_seconds::max)(), stack_buf) || format_rfc3339_utc((sys_days::min)()) || format_rfc3339_utc((sys_days::max)()) || format_rfc3339_utc(*parsed_us, static_cast<rfc3339_subsecond_precision>(9)));

    const auto entering = parse_rfc3339_utc("0000-01-01T00:00:00.9999999+00:01");
    const auto exiting = parse_rfc3339_utc("9999-12-31T23:59:59.9999999-00:01");
    ASSERT_TRUE(entering == first - seconds{60} + microseconds{999999} && exiting == end + seconds{60} - microseconds{1});
    EXPECT_FALSE(format_rfc3339_utc(*entering) || format_rfc3339_utc(*exiting));
    EXPECT_TRUE(parse_rfc3339_utc("0000-01-01T00:01:00+00:01") == first && format_rfc3339_utc(first) == "0000-01-01T00:00:00Z");
    EXPECT_TRUE(parse_rfc3339_utc("9999-12-31T23:58:59.9999999-00:01") == end - microseconds{1} && format_rfc3339_utc(end - microseconds{1}, rfc3339_subsecond_precision::microseconds) == "9999-12-31T23:59:59.999999Z");

    // Minute offsets across calendar rollovers, zero offsets, and truncation toward earlier time across epoch.
    for (const auto& [wire, instant, utc] : std::array<std::tuple<std::string_view, sys_time<microseconds>, std::string_view>, 3>{{{"1937-01-01T12:00:27.87+00:20", sys_days{year{1937} / January / 1} + hours{11} + minutes{40} + seconds{27} + milliseconds{870}, "1937-01-01T11:40:27.870000Z"}, {"2000-03-01T05:44:59.000001+05:45", sys_days{year{2000} / March / 1} - seconds{1} + microseconds{1}, "2000-02-29T23:59:59.000001Z"}, {"2100-02-28T20:30:00.010-03:30", sys_days{year{2100} / March / 1} + milliseconds{10}, "2100-03-01T00:00:00.010000Z"}}}) {
        const auto parsed = parse_rfc3339_utc(wire);
        ASSERT_EQ(parsed, instant) << wire;
        EXPECT_EQ(format_rfc3339_utc(*parsed, rfc3339_subsecond_precision::microseconds), utc);
    }
    for (const auto wire : {"1985-04-12T23:20:50.+00:00", "1985-04-12T23:20:50.123456x-01:00", "1985-04-12T23:20:50Z+00:00", "1985-04-12T23:20:50+01:00Z", "1985-04-12T23:20:50.123456"}) {
        EXPECT_FALSE(parse_rfc3339_utc(wire)) << wire;
    }
    constexpr auto z_instant = sys_days{year{1985} / April / 12} + hours{23} + minutes{20} + seconds{50} + milliseconds{500};
    for (const auto wire : {"1985-04-12T23:20:50.5Z", "1985-04-12T23:20:50.5+00:00", "1985-04-12T23:20:50.5-00:00"}) {
        EXPECT_EQ(parse_rfc3339_utc(wire), z_instant) << wire;
    }
    for (const auto& [wire, us, sec_w, ms_w] : std::array<std::tuple<std::string_view, microseconds, std::string_view, std::string_view>, 2>{{{"1970-01-01T05:44:59.9989999+05:45", microseconds{-1001}, "1969-12-31T23:59:59Z", "1969-12-31T23:59:59.998Z"}, {"1969-12-31T20:30:00.0019999-03:30", microseconds{1999}, "1970-01-01T00:00:00Z", "1970-01-01T00:00:00.001Z"}}}) {
        const auto parsed = parse_rfc3339_utc(wire);
        ASSERT_EQ(parsed, sys_time<microseconds>{us}) << wire;
        EXPECT_TRUE(format_rfc3339_utc(*parsed, rfc3339_subsecond_precision::seconds) == sec_w && format_rfc3339_utc(*parsed, rfc3339_subsecond_precision::milliseconds) == ms_w);
    }
    for (const std::string_view bad : {"", "2024-02-29T23:59:59", "2023-02-29T00:00:00Z", "1900-02-29T00:00:00Z", "2100-02-29T00:30:00+05:45", "2024-13-01T00:00:00Z", "2024-01-32T00:00:00Z", "2024-01-01T24:00:00Z", "2024-01-01T00:60:00Z", "2024-01-01T00:00:60Z", "2024-01-01T00:00:00.Z", "2024-01-01T00:00:00.1234567890xZ", "2024-01-01T00:00:00+24:00", "2024-01-01T00:00:00+00:60", "2024-01-01T00:00:00Z ", " 2024-01-01T00:00:00Z"}) {
        EXPECT_FALSE(parse_rfc3339_utc(bad).has_value()) << bad;
    }

    EXPECT_TRUE(try_parse_civil_date("0000-01-01") == (year_month_day{year{0}, month{1}, day{1}}) && try_parse_civil_date("9999-12-31") == (year_month_day{year{9999}, month{12}, day{31}}));
    for (const std::string_view bad : {"", "2024-2-09", "2024/02/09", "2024-00-01", "2024-13-01", "2024-04-31", "2100-02-29", "2024-02-29 ", " 2024-02-29"}) {
        EXPECT_FALSE(try_parse_civil_date(bad).has_value()) << bad;
    }
}
