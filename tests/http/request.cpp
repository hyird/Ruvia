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
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include "content_decoding_fixture.h"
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

// Appends the trailer section that ends the chunked `wire` the way an HTTP/1
// server receives it.
ruvia::http_request_trailer_status append_received_http1(ruvia::http_request_trailers& trailers, std::string_view wire) {
    ruvia::http1_chunked_body_decoder decoder;
    const auto decoded = decoder.decode(wire);
    const bool complete = decoded.holds<ruvia::http1_chunk_decode_complete>();
    EXPECT_TRUE(complete);
    return complete ? trailers.append_received(decoder.extract_trailers()) : ruvia::http_request_trailer_status::invalid_field;
}

}  // namespace

TEST(Ruvia, request_trailers_append_received_is_atomic_and_discards_fields_not_permitted_as_trailers) {
    ruvia::http_request_trailers trailers;
    EXPECT_EQ(trailers.append("X-First", "1"), ruvia::http_request_trailer_status::accepted);
    EXPECT_EQ(trailers.append("Content-Length", "3"), ruvia::http_request_trailer_status::forbidden_field);

    // RFC 9112 section 7.1.2: a recipient may discard received trailer fields;
    // the sender-only prohibition of RFC 9110 section 6.5.1 does not fail the section.
    EXPECT_EQ(append_received_http1(trailers, "0\r\nX-Second: 2\r\nContent-Length: 3\r\nCache-Control: no-cache\r\n\r\n"), ruvia::http_request_trailer_status::accepted);
    ruvia::http_header_block received;
    received.append("x-third", "3");
    received.append("content-length", "3");
    EXPECT_EQ(trailers.append_received(std::move(received)), ruvia::http_request_trailer_status::accepted);
    EXPECT_EQ(trailers.fields().size(), std::size_t{3});
    EXPECT_EQ(trailers.field("X-Second").value_or(""), "2");
    EXPECT_EQ(trailers.field("X-Third").value_or(""), "3");
    EXPECT_TRUE(!trailers.field("Content-Length").has_value());
    EXPECT_TRUE(!trailers.field("Cache-Control").has_value());

    // Even a known field that would be discarded must have a lowercase
    // wire name. A malformed section leaves both source and target intact.
    for (const auto name : {":path", "content-Length"}) {
        ruvia::http_header_block invalid;
        invalid.append("x-fourth", "4");
        invalid.append(name, "3");
        EXPECT_EQ(trailers.append_received(std::move(invalid)), ruvia::http_request_trailer_status::invalid_field);
        ASSERT_EQ(invalid.size(), 2U);
        EXPECT_EQ(invalid[0].value(), "4");
        EXPECT_EQ(trailers.fields().size(), std::size_t{3});
    }
    ruvia::http_header_block invalid_value;
    invalid_value.append("x-extra", "bad\r\nvalue");
    EXPECT_EQ(trailers.append_received(std::move(invalid_value)), ruvia::http_request_trailer_status::invalid_field);
    EXPECT_EQ(trailers.fields().size(), std::size_t{3});

    // A section that would exceed the remaining byte budget leaves no partial fields behind.
    ruvia::http_header_block oversized;
    oversized.append("x-fill", "v");
    oversized.append("x-oversize", std::string(ruvia::max_http_header_bytes, 'x'));
    EXPECT_EQ(trailers.append_received(std::move(oversized)), ruvia::http_request_trailer_status::section_too_large);
    EXPECT_EQ(trailers.fields().size(), std::size_t{3});
    // X-First used 12 normalized bytes, x-second 13, x-third 12, the discarded
    // content-length 19 and the terminating empty line 2; the remaining budget
    // is intact only if the failed sections rolled back.
    EXPECT_EQ(trailers.append("X-Last", std::string(ruvia::max_http_header_bytes - 67, 'z')), ruvia::http_request_trailer_status::section_too_large);
    EXPECT_EQ(trailers.append("X-Last", std::string(ruvia::max_http_header_bytes - 68, 'z')), ruvia::http_request_trailer_status::accepted);
}

TEST(Ruvia, discarded_request_trailer_section_spends_field_budget_until_extraction) {
    ruvia::http_request_trailers trailers;
    ruvia::http_header_block forbidden;
    for (std::size_t i = 0; i < ruvia::max_http_header_fields; ++i) {
        forbidden.append("content-length", "0");
    }
    ASSERT_EQ(trailers.append_received(std::move(forbidden)), ruvia::http_request_trailer_status::accepted);
    EXPECT_TRUE(trailers.fields().empty());
    EXPECT_EQ(trailers.append("x-result", "v"), ruvia::http_request_trailer_status::section_too_large);
    EXPECT_TRUE(std::move(trailers).take_fields().empty());
    EXPECT_EQ(trailers.append("x-result", "v"), ruvia::http_request_trailer_status::accepted);
}

TEST(Ruvia, request_trailers_owned_section_keeps_order_across_discarded_fields) {
    ruvia::http_request_trailers trailers;
    for (const auto& [first, second] : {std::pair{"one", "two"}, std::pair{"three", "four"}}) {
        ruvia::http_header_block received;
        received.append("content-length", "3");
        received.append("x-result", first);
        received.append("cache-control", "no-cache");
        received.append("x-result", second);
        received.append("accept-ranges", "bytes");
        ASSERT_EQ(trailers.append_received(std::move(received)), ruvia::http_request_trailer_status::accepted);
    }
    ASSERT_EQ(trailers.fields().size(), 4U);
    EXPECT_EQ(trailers.fields()[0].value(), "one");
    EXPECT_EQ(trailers.fields()[1].value(), "two");
    EXPECT_EQ(trailers.fields()[2].value(), "three");
    EXPECT_EQ(trailers.fields()[3].value(), "four");
}

TEST(Ruvia, request_trailers_cap_field_count) {
    for (const std::size_t excess : {std::size_t{0}, std::size_t{1}}) {
        std::string block;
        for (std::size_t index = 0; index < ruvia::max_http_header_fields + excess; ++index) {
            block.append("X:a\r\n");
        }
        const std::string wire = "0\r\n" + block + "\r\n";
        ruvia::http1_chunked_body_decoder decoder;
        const auto decoded = decoder.decode(wire);
        ruvia::http_request_trailers trailers;
        if (excess == 0) {
            ASSERT_TRUE(decoded.holds<ruvia::http1_chunk_decode_complete>());
            EXPECT_EQ(trailers.append_received(decoder.extract_trailers()), ruvia::http_request_trailer_status::accepted);
            EXPECT_EQ(trailers.fields().size(), ruvia::max_http_header_fields);
            // A full section admits no further field through either entry.
            EXPECT_EQ(trailers.append("X", "b"), ruvia::http_request_trailer_status::section_too_large);
            ruvia::http_header_block more;
            more.append("x", "b");
            EXPECT_EQ(trailers.append_received(std::move(more)), ruvia::http_request_trailer_status::section_too_large);
            EXPECT_EQ(trailers.fields().size(), ruvia::max_http_header_fields);
        } else {
            EXPECT_TRUE(decoded.holds<ruvia::http1_chunk_decode_failure>());
            if (const auto* failure = decoded.get_if<ruvia::http1_chunk_decode_failure>()) {
                EXPECT_TRUE(failure->error() == ruvia::http1_chunk_decode_error::framing_limit_exceeded);
            }
        }
    }
}

TEST(Ruvia, request_trailers_enforce_normalized_section_limit_during_chunk_decoding) {
    for (const std::size_t field_count : {std::size_t{3}, std::size_t{80}}) {
        for (const std::size_t excess : {std::size_t{0}, std::size_t{1}}) {
            // Each "X:a" field costs 6 normalized bytes and the last field 5 plus
            // its value; the section also pays 2 for its terminating empty line.
            const auto value_size = ruvia::max_http_header_bytes - 6 * (field_count - 1) - 5 - 2 + excess;
            std::string block;
            for (std::size_t index = 1; index < field_count; ++index) {
                block.append("X:a\r\n");
            }
            block.append("X:");
            block.append(value_size, 'z');
            const std::string wire = "0\r\n" + block + "\r\n\r\n";
            ruvia::http1_chunked_body_decoder decoder;
            const auto decoded = decoder.decode(wire);
            ruvia::http_request_trailers trailers;
            if (excess == 0) {
                ASSERT_TRUE(decoded.holds<ruvia::http1_chunk_decode_complete>());
                EXPECT_EQ(trailers.append_received(decoder.extract_trailers()), ruvia::http_request_trailer_status::accepted);
                EXPECT_EQ(trailers.fields().size(), field_count);
                EXPECT_EQ(trailers.field("X").value_or(""), "a");
                EXPECT_EQ(trailers.fields().back().value(), std::string(value_size, 'z'));
            } else {
                EXPECT_TRUE(decoded.holds<ruvia::http1_chunk_decode_failure>());
                if (const auto* failure = decoded.get_if<ruvia::http1_chunk_decode_failure>()) {
                    EXPECT_TRUE(failure->error() == ruvia::http1_chunk_decode_error::framing_limit_exceeded);
                }
            }
        }
    }
}

TEST(Ruvia, request_and_response_trailer_sections_share_one_byte_rule) {
    // Two fields named "X-A": each costs name + value + 4 normalized bytes, and
    // the section pays 2 for its terminating empty line.
    for (const std::size_t excess : {std::size_t{0}, std::size_t{1}}) {
        const auto first_value = std::string(1000, 'a');
        const auto second_value = std::string(ruvia::max_http_header_bytes - 2 * (3 + 4) - 2 - first_value.size() + excess, 'b');
        ruvia::http_request_trailers received;
        EXPECT_EQ(received.append("X-A", first_value), ruvia::http_request_trailer_status::accepted);
        const auto appended = received.append("X-A", second_value);
        const std::array forwarded{ruvia::http_header_view{"X-A", first_value}, ruvia::http_header_view{"X-A", second_value}};
        bool response_rejected = false;
        try {
            (void)ruvia::validate_http_response_trailers(forwarded);
        } catch (const std::exception&) {
            response_rejected = true;
        }
        if (excess == 0) {
            // A received request section can always be forwarded as response trailers.
            EXPECT_EQ(appended, ruvia::http_request_trailer_status::accepted);
            EXPECT_TRUE(!response_rejected);
        } else {
            EXPECT_EQ(appended, ruvia::http_request_trailer_status::section_too_large);
            EXPECT_TRUE(response_rejected);
        }
    }
}

TEST(Ruvia, largest_accepted_response_trailer_section_decodes) {
    // One field whose encoded section "X: <value>\r\n\r\n" is exactly the limit
    // is accepted for sending and decoded by a chunk decoder; one more value
    // byte is rejected before anything is emitted.
    for (const std::size_t excess : {std::size_t{0}, std::size_t{1}}) {
        const std::string value(ruvia::max_http_header_bytes - 1 - 4 - 2 + excess, 'v');
        const std::array trailers{ruvia::http_header_view{"X", value}};
        bool rejected = false;
        try {
            (void)ruvia::validate_http_response_trailers(trailers);
        } catch (const std::exception&) {
            rejected = true;
        }
        EXPECT_EQ(rejected, excess != 0);
        if (excess != 0) {
            continue;
        }
        const std::string wire = "0\r\nX: " + value + "\r\n\r\n";
        ruvia::http1_chunked_body_decoder decoder;
        const auto decoded = decoder.decode(wire);
        EXPECT_TRUE(decoded.holds<ruvia::http1_chunk_decode_complete>());
        if (const auto* complete = decoded.get_if<ruvia::http1_chunk_decode_complete>()) {
            EXPECT_EQ(complete->trailers().size(), std::size_t{1});
            if (complete->trailers().size() == 1) {
                EXPECT_EQ(complete->trailers()[0].name(), "x");
                EXPECT_EQ(complete->trailers()[0].value(), value);
            }
        }
    }
}

TEST(Ruvia, request_trailers_append_handles_self_aliasing_across_reallocation) {
    ruvia::http_request_trailers trailers;
    EXPECT_EQ(trailers.append("X-One", "first-value"), ruvia::http_request_trailer_status::accepted);
    EXPECT_EQ(trailers.append("X-Two", "second-value"), ruvia::http_request_trailer_status::accepted);
    // Appending the container's own span across capacity growth must not read
    // from invalidated elements.
    for (int round = 0; round < 3; ++round) {
        EXPECT_EQ(trailers.append(trailers.fields()), ruvia::http_request_trailer_status::accepted);
    }
    EXPECT_EQ(trailers.fields().size(), std::size_t{16});
    EXPECT_EQ(trailers.fields()[0].name(), "x-one");
    EXPECT_EQ(trailers.fields()[0].value(), "first-value");
    EXPECT_EQ(trailers.fields()[15].name(), "x-two");
    EXPECT_EQ(trailers.fields()[15].value(), "second-value");
}

TEST(Ruvia, request_trailers_preserve_borrowed_slices_when_appending_fields) {
    const std::string value = "Mixed-" + std::string(300, 'Q');
    for (const bool batch : {false, true}) {
        ruvia::http_request_trailers trailers;
        ASSERT_EQ(trailers.append("X-Source", value), ruvia::http_request_trailer_status::accepted);
        const auto source = trailers.fields()[0].value();
        if (batch) {
            const std::array fields{
                ruvia::http_header_view{source.substr(0, 5), source.substr(6)},
                ruvia::http_header_view{"X-Other", source},
            };
            ASSERT_EQ(trailers.append(fields), ruvia::http_request_trailer_status::accepted);
            EXPECT_EQ(trailers.field("x-other"), value);
        } else {
            ASSERT_EQ(trailers.append(source.substr(0, 5), source.substr(6)), ruvia::http_request_trailer_status::accepted);
        }
        EXPECT_EQ(trailers.fields()[1].name(), "mixed");
        EXPECT_EQ(trailers.fields()[1].value(), std::string_view(value).substr(6));
        EXPECT_EQ(trailers.field("x-source"), value);
    }
}

namespace {

using ruvia::http_content_coding;
using ruvia::http_header_view;
using ruvia::http_known_method;
using ruvia::http_protocol_version;
using ruvia::http_request;
using ruvia::http_request_target_form;
using ruvia::parse_http_request_content_coding;
using ruvia::test::parse_http1_request_message;

}  // namespace

TEST(Ruvia, request_header_blocks_reclaim_repeated_parses_and_preserve_retained_results) {
    {
        auto retained = parse_http1_request_message("GET /saved HTTP/1.1\r\nHost: example\r\nX-Data: saved\r\n\r\n");
        EXPECT_TRUE(retained.complete());
        for (int i = 0; i < 64; ++i) {
            {
                auto result_value = parse_http1_request_message("GET / HTTP/1.1\r\nHost: second\r\n\r\n");
                EXPECT_TRUE(result_value.complete());
                auto moved = std::move(result_value);
                EXPECT_EQ(moved.state_.request().header("Host").value(), std::string_view("second"));
                EXPECT_EQ(retained.state_.request().header("X-Data").value(), std::string_view("saved"));
            }
            {
                const auto incomplete = parse_http1_request_message("POST / HTTP/1.1\r\nHost: example\r\nContent-Length: 3\r\n\r\nx");
                EXPECT_TRUE(incomplete.need_body());
            }
        }
        EXPECT_EQ(retained.state_.request().path(), std::string_view("/saved"));
    }
}

TEST(Ruvia, request_public_reset_clears_borrowed_views_and_owned_headers) {
    const http_header_view headers[]{{"Host", "example.test"}};
    auto request = ruvia::make_http_request("GET", "https://example.test/path?key=value", headers, {}).value();
    {
        const http_header_view conflicting_host[]{{"Host", "conflicting.example"}};
        auto rebound_req = ruvia::make_http_request("GET", "https://example.test/path", conflicting_host, {}).value();
        EXPECT_EQ(rebound_req.header("Host").value_or(""), std::string_view("example.test"));
    }
    request.reset();
    EXPECT_TRUE(request.method().empty());
    EXPECT_TRUE(request.target().empty());
    EXPECT_TRUE(request.scheme().empty());
    EXPECT_TRUE(request.authority().empty());
    EXPECT_TRUE(request.path().empty());
    EXPECT_TRUE(request.query_string().empty());
    EXPECT_TRUE(request.headers().empty());
    EXPECT_TRUE(!request.header("Host").has_value());
    EXPECT_TRUE(request.body_bytes().empty());
    EXPECT_TRUE(request.body().empty());
    EXPECT_TRUE(request.protocol_version() == http_protocol_version::http11);
    EXPECT_TRUE(request.target_form() == http_request_target_form::origin);
}

TEST(Ruvia, request_header_distinguishes_missing_from_present_empty) {
    const http_header_view headers[]{{"X-Empty", ""}, {"Host", ""}};
    const auto request = ruvia::make_http_request("GET", "/", headers, {}).value();
    EXPECT_TRUE(!request.header("X-Missing").has_value());
    const auto present_empty = request.header("x-empty");
    EXPECT_TRUE(present_empty.has_value());
    EXPECT_TRUE(present_empty.value_or("missing").empty());

    const auto known_present_empty = request.header("HOST");
    EXPECT_TRUE(known_present_empty.has_value());
    EXPECT_TRUE(known_present_empty.value_or("missing").empty());
}

TEST(Ruvia, request_target_rejects_encoded_nul_in_path) {
    EXPECT_TRUE(ruvia::is_valid_http_origin_form_target("/a%41b"));
    EXPECT_TRUE(ruvia::is_valid_http_origin_form_target("/a%01b"));
    for (const auto target : {std::string_view("/a%00b"), std::string_view("/%00"), std::string_view("/a/%00/b?q=1")}) {
        EXPECT_TRUE(!ruvia::is_valid_http_origin_form_target(target));
        const auto rejected = ruvia::make_http_request("GET", target, {}, {});
        EXPECT_TRUE(!rejected && ruvia::make_http_protocol_error(rejected.error()).status() == ruvia::http_status::bad_request);
    }
    const auto absolute_rejected = ruvia::make_http_request("GET", "http://example.com/a%00b", {}, {});
    EXPECT_TRUE(!absolute_rejected && ruvia::make_http_protocol_error(absolute_rejected.error()).status() == ruvia::http_status::bad_request);
    const auto request = ruvia::make_http_request("GET", "/a%41b", {}, {}).value();
    EXPECT_EQ(request.path(), std::string_view("/a%41b"));
}

TEST(Ruvia, parsed_request_applies_recipient_field_rules_like_wire_parsers) {
    // RFC 9110 section 5.3: only list fields may repeat; joined Range or
    // If-Range lines would otherwise resolve to their last line.
    const http_header_view duplicate_range[]{{"Range", "bytes=0-0"}, {"Range", "bytes=5-5"}};
    const http_header_view duplicate_if_range[]{{"If-Range", "\"y\""}, {"If-Range", "\"x\""}};
    const http_header_view duplicate_host[]{{"Host", "a.example"}, {"Host", "b.example"}};
    for (const auto headers : {std::span<const http_header_view>(duplicate_range), std::span<const http_header_view>(duplicate_if_range), std::span<const http_header_view>(duplicate_host)}) {
        const auto rejected = ruvia::make_http_request("GET", "/", headers, {});
        EXPECT_TRUE(!rejected && ruvia::make_http_protocol_error(rejected.error()).status() == ruvia::http_status::bad_request);
    }

    const http_header_view repeated_list[]{{"Accept", "text/plain"}, {"Accept", "text/html"}, {"User-Agent", "first/1"}, {"User-Agent", "second/2"}};
    const auto request = ruvia::make_http_request("GET", "/", repeated_list, {}).value();
    EXPECT_EQ(request.headers().size(), std::size_t{4});
}

TEST(Ruvia, request_content_coding_combines_field_lines_with_list_semantics) {
    const http_header_view headers[]{{"Content-Encoding", ","}, {"Content-Encoding", "gzip"}};
    const auto request = ruvia::make_http_request("POST", "/", headers, {}).value();

    const auto coding = parse_http_request_content_coding(request);
    EXPECT_TRUE(coding.invalid() == nullptr);
    EXPECT_TRUE(coding.unsupported() == nullptr);
    EXPECT_EQ(coding.codings().size(), 1U);
    if (!coding.codings().empty()) {
        EXPECT_TRUE(coding.codings().front() == http_content_coding::gzip);
    }
}

TEST(Ruvia, request_access_raw_query_lookup_preserves_encoding_and_uses_last_match) {
    const auto request = ruvia::make_http_request("GET", "/?a=first&b=2&a=second+value&encoded%20key=raw%2Fvalue", {}, {}).value();

    const auto value = request.last_raw_query_value("a");
    EXPECT_TRUE(value.has_value());
    EXPECT_EQ(*value, std::string_view("second+value"));
    EXPECT_TRUE(!request.last_raw_query_value("encoded key").has_value());
    EXPECT_EQ(*request.last_raw_query_value("encoded%20key"), std::string_view("raw%2Fvalue"));
}

TEST(Ruvia, request_access_cookie_lookup_scans_repeated_cookie_fields) {
    const http_header_view headers[]{{"Cookie", "a=1"}, {"Cookie", "b=2"}};
    const auto request = ruvia::make_http_request("GET", "/", headers, {}).value();

    const auto first = request.cookie("a");
    EXPECT_TRUE(first.has_value());
    EXPECT_EQ(*first, std::string_view("1"));
    const auto second = request.cookie("b");
    EXPECT_TRUE(second.has_value());
    EXPECT_EQ(*second, std::string_view("2"));
}

TEST(Ruvia, request_access_cookie_lookup_preserves_distinct_fields_with_shared_storage) {
    constexpr std::string_view shared = "sid=old; sid=new; token=present";
    const http_header_view headers[]{{"Cookie", shared}, {"Cookie", shared.substr(0, 7)}};
    const auto request = ruvia::make_http_request("GET", "/", headers, {}).value();
    EXPECT_EQ(request.headers().size(), std::size_t{2});
    EXPECT_EQ(request.header("Cookie").value_or("missing"), shared);
    EXPECT_EQ(request.cookie("sid").value_or("missing"), std::string_view("old"));
    EXPECT_EQ(request.cookie("token").value_or("missing"), std::string_view("present"));
    EXPECT_TRUE(!request.cookie("absent").has_value());
}

TEST(Ruvia, request_unique_header_distinguishes_absent_found_and_repeated) {
    using ruvia::unique_lookup_status;
    const http_header_view headers[]{
        {"User-Agent", "first/1"},
        {"Accept", "text/plain"},
        {"X-Custom", "one"},
        {"Accept", "text/html"},
        {"User-Agent", "second/2"},
        {"x-custom", "two"},
        {"X-Empty", ""},
        {"Content-Type", "text/plain"},
    };
    const auto request = ruvia::make_http_request("POST", "/", headers, {}).value();

    // Known singleton field accepted as recipient-tolerant when repeated.
    EXPECT_TRUE(request.unique_header("user-agent").status_ == unique_lookup_status::repeated);
    EXPECT_TRUE(request.unique_header("User-Agent").value_.empty());
    // Known list field.
    EXPECT_TRUE(request.unique_header("Accept").status_ == unique_lookup_status::repeated);
    // Unknown field, case-insensitive across lines.
    EXPECT_TRUE(request.unique_header("X-CUSTOM").status_ == unique_lookup_status::repeated);
    EXPECT_TRUE(request.unique_header("X-Missing").status_ == unique_lookup_status::absent);
    EXPECT_TRUE(request.unique_header("Authorization").status_ == unique_lookup_status::absent);

    const auto empty = request.unique_header("x-empty");
    EXPECT_TRUE(empty.status_ == unique_lookup_status::found);
    EXPECT_TRUE(empty.value_.empty());
    const auto content_type = request.unique_header("content-type");
    EXPECT_TRUE(content_type.status_ == unique_lookup_status::found);
    EXPECT_EQ(content_type.value_, std::string_view("text/plain"));

    // Singular getters return the first line, for known and unknown kinds.
    EXPECT_EQ(request.header("User-Agent").value_or(""), std::string_view("first/1"));
    EXPECT_EQ(request.header("accept").value_or(""), std::string_view("text/plain"));
    EXPECT_EQ(request.header("X-Custom").value_or(""), std::string_view("one"));
}

TEST(Ruvia, request_trailers_singular_lookup_uses_first_match) {
    ruvia::http_request_trailers trailers;
    ruvia::http_header_block fields;
    fields.append("x-check", "a");
    fields.append("x-check", "b");
    EXPECT_EQ(trailers.append_received(std::move(fields)), ruvia::http_request_trailer_status::accepted);
    EXPECT_EQ(trailers.field("X-Check").value_or(""), std::string_view("a"));
    EXPECT_TRUE(ruvia::find_unique_http_header(trailers.fields(), "x-check").status_ == ruvia::unique_lookup_status::repeated);
}

TEST(Ruvia, request_body_string_view_and_known_method_bits_match_contracts) {
    const std::array<std::byte, 4> payload{std::byte{'d'}, std::byte{'a'}, std::byte{'t'}, std::byte{'a'}};
    const auto request = ruvia::make_http_request("POST", "/", {}, payload).value();
    EXPECT_EQ(request.body(), std::string_view("data"));
    EXPECT_EQ(request.body_bytes().size(), std::size_t{4});
    static_assert(ruvia::http_known_method_bit(http_known_method::unknown) == 0U);
    static_assert(ruvia::http_known_method_bit(static_cast<http_known_method>(255)) == 0U);
}

namespace {

template <typename method_type, typename target_type, typename body_type>
concept make_parsed_request_accepts = requires(method_type&& method, target_type&& target, body_type&& body) { ruvia::make_http_request(std::forward<method_type>(method), std::forward<target_type>(target), std::span<const ruvia::http_header_view>{}, std::forward<body_type>(body)); };

static_assert(make_parsed_request_accepts<const std::string&, const std::string&, const std::vector<std::byte>&>);
static_assert(!make_parsed_request_accepts<std::string, const std::string&, const std::vector<std::byte>&>);
static_assert(!make_parsed_request_accepts<const std::string&, std::string, const std::vector<std::byte>&>);
static_assert(!make_parsed_request_accepts<const std::string&, const std::string&, std::vector<std::byte>>);
static_assert(!make_parsed_request_accepts<const std::string&, const std::string&, std::array<std::byte, 1>>);

template <typename request_type>
concept request_allows_body = requires(request_type&& req) { std::forward<request_type>(req).body(); };
static_assert(request_allows_body<const http_request&>);
static_assert(!request_allows_body<http_request>);

using ruvia::http_target_host_kind;
using ruvia::http_target_origin;
using ruvia::http_target_origin_action;
using ruvia::http_target_origin_connection;

constexpr http_target_origin_connection cleartext{};
constexpr http_target_origin_connection secured{.secured_ = true};

struct target_origin_snapshot final {
    http_target_origin_action action_{};
    http_target_host_kind host_kind_{};
    std::string host_{};
    std::vector<std::uint8_t> address_{};

    [[nodiscard]] http_target_origin_action action() const noexcept {
        return action_;
    }
    [[nodiscard]] http_target_host_kind host_kind() const noexcept {
        return host_kind_;
    }
    [[nodiscard]] std::string_view host() const noexcept {
        return host_;
    }
    [[nodiscard]] std::span<const std::uint8_t> address() const noexcept {
        return address_;
    }
};

[[nodiscard]] target_origin_snapshot decide(std::string_view method, std::string_view target, std::string_view host, http_target_origin_connection connection) {
    const std::array headers{ruvia::http_header_view("Host", host)};
    const auto request = ruvia::make_http_request(method, target, headers, {}).value();
    const auto origin = ruvia::plan_http_target_origin(request, connection);
    const auto addr = origin.address();
    return {origin.action(), origin.host_kind(), std::string(origin.host()), std::vector<std::uint8_t>(addr.begin(), addr.end())};
}

template <typename origin_type>
concept target_origin_allows_host = requires(origin_type&& origin) { std::forward<origin_type>(origin).host(); };

template <typename origin_type>
concept target_origin_allows_address = requires(origin_type&& origin) { std::forward<origin_type>(origin).address(); };

static_assert(target_origin_allows_host<const http_target_origin&>);
static_assert(!target_origin_allows_host<http_target_origin>);
static_assert(target_origin_allows_address<const http_target_origin&>);
static_assert(!target_origin_allows_address<http_target_origin>);
}  // namespace

TEST(Ruvia, target_origin_copies_keep_their_owned_host_and_address) {
    constexpr auto origin = http_target_origin::decoded_dns_name("a.example");
    constexpr auto constant_copy = origin;
    static_assert(constant_copy.host() == "a.example");

    auto original = http_target_origin::decoded_dns_name("b.example");
    auto copy = original;
    original = http_target_origin::misdirected();
    auto assigned = http_target_origin::accepted();
    assigned = copy;
    constexpr std::array<std::uint8_t, 4> ipv4{192, 0, 2, 1};
    copy = http_target_origin::from_ip_address(http_target_host_kind::ipv4, ipv4);
    EXPECT_EQ(assigned.host(), "b.example");
    EXPECT_TRUE(copy.host().empty());
    assigned = copy;
    copy = http_target_origin::accepted();
    EXPECT_TRUE(assigned.host().empty());
    EXPECT_TRUE(std::ranges::equal(assigned.address(), ipv4));
}

TEST(Ruvia, target_origin_dns_reference_names_follow_label_and_full_name_boundaries) {
    const auto maximal = std::string(63, 'a') + "." + std::string(63, 'b') + "." + std::string(63, 'c') + "." + std::string(61, 'd');
    for (const std::string_view host : {std::string_view(maximal), std::string_view("7.example"), std::string_view("xn--bcher-kva.example")}) {
        const auto origin = decide("GET", "/", host, secured);
        EXPECT_TRUE(origin.action() == http_target_origin_action::verify_certificate);
        EXPECT_TRUE(origin.host_kind() == http_target_host_kind::dns_name);
        EXPECT_EQ(origin.host(), host);
    }
    const auto rooted_name = maximal + ".";
    const auto rooted = decide("GET", "/", rooted_name, secured);
    EXPECT_TRUE(rooted.action() == http_target_origin_action::verify_certificate);
    EXPECT_EQ(rooted.host(), std::string_view(maximal));

    for (const auto& host : {maximal + "d", std::string(64, 'a') + ".example"}) {
        EXPECT_TRUE(decide("GET", "/", host, secured).action() == http_target_origin_action::misdirected);
    }
}

// RFC 9110 §7.4: an "https" target needs a secured connection whose
// certificate covers the target host; "http" targets and tunnel destinations
// impose nothing, and a trusted gateway vouches for the target itself.
TEST(Ruvia, target_origin_decision_follows_scheme_transport_and_gateway_trust) {
    EXPECT_TRUE(decide("GET", "https://a.example/x", "x", cleartext).action() == http_target_origin_action::misdirected);
    EXPECT_TRUE(decide("GET", "HTTPS://a.example/x", "x", cleartext).action() == http_target_origin_action::misdirected);
    EXPECT_TRUE(decide("GET", "https://a.example/x", "x", {.trusted_gateway_ = true}).action() == http_target_origin_action::accept);
    EXPECT_TRUE(decide("GET", "http://a.example/x", "x", cleartext).action() == http_target_origin_action::accept);
    EXPECT_TRUE(decide("GET", "/x", "a.example", cleartext).action() == http_target_origin_action::accept);
    EXPECT_TRUE(decide("GET", "http://a.example/x", "x", secured).action() == http_target_origin_action::accept);
    EXPECT_TRUE(decide("CONNECT", "a.example:443", "a.example:443", secured).action() == http_target_origin_action::accept);

    const auto ftp_request = ruvia::make_http_request({.method_ = "GET", .target_ = "/x", .protocol_version_ = ruvia::http_protocol_version::http2, .scheme_ = "ftp", .authority_ = "a.example"}).value();
    EXPECT_TRUE(ruvia::plan_http_target_origin(ftp_request, cleartext).action() == http_target_origin_action::misdirected);
    EXPECT_TRUE(ruvia::plan_http_target_origin(ftp_request, secured).action() == http_target_origin_action::misdirected);
    EXPECT_TRUE(ruvia::plan_http_target_origin(ftp_request, {.trusted_gateway_ = true}).action() == http_target_origin_action::accept);
    // RFC 9112 §3.3: an empty authority takes the configured default.
    EXPECT_TRUE(decide("GET", "/x", "", secured).action() == http_target_origin_action::accept);

    const auto name = decide("GET", "/x", "Example.COM.:8443", secured);
    EXPECT_TRUE(name.action() == http_target_origin_action::verify_certificate);
    EXPECT_TRUE(name.host_kind() == http_target_host_kind::dns_name);
    EXPECT_TRUE(name.host() == "Example.COM");
    EXPECT_TRUE(name.address().empty());

    // The absolute-form authority, not a conflicting Host, is the target.
    const auto absolute = decide("GET", "https://b.example/x", "a.example", secured);
    EXPECT_TRUE(absolute.action() == http_target_origin_action::verify_certificate);
    EXPECT_TRUE(absolute.host() == "b.example");

    const auto asterisk = decide("OPTIONS", "*", "a.example", secured);
    EXPECT_TRUE(asterisk.action() == http_target_origin_action::verify_certificate);
    EXPECT_TRUE(asterisk.host() == "a.example");

    // RFC 3986 §3.2.2 / §6.2.2.2 and RFC 9110 §4.2.3: percent-encoded
    // unreserved octets in reg-name are decoded before host classification.
    const auto encoded_dns = decide("GET", "/x", "%6Cocalhost%2E:8443", secured);
    EXPECT_TRUE(encoded_dns.action() == http_target_origin_action::verify_certificate);
    EXPECT_TRUE(encoded_dns.host_kind() == http_target_host_kind::dns_name);
    EXPECT_TRUE(encoded_dns.host() == "localhost");

    const auto encoded_abs = decide("GET", "https://%6Cocalhost/x", "localhost", secured);
    EXPECT_TRUE(encoded_abs.action() == http_target_origin_action::verify_certificate);
    EXPECT_TRUE(encoded_abs.host_kind() == http_target_host_kind::dns_name);
    EXPECT_TRUE(encoded_abs.host() == "localhost");

    const auto encoded_ipv4 = decide("GET", "/x", "192.0.2.%37:443", secured);
    EXPECT_TRUE(encoded_ipv4.action() == http_target_origin_action::verify_certificate);
    EXPECT_TRUE(encoded_ipv4.host_kind() == http_target_host_kind::ipv4);
    EXPECT_TRUE(std::ranges::equal(encoded_ipv4.address(), std::array<std::uint8_t, 4>{192, 0, 2, 7}));

    const auto ipv4 = decide("GET", "/x", "192.0.2.7:443", secured);
    EXPECT_TRUE(ipv4.action() == http_target_origin_action::verify_certificate);
    EXPECT_TRUE(ipv4.host_kind() == http_target_host_kind::ipv4);
    constexpr std::array<std::uint8_t, 4> ipv4_bytes{192, 0, 2, 7};
    EXPECT_TRUE(std::ranges::equal(ipv4.address(), ipv4_bytes));

    const auto ipv6 = decide("GET", "/x", "[2001:db8::1]", secured);
    EXPECT_TRUE(ipv6.action() == http_target_origin_action::verify_certificate);
    EXPECT_TRUE(ipv6.host_kind() == http_target_host_kind::ipv6);
    constexpr std::array<std::uint8_t, 16> ipv6_bytes{0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    EXPECT_TRUE(std::ranges::equal(ipv6.address(), ipv6_bytes));
    EXPECT_TRUE(ipv6.host().empty());

    // No certificate identifies an IPvFuture host.
    EXPECT_TRUE(decide("GET", "/x", "[v1.x]", secured).action() == http_target_origin_action::misdirected);

    // RFC 1034/1123 and RFC 9525 §6.2: leading dots, wildcards, multi-dot
    // suffixes, invalid LDH labels, and trailing-dot IPv4 literals are not
    // valid DNS reference identifiers.
    EXPECT_TRUE(decide("GET", "/x", ".example.com", secured).action() == http_target_origin_action::misdirected);
    EXPECT_TRUE(decide("GET", "/x", "%2Eexample.com", secured).action() == http_target_origin_action::misdirected);
    EXPECT_TRUE(decide("GET", "/x", "*.wild.test", secured).action() == http_target_origin_action::misdirected);
    EXPECT_TRUE(decide("GET", "/x", "Example.COM..", secured).action() == http_target_origin_action::misdirected);
    EXPECT_TRUE(decide("GET", "/x", "example..com", secured).action() == http_target_origin_action::misdirected);
    EXPECT_TRUE(decide("GET", "/x", "-example.com", secured).action() == http_target_origin_action::misdirected);
    EXPECT_TRUE(decide("GET", "/x", "example-.com", secured).action() == http_target_origin_action::misdirected);
    EXPECT_TRUE(decide("GET", "/x", "192.0.2.7.", secured).action() == http_target_origin_action::misdirected);
    EXPECT_TRUE(decide("GET", "/x", "192.0.2.7%2E", secured).action() == http_target_origin_action::misdirected);
}

namespace {

using ruvia::classify_http_method;
using ruvia::http_known_method;
using ruvia::http_parse_error;
using ruvia::is_valid_http_header_name;
using ruvia::is_valid_http_header_value;
using ruvia::is_valid_http_method_token;
using ruvia::is_valid_http_request_application_field;
using ruvia::is_valid_http_response_field;
using ruvia::known_http_method_token;
using ruvia::make_http_protocol_error;

}  // namespace

// What bytes a field name or field value (including a reason phrase) may carry.

TEST(Ruvia, http_header_name_validation) {
    EXPECT_TRUE(is_valid_http_header_name("Content-Type"));
    EXPECT_TRUE(is_valid_http_header_name("X-Custom-Header"));
    EXPECT_TRUE(is_valid_http_header_name("a"));
    EXPECT_TRUE(!is_valid_http_header_name(""));                           // empty name is invalid
    EXPECT_TRUE(!is_valid_http_header_name("X Y"));                        // space is not a token char
    EXPECT_TRUE(!is_valid_http_header_name("X:Y"));                        // ':' is a separator
    EXPECT_TRUE(!is_valid_http_header_name("(comment)"));                  // '(' ')' are separators
    EXPECT_TRUE(!is_valid_http_header_name("a@b"));                        // '@' is a separator
    EXPECT_TRUE(!is_valid_http_header_name(std::string_view("a\rb", 3)));  // control char
}

TEST(Ruvia, http_header_value_rejects_injection) {
    EXPECT_TRUE(is_valid_http_header_value("text/html; charset=utf-8"));  // spaces allowed
    EXPECT_TRUE(is_valid_http_header_value("a b"));                       // inner spaces allowed
    EXPECT_TRUE(is_valid_http_header_value(""));                          // empty value is valid
    EXPECT_TRUE(!is_valid_http_header_value(" leading"));
    EXPECT_TRUE(!is_valid_http_header_value("trailing "));
    EXPECT_TRUE(!is_valid_http_header_value("\ttab"));
    EXPECT_TRUE(!is_valid_http_header_value("tab\t"));
    // CR, LF and NUL must be rejected -- these are response/header-injection bytes.
    EXPECT_TRUE(!is_valid_http_header_value(std::string_view("a\rb", 3)));
    EXPECT_TRUE(!is_valid_http_header_value(std::string_view("a\nb", 3)));
    EXPECT_TRUE(!is_valid_http_header_value(std::string_view("a\r\nInjected: x", 14)));
    EXPECT_TRUE(!is_valid_http_header_value(std::string_view("a\0b", 3)));
}

TEST(Ruvia, http_outbound_field_checks_normalized_syntax) {
    for (const std::string_view name : {"", "X Y", "X:Y", ":authority", "X-Name ", "\tX-Name"}) {
        EXPECT_TRUE(!is_valid_http_request_application_field(name, "value"));
        EXPECT_TRUE(!is_valid_http_response_field(name, "value"));
    }
    EXPECT_TRUE(!is_valid_http_request_application_field(std::string_view("X\0Name", 6), "value"));
    EXPECT_TRUE(!is_valid_http_response_field(std::string_view("X\0Name", 6), "value"));
    for (const std::string_view value : {" leading", "trailing ", "\tleading", "trailing\t", " ", "\t"}) {
        EXPECT_TRUE(!is_valid_http_request_application_field("X-Extension", value));
        EXPECT_TRUE(!is_valid_http_response_field("X-Extension", value));
    }
    // 同时覆盖短值与长值：内部 HTAB、SP、可打印 ASCII 和 obs-text 合法，
    // NUL、CR/LF、其余控制字节及 DEL 不得进入应用发送的字段值。
    for (const std::size_t size : {std::size_t{3}, std::size_t{40}}) {
        std::string value(size, 'a');
        for (unsigned byte = 0; byte < 256; ++byte) {
            value[size / 2] = static_cast<char>(byte);
            const bool allowed = byte == '\t' || (byte >= 0x20 && byte != 0x7f);
            EXPECT_EQ(is_valid_http_request_application_field("X-Extension", value), allowed);
            EXPECT_EQ(is_valid_http_response_field("X-Extension", value), allowed);
        }
    }
    EXPECT_TRUE(is_valid_http_request_application_field("X-Extension", ""));
    EXPECT_TRUE(is_valid_http_response_field("X-Extension", ""));
    EXPECT_TRUE(is_valid_http_request_application_field("X-!#$%&'*+-.^_`|~", "a b\tc"));
    EXPECT_TRUE(is_valid_http_response_field("X-!#$%&'*+-.^_`|~", "a b\tc"));
}

TEST(Ruvia, http_request_application_field_rejects_protocol_owned_names) {
    for (const std::string_view name : {"Host", "hOsT", "Content-Length", "cOnTeNt-LeNgTh", "Transfer-Encoding", "tRaNsFeR-EnCoDiNg", "Trailer", "tRaIlEr", "Expect", "eXpEcT", "Connection", "cOnNeCtIoN", "Keep-Alive", "kEeP-aLiVe", "Proxy-Connection", "pRoXy-CoNnEcTiOn", "TE", "tE", "Upgrade", "uPgRaDe"}) {
        EXPECT_TRUE(!is_valid_http_request_application_field(name, "value"));
        EXPECT_TRUE(!is_valid_http_request_application_field(name, ""));
    }
    // 即使协议字段值本身合法，也不能从应用首部入口注入。
    const ruvia::http_header_view managed[] = {
        {"Host", "example.test"},
        {"Content-Length", "0"},
        {"Transfer-Encoding", "chunked"},
        {"Trailer", "Digest"},
        {"Expect", "100-continue"},
        {"Connection", "close"},
        {"Keep-Alive", "timeout=5"},
        {"Proxy-Connection", "keep-alive"},
        {"TE", "trailers"},
        {"Upgrade", "websocket"},
    };
    for (const auto& field : managed) {
        EXPECT_TRUE(!is_valid_http_request_application_field(field.name(), field.value()));
    }
    EXPECT_TRUE(is_valid_http_request_application_field("X-Host", "example.test"));
    EXPECT_TRUE(is_valid_http_request_application_field("Expect-Extension", "100-continue"));
}

TEST(Ruvia, http_request_application_field_uses_known_sender_semantics) {
    const ruvia::http_header_view invalid[] = {
        {"Content-Type", ""},
        {"cOnTeNt-TyPe", "text plain"},
        {"Content-Type", "*/plain"},
        {"Content-Type", "text/plain; charset"},
        {"Content-Type", "text/plain; charset="},
        {"Content-Type", "text/plain; charset =utf-8"},
        {"Content-Type", "text/plain; charset=utf-8; CHARSET=latin1"},
        {"Content-Type", "text/plain; charset=\"unfinished"},
        {"Origin", ""},
        {"oRiGiN", "https://example.test/path"},
        {"Origin", "null https://example.test"},
        {"Origin", "https://first.test\thttps://second.test"},
        {"Access-Control-Request-Method", ""},
        {"aCcEsS-cOnTrOl-ReQuEsT-mEtHoD", "GET, POST"},
        {"Access-Control-Request-Headers", ""},
        {"aCcEsS-cOnTrOl-ReQuEsT-hEaDeRs", "X-Good, Bad Header"},
        {"Content-Encoding", ""},
        {"cOnTeNt-EnCoDiNg", "gzip;level=9"},
        {"Content-Encoding", ",gzip"},
        {"Content-Encoding", "gzip,"},
    };
    for (const auto& field : invalid) {
        EXPECT_TRUE(!is_valid_http_request_application_field(field.name(), field.value()));
    }
    const ruvia::http_header_view valid[] = {
        {"Content-Type", "text/plain; charset=\"utf-8\""},
        {"content-type", "application/x-example"},
        {"Content-Type", "application/example; extension=\"\""},
        {"Origin", "null"},
        {"origin", "https://first.test https://second.test"},
        {"Access-Control-Request-Method", "CUSTOM"},
        {"Access-Control-Request-Headers", "X-First, X-Second"},
        {"Content-Encoding", "gzip, br"},
        {"content-encoding", "example-extension"},
        {"X-Extension", "not a media type"},
    };
    for (const auto& field : valid) {
        EXPECT_TRUE(is_valid_http_request_application_field(field.name(), field.value()));
    }
}

TEST(Ruvia, http_response_field_uses_known_sender_semantics) {
    const ruvia::http_header_view invalid[] = {
        {"Content-Type", ""},
        {"cOnTeNt-TyPe", "text plain"},
        {"Content-Type", "*/plain"},
        {"Content-Type", "text/plain; charset="},
        {"Content-Type", "text/plain; charset=utf-8; CHARSET=latin1"},
        {"Content-Type", "text/plain; charset=\"unfinished"},
        {"Content-Encoding", ""},
        {"cOnTeNt-EnCoDiNg", "gzip;level=9"},
        {"Content-Encoding", ",gzip"},
        {"Content-Encoding", "gzip,"},
        {"Trailer", "Content-Length"},
        {"tRaIlEr", "bad name"},
    };
    for (const auto& field : invalid) {
        EXPECT_TRUE(!is_valid_http_response_field(field.name(), field.value()));
    }
    const ruvia::http_header_view valid[] = {
        {"Content-Type", "text/plain; charset=\"utf-8\""},
        {"content-type", "application/x-example"},
        {"Content-Type", "application/example; extension=\"\""},
        {"Content-Encoding", "gzip, br"},
        {"content-encoding", "example-extension"},
        {"Trailer", "ETag, X-Checksum"},
        {"X-Extension", "not a media type"},
    };
    for (const auto& field : valid) {
        EXPECT_TRUE(is_valid_http_response_field(field.name(), field.value()));
    }
}

TEST(Ruvia, http_response_field_does_not_apply_request_admission_rules) {
    const ruvia::http_header_view fields[] = {
        {"Origin", "https://example.test/path"},
        {"Access-Control-Request-Method", "GET, POST"},
        {"Access-Control-Request-Headers", "X-Good, Bad Header"},
        {"Expect", "extension"},
        {"Origin", ""},
        {"Content-Length", "0"},
        {"Connection", "close"},
        {"Upgrade", "websocket"},
    };
    for (const auto& field : fields) {
        EXPECT_TRUE(is_valid_http_response_field(field.name(), field.value()));
        EXPECT_TRUE(!is_valid_http_request_application_field(field.name(), field.value()));
    }
}

TEST(Ruvia, http_parse_error_messages_and_codes) {
    const auto missing_host = make_http_protocol_error(http_parse_error::missing_host);
    const auto header_too_large = make_http_protocol_error(http_parse_error::header_too_large);
    const auto unsupported_version = make_http_protocol_error(http_parse_error::unsupported_http_version);
    EXPECT_EQ(std::string_view(missing_host.what()), std::string_view("missing Host header"));
    EXPECT_EQ(missing_host.code(), std::string_view("missing_host"));
    EXPECT_EQ(std::string_view(header_too_large.what()), std::string_view("request header is too large"));
    EXPECT_EQ(header_too_large.code(), std::string_view("header_too_large"));
    EXPECT_EQ(std::string_view(unsupported_version.what()), std::string_view("unsupported HTTP version"));
    EXPECT_EQ(unsupported_version.code(), std::string_view("unsupported_http_version"));
    // The two Content-Length faults carry distinct machine codes.
    const auto invalid_length = make_http_protocol_error(http_parse_error::invalid_content_length);
    const auto conflicting_length = make_http_protocol_error(http_parse_error::conflicting_content_length);
    EXPECT_EQ(invalid_length.code(), std::string_view("invalid_content_length"));
    EXPECT_EQ(conflicting_length.code(), std::string_view("conflicting_content_length"));
    EXPECT_TRUE(invalid_length.status() == conflicting_length.status());
    // Reachable errors all map to a non-empty message.
    EXPECT_TRUE(std::string_view(make_http_protocol_error(http_parse_error::invalid_transfer_encoding).what()).size() != 0);
    EXPECT_TRUE(std::string_view(make_http_protocol_error(http_parse_error::invalid_connection).what()).size() != 0);
    EXPECT_TRUE(std::string_view(make_http_protocol_error(http_parse_error::invalid_upgrade).what()).size() != 0);
}

TEST(Ruvia, http_field_ows_trims_only_space_and_tab) {
    EXPECT_EQ(ruvia::http_trim_ows(" \t text/plain \t"), std::string_view("text/plain"));
    EXPECT_EQ(ruvia::http_trim_ows("\ntext/plain\n"), std::string_view("\ntext/plain\n"));
}

TEST(Ruvia, http_serialized_origin_rejects_opaque_origin_and_origin_lists) {
    // A field can contain null or several origins; neither is a single
    // serialized origin usable in configuration or connection advertisements.
    EXPECT_TRUE(!ruvia::is_valid_http_serialized_origin("null"));
    EXPECT_TRUE(!ruvia::is_valid_http_serialized_origin("https://example.com http://other.example"));
}

TEST(Ruvia, http_field_name_list_preserves_fields_and_skips_empty_members) {
    ruvia::http_field_name_list names(" , X-One,\tX-Two\t, ");
    EXPECT_EQ(names.next().value(), std::string_view("X-One"));
    EXPECT_EQ(names.next().value(), std::string_view("X-Two"));
    EXPECT_TRUE(!names.next());
    EXPECT_TRUE(names.valid());
}

TEST(Ruvia, http_field_name_list_borrows_input_and_keeps_terminal_state) {
    constexpr std::string_view field = "\tX-One , X-Two";
    ruvia::http_field_name_list names(field);
    EXPECT_TRUE(!names.valid());
    const auto first = names.next();
    EXPECT_TRUE(first.has_value());
    EXPECT_EQ(first->data(), field.data() + 1);
    EXPECT_TRUE(!names.valid());
    const auto second = names.next();
    EXPECT_TRUE(second.has_value());
    EXPECT_EQ(second->data(), field.data() + 9);
    EXPECT_TRUE(names.valid());
    EXPECT_TRUE(!names.next());
    EXPECT_TRUE(!names.next());
    EXPECT_TRUE(names.valid());
}

TEST(Ruvia, http_field_name_list_accepts_empty_lists_and_rejects_invalid_names) {
    ruvia::http_field_name_list empty(" , \t, ");
    EXPECT_TRUE(!empty.next());
    EXPECT_TRUE(empty.valid());

    ruvia::http_field_name_list invalid("X-Ok, bad name");
    EXPECT_EQ(invalid.next().value(), std::string_view("X-Ok"));
    EXPECT_TRUE(!invalid.next());
    EXPECT_TRUE(!invalid.valid());
    EXPECT_TRUE(!invalid.next());
    EXPECT_TRUE(!invalid.valid());
}

namespace {

using ruvia::http_media_type_only;

}  // namespace

TEST(Ruvia, http_media_type_only_strips_parameters_and_ows) {
    EXPECT_EQ(http_media_type_only("application/json"), std::string_view("application/json"));
    EXPECT_EQ(http_media_type_only("application/json; charset=utf-8"), std::string_view("application/json"));
    EXPECT_EQ(http_media_type_only("application/json ; charset=utf-8"), std::string_view("application/json"));
    EXPECT_EQ(http_media_type_only(""), std::string_view(""));
}

TEST(Ruvia, http_content_type_allows_empty_parameter_slots) {
    for (const std::string_view field : {"text/plain;", "text/plain;;", "text/plain; \t; charset=utf-8; ;", R"(text/plain;;note="a;b";;charset="utf-8";)", R"(text/plain;;note="";)", "text/plain;q=invalid", R"(text/plain;q="0.5")"}) {
        EXPECT_TRUE(ruvia::is_valid_http_content_type_field_value(field));
    }
}

TEST(Ruvia, http_content_type_empty_slots_do_not_relax_nonempty_parameter_syntax) {
    for (const std::string_view field : {"text/plain;;charset;", "text/plain;;charset=;", "text/plain;;=utf-8;", "text/plain;;charset =utf-8;", "text/plain;;charset= utf-8;", "text/plain;;charset=utf-8;;CHARSET=utf-8;", "text/plain;;note=\"unterminated;", R"(text/plain;note="closed"suffix)", "text/plain;note=a/b"}) {
        EXPECT_TRUE(!ruvia::is_valid_http_content_type_field_value(field));
    }
}

TEST(Ruvia, http_content_type_preserves_repeatable_calendar_parameters) {
    constexpr std::string_view content_type = R"(text/calendar;component=VEVENT;Component="VTODO";optinfo=accepted;optinfo=declined)";
    EXPECT_TRUE(ruvia::is_valid_http_content_type_field_value(content_type));
    ruvia::http_response response;
    response.header("Content-Type", content_type);
    EXPECT_EQ(response.header("Content-Type"), content_type);
    EXPECT_FALSE(ruvia::is_valid_http_content_type_field_value("text/calendar;method=REQUEST;Method=REPLY"));
    EXPECT_FALSE(ruvia::is_valid_http_content_type_field_value("text/plain;component=VEVENT;Component=VTODO"));
}

namespace {

std::string format_date(std::time_t time) {
    const auto out = ruvia::format_http_date(time).value();
    return std::string(out.data(), out.size());
}

}  // namespace

TEST(Ruvia, http_format_date_known_vectors) {
    EXPECT_EQ(format_date(0), std::string("Thu, 01 Jan 1970 00:00:00 GMT"));
    EXPECT_EQ(format_date(86400), std::string("Fri, 02 Jan 1970 00:00:00 GMT"));
    EXPECT_EQ(format_date(784111777), std::string("Sun, 06 Nov 1994 08:49:37 GMT"));
    EXPECT_EQ(format_date(172800), std::string("Sat, 03 Jan 1970 00:00:00 GMT"));
    EXPECT_EQ(format_date(345600), std::string("Mon, 05 Jan 1970 00:00:00 GMT"));
    EXPECT_EQ(format_date(432000), std::string("Tue, 06 Jan 1970 00:00:00 GMT"));
    EXPECT_EQ(format_date(518400), std::string("Wed, 07 Jan 1970 00:00:00 GMT"));
    EXPECT_EQ(format_date(946684799), std::string("Fri, 31 Dec 1999 23:59:59 GMT"));
    EXPECT_EQ(format_date(946684800), std::string("Sat, 01 Jan 2000 00:00:00 GMT"));
}

TEST(Ruvia, http_format_date_round_trips_through_public_parser) {
    for (const auto time : std::array<std::int64_t, 6>{-2208988800, -315619200, -1, 0, 784111777, 253402300799}) {
        if (!std::in_range<std::time_t>(time)) {
            continue;
        }
        const auto parsed = ruvia::parse_http_date(format_date(static_cast<std::time_t>(time)));
        ASSERT_TRUE(parsed.has_value());
        EXPECT_EQ(static_cast<std::int64_t>(*parsed), time);
    }
}

TEST(Ruvia, http_date_leap_day_formats_round_trip_in_utc) {
    constexpr std::time_t leap_day_end{951868799};
    constexpr std::string_view imf_fixdate = "Tue, 29 Feb 2000 23:59:59 GMT";
    EXPECT_EQ(format_date(leap_day_end), imf_fixdate);
    for (const auto wire : {imf_fixdate, std::string_view{"Tue Feb 29 23:59:59 2000"}}) {
        EXPECT_EQ(ruvia::parse_http_date(wire), leap_day_end) << wire;
    }
}

TEST(Ruvia, http_date_preserves_seconds_across_signed_32_bit_boundary) {
    struct date_case final {
        std::int64_t seconds_;
        std::string_view imf_;
        std::string_view asctime_;
    };
    constexpr date_case cases[]{
        {2'147'483'647, "Tue, 19 Jan 2038 03:14:07 GMT", "Tue Jan 19 03:14:07 2038"},
        {2'147'483'648, "Tue, 19 Jan 2038 03:14:08 GMT", "Tue Jan 19 03:14:08 2038"},
        {4'107'542'400, "Mon, 01 Mar 2100 00:00:00 GMT", "Mon Mar  1 00:00:00 2100"},
    };
    for (const auto& [seconds, imf, asctime] : cases) {
        SCOPED_TRACE(imf);
        if (!std::in_range<std::time_t>(seconds)) {
            EXPECT_FALSE(ruvia::parse_http_date(imf));
            EXPECT_FALSE(ruvia::parse_http_date(asctime));
            continue;
        }
        const auto expected = static_cast<std::time_t>(seconds);
        EXPECT_EQ(ruvia::parse_http_date(imf), expected);
        EXPECT_EQ(ruvia::parse_http_date(asctime), expected);
        EXPECT_EQ(format_date(expected), imf);
    }
}

TEST(Ruvia, http_date_conversion_rejects_unrepresentable_years) {
    for (const auto time : {std::int64_t{-62167219201LL}, std::int64_t{-2208988801LL}, std::int64_t{253402300800LL}, std::numeric_limits<std::int64_t>::min(), std::numeric_limits<std::int64_t>::max()}) {
        if (!std::in_range<std::time_t>(time)) {
            continue;
        }
        EXPECT_TRUE(!ruvia::format_http_date(static_cast<std::time_t>(time)));
    }
    EXPECT_EQ(format_date(-315619200), std::string("Fri, 01 Jan 1960 00:00:00 GMT"));
    EXPECT_EQ(format_date(-1), std::string("Wed, 31 Dec 1969 23:59:59 GMT"));
    if (std::in_range<std::time_t>(-2208988800LL)) {
        EXPECT_EQ(format_date(static_cast<std::time_t>(-2208988800LL)), std::string("Mon, 01 Jan 1900 00:00:00 GMT"));
    }
    if (std::in_range<std::time_t>(253402300799LL)) {
        EXPECT_EQ(format_date(static_cast<std::time_t>(253402300799LL)), std::string("Fri, 31 Dec 9999 23:59:59 GMT"));
    }
}

namespace {

using ruvia::http_request_content_indication;
using ruvia::http_request_expectations;
using ruvia::http_unsupported_expectation_policy;
using ruvia::is_valid_http_client_expectation;

}  // namespace

// The Expect field and what a client that sends it must follow with.

TEST(Ruvia, client_expectation_requires_following_content) {
    EXPECT_TRUE(is_valid_http_client_expectation(ruvia::http_client_request_expectation::none, http_request_content_indication::no_content));
    EXPECT_TRUE(!is_valid_http_client_expectation(ruvia::http_client_request_expectation::continue_, http_request_content_indication::no_content));
    EXPECT_TRUE(is_valid_http_client_expectation(ruvia::http_client_request_expectation::continue_, http_request_content_indication::will_follow));
}

TEST(Ruvia, expectations_parse_one_logical_recipient_list) {
    http_request_expectations expectations;
    expectations.update(" , 100-continue, , 100-Continue, ");
    expectations.update(" 100-CONTINUE ");

    EXPECT_TRUE(expectations.has_continue());
    EXPECT_TRUE(!expectations.has_unsupported());
    const auto no_content = expectations.server_plan(http_request_content_indication::no_content, http_unsupported_expectation_policy::reject);
    EXPECT_TRUE(no_content == ruvia::http_server_expectation_plan::no_action);
    const auto with_content = expectations.server_plan(http_request_content_indication::will_follow, http_unsupported_expectation_policy::reject);
    EXPECT_TRUE(with_content == ruvia::http_server_expectation_plan::send_continue);
}

TEST(Ruvia, expectations_preserve_unsupported_extensions_as_semantics) {
    http_request_expectations expectations;
    expectations.update("100-continue");
    expectations.update(R"(custom="a,b")");

    EXPECT_TRUE(expectations.has_continue());
    EXPECT_TRUE(expectations.has_unsupported());
    const auto rejected = expectations.server_plan(http_request_content_indication::will_follow, http_unsupported_expectation_policy::reject);
    EXPECT_TRUE(rejected == ruvia::http_server_expectation_plan::reject_unsupported);
    EXPECT_EQ(ruvia::make_http_unsupported_expectation_error().status(), ruvia::http_status::expectation_failed);
    const auto ignored = expectations.server_plan(http_request_content_indication::will_follow, http_unsupported_expectation_policy::ignore);
    EXPECT_TRUE(ignored == ruvia::http_server_expectation_plan::send_continue);

    expectations.ignore_continue();
    EXPECT_TRUE(!expectations.has_continue());
    EXPECT_TRUE(expectations.has_unsupported());
}

namespace {

using ruvia::classify_http_method;
using ruvia::http_known_method;
using ruvia::http_parse_error;
using ruvia::is_valid_http_header_name;
using ruvia::is_valid_http_header_value;
using ruvia::is_valid_http_method_token;
using ruvia::known_http_method_token;
using ruvia::make_http_protocol_error;

}  // namespace

// The method vocabulary: recognising tokens, spelling them back, and the
// safe and idempotent properties a recipient acts on.

TEST(Ruvia, http_request_method_content_semantics_are_shared_by_client_and_server) {
    using ruvia::classify_http_request_content_semantics;
    using ruvia::http_request_content_semantics;
    EXPECT_TRUE(classify_http_request_content_semantics("CONNECT") == http_request_content_semantics::forbidden);
    EXPECT_TRUE(classify_http_request_content_semantics("TRACE") == http_request_content_semantics::forbidden);
    EXPECT_TRUE(classify_http_request_content_semantics("OPTIONS") == http_request_content_semantics::content_type_required);
    EXPECT_TRUE(classify_http_request_content_semantics("POST") == http_request_content_semantics::no_additional_requirements);
}

TEST(Ruvia, http_method_parsing_is_exact_and_case_sensitive) {
    EXPECT_TRUE(classify_http_method("GET") == http_known_method::get);
    EXPECT_TRUE(classify_http_method("POST") == http_known_method::post);
    EXPECT_TRUE(classify_http_method("PUT") == http_known_method::put);
    EXPECT_TRUE(classify_http_method("DELETE") == http_known_method::delete_);
    EXPECT_TRUE(classify_http_method("PATCH") == http_known_method::patch);
    EXPECT_TRUE(classify_http_method("HEAD") == http_known_method::head);
    EXPECT_TRUE(classify_http_method("OPTIONS") == http_known_method::options);
    EXPECT_TRUE(classify_http_method("CONNECT") == http_known_method::connect);
    // Methods are case-sensitive (RFC 9110 section 9.1); anything outside the
    // framework's fixed semantic set remains an unknown classification.
    EXPECT_TRUE(classify_http_method("get") == http_known_method::unknown);
    EXPECT_TRUE(classify_http_method("Get") == http_known_method::unknown);
    EXPECT_TRUE(classify_http_method("FOO") == http_known_method::unknown);
    EXPECT_TRUE(classify_http_method("") == http_known_method::unknown);
    EXPECT_TRUE(classify_http_method("GETX") == http_known_method::unknown);
}

TEST(Ruvia, http_method_token_validation_is_separate_from_classification) {
    EXPECT_TRUE(is_valid_http_method_token("PROPFIND"));
    EXPECT_TRUE(is_valid_http_method_token("get"));
    EXPECT_TRUE(is_valid_http_method_token("M-SEARCH"));
    EXPECT_TRUE(!is_valid_http_method_token(""));
    EXPECT_TRUE(!is_valid_http_method_token("BAD METHOD"));
    EXPECT_TRUE(!is_valid_http_method_token("BAD(METHOD"));
    EXPECT_TRUE(!is_valid_http_method_token(std::string_view("BAD\x01METHOD", 10)));
}

TEST(Ruvia, http_method_safety_and_idempotency_follow_wire_semantics) {
    for (const std::string_view method : {"GET", "HEAD", "OPTIONS", "TRACE"}) {
        EXPECT_TRUE(ruvia::is_http_method_safe(method));
        EXPECT_TRUE(ruvia::is_http_method_idempotent(method));
    }
    for (const std::string_view method : {"PUT", "DELETE"}) {
        EXPECT_TRUE(!ruvia::is_http_method_safe(method));
        EXPECT_TRUE(ruvia::is_http_method_idempotent(method));
    }
    for (const std::string_view method : {"POST", "PATCH", "CONNECT", "CUSTOM", "get"}) {
        EXPECT_TRUE(!ruvia::is_http_method_safe(method));
        EXPECT_TRUE(!ruvia::is_http_method_idempotent(method));
    }
}

TEST(Ruvia, http_known_method_token_round_trips) {
    const http_known_method methods[] = {http_known_method::get, http_known_method::post, http_known_method::put, http_known_method::delete_, http_known_method::patch, http_known_method::head, http_known_method::options, http_known_method::connect};
    for (const auto method : methods) {
        EXPECT_TRUE(classify_http_method(known_http_method_token(method)) == method);
    }
    // An unknown classification has no canonical wire spelling. Callers that
    // need it must retain the exact token instead of manufacturing "UNKNOWN".
    EXPECT_TRUE(known_http_method_token(http_known_method::unknown).empty());
}

// A quoted-string in a field value is opaque: a delimiter inside it never splits the field.

TEST(Ruvia, public_quoted_string_cursor_validates_and_decodes) {
    std::string decoded;
    ruvia::http_quoted_string_cursor cursor(R"("a\"b\\c";rest)");
    unsigned char byte = 0;
    while (cursor.next(byte)) {
        decoded.push_back(static_cast<char>(byte));
    }
    EXPECT_TRUE(cursor.closed());
    EXPECT_EQ(decoded, std::string_view(R"(a"b\c)"));
    EXPECT_EQ(cursor.consumed(), std::size_t{9});

    EXPECT_EQ(ruvia::http_quoted_string_size(R"("x" tail)"), std::size_t{3});
    EXPECT_TRUE(ruvia::is_http_quoted_string(R"("")"));
    EXPECT_TRUE(ruvia::is_http_quoted_string("\"\t obs\x80\""));
    EXPECT_TRUE(!ruvia::is_http_quoted_string(""));
    EXPECT_TRUE(!ruvia::is_http_quoted_string("token"));
    EXPECT_TRUE(!ruvia::is_http_quoted_string(R"("open)"));
    EXPECT_TRUE(!ruvia::is_http_quoted_string(R"("a"b")"));
    EXPECT_TRUE(!ruvia::is_http_quoted_string(R"("trailing\")"));
    EXPECT_TRUE(!ruvia::is_http_quoted_string("\"ctl\x01\""));
    EXPECT_TRUE(!ruvia::is_http_quoted_string("\"del\x7f\""));

    EXPECT_EQ(ruvia::http_find_unquoted_delimiter(R"(a="x,\",y",b)", 0, ','), std::size_t{10});
}

TEST(Ruvia, public_unquoted_delimiter_preserves_quote_state_before_start) {
    constexpr std::string_view field = R"(p="a;b";q=x)";
    for (std::size_t start = 0; start <= 7; ++start) {
        EXPECT_EQ(ruvia::http_find_unquoted_delimiter(field, start, ';'), std::size_t{7});
    }
    EXPECT_EQ(ruvia::http_find_unquoted_delimiter(field, 8, ';'), field.size());
    EXPECT_EQ(ruvia::http_find_unquoted_delimiter(field, field.size() + 1, ';'), field.size());

    constexpr std::string_view escaped = R"(p="a\";b";q=x)";
    for (std::size_t start = 4; start <= 9; ++start) {
        EXPECT_EQ(ruvia::http_find_unquoted_delimiter(escaped, start, ';'), std::size_t{9});
    }
    EXPECT_EQ(ruvia::http_find_unquoted_delimiter(R"(p="a;b)", 4, ';'), std::size_t{6});
}

TEST(Ruvia, request_accept_encoding_distinguishes_empty_and_excluded_identity) {
    using ruvia::http_content_coding;
    struct encoding_case final {
        std::string_view fields_;
        bool identity_;
        bool gzip_;
        bool compress_;
        bool extension_;
    };
    constexpr encoding_case cases[] = {
        {"", true, true, true, true},
        {"Accept-Encoding:\r\n", true, false, false, false},
        {"Accept-Encoding: identity;q=0\r\n", false, false, false, false},
        {"Accept-Encoding: *;q=0\r\n", false, false, false, false},
        {"Accept-Encoding: *;q=0.4\r\n", true, true, true, true},
        {"Accept-Encoding: *;q=0.4\r\naccept-encoding: identity;q=0, X-GZIP;q=0, X-COMPRESS;q=0\r\n", false, false, false, true},
        {"Accept-Encoding: identity;q=0, X-GZIP;q=0, X-COMPRESS;q=0, *;q=0.4\r\n", false, false, false, true},
        {"Accept-Encoding: *;q=0\r\naccept-encoding: identity;q=0.4, X-GZIP;q=0.6, X-COMPRESS;q=0.8\r\n", true, true, true, false},
        {"Accept-Encoding:\r\naccept-encoding: x-gzip, x-compress\r\n", true, true, true, false},
    };
    for (const auto& item : cases) {
        SCOPED_TRACE(item.fields_);
        std::string wire = "GET / HTTP/1.1\r\nHost: example.test\r\n";
        wire.append(item.fields_).append("\r\n");
        const auto parsed = parse_http1_request_message(wire);
        ASSERT_TRUE(parsed.complete());
        const auto& request = parsed.state_.request();
        const auto selection = ruvia::http_response_coding_selection_for(request);

        // RFC 9110 §12.5.3 defines acceptability; the choice among multiple
        // acceptable candidates is not asserted here.
        EXPECT_EQ(selection.identity_accepted(), item.identity_);
        EXPECT_EQ(selection.accepts(http_content_coding::gzip), item.gzip_);
        EXPECT_EQ(selection.select(ruvia::http_response_coding_candidates::identity_only()).acceptable(), item.identity_);
        for (const auto coding : {"gzip", "x-gzip"}) {
            EXPECT_EQ(ruvia::http_accepts_encoding(request, coding), item.gzip_) << coding;
            EXPECT_EQ(selection.accepts(coding, request), item.gzip_) << coding;
        }
        for (const auto coding : {"compress", "x-compress"}) {
            EXPECT_EQ(ruvia::http_accepts_encoding(request, coding), item.compress_) << coding;
            EXPECT_EQ(selection.accepts(coding, request), item.compress_) << coding;
        }
        EXPECT_EQ(selection.accepts("example-coding", request), item.extension_);
    }
}

TEST(Ruvia, accept_quality_quoted_comma_does_not_split_item) {
    using ruvia::http_accepts_encoding;
    EXPECT_TRUE(!http_accepts_encoding(R"(gzip;note="a,b";q=0)", "gzip"));
}

static_assert(std::is_constructible_v<ruvia::http_quoted_string_cursor, const std::string&>);
static_assert(std::is_constructible_v<ruvia::http_quoted_string_cursor, std::string_view>);
static_assert(!std::is_constructible_v<ruvia::http_quoted_string_cursor, std::string>);

TEST(Ruvia, quoted_field_members_keep_escaped_quotes_delimiters_and_empty_items) {
    constexpr std::string_view input = R"( first , "second,\"still quoted",, last, )";
    std::vector<std::string_view> items;
    ruvia::http_visit_comma_separated_quoted_field_items(input, [&](std::string_view item) {
        items.push_back(item);
        return true;
    });
    EXPECT_EQ(items, (std::vector<std::string_view>{"first", R"("second,\"still quoted")", "", "last", ""}));
    EXPECT_EQ(items.front().data(), input.data() + 1);
    int empty_visits{};
    ruvia::http_visit_comma_separated_quoted_field_items({}, [&](std::string_view item) {
        ++empty_visits;
        EXPECT_TRUE(item.empty());
        return true;
    });
    EXPECT_EQ(empty_visits, 1);
}

TEST(Ruvia, quoted_field_parameters_preserve_quotes_and_skip_non_parameters) {
    constexpr std::string_view input = R"( text/plain ; name = "a;\"still quoted" ; ignored ; empty= ;=value; )";
    std::vector<std::pair<std::string_view, std::string_view>> parameters;
    ruvia::http_visit_semicolon_parameters_quoted_field(input, [&](std::string_view name, std::string_view value) {
        parameters.emplace_back(name, value);
        return true;
    });
    EXPECT_EQ(parameters, (std::vector<std::pair<std::string_view, std::string_view>>{{"name", R"("a;\"still quoted")"}, {"empty", ""}, {"", "value"}}));
}

TEST(Ruvia, quoted_field_visitors_stop_without_visiting_remaining_segments) {
    std::vector<std::string_view> members;
    ruvia::http_visit_comma_separated_quoted_field_items("first,second,third", [&](std::string_view item) {
        members.push_back(item);
        return members.size() != 2;
    });
    EXPECT_EQ(members, (std::vector<std::string_view>{"first", "second"}));
    std::vector<std::string_view> names;
    ruvia::http_visit_semicolon_parameters_quoted_field("ignored;a=1;b=2;c=3", [&](std::string_view name, std::string_view) {
        names.push_back(name);
        return false;
    });
    EXPECT_EQ(names, (std::vector<std::string_view>{"a"}));
}

namespace {

std::string media_type_with_parameters(int count) {
    std::string value = "text/plain";
    for (int index = 0; index < count; ++index) {
        value += std::string(";p") + std::to_string(index).c_str() + "=\"a;b\"";
    }
    return value;
}

}  // namespace

TEST(Ruvia, http_media_type_parameters_up_to_the_cap_are_matched) {
    const auto full = media_type_with_parameters(64);
    EXPECT_TRUE(ruvia::is_valid_http_content_type_field_value(full));

    ruvia::http_accept_match wildcard;
    wildcard.update_media_type("*/*", full);
    EXPECT_EQ(wildcard.quality(), 1000);

    ruvia::http_accept_match tail;
    tail.update_media_type("text/plain;p63=\"a;b\";q=0.4", full);
    EXPECT_EQ(tail.quality(), 400);

    // One slot below the cap leaves room for q in the media range.
    const auto offered = media_type_with_parameters(63);
    ruvia::http_accept_match specific;
    specific.update_media_type("text/plain;q=0.9", offered);
    specific.update_media_type(offered + ";q=0.2", offered);
    EXPECT_EQ(specific.quality(), 200);

    EXPECT_TRUE(!ruvia::is_valid_http_content_type_field_value(offered + ";p62=v"));
    EXPECT_TRUE(!ruvia::is_valid_http_content_type_field_value(offered + ";P0=v"));
    EXPECT_TRUE(!ruvia::is_valid_http_content_type_field_value(offered + ";broken=\"unterminated"));

    ruvia::http_accept_match malformed;
    malformed.update_media_type("text/*;q=0.7", offered);
    malformed.update_media_type(offered + ";broken=", offered);
    EXPECT_EQ(malformed.quality(), 700);
}

TEST(Ruvia, http_media_type_parameters_beyond_the_cap_are_invalid) {
    for (const int count : {65, 512}) {
        const auto offered = media_type_with_parameters(count);
        EXPECT_TRUE(!ruvia::is_valid_http_content_type_field_value(offered));

        ruvia::http_accept_match wildcard;
        wildcard.update_media_type("*/*", offered);
        EXPECT_TRUE(!wildcard.matched());
    }

    // q counts toward the cap: the over-long range is ignored, the shorter one applies.
    const auto full = media_type_with_parameters(64);
    ruvia::http_accept_match range;
    range.update_media_type("text/*;q=0.3", full);
    range.update_media_type(full + ";q=0.9", full);
    EXPECT_EQ(range.quality(), 300);
}

TEST(Ruvia, http_accept_match_accumulates_fields_and_respects_specific_exclusion) {
    ruvia::http_accept_match media;
    media.update_media_type("text/*;q=0.8", "text/html");
    EXPECT_TRUE(media.matched());
    EXPECT_EQ(media.quality(), 800);
    media.update_media_type("text/html;q=0", "text/html");
    EXPECT_TRUE(!media.matched());
    EXPECT_EQ(media.quality(), 0);

    ruvia::http_accept_match language;
    language.update_token("en;q=0.5", "en-US", ruvia::http_accept_token_match_mode::language_prefix);
    EXPECT_TRUE(language.matched());
    EXPECT_EQ(language.quality(), 500);
}

TEST(Ruvia, http_accept_match_uses_the_offered_media_parameter_case_rules) {
    constexpr std::string_view accept = "application/atom+xml;TYPE=\"ENTRY\";q=0.9, application/*;q=0.2";
    ruvia::http_accept_match entry;
    entry.update_media_type(accept, "application/atom+xml;type=entry");
    EXPECT_EQ(entry.quality(), 900);
    ruvia::http_accept_match feed;
    feed.update_media_type(accept, "application/atom+xml;type=feed");
    EXPECT_EQ(feed.quality(), 200);

    ruvia::http_accept_match related;
    related.update_media_type("multipart/related;type=\"Application/X-FixedRecord\";q=0.9, multipart/*;q=0.2", "multipart/related;type=\"application/x-fixedrecord\";boundary=Demo");
    EXPECT_EQ(related.quality(), 900);

    constexpr std::string_view related_offer = R"(Multipart/Related;Start="<Root@calendar.example>";TYPE="text/calendar";boundary=CalendarParts)";
    ruvia::http_accept_match root;
    root.update_media_type(R"(multipart/related;type="TEXT/CALENDAR";q=0.8, multipart/related;START="<Root@calendar.example>";type="TEXT/CALENDAR";q=0.4)", related_offer);
    EXPECT_EQ(root.quality(), 400);

    ruvia::http_accept_match boundary;
    boundary.update_media_type("multipart/related;boundary=demo", "multipart/related;type=\"application/x-fixedrecord\";boundary=Demo");
    EXPECT_EQ(boundary.quality(), 0);
    ruvia::http_accept_match unrelated;
    unrelated.update_media_type("application/x-custom;type=ENTRY", "application/x-custom;type=entry");
    EXPECT_EQ(unrelated.quality(), 0);
}

TEST(Ruvia, http_accept_match_media_charset_uses_registered_aliases) {
    struct media_case final {
        std::string_view field_;
        std::string_view offered_;
        int quality_;
    };
    constexpr media_case cases[] = {
        {R"(text/html;Charset="utf-8";q=0.3)", "Text/HTML;charset=UTF-8", 300},
        {"application/atom+xml;charset=UTF-8;TYPE=FEED;q=0.3", R"(application/atom+xml;type="feed";charset="csUTF8")", 300},
        {"text/plain;charset=LaTiN1;q=0.3", "text/plain;charset=ISO-8859-1", 300},
        {"text/plain;charset=latin1;q=0", R"(text/plain;charset="ISO_8859-1:1987")", 0},
        {R"(text/plain;charset="ISO_8859-1\:1987";q=0.3)", "text/plain;charset=ISO-8859-1", 300},
        {"text/plain;charset=latin1;q=0.3", "text/plain;charset=windows-1252", 800},
        {"text/plain;charset=x-example;q=0.3", R"(text/plain;charset="X-Example")", 300},
        {"text/plain;charset=x-example;q=0.3", "text/plain;charset=x-other", 800},
    };
    for (const auto& item : cases) {
        SCOPED_TRACE(item.field_);
        SCOPED_TRACE(item.offered_);
        ruvia::http_accept_match match;
        match.update_media_type("*/*;q=0.8", item.offered_);
        match.update_media_type(item.field_, item.offered_);
        EXPECT_EQ(match.quality(), item.quality_);
    }
}

TEST(Ruvia, http_accept_match_calendar_parameters_compare_registered_values) {
    constexpr std::string_view field = R"(text/calendar;method="REQUEST";q=0.9, text/*;q=0.3)";
    ruvia::http_accept_match request;
    request.update_media_type(field, "text/calendar;method=request");
    EXPECT_EQ(request.quality(), 900);
    ruvia::http_accept_match reply;
    reply.update_media_type(field, "text/calendar;method=REPLY");
    EXPECT_EQ(reply.quality(), 300);
}

TEST(Ruvia, http_accept_match_calendar_ranges_match_all_repeated_values) {
    constexpr std::string_view field = R"(text/*;component=vevent;Component="vtodo";q=0.8, text/*;component=vtodo;q=0.5, text/*;q=0.3)";
    const auto range = ruvia::parse_http_media_range(R"(text/*;component=vevent;Component="vtodo";q=0.8)");
    ASSERT_TRUE(range.has_value());
    EXPECT_EQ(range->parameter_count_, 2U);
    ruvia::http_accept_match both;
    both.update_media_type(field, "text/calendar;component=VTODO;component=VEVENT");
    EXPECT_EQ(both.quality(), 800);
    ruvia::http_accept_match task;
    task.update_media_type(field, "text/calendar;component=VTODO");
    EXPECT_EQ(task.quality(), 500);
    ruvia::http_accept_match event;
    event.update_media_type(field, "text/calendar;component=VEVENT");
    EXPECT_EQ(event.quality(), 300);

    ruvia::http_accept_match status;
    status.update_media_type(R"(text/calendar;optinfo="declined";q=0.7, text/calendar;optinfo=accepted;OptInfo="declined";q=0.4)", "text/calendar;optinfo=declined;optinfo=accepted");
    EXPECT_EQ(status.quality(), 400);

    ruvia::http_accept_match plain;
    plain.update_media_type("text/*;component=event;component=event;q=0, */*;q=0.6", "text/plain;component=event");
    EXPECT_EQ(plain.quality(), 600);
}

TEST(Ruvia, http_accept_match_calendar_uses_default_utf8_charset) {
    constexpr std::string_view field = R"(text/calendar;component="vtimezone";COMPONENT=vevent;q=0.7, text/calendar;charset=csUTF8;component=vevent;Component=vtimezone;q=0.3, text/calendar;charset=US-ASCII;q=0.5)";

    ruvia::http_accept_match implicit_utf8;
    implicit_utf8.update_media_type(field, "Text/Calendar;component=VEVENT;COMPONENT=VTIMEZONE");
    EXPECT_EQ(implicit_utf8.quality(), 300);

    ruvia::http_accept_match explicit_ascii;
    explicit_ascii.update_media_type(field, "text/calendar;component=VTIMEZONE;component=VEVENT;charset=US-ASCII");
    EXPECT_EQ(explicit_ascii.quality(), 700);

    ruvia::http_accept_match wildcard;
    wildcard.update_media_type("text/*;charset=UTF-8;q=0.3, text/*;q=0.7", "text/calendar");
    EXPECT_EQ(wildcard.quality(), 300);
}

TEST(Ruvia, http_accept_match_language_filters_at_whole_subtag_boundaries) {
    // RFC 4647 §3.3.1: basic filtering neither truncates the range nor
    // skips subtags in the tag. A region is not a prefix of a script.
    constexpr auto mode = ruvia::http_accept_token_match_mode::language_prefix;
    struct language_case final {
        std::string_view offered_;
        int quality_;
    };
    constexpr language_case cases[] = {
        {"de-DE", 800},
        {"de-DE-1996", 800},
        {"de", 0},
        {"de-Deva", 0},
        {"de-Latn-DE", 0},
        {"es-419", 600},
        {"es-ES", 0},
    };
    for (const auto& item : cases) {
        SCOPED_TRACE(item.offered_);
        ruvia::http_accept_match match;
        match.update_token("dE-dE;q=0.8, ES-419;q=0.6", item.offered_, mode);
        EXPECT_EQ(match.quality(), item.quality_);
    }
}

TEST(Ruvia, http_accept_match_language_uses_longest_matching_range) {
    // Longest match and highest weight at equal specificity are Ruvia's
    // selection policy, not requirements of basic filtering.
    constexpr auto mode = ruvia::http_accept_token_match_mode::language_prefix;
    struct language_case final {
        std::string_view field_;
        int quality_;
    };
    constexpr language_case cases[] = {
        {"zh;q=1, zh-Hant;q=0", 0},
        {"zh-Hant;q=0, zh;q=1", 0},
        {"zh;q=1, zh-Hant;q=0.6", 600},
        {"zh-Hant;q=0.6, zh;q=1", 600},
        {"zh;q=0, ZH-hant;q=0.6", 600},
        {"*;q=1, zh-Hant;q=0", 0},
        {"zh-Hant;q=0.3, zh-Hant;q=0.8", 800},
        {"zh-Hant;q=0.8, zh-Hant;q=0.3", 800},
        {"zh-Hant;q=1, zh-Hant-TW;q=0", 0},
        {"zh-Hant;q=0, zh-Hant-TW;q=0.4", 400},
    };
    for (const auto& item : cases) {
        ruvia::http_accept_match match;
        match.update_token(item.field_, "zh-Hant-TW", mode);
        EXPECT_EQ(match.quality(), item.quality_);
        EXPECT_EQ(match.matched(), item.quality_ > 0);
    }
}

TEST(Ruvia, http_accept_match_language_keeps_locale_extension_subtags) {
    // Basic filtering compares extension subtags too. Ruvia gives the
    // longer matching range precedence even though its weight is lower.
    constexpr auto mode = ruvia::http_accept_token_match_mode::language_prefix;
    constexpr std::string_view field = "zh-Hant;q=0.9, zh-Hant-TW-u-ca-roc; q=0.075";

    ruvia::http_accept_match roc_calendar;
    roc_calendar.update_token(field, "zh-Hant-TW-u-ca-roc-nu-hanidec", mode);
    EXPECT_EQ(roc_calendar.quality(), 75);

    ruvia::http_accept_match gregorian_calendar;
    gregorian_calendar.update_token(field, "zh-Hant-TW-u-ca-gregory-nu-hanidec", mode);
    EXPECT_EQ(gregorian_calendar.quality(), 900);
}

TEST(Ruvia, http_accept_match_language_combines_wire_field_lines) {
    // RFC 9110 §§5.2–5.3 and §12.5.4: this list field can be sent on
    // separate lines or joined with commas. Under Ruvia's policy, q=0
    // overrides a less specific match but not a more specific one.
    constexpr std::string_view requests[] = {
        "GET / HTTP/1.1\r\nHost: example.test\r\n"
        "Accept-Language: *;q=0.3, de-DE;q=0, fr-CA;q=0.4, da, EN-gb;q=0.8, sr-Latn;q=0.9\r\n"
        "accept-language: de;q=0.7, fr;q=0, en;q=0.7, SR-latn;q=0.2\r\n\r\n",
        "GET / HTTP/1.1\r\nHost: example.test\r\n"
        "accept-language: de;q=0.7, fr;q=0, en;q=0.7, SR-latn;q=0.2\r\n"
        "Accept-Language: *;q=0.3, de-DE;q=0, fr-CA;q=0.4, da, EN-gb;q=0.8, sr-Latn;q=0.9\r\n\r\n",
        "GET / HTTP/1.1\r\nHost: example.test\r\n"
        "Accept-Language: *;q=0.3, de-DE;q=0, fr-CA;q=0.4, da, EN-gb;q=0.8, sr-Latn;q=0.9, "
        "de;q=0.7, fr;q=0, en;q=0.7, SR-latn;q=0.2\r\n\r\n",
    };
    struct language_case final {
        std::string_view offered_;
        int quality_;
    };
    constexpr language_case cases[] = {
        {"de-DE-1996", 0},
        {"de-Latn-DE", 700},
        {"fr-FR", 0},
        {"fr-CA", 400},
        {"it-IT", 300},
        {"da-DK", 1000},
        {"en-GB", 800},
        {"en-US", 700},
        {"enm", 300},  // Middle English is a separate primary language tag.
        {"sr-Latn-RS", 900},
        {"sr-Cyrl-RS", 300},
    };
    for (const auto wire : requests) {
        SCOPED_TRACE(wire);
        const auto request = parse_http1_request_message(wire);
        ASSERT_TRUE(request.complete());
        for (const auto& item : cases) {
            SCOPED_TRACE(item.offered_);
            ruvia::http_accept_match match;
            for (const auto& header : request.state_.request().headers()) {
                if (ruvia::http_ascii_equals_ignore_case(header.name(), "Accept-Language")) {
                    match.update_token(header.value(), item.offered_, ruvia::http_accept_token_match_mode::language_prefix);
                }
            }
            EXPECT_EQ(match.quality(), item.quality_);
            EXPECT_EQ(match.matched(), item.quality_ > 0);
        }
    }
}

TEST(Ruvia, http_accept_match_exact_mode_does_not_use_language_prefixes) {
    ruvia::http_accept_match exact;
    exact.update_token("de-DE;q=1", "de-DE-1996", ruvia::http_accept_token_match_mode::exact);
    EXPECT_TRUE(!exact.matched());
    exact.update_token("*;q=0.8", "de-DE-1996", ruvia::http_accept_token_match_mode::exact);
    EXPECT_EQ(exact.quality(), 800);
    exact.update_token("DE-de-1996;q=0.2", "de-DE-1996", ruvia::http_accept_token_match_mode::exact);
    EXPECT_EQ(exact.quality(), 200);
}

TEST(Ruvia, http_accept_match_token_fields_allow_only_an_optional_weight) {
    struct token_weight_case final {
        std::string_view field_;
        int quality_;
    };
    constexpr token_weight_case cases[] = {
        {"en", 1000},
        {"EN \t; \tQ=0.5", 500},
        {"en;q=0", 0},
        {"en;q=0.999", 999},
        {"en;level=1", 0},
        {"en;q=0.5;level=1", 0},
        {"en;level=1;q=0.5", 0},
        {"en;q=\"0.5\"", 0},
        {"en;q=0.8;q=0.6", 0},
        {"en;q =1", 0},
        {"en;q= 1", 0},
        {"en;q=0.1234", 0},
        {"*;level=1", 0},
        {"*;q=0.5;level=1", 0},
        {"en;", 0},
        {"en;;q=0.5", 0},
        {"en;q=0.5;", 0},
        {"*;;", 0},
        {"*;q=0.4", 400},
    };
    for (const auto mode : {ruvia::http_accept_token_match_mode::exact, ruvia::http_accept_token_match_mode::language_prefix}) {
        const auto offered = mode == ruvia::http_accept_token_match_mode::exact ? "en" : "en-US";
        for (const auto& item : cases) {
            ruvia::http_accept_match match;
            match.update_token(item.field_, offered, mode);
            EXPECT_EQ(match.quality(), item.quality_);
            EXPECT_EQ(match.matched(), item.quality_ > 0);
        }
    }
}

TEST(Ruvia, http_accept_match_token_weights_accumulate_across_field_lines) {
    for (const auto mode : {ruvia::http_accept_token_match_mode::exact, ruvia::http_accept_token_match_mode::language_prefix}) {
        const auto offered = mode == ruvia::http_accept_token_match_mode::exact ? "en" : "en-US";
        for (const bool invalid_first : {false, true}) {
            ruvia::http_accept_match match;
            match.update_token(invalid_first ? "en;level=1" : "en;q=0.6", offered, mode);
            match.update_token(invalid_first ? "en;q=0.6" : "en;level=1", offered, mode);
            EXPECT_TRUE(match.matched());
            EXPECT_EQ(match.quality(), 600);
        }
    }
}

TEST(Ruvia, http_accept_match_charset_uses_registered_aliases_before_wildcard) {
    constexpr auto mode = ruvia::http_accept_token_match_mode::charset;
    ruvia::http_accept_match latin1;
    latin1.update_token("*;q=1", "ISO-8859-1", mode);
    latin1.update_token("LaTiN1;q=0.", "ISO-8859-1", mode);
    EXPECT_EQ(latin1.quality(), 0);

    ruvia::http_accept_match alternate_alias;
    alternate_alias.update_token("cp819;Q=0.125", "latin1", mode);
    EXPECT_EQ(alternate_alias.quality(), 125);

    ruvia::http_accept_match utf8;
    utf8.update_token("UTF-8;q=1.", "csUTF8", mode);
    EXPECT_EQ(utf8.quality(), 1000);

    ruvia::http_accept_match distinct;
    distinct.update_token("latin1, *;q=0.001", "windows-1252", mode);
    EXPECT_EQ(distinct.quality(), 1);

    ruvia::http_accept_match custom;
    custom.update_token("x-example, *;q=0", "X-Example", mode);
    EXPECT_EQ(custom.quality(), 1000);

    // This IANA alias requires quoting in a media parameter, not a token.
    ruvia::http_accept_match parameter_only;
    parameter_only.update_token("ISO_8859-1:1987;q=0, *;q=0.6", "latin1", mode);
    EXPECT_EQ(parameter_only.quality(), 600);

    ruvia::http_accept_match generic_token;
    generic_token.update_token("latin1, *;q=0.1", "ISO-8859-1", ruvia::http_accept_token_match_mode::exact);
    EXPECT_EQ(generic_token.quality(), 100);
}

TEST(Ruvia, media_range_specificity_ordering) {
    // Full type/subtype overrides type/*, which overrides */*, even at lower q.
    constexpr std::string_view field = "*/*;q=0.9, text/*;q=0.7, text/html;q=0.2";
    ruvia::http_accept_match exact;
    exact.update_media_type(field, "text/html");
    EXPECT_EQ(exact.quality(), 200);
    ruvia::http_accept_match subtype_wildcard;
    subtype_wildcard.update_media_type(field, "text/plain");
    EXPECT_EQ(subtype_wildcard.quality(), 700);
    ruvia::http_accept_match wildcard;
    wildcard.update_media_type(field, "application/json");
    EXPECT_EQ(wildcard.quality(), 900);
}

TEST(Ruvia, http_accept_match_treats_structured_suffixes_as_part_of_the_subtype) {
    constexpr std::string_view offered = "Application/Vnd.Api+Json";
    ruvia::http_accept_match literal_suffix;
    literal_suffix.update_media_type("application/*+json", offered);
    EXPECT_FALSE(literal_suffix.matched());

    ruvia::http_accept_match generic_json;
    generic_json.update_media_type("application/json", offered);
    EXPECT_FALSE(generic_json.matched());

    ruvia::http_accept_match match;
    match.update_media_type("*/*;q=0.9, application/*;q=0.7", offered);
    EXPECT_EQ(match.quality(), 700);
    match.update_media_type("application/vnd.api+json;q=0.3", offered);
    EXPECT_EQ(match.quality(), 300);
}

TEST(Ruvia, http_accept_match_vendor_profile_exclusion_overrides_repeated_ranges) {
    constexpr std::string_view compatible = "application/vnd.api+json;q=0.6, application/*;q=0.8";
    constexpr std::string_view excluded = R"(APPLICATION/VND.API+JSON;PROFILE="https://example.org/profiles/Compact;a,b";q=0)";
    constexpr std::string_view repeated = "application/vnd.api+json;q=0.6";
    constexpr std::string_view compact = R"(application/vnd.api+json;profile="https://example.org/profiles/Compact;a,b")";
    constexpr std::string_view other = R"(application/vnd.api+json;profile="https://example.org/profiles/compact;a,b")";
    for (const bool exclusion_first : {false, true}) {
        for (const auto offered : {compact, other}) {
            SCOPED_TRACE(offered);
            SCOPED_TRACE(exclusion_first);
            ruvia::http_accept_match match;
            match.update_media_type(exclusion_first ? excluded : compatible, offered);
            match.update_media_type(repeated, offered);
            match.update_media_type(exclusion_first ? compatible : excluded, offered);
            EXPECT_EQ(match.quality(), offered == compact ? 0 : 600);
            EXPECT_EQ(match.matched(), offered == other);
        }
    }
}

TEST(Ruvia, http_accept_match_keeps_json_ld_profile_uris_distinct) {
    // An escaped slash can belong to a path segment and does not identify
    // the same profile as a slash separating two segments (RFC 3986 §2.2).
    const auto parsed = parse_http1_request_message(
        "GET / HTTP/1.1\r\nHost: example.test\r\n"
        "Accept: application/ld+json;profile=\"https://example.test/profiles/report%2Fsummary\";q=0.4, "
        "application/ld+json;profile=\"https://example.test/profiles/report/summary\";q=0.7\r\n"
        "accept: application/ld+json;q=0.9\r\n\r\n");
    ASSERT_TRUE(parsed.complete());

    struct media_case final {
        std::string_view offered_;
        int quality_;
    };
    constexpr media_case cases[] = {
        {R"(application/ld+json;profile="https://example.test/profiles/report%2Fsummary")", 400},
        {R"(application/ld+json;profile="https://example.test/profiles/report/summary")", 700},
        {"application/ld+json", 900},
    };
    for (const auto& item : cases) {
        SCOPED_TRACE(item.offered_);
        ruvia::http_accept_match match;
        for (const auto& header : parsed.state_.request().headers()) {
            if (ruvia::http_ascii_equals_ignore_case(header.name(), "Accept")) {
                match.update_media_type(header.value(), item.offered_);
            }
        }
        EXPECT_EQ(match.quality(), item.quality_);
    }
}

TEST(Ruvia, http_accept_match_related_type_compares_the_full_vendor_subtype_without_case) {
    constexpr std::string_view field = R"(multipart/related;TYPE="APPLICATION/VND.API+JSON";q=0.4, multipart/related;type="application/json";q=0.9, multipart/*;q=0.8)";
    ruvia::http_accept_match vendor;
    vendor.update_media_type(field, R"(multipart/related;boundary=Parts;type="application/vnd.api+json")");
    EXPECT_EQ(vendor.quality(), 400);

    ruvia::http_accept_match another_vendor;
    another_vendor.update_media_type(field, R"(multipart/related;type="application/vnd.example+json";boundary=Parts)");
    EXPECT_EQ(another_vendor.quality(), 800);
}

TEST(Ruvia, http_accept_match_uses_dynamic_multipart_boundary_across_wire_fields) {
    const auto parsed = parse_http1_request_message(
        "GET / HTTP/1.1\r\nHost: example.test\r\n"
        "Accept: multipart/mixed;q=0.7\r\n"
        "accept: multipart/mixed;boundary=\"Report,2026:Part\";q=0\r\n\r\n");
    ASSERT_TRUE(parsed.complete());
    for (const bool exact_boundary : {true, false}) {
        std::string offered = "multipart/mixed;boundary=\"Report,";
        offered.append(exact_boundary ? R"(2026\:Part")" : R"(2026\:part")");
        SCOPED_TRACE(offered);
        ruvia::http_accept_match match;
        for (const auto& header : parsed.state_.request().headers()) {
            if (ruvia::http_ascii_equals_ignore_case(header.name(), "Accept")) {
                match.update_media_type(header.value(), offered);
            }
        }
        EXPECT_EQ(match.quality(), exact_boundary ? 0 : 700);
    }
}

TEST(Ruvia, http_accept_match_media_parameters_decide_specificity_across_fields) {
    constexpr std::string_view offered = "text/plain;charset=utf-8;format=flowed";
    constexpr std::string_view less_specific = "text/plain;format=flowed;q=0.8";
    constexpr std::string_view more_specific = "text/plain;CHARSET=\"UTF-8\";format=flowed;q=0.2";
    for (const bool specific_first : {false, true}) {
        ruvia::http_accept_match match;
        match.update_media_type(specific_first ? more_specific : less_specific, offered);
        match.update_media_type(specific_first ? less_specific : more_specific, offered);
        EXPECT_EQ(match.quality(), 200);
    }
    ruvia::http_accept_match joined;
    joined.update_media_type("text/plain;format=flowed;q=0.8, text/plain;CHARSET=\"UTF-8\";format=flowed;q=0.2", offered);
    EXPECT_EQ(joined.quality(), 200);

    // q is a weight, not an additional matching media parameter.
    for (const bool weighted_first : {false, true}) {
        ruvia::http_accept_match match;
        match.update_media_type(weighted_first ? "text/plain;q=0.9" : "text/plain", offered);
        match.update_media_type(weighted_first ? "text/plain" : "text/plain;q=0.9", offered);
        EXPECT_EQ(match.quality(), 1000);
    }
}

TEST(Ruvia, http_accept_match_keeps_parameters_on_both_sides_of_weight_across_wire_fields) {
    // RFC 9110 §12.5.1 uses the most specific matching range. Senders
    // SHOULD put q last, but recipients SHOULD recognize it in any position.
    constexpr std::string_view requests[] = {
        "GET / HTTP/1.1\r\nHost: example.test\r\n"
        "Accept: text/plain;q=0.9, text/plain;format=flowed;q=0.4\r\n"
        "accept: text/plain;format=flowed;q=0.2;delsp=yes, text/plain;q=0.6;charset=utf-8\r\n\r\n",
        "GET / HTTP/1.1\r\nHost: example.test\r\n"
        "accept: text/plain;format=flowed;q=0.2;delsp=yes, text/plain;q=0.6;charset=utf-8\r\n"
        "Accept: text/plain;q=0.9, text/plain;format=flowed;q=0.4\r\n\r\n",
        "GET / HTTP/1.1\r\nHost: example.test\r\n"
        "Accept: text/plain;q=0.9, text/plain;format=flowed;q=0.4, "
        "text/plain;format=flowed;q=0.2;delsp=yes, text/plain;q=0.6;charset=utf-8\r\n\r\n",
    };
    struct media_case final {
        std::string_view offered_;
        int quality_;
    };
    constexpr media_case cases[] = {
        {"text/plain;charset=utf-8;format=flowed;delsp=yes", 200},
        {"text/plain;charset=us-ascii;format=flowed;delsp=no", 400},
        // Ruvia breaks equal-specificity ties by higher q; RFC 9110 does not
        // require a particular winner between the format and charset ranges.
        {"text/plain;charset=utf-8;format=flowed;delsp=no", 600},
        {"text/plain;charset=utf-8;format=fixed", 600},
        {"text/plain;charset=us-ascii;format=fixed", 900},
    };
    for (const auto wire : requests) {
        SCOPED_TRACE(wire);
        const auto parsed = parse_http1_request_message(wire);
        ASSERT_TRUE(parsed.complete());
        for (const auto& item : cases) {
            SCOPED_TRACE(item.offered_);
            ruvia::http_accept_match match;
            for (const auto& header : parsed.state_.request().headers()) {
                if (ruvia::http_ascii_equals_ignore_case(header.name(), "Accept")) {
                    match.update_media_type(header.value(), item.offered_);
                }
            }
            EXPECT_EQ(match.quality(), item.quality_);
        }
    }
}

TEST(Ruvia, http_accept_match_media_invalid_parameter_suffix_preserves_the_best_match) {
    constexpr std::string_view offered = "text/plain;charset=utf-8;format=flowed";
    for (const std::string_view field : {"text/plain;format=flowed;FORMAT=flowed;q=1", "text/plain;format=flowed;charset=\"unterminated", "text/plain;format=flowed;charset;q=1", "text/plain;format=flowed;unknown=present;q=1"}) {
        ruvia::http_accept_match match;
        match.update_media_type("text/plain;q=0.5", offered);
        match.update_media_type(field, offered);
        EXPECT_EQ(match.quality(), 500);
    }
}

TEST(Ruvia, http_accept_match_media_parameter_lookup_handles_order_and_quoted_values) {
    constexpr std::string_view field = R"(text/plain;note="a;b=c";format="flowed";profile=aB;charset=utf-8;q=0.8)";
    for (const std::string_view offered : {R"(text/plain;FORMAT=flowed;note="a;b=c";profile="\a\B";CHARSET="UTF-8")", R"(text/plain;CHARSET="UTF-8";profile="\a\B";note="a;b=c";FORMAT=flowed)", R"(text/plain;profile=aB;note="a;b=c";charset=utf-8;format="flowed")"}) {
        ruvia::http_accept_match match;
        match.update_media_type(field, offered);
        EXPECT_EQ(match.quality(), 800);
    }
}

TEST(Ruvia, http_accept_match_distinguishes_parameter_prefixes_and_empty_values) {
    constexpr std::string_view offered = R"(application/example;type="";typed="a=b")";
    ruvia::http_accept_match match;
    match.update_media_type(R"(application/example;TYPED="a=b";TYPE="";q=0.3, application/example;type="a=b";q=0.9)", offered);
    EXPECT_EQ(match.quality(), 300);
    EXPECT_FALSE(ruvia::is_valid_http_content_type_field_value(R"(application/example;type="";typed="a=b";Type=other)"));
}

TEST(Ruvia, http_accept_match_plain_text_parameters_ignore_value_case) {
    struct media_case final {
        std::string_view field_;
        std::string_view offered_;
        int quality_;
    };
    constexpr media_case cases[] = {
        {"text/plain;format=Flowed;q=0.7", "text/plain;format=flowed", 700},
        {"text/plain;format=fixed;q=0.4", "TEXT/PLAIN;FORMAT=FIXED", 400},
        {"text/plain;delsp=Yes;q=0.6", "text/plain;format=flowed;delsp=yes", 600},
        {R"(text/plain;format="\F\L\O\W\E\D";delsp="\N\O";q=0.5)", "text/plain;format=flowed;delsp=no", 500},
        {"text/plain;format=flowed;delsp=yes;q=0.3", R"(text/plain;format="\F\L\O\W\E\D";DELSP="\Y\E\S")", 300},
    };
    for (const auto& item : cases) {
        SCOPED_TRACE(item.field_);
        ruvia::http_accept_match match;
        match.update_media_type(item.field_, item.offered_);
        EXPECT_EQ(match.quality(), item.quality_);
    }
}

TEST(Ruvia, http_accept_match_plain_text_uses_media_type_defaults) {
    struct media_case final {
        std::string_view field_;
        std::string_view offered_;
        int quality_;
    };
    constexpr media_case cases[] = {
        {"text/plain;format=fixed;q=0.5", "text/plain", 500},
        {"text/plain;format=fixed", "text/plain;format=unrecognized", 1000},
        {"text/plain;format=flowed", "text/plain", 0},
        {"text/plain;format=flowed;DelSp=No", "text/plain;format=flowed", 1000},
        {"text/plain;delsp=no", "text/plain;format=flowed;delsp=unrecognized", 1000},
        {"text/plain;delsp=no", "text/plain;format=flowed;delsp=yes", 0},
        {"text/plain;delsp=yes", "text/plain;format=fixed;delsp=yes", 0},
        {"text/*;charset=\"ANSI_X3.4-1968\";q=0.7", "TEXT/PLAIN", 700},
        {"text/plain;charset=us-ascii", "text/plain;charset=utf-8", 0},
        {"text/*;charset=us-ascii", "text/example", 0},
        {"*/*;format=fixed", "text/example", 0},
        {"*/*;q=1, text/plain;format=fixed;charset=us-ascii;q=0", "text/plain", 0},
    };
    for (const auto& item : cases) {
        SCOPED_TRACE(item.field_);
        SCOPED_TRACE(item.offered_);
        ruvia::http_accept_match match;
        match.update_media_type(item.field_, item.offered_);
        EXPECT_EQ(match.quality(), item.quality_);
    }
}

TEST(Ruvia, http_accept_match_plain_text_parameter_exclusions_survive_field_order) {
    constexpr std::string_view offered = "text/plain;format=flowed;delsp=yes";
    constexpr std::string_view general = "*/*;q=0.8";
    for (const std::string_view excluded : {"text/plain;format=FLOWED;q=0", "text/*;delsp=YES;q=0", "*/*;format=FLOWED;delsp=YES;q=0"}) {
        SCOPED_TRACE(excluded);
        for (const bool exclusion_first : {false, true}) {
            ruvia::http_accept_match match;
            match.update_media_type(exclusion_first ? excluded : general, offered);
            match.update_media_type(exclusion_first ? general : excluded, offered);
            EXPECT_EQ(match.quality(), 0);
            EXPECT_FALSE(match.matched());
        }
        ruvia::http_accept_match joined;
        joined.update_media_type(std::string(general) + ", " + std::string(excluded), offered);
        EXPECT_FALSE(joined.matched());
    }
}

TEST(Ruvia, http_accept_match_preserves_other_parameter_value_case) {
    struct media_case final {
        std::string_view field_;
        std::string_view offered_;
    };
    constexpr media_case cases[] = {
        {"application/plain;format=Flowed", "application/plain;format=flowed"},
        {"text/example;format=Flowed", "text/example;format=flowed"},
        {"application/plain;delsp=Yes", "application/plain;delsp=yes"},
        {"text/example;delsp=Yes", "text/example;delsp=yes"},
        {"text/plain;profile=Example", "text/plain;profile=example"},
    };
    for (const auto& item : cases) {
        SCOPED_TRACE(item.field_);
        ruvia::http_accept_match match;
        match.update_media_type(item.field_, item.offered_);
        EXPECT_FALSE(match.matched());
    }
}

TEST(Ruvia, accepts_media_type_requires_a_valid_complete_offered_value) {
    constexpr std::string_view field = "text/plain;charset=utf-8;q=1";
    for (const std::string_view offered : {"text/plain;charset=utf-8;profile", "text/plain;charset=utf-8;profile=", "text/plain;charset=utf-8;profile=\"unterminated", "text/plain;charset=utf-8;CHARSET=utf-8", "text/plain;charset=utf-8;CHARSET=latin1", "text/plain;charset=utf-8;profile =example"}) {
        ruvia::http_accept_match match;
        match.update_media_type(field, offered);
        EXPECT_TRUE(!match.matched());
        EXPECT_EQ(match.quality(), 0);
    }
}

TEST(Ruvia, http_accept_match_media_empty_parameter_slots_preserve_quality) {
    struct media_case final {
        std::string_view field_;
        int quality_;
    };
    constexpr media_case cases[] = {
        {"", 0},
        {", ,", 0},
        {"text/plain;", 1000},
        {"text/plain; \t; charset=utf-8;;", 1000},
        {"text/plain;;q=0.6; ;", 600},
        {"text/plain;;q=0;;", 0},
        {"text/*;;q=0.4;", 400},
        {"*/*;;q=0.3;", 300},
        {"text/plain;;q=;", 0},
        {"text/plain;;q=\"0.6\";", 0},
        {"text/plain;;q=0.6;;Q=0.8;", 0},
        {"text/plain;;q=0.1234;", 0},
        {"text/plain;;charset=;q=1;", 0},
        {"text/plain;;charset =utf-8;q=1;", 0},
        {"text/plain;;charset= utf-8;q=1;", 0},
        {"text/plain;;charset=latin1;q=1;", 0},
    };
    for (const std::string_view offered : {"text/plain;charset=utf-8", "text/plain;;charset=utf-8; ;"}) {
        for (const auto& item : cases) {
            ruvia::http_accept_match match;
            match.update_media_type(item.field_, offered);
            EXPECT_EQ(match.quality(), item.quality_);
            EXPECT_EQ(match.matched(), item.quality_ > 0);
        }
    }
}

TEST(Ruvia, http_accept_match_media_empty_slots_preserve_specificity_across_fields) {
    constexpr std::string_view general = "text/plain;;q=0.8;";
    constexpr std::string_view specific = "text/plain; ;charset=utf-8;;q=0;";
    for (const bool specific_first : {false, true}) {
        ruvia::http_accept_match excluded;
        excluded.update_media_type(specific_first ? specific : general, "text/plain;;charset=utf-8;");
        excluded.update_media_type(specific_first ? general : specific, "text/plain;;charset=utf-8;");
        EXPECT_TRUE(!excluded.matched());

        ruvia::http_accept_match other_charset;
        other_charset.update_media_type(specific_first ? specific : general, "text/plain;;charset=latin1;");
        other_charset.update_media_type(specific_first ? general : specific, "text/plain;;charset=latin1;");
        EXPECT_EQ(other_charset.quality(), 800);
    }
    for (const bool higher_first : {false, true}) {
        ruvia::http_accept_match repeated;
        repeated.update_media_type(higher_first ? "text/plain;;q=0.8;" : "text/plain;q=0.2", "text/plain;");
        repeated.update_media_type(higher_first ? "text/plain;q=0.2" : "text/plain;;q=0.8;", "text/plain;");
        EXPECT_EQ(repeated.quality(), 800);
    }
}

TEST(Ruvia, http_accept_match_keeps_quality_and_parameter_validation_consistent) {
    constexpr std::string_view offered = R"(text/plain;profile="a;b=c";charset=UTF-8)";
    struct media_case final {
        std::string_view field_;
        int quality_;
    };
    constexpr media_case cases[] = {
        {R"(text/plain;q=0.2;profile="a;b=c";charset=utf-8)", 200},
        {R"(text/plain;charset="utf-8";profile="a;b=c";q=0.3)", 300},
        {R"(text/plain;profile="a;b=c";q=0)", 0},
        {R"(text/plain;q=invalid;profile="a;b=c")", 0},
        {R"(text/plain;profile="a;b=c";q="0.5")", 0},
        {R"(text/plain;q=;profile="a;b=c")", 800},
        {R"(text/plain;q=0.5;Q=0.4;profile="a;b=c")", 800},
        {R"(text/plain;profile="a;b=c"suffix;q=0.5)", 800},
        {R"(text/plain;profile=a/b;q=0.5)", 800},
        {R"(text/plain;profile="a;b=c";charset =utf-8;q=0.5)", 800},
        {R"(text/plain;profile="a;b=c";charset= utf-8;q=0.5)", 800},
    };
    for (const auto& item : cases) {
        for (const bool specific_first : {false, true}) {
            ruvia::http_accept_match match;
            match.update_media_type(specific_first ? item.field_ : "text/*;q=0.8", offered);
            match.update_media_type(specific_first ? "text/*;q=0.8" : item.field_, offered);
            EXPECT_EQ(match.quality(), item.quality_);
        }
    }
}

namespace {

using ruvia::http_byte_range_set;
using ruvia::resolve_http_byte_range_set;

[[nodiscard]] bool is_ignored_range(std::string_view value, std::uint64_t representation_length) {
    return resolve_http_byte_range_set(value, representation_length).ignored();
}

[[nodiscard]] bool is_unsatisfiable_range(std::string_view value, std::uint64_t representation_length) {
    return resolve_http_byte_range_set(value, representation_length).unsatisfiable();
}

}  // namespace

TEST(Ruvia, byte_range_set_discriminates_outcomes) {
    const auto resolved = resolve_http_byte_range_set("bytes=10-19", 100);
    EXPECT_TRUE(!resolved.ignored());
    EXPECT_TRUE(!resolved.unsatisfiable());
    EXPECT_EQ(resolved.size(), std::size_t{1});
    if (resolved.size() == 1) {
        const auto range = resolved[0];
        EXPECT_EQ(range.offset_, std::uint64_t{10});
        EXPECT_EQ(range.length_, std::uint64_t{10});
    }

    const auto ignored = resolve_http_byte_range_set("items=10-19", 100);
    EXPECT_TRUE(ignored.ignored());
    EXPECT_EQ(ignored.size(), std::size_t{0});

    const auto unsatisfiable = resolve_http_byte_range_set("bytes=100-", 100);
    EXPECT_TRUE(!unsatisfiable.ignored());
    EXPECT_TRUE(unsatisfiable.unsatisfiable());
    EXPECT_EQ(unsatisfiable.size(), std::size_t{0});
}

TEST(Ruvia, byte_range_set_ignores_invalid_and_unknown_values) {
    EXPECT_TRUE(is_ignored_range("items=0-99", 1000));
    EXPECT_TRUE(is_ignored_range("0-99", 1000));
    EXPECT_TRUE(is_ignored_range("bytes=500-100", 1000));
    EXPECT_TRUE(is_ignored_range("bytes=abc", 1000));
    EXPECT_TRUE(is_ignored_range("bytes=x-9", 1000));
    EXPECT_TRUE(is_ignored_range("bytes=0-x", 1000));
    EXPECT_TRUE(is_ignored_range("bytes=-x", 1000));
    EXPECT_TRUE(is_ignored_range("bytes=-", 1000));
    EXPECT_TRUE(is_ignored_range("bytes=0--1", 1000));
    EXPECT_TRUE(is_ignored_range("bytes=0 -1", 1000));
    EXPECT_TRUE(is_ignored_range("bytes=0- 1", 1000));
    EXPECT_TRUE(is_ignored_range("bytes=0-1 \t 2-3", 1000));
    EXPECT_TRUE(is_ignored_range("bytes=", 1000));
}

TEST(Ruvia, byte_range_set_allows_ows_after_equals) {
    const auto spaced = resolve_http_byte_range_set("bytes= \t10-19", 100);
    EXPECT_EQ(spaced.size(), std::size_t{1});
    if (spaced.size() == 1) {
        EXPECT_EQ(spaced[0].offset_, std::uint64_t{10});
        EXPECT_EQ(spaced[0].length_, std::uint64_t{10});
    }
}

TEST(Ruvia, byte_range_set_trims_field_value_ows) {
    const auto trailing = resolve_http_byte_range_set("bytes=10-19 \t", 100);
    const auto wrapped = resolve_http_byte_range_set(" \tbytes=20-29\t ", 100);
    EXPECT_EQ(trailing.size(), std::size_t{1});
    EXPECT_EQ(wrapped.size(), std::size_t{1});
    if (trailing.size() == 1) {
        EXPECT_EQ(trailing[0].offset_, std::uint64_t{10});
        EXPECT_EQ(trailing[0].length_, std::uint64_t{10});
    }
    if (wrapped.size() == 1) {
        EXPECT_EQ(wrapped[0].offset_, std::uint64_t{20});
        EXPECT_EQ(wrapped[0].length_, std::uint64_t{10});
    }
}

TEST(Ruvia, byte_range_set_huge_decimal_numerals_preserve_semantics) {
    const auto huge_start = resolve_http_byte_range_set("bytes=184467440737095516160-", 1000);
    EXPECT_TRUE(huge_start.unsatisfiable());

    const auto huge_end = resolve_http_byte_range_set("bytes=0-184467440737095516160", 1000);
    EXPECT_EQ(huge_end.size(), std::size_t{1});
    if (huge_end.size() == 1) {
        EXPECT_EQ(huge_end[0].offset_, std::uint64_t{0});
        EXPECT_EQ(huge_end[0].length_, std::uint64_t{1000});
    }

    const auto huge_suffix = resolve_http_byte_range_set("bytes=-184467440737095516160", 1000);
    EXPECT_EQ(huge_suffix.size(), std::size_t{1});
    if (huge_suffix.size() == 1) {
        EXPECT_EQ(huge_suffix[0].offset_, std::uint64_t{0});
        EXPECT_EQ(huge_suffix[0].length_, std::uint64_t{1000});
    }

    EXPECT_TRUE(is_ignored_range("bytes=184467440737095516160x-", 1000));
    EXPECT_TRUE(is_ignored_range("bytes=184467440737095516160-184467440737095516159", 1000));
    EXPECT_TRUE(is_ignored_range("bytes=184467440737095516160-00018446744073709551616", 1000));
    EXPECT_TRUE(is_unsatisfiable_range("bytes=00018446744073709551616-18446744073709551617", 1000));
    EXPECT_TRUE(is_ignored_range("bytes=18446744073709551616-18446744073709551615", 1000));
    EXPECT_TRUE(is_unsatisfiable_range("bytes=18446744073709551615-18446744073709551616", 1000));
}

TEST(Ruvia, byte_range_set_preserves_disjoint_order_and_coalesces_touching_ranges) {
    const auto ranges = resolve_http_byte_range_set("bytes=50-59,0-9,20-29,90-", 100);
    EXPECT_EQ(ranges.size(), std::size_t{4});
    if (ranges.size() == 4) {
        EXPECT_EQ(ranges[0].offset_, std::uint64_t{50});
        EXPECT_EQ(ranges[1].offset_, std::uint64_t{0});
        EXPECT_EQ(ranges[2].offset_, std::uint64_t{20});
        EXPECT_EQ(ranges[3].offset_, std::uint64_t{90});
    }
    // A coalesced part takes the place of its earliest member, whatever order
    // its members were received in.
    const auto coalesced = resolve_http_byte_range_set("bytes=20-29,0-9,10-19,18-22,90-", 100);
    EXPECT_TRUE(!coalesced.ignored());
    EXPECT_TRUE(!coalesced.unsatisfiable());
    EXPECT_EQ(coalesced.size(), std::size_t{2});
    if (coalesced.size() == 2) {
        EXPECT_EQ(coalesced[0].offset_, std::uint64_t{0});
        EXPECT_EQ(coalesced[0].length_, std::uint64_t{30});
        EXPECT_EQ(coalesced[1].offset_, std::uint64_t{90});
        EXPECT_EQ(coalesced[1].length_, std::uint64_t{10});
    }
    const auto partial = resolve_http_byte_range_set("bytes=0-1,900-", 100);
    EXPECT_EQ(partial.size(), std::size_t{1});
    const auto none = resolve_http_byte_range_set("bytes=100-,200-", 100);
    EXPECT_TRUE(none.unsatisfiable());
}

TEST(Ruvia, byte_range_set_never_repeats_representation_bytes) {
    // Descending open-ended and suffix ranges each overlap every earlier one;
    // as separate parts they would multiply the response size.
    std::string open_ended = "bytes=";
    std::string suffixes = "bytes=";
    for (std::size_t index = 0; index < http_byte_range_set::capacity; ++index) {
        if (index != 0) {
            open_ended.push_back(',');
            suffixes.push_back(',');
        }
        open_ended.append(std::to_string(http_byte_range_set::capacity - 1 - index) + "-");
        suffixes.append(std::string("-") + std::to_string(1000 - index).c_str());
    }
    for (const auto& field : {open_ended, suffixes}) {
        const auto ranges = resolve_http_byte_range_set(field, 1000);
        EXPECT_EQ(ranges.size(), std::size_t{1});
        if (ranges.size() == 1) {
            EXPECT_EQ(ranges[0].offset_, std::uint64_t{0});
            EXPECT_EQ(ranges[0].length_, std::uint64_t{1000});
        }
    }

    // Ranges that only touch once a later range bridges them become one part.
    const auto bridged = resolve_http_byte_range_set("bytes=30-39,0-9,50-59,5-35", 100);
    EXPECT_EQ(bridged.size(), std::size_t{2});
    if (bridged.size() == 2) {
        EXPECT_EQ(bridged[0].offset_, std::uint64_t{0});
        EXPECT_EQ(bridged[0].length_, std::uint64_t{40});
        EXPECT_EQ(bridged[1].offset_, std::uint64_t{50});
        EXPECT_EQ(bridged[1].length_, std::uint64_t{10});
    }
}

TEST(Ruvia, byte_range_set_tolerates_bounded_empty_members) {
    const auto ranges = resolve_http_byte_range_set("bytes=,0-1,,2-3,", 100);
    EXPECT_EQ(ranges.size(), std::size_t{1});
    if (ranges.size() == 1) {
        EXPECT_EQ(ranges[0].offset_, std::uint64_t{0});
        EXPECT_EQ(ranges[0].length_, std::uint64_t{4});
    }
    EXPECT_TRUE(resolve_http_byte_range_set("bytes=,,", 100).ignored());
    EXPECT_EQ(resolve_http_byte_range_set("bytes=0-1,,3-4", 100).size(), std::size_t{2});
    EXPECT_TRUE(resolve_http_byte_range_set("bytes=0-1,,,,,,,,,,,,,,,,,,,,,,,,,,,,,,,,,,,,", 100).ignored());
}

TEST(Ruvia, byte_range_set_counts_only_received_empty_members) {
    const auto prefix = std::string("bytes=") + std::string(32, ',');
    for (const auto tail : {"100-", "100-199", "-0"}) {
        const auto ranges = resolve_http_byte_range_set(prefix + tail, 100);
        EXPECT_TRUE(!ranges.ignored());
        EXPECT_TRUE(ranges.unsatisfiable());
    }
    const auto satisfiable = resolve_http_byte_range_set(prefix + "0-1", 100);
    EXPECT_EQ(satisfiable.size(), std::size_t{1});
    if (satisfiable.size() == 1) {
        EXPECT_EQ(satisfiable[0].offset_, std::uint64_t{0});
        EXPECT_EQ(satisfiable[0].length_, std::uint64_t{2});
    }
    EXPECT_TRUE(resolve_http_byte_range_set(prefix + ",100-", 100).ignored());
    EXPECT_TRUE(resolve_http_byte_range_set(prefix + ",0-1", 100).ignored());
}

TEST(Ruvia, byte_range_set_ignores_malformed_and_over_limit_sets) {
    std::string ranges = "bytes=";
    for (std::size_t index = 0; index <= http_byte_range_set::capacity; ++index) {
        if (index != 0) {
            ranges.push_back(',');
        }
        ranges.append(std::to_string(index * 2));
        ranges.push_back('-');
        ranges.append(std::to_string(index * 2));
    }
    EXPECT_TRUE(resolve_http_byte_range_set(ranges, 100).ignored());
}

TEST(Ruvia, byte_range_set_empty_representation_validates_syntax_before_unsatisfiable) {
    EXPECT_TRUE(is_unsatisfiable_range("bytes=0-0", 0));
    EXPECT_TRUE(is_unsatisfiable_range("bytes=0-99", 0));
    EXPECT_TRUE(is_unsatisfiable_range("BYTES=0-", 0));

    EXPECT_TRUE(is_ignored_range("bytes=-5", 0));
    EXPECT_TRUE(is_ignored_range("bytes=-1", 0));
    EXPECT_TRUE(is_ignored_range("bytes=abc", 0));
    EXPECT_TRUE(is_ignored_range("bytes=5-2", 0));
    EXPECT_TRUE(is_ignored_range("bytes=", 0));
    EXPECT_TRUE(is_ignored_range("bytes=-", 0));
    EXPECT_TRUE(is_ignored_range("bytes=0-0, invalid", 0));

    for (const auto invalid : {std::numeric_limits<std::int64_t>::min(), std::int64_t{-1}}) {
        EXPECT_TRUE(ruvia::test::throws_on([&] {
            (void)resolve_http_byte_range_set("bytes=0-1", invalid);
        }));
    }
}

TEST(Ruvia, byte_range_set_rejects_out_of_range_index) {
    const auto resolved = resolve_http_byte_range_set("bytes=0-9", 100);
    EXPECT_EQ(resolved.size(), std::size_t{1});
    const auto throws_out_of_range = [](auto&& access) {
        try {
            (void)access();
        } catch (const std::out_of_range&) {
            return true;
        }
        return false;
    };
    EXPECT_TRUE(!throws_out_of_range([&] {
        return resolved[0];
    }));
    EXPECT_TRUE(throws_out_of_range([&] {
        return resolved[1];
    }));
    EXPECT_TRUE(throws_out_of_range([&] {
        return resolved[http_byte_range_set::capacity];
    }));
    const auto ignored = resolve_http_byte_range_set("items=0-9", 100);
    EXPECT_TRUE(throws_out_of_range([&] {
        return ignored[0];
    }));
}

TEST(Ruvia, parse_http_date_imf_fixdate_and_asctime) {
    // RFC 9110 example with both day-of-month widths allowed by asctime.
    for (const auto wire : {"Sun, 06 Nov 1994 08:49:37 GMT", "Sun Nov  6 08:49:37 1994", "Sun Nov 06 08:49:37 1994"}) {
        EXPECT_EQ(ruvia::parse_http_date(wire), std::time_t{784111777}) << wire;
    }
    EXPECT_TRUE(!ruvia::parse_http_date("not a date").has_value());
}

TEST(Ruvia, parse_http_date_rfc850_uses_a_rolling_century) {
    using namespace std::chrono;
    const auto now = std::time(nullptr);
    ASSERT_NE(now, std::time_t{-1});
    const sys_seconds current{seconds{now}};
    constexpr std::array<std::string_view, 7> weekdays{"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
    // Leave a margin on both sides for the two wall-clock reads. The
    // nearby candidates distinguish a full timestamp pivot from a year pivot.
    constexpr std::array<minutes, 4> offsets{-days{366}, -minutes{1}, minutes{1}, days{366}};
    for (const auto offset : offsets) {
        const auto reference = current + offset;
        const auto reference_day = floor<days>(reference);
        const year_month_day calendar{reference_day};
        const auto wire_date = calendar + years{50};
        const auto expected_date = calendar + years{offset > minutes{0} ? -50 : 50};
        if (!wire_date.ok() || !expected_date.ok()) {
            continue;
        }
        const auto day = sys_days{expected_date};
        const auto unix_seconds = (day + (reference - reference_day)).time_since_epoch().count();
        if (!std::in_range<std::time_t>(unix_seconds)) {
            continue;
        }
        const auto expected = static_cast<std::time_t>(unix_seconds);
        const auto canonical = format_date(expected);
        std::string wire(weekdays[weekday{day}.c_encoding()]);
        wire.append(", ").append(canonical, 5, 2).append("-").append(canonical, 8, 3).append("-").append(canonical, 14, 2).append(canonical, 16);
        EXPECT_FALSE(ruvia::parse_http_date(wire).has_value()) << wire;
        EXPECT_EQ(ruvia::parse_http_date(wire, now), expected) << wire;
    }
}

TEST(Ruvia, parse_http_date_rfc850_preserves_weekday_and_separator_boundaries) {
    constexpr std::time_t sunday{784111777};
    constexpr std::time_t wednesday{784370977};
    EXPECT_EQ(ruvia::parse_http_date(" \tSunday, 06-Nov-94 08:49:37 GMT\t ", sunday), sunday);
    EXPECT_EQ(ruvia::parse_http_date("Wednesday, 09-Nov-94 08:49:37 GMT", sunday), wednesday);

    for (const std::string_view wire : {"Sunday; 06-Nov-94 08:49:37 GMT", "Sunday,  06-Nov-94 08:49:37 GMT", ", 06-Nov-94 08:49:37 GMT"}) {
        EXPECT_EQ(ruvia::parse_http_date(wire, sunday), std::nullopt) << wire;
    }
}

TEST(Ruvia, obsolete_http_dates_keep_a_leap_second_before_midnight) {
    constexpr std::time_t midnight{1'483'228'800};
    for (const auto date : {"Saturday, 31-Dec-16 23:59:60 GMT", "Sat Dec 31 23:59:60 2016"}) {
        SCOPED_TRACE(date);
        EXPECT_EQ(ruvia::parse_http_date(date, midnight), midnight);
        EXPECT_TRUE(ruvia::http_date_not_modified(date, midnight - 1, midnight));
        EXPECT_FALSE(ruvia::http_date_not_modified(date, midnight, midnight));
        EXPECT_FALSE(ruvia::http_if_range_allows(date, {}, midnight, true, midnight));
    }
}

TEST(Ruvia, rfc3339_utc_parses_and_formats_subsecond_precisions) {
    using namespace std::chrono;
    const auto parsed_us = ruvia::parse_rfc3339_utc("2024-02-29T23:59:59.123456Z");
    ASSERT_TRUE(parsed_us.has_value());
    EXPECT_EQ(ruvia::format_rfc3339_utc(*parsed_us, ruvia::rfc3339_subsecond_precision::seconds), std::optional<std::string>("2024-02-29T23:59:59Z"));
    EXPECT_EQ(ruvia::format_rfc3339_utc(*parsed_us, ruvia::rfc3339_subsecond_precision::milliseconds), std::optional<std::string>("2024-02-29T23:59:59.123Z"));
    EXPECT_EQ(ruvia::format_rfc3339_utc(*parsed_us, ruvia::rfc3339_subsecond_precision::microseconds), std::optional<std::string>("2024-02-29T23:59:59.123456Z"));

    std::array<char, ruvia::rfc3339_utc_max_size> stack_buf{};
    EXPECT_EQ(ruvia::format_rfc3339_utc_to(*parsed_us, stack_buf, ruvia::rfc3339_subsecond_precision::microseconds), std::optional<std::string_view>("2024-02-29T23:59:59.123456Z"));

    // Explicit timezone offsets, lowercase 't'/'z', space separator and 1/3/9 fractional digits.
    const auto with_offset = ruvia::parse_rfc3339_utc("2024-03-01t07:59:59.123456789+08:00");
    ASSERT_TRUE(with_offset.has_value());
    EXPECT_EQ(*with_offset, *parsed_us);
    const auto long_fraction = ruvia::parse_rfc3339_utc("2024-03-01T07:59:59.123456789123+08:00");
    EXPECT_EQ(long_fraction, parsed_us);
    const auto neg_offset = ruvia::parse_rfc3339_utc("2024-02-29 18:29:59.12z");
    ASSERT_TRUE(neg_offset.has_value());
    EXPECT_EQ(ruvia::format_rfc3339_utc(*neg_offset, ruvia::rfc3339_subsecond_precision::microseconds), std::optional<std::string>("2024-02-29T18:29:59.120000Z"));
    const auto rollover = ruvia::parse_rfc3339_utc("2024-03-01T00:15:00-01:30");
    ASSERT_TRUE(rollover.has_value());
    EXPECT_EQ(ruvia::format_rfc3339_utc(*rollover), std::optional<std::string>("2024-03-01T01:45:00Z"));

    // Pre-1970 negative sys_time and 4-digit year endpoints 0000 / 9999.
    const auto pre_epoch = ruvia::parse_rfc3339_utc("1969-12-31T23:59:59.500000Z");
    ASSERT_TRUE(pre_epoch.has_value());
    EXPECT_EQ(pre_epoch->time_since_epoch().count(), -500000LL);
    EXPECT_EQ(ruvia::format_rfc3339_utc(*pre_epoch, ruvia::rfc3339_subsecond_precision::microseconds), std::optional<std::string>("1969-12-31T23:59:59.500000Z"));
    const auto pre_epoch_long_fraction = ruvia::parse_rfc3339_utc("1969-12-31T23:59:59.999999999999999999Z");
    EXPECT_EQ(pre_epoch_long_fraction, sys_time<microseconds>{microseconds{-1}});
    const auto year_zero = ruvia::parse_rfc3339_utc("0000-01-01T00:00:00Z");
    ASSERT_TRUE(year_zero.has_value());
    EXPECT_EQ(ruvia::format_rfc3339_utc(*year_zero), std::optional<std::string>("0000-01-01T00:00:00Z"));
    const auto year_max = ruvia::parse_rfc3339_utc("9999-12-31T23:59:59.999999Z");
    ASSERT_TRUE(year_max.has_value());
    EXPECT_EQ(ruvia::format_rfc3339_utc(*year_max, ruvia::rfc3339_subsecond_precision::microseconds), std::optional<std::string>("9999-12-31T23:59:59.999999Z"));

    // Out-of-range years and invalid precision enum fail closed.
    EXPECT_FALSE(ruvia::format_rfc3339_utc(*year_zero - microseconds{1}).has_value());
    EXPECT_FALSE(ruvia::format_rfc3339_utc(*year_max + microseconds{1}).has_value());
    EXPECT_FALSE(ruvia::format_rfc3339_utc((sys_seconds::min)()).has_value());
    EXPECT_FALSE(ruvia::format_rfc3339_utc((sys_seconds::max)()).has_value());
    EXPECT_FALSE(ruvia::format_rfc3339_utc_to((sys_seconds::min)(), stack_buf).has_value());
    EXPECT_FALSE(ruvia::format_rfc3339_utc_to((sys_seconds::max)(), stack_buf).has_value());
    EXPECT_FALSE(ruvia::format_rfc3339_utc((sys_days::min)()).has_value());
    EXPECT_FALSE(ruvia::format_rfc3339_utc((sys_days::max)()).has_value());
    EXPECT_FALSE(ruvia::format_rfc3339_utc(*parsed_us, static_cast<ruvia::rfc3339_subsecond_precision>(9)).has_value());

    for (const std::string_view bad : {
             "",
             "2024-02-29T23:59:59",
             "2023-02-29T00:00:00Z",
             "1900-02-29T00:00:00Z",
             "2024-13-01T00:00:00Z",
             "2024-01-32T00:00:00Z",
             "2024-01-01T24:00:00Z",
             "2024-01-01T00:60:00Z",
             "2024-01-01T00:00:60Z",
             "2024-01-01T00:00:00.Z",
             "2024-01-01T00:00:00.1234567890xZ",
             "2024-01-01T00:00:00+24:00",
             "2024-01-01T00:00:00+00:60",
             "2024-01-01T00:00:00Z ",
             " 2024-01-01T00:00:00Z",
         }) {
        EXPECT_FALSE(ruvia::parse_rfc3339_utc(bad).has_value()) << bad;
    }
}

TEST(Ruvia, rfc3339_utc_offsets_can_cross_the_four_digit_wire_year_boundary) {
    using namespace std::chrono;
    constexpr auto first = sys_days{year{0} / January / 1};
    constexpr auto end = sys_days{year{10000} / January / 1};

    const auto entering = ruvia::parse_rfc3339_utc("0000-01-01T00:00:00.9999999+00:01");
    ASSERT_EQ(entering, first - seconds{60} + microseconds{999999});
    EXPECT_FALSE(ruvia::format_rfc3339_utc(*entering));

    const auto exiting = ruvia::parse_rfc3339_utc("9999-12-31T23:59:59.9999999-00:01");
    ASSERT_EQ(exiting, end + seconds{60} - microseconds{1});
    EXPECT_FALSE(ruvia::format_rfc3339_utc(*exiting));

    const auto first_second = ruvia::parse_rfc3339_utc("0000-01-01T00:01:00+00:01");
    ASSERT_EQ(first_second, first);
    EXPECT_EQ(ruvia::format_rfc3339_utc(*first_second), "0000-01-01T00:00:00Z");

    const auto last_microsecond = ruvia::parse_rfc3339_utc("9999-12-31T23:58:59.9999999-00:01");
    ASSERT_EQ(last_microsecond, end - microseconds{1});
    EXPECT_EQ(ruvia::format_rfc3339_utc(*last_microsecond, ruvia::rfc3339_subsecond_precision::microseconds), "9999-12-31T23:59:59.999999Z");
}

TEST(Ruvia, rfc3339_utc_minute_offsets_preserve_fractions_across_calendar_rollovers) {
    using namespace std::chrono;
    struct date_case final {
        std::string_view wire_;
        sys_time<microseconds> instant_;
        std::string_view utc_;
    };
    constexpr date_case cases[]{
        // RFC 3339 §5.8 gives the Netherlands example with a minute offset.
        {"1937-01-01T12:00:27.87+00:20", sys_days{year{1937} / January / 1} + hours{11} + minutes{40} + seconds{27} + milliseconds{870}, "1937-01-01T11:40:27.870000Z"},
        {"2000-03-01T05:44:59.000001+05:45", sys_days{year{2000} / March / 1} - seconds{1} + microseconds{1}, "2000-02-29T23:59:59.000001Z"},
        {"2100-02-28T20:30:00.010-03:30", sys_days{year{2100} / March / 1} + milliseconds{10}, "2100-03-01T00:00:00.010000Z"},
    };
    for (const auto& [wire, instant, utc] : cases) {
        SCOPED_TRACE(wire);
        const auto parsed = ruvia::parse_rfc3339_utc(wire);
        ASSERT_EQ(parsed, instant);
        EXPECT_EQ(ruvia::format_rfc3339_utc(*parsed, ruvia::rfc3339_subsecond_precision::microseconds), utc);
    }
    EXPECT_FALSE(ruvia::parse_rfc3339_utc("2100-02-29T00:30:00+05:45"));
}

TEST(Ruvia, rfc3339_utc_zero_offsets_refer_to_the_same_instant) {
    using namespace std::chrono;
    constexpr auto instant = sys_days{year{1985} / April / 12} + hours{23} + minutes{20} + seconds{50} + milliseconds{500};
    // RFC 9557 §2 distinguishes reference-point metadata, not the UTC instant.
    for (const auto wire : {"1985-04-12T23:20:50.5Z", "1985-04-12T23:20:50.5+00:00", "1985-04-12T23:20:50.5-00:00"}) {
        EXPECT_EQ(ruvia::parse_rfc3339_utc(wire), instant) << wire;
    }
}

TEST(Ruvia, rfc3339_utc_reduces_precision_toward_earlier_time_across_the_epoch) {
    using namespace std::chrono;
    using ruvia::rfc3339_subsecond_precision;
    struct date_case final {
        std::string_view wire_;
        microseconds since_epoch_;
        std::string_view seconds_wire_;
        std::string_view milliseconds_wire_;
    };
    constexpr date_case cases[]{
        {"1970-01-01T05:44:59.9989999+05:45", microseconds{-1001}, "1969-12-31T23:59:59Z", "1969-12-31T23:59:59.998Z"},
        {"1969-12-31T20:30:00.0019999-03:30", microseconds{1999}, "1970-01-01T00:00:00Z", "1970-01-01T00:00:00.001Z"},
    };
    for (const auto& [wire, since_epoch, seconds_wire, milliseconds_wire] : cases) {
        SCOPED_TRACE(wire);
        const auto parsed = ruvia::parse_rfc3339_utc(wire);
        ASSERT_EQ(parsed, sys_time<microseconds>{since_epoch});
        EXPECT_EQ(ruvia::format_rfc3339_utc(*parsed, rfc3339_subsecond_precision::seconds), seconds_wire);
        EXPECT_EQ(ruvia::format_rfc3339_utc(*parsed, rfc3339_subsecond_precision::milliseconds), milliseconds_wire);
    }
}

static_assert(ruvia::civil_date_wire_size == 10);
static_assert(ruvia::try_parse_civil_date("2024-02-29") == std::chrono::year_month_day{std::chrono::year{2024}, std::chrono::month{2}, std::chrono::day{29}});
static_assert(!ruvia::try_parse_civil_date("2023-02-29").has_value());

TEST(Ruvia, civil_date_parses_exact_calendar_dates_and_rejects_invalid_days) {
    using namespace std::chrono;
    EXPECT_EQ(ruvia::try_parse_civil_date("0000-01-01"), (year_month_day{year{0}, month{1}, day{1}}));
    EXPECT_EQ(ruvia::try_parse_civil_date("9999-12-31"), (year_month_day{year{9999}, month{12}, day{31}}));
    for (const std::string_view invalid : {"", "2024-2-09", "2024/02/09", "2024-00-01", "2024-13-01", "2024-04-31", "2100-02-29", "2024-02-29 ", " 2024-02-29"}) {
        SCOPED_TRACE(invalid);
        EXPECT_FALSE(ruvia::try_parse_civil_date(invalid).has_value());
    }
}

TEST(Ruvia, protocol_error_preserves_static_code_and_copies_message) {
    const ruvia::http_protocol_error failure(ruvia::http_status::bad_request, ruvia::static_text{"invalid_request"}, std::string("invalid request"));
    EXPECT_EQ(failure.code(), "invalid_request");
    EXPECT_STREQ(failure.what(), "invalid request");
}

namespace {

template <typename req_type>
concept request_allows_rvalue_method = requires(const req_type req) { std::move(req).method(); };
template <typename req_type>
concept request_allows_rvalue_target = requires(const req_type req) { std::move(req).target(); };
template <typename req_type>
concept request_allows_rvalue_scheme = requires(const req_type req) { std::move(req).scheme(); };
template <typename req_type>
concept request_allows_rvalue_authority = requires(const req_type req) { std::move(req).authority(); };
template <typename req_type>
concept request_allows_rvalue_protocol = requires(const req_type req) { std::move(req).protocol(); };
template <typename req_type>
concept request_allows_rvalue_path = requires(const req_type req) { std::move(req).path(); };
template <typename req_type>
concept request_allows_rvalue_query_string = requires(const req_type req) { std::move(req).query_string(); };
template <typename req_type>
concept request_allows_rvalue_header = requires(const req_type req) { std::move(req).header("host"); };
template <typename req_type>
concept request_allows_rvalue_unique_header = requires(const req_type req) { std::move(req).unique_header("host"); };
template <typename req_type>
concept request_allows_rvalue_last_raw_query_value = requires(const req_type req) { std::move(req).last_raw_query_value("a"); };
template <typename req_type>
concept request_allows_rvalue_cookie = requires(const req_type req) { std::move(req).cookie("sid"); };

}  // namespace

TEST(Ruvia, request_rvalue_borrow_guards_and_trailers_zero_copy_transfer) {
    static_assert(!request_allows_rvalue_method<ruvia::http_request>);
    static_assert(!request_allows_rvalue_target<ruvia::http_request>);
    static_assert(!request_allows_rvalue_scheme<ruvia::http_request>);
    static_assert(!request_allows_rvalue_authority<ruvia::http_request>);
    static_assert(!request_allows_rvalue_protocol<ruvia::http_request>);
    static_assert(!request_allows_rvalue_path<ruvia::http_request>);
    static_assert(!request_allows_rvalue_query_string<ruvia::http_request>);
    static_assert(!request_allows_rvalue_header<ruvia::http_request>);
    static_assert(!request_allows_rvalue_unique_header<ruvia::http_request>);
    static_assert(!request_allows_rvalue_last_raw_query_value<ruvia::http_request>);
    static_assert(!request_allows_rvalue_cookie<ruvia::http_request>);

    ruvia::http1_chunked_body_decoder decoder;
    const std::string wire = "0\r\nX-Trace: " + std::string(160, 'v') + "\r\n\r\n";
    const auto decoded = decoder.decode(wire);
    const auto* complete = decoded.get_if<ruvia::http1_chunk_decode_complete>();
    ASSERT_NE(complete, nullptr);
    ASSERT_EQ(complete->trailers().size(), 1U);
    const char* const raw_ptr = complete->trailers()[0].value().data();
    ruvia::http_request_trailers trailers;
    EXPECT_EQ(trailers.append_received(decoder.extract_trailers()), ruvia::http_request_trailer_status::accepted);
    ASSERT_EQ(trailers.fields().size(), std::size_t{1});
    EXPECT_EQ(trailers.fields()[0].value().data(), raw_ptr);

    const auto taken = std::move(trailers).take_fields();
    ASSERT_EQ(taken.size(), std::size_t{1});
    EXPECT_EQ(taken[0].value().data(), raw_ptr);
    EXPECT_TRUE(trailers.fields().empty());
}

TEST(Ruvia, received_status_explicit_constructors_validate_range_and_digits) {
    const ruvia::http_received_status ok(200);
    EXPECT_EQ(ok.status(), ruvia::http_status::ok);
    EXPECT_EQ(ok.value(), std::uint16_t{200});

    const ruvia::http_received_status mapped(999);
    EXPECT_EQ(mapped.status(), ruvia::http_status::internal_server_error);
    EXPECT_EQ(mapped.value(), std::uint16_t{999});

    const ruvia::http_received_status parsed("999");
    EXPECT_EQ(parsed, mapped);

    EXPECT_THROW((void)ruvia::http_received_status(-1), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http_received_status(1000), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http_received_status("99"), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http_received_status("abc"), std::invalid_argument);
}

TEST(Ruvia, make_http_request_rejects_invalid_protocol_version) {
    const auto invalid_version = static_cast<ruvia::http_protocol_version>(255);
    const auto rejected = ruvia::make_http_request({
        .method_ = "GET",
        .target_ = "/",
        .protocol_version_ = invalid_version,
    });
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.error(), ruvia::http_parse_error::unsupported_http_version);
}
