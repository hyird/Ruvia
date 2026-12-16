#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <new>
#include <optional>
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
#include "ruvia/http1_client_request.h"
#include "ruvia/http1_client_response.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http1_message_body.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_cache.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"

namespace {

using ruvia::http1_message_framing;
using ruvia::http1_request_connection_plan;
using ruvia::http1_response_head_plan;
using ruvia::http_known_method;
using ruvia::http_response;
using ruvia::plan_http1_buffered_response_head;
using ruvia::plan_http1_response_stream_head;
using ruvia::plan_http_response_body;

ruvia::http1_request_connection_plan connection_plan_for(ruvia::http_protocol_version protocol_version) {
    return ruvia::plan_http1_request_connection(protocol_version);
}

std::string emit_head(http_response& response, const http1_response_head_plan& plan, std::optional<std::time_t> generated_date = std::nullopt) {
    ruvia::http_response_head_buffer buffer;
    if (!ruvia::append_http1_response_head(response, buffer, plan, generated_date)) {
        throw std::invalid_argument("HTTP/1 response head rejected");
    }
    const auto view = buffer.view();
    return std::string(view.data(), view.size());
}

std::string emit_buffered_head(http_response& response, http_known_method request_method = http_known_method::get, ruvia::http_protocol_version protocol_version = ruvia::http_protocol_version::http11, std::optional<std::time_t> generated_date = std::nullopt) {
    const auto write_plan = ruvia::plan_buffered_http_response_write(request_method, response);
    return emit_head(response, plan_http1_buffered_response_head(write_plan, connection_plan_for(protocol_version)), generated_date);
}

std::string emit_chunked_stream_head(http_response& response, http_known_method request_method = http_known_method::get, ruvia::http_protocol_version protocol_version = ruvia::http_protocol_version::http11) {
    return emit_head(response, plan_http1_response_stream_head(plan_http_response_body(request_method, response.status()), connection_plan_for(protocol_version), http1_message_framing::chunked()));
}

std::string emit_close_delimited_stream_head(http_response& response, http_known_method request_method = http_known_method::get, ruvia::http_protocol_version protocol_version = ruvia::http_protocol_version::http11) {
    return emit_head(response, plan_http1_response_stream_head(plan_http_response_body(request_method, response.status()), connection_plan_for(protocol_version), http1_message_framing::close_delimited()));
}

std::size_t count_occurrences(std::string_view haystack, std::string_view needle) {
    std::size_t count = 0;
    for (auto pos = haystack.find(needle); pos != std::string_view::npos; pos = haystack.find(needle, pos + needle.size())) {
        ++count;
    }
    return count;
}

template <typename fn_type>
bool throws_invalid(fn_type&& fn) {
    try {
        fn();
        return false;
    } catch (const std::invalid_argument&) {
        return true;
    }
}

}  // namespace

TEST(Ruvia, http1_head_metadata_body_preserves_declared_or_unknown_representation_length) {
    for (const auto version : {ruvia::http_protocol_version::http10, ruvia::http_protocol_version::http11}) {
        http_response response;
        response.mark_head_metadata_only();
        const auto unknown = emit_buffered_head(response, http_known_method::head, version);
        EXPECT_TRUE(unknown.find("Content-Length:") == std::string::npos);

        response.header("Content-Length", "256");
        const auto declared = emit_buffered_head(response, http_known_method::head, version);
        EXPECT_TRUE(declared.find("Content-Length: 256\r\n") != std::string::npos);
        const auto get = emit_buffered_head(response, http_known_method::get, version);
        EXPECT_TRUE(get.find("Content-Length: 0\r\n") != std::string::npos);

        response.remove_header("Content-Length");
        response.body("");
        const auto empty = emit_buffered_head(response, http_known_method::head, version);
        EXPECT_TRUE(empty.find("Content-Length: 0\r\n") != std::string::npos);
    }
}

TEST(Ruvia, http1_response_head_copy_preserves_committed_bytes) {
    for (const auto size : {std::size_t{8}, ruvia::response_head_stack_bytes + 1}) {
        SCOPED_TRACE(size);
        const std::string committed(size, 'a');
        ruvia::http_response_head_buffer source;
        source.append(committed);
        auto copy = source;

        source.reset();
        source.append("replacement");
        EXPECT_EQ(copy.view(), committed);
        copy.append("!");
        EXPECT_EQ(copy.view(), committed + "!");
        EXPECT_EQ(source.view(), "replacement");
    }
}

TEST(Ruvia, http1_response_head_append_accepts_overlapping_written_inline_ranges) {
    for (const auto back : {std::size_t{0}, std::size_t{1}, ruvia::response_head_stack_bytes / 8, ruvia::response_head_stack_bytes / 4}) {
        ruvia::http_response_head_buffer buffer;
        const auto size = ruvia::response_head_stack_bytes / 4;
        std::string prefix(size, 'a');
        std::string generated(size, 'A');
        for (std::size_t index = 0; index < size; ++index) {
            prefix[index] = static_cast<char>('a' + index % 26);
            generated[index] = static_cast<char>('A' + index % 26);
        }
        buffer.append(prefix);
        auto* const cursor = buffer.stack_cursor(size);
        EXPECT_TRUE(cursor != nullptr);
        if (cursor == nullptr) {
            continue;
        }
        std::memcpy(cursor, generated.data(), size);
        const std::string_view source(cursor - back, size);
        const std::string expected = prefix + std::string(source);
        buffer.append(source);
        EXPECT_EQ(buffer.view(), std::string_view(expected));
    }
}

TEST(Ruvia, http1_response_head_commit_checks_owner_and_accepts_inline_boundaries) {
    ruvia::http_response_head_buffer buffer;
    ruvia::http_response_head_buffer other;
    buffer.append("prefix");
    EXPECT_TRUE(throws_invalid([&] {
        buffer.commit_stack(nullptr);
    }));
    EXPECT_EQ(buffer.view(), std::string_view("prefix"));
    EXPECT_TRUE(throws_invalid([&] {
        buffer.commit_stack(other.stack_cursor(1));
    }));
    EXPECT_EQ(buffer.view(), std::string_view("prefix"));

    const auto remaining = ruvia::response_head_stack_bytes - buffer.view().size();
    auto* const cursor = buffer.stack_cursor(remaining);
    EXPECT_TRUE(cursor != nullptr);
    if (cursor == nullptr) {
        return;
    }
    std::memset(cursor, 's', remaining);
    buffer.commit_stack(cursor + remaining);
    const std::string expected = "prefix" + std::string(remaining, 's');
    EXPECT_EQ(buffer.view(), std::string_view(expected));
    buffer.commit_stack(cursor);
    EXPECT_EQ(buffer.view(), std::string_view("prefix"));
    buffer.commit_stack(cursor - 6);
    EXPECT_TRUE(buffer.view().empty());
    buffer.append("reused");
    EXPECT_EQ(buffer.view(), std::string_view("reused"));
}

TEST(Ruvia, http1_response_head_commit_after_spill_rejects_without_losing_content) {
    ruvia::http_response_head_buffer buffer;
    buffer.append("prefix");
    auto* const cursor = buffer.stack_cursor(1);
    EXPECT_TRUE(cursor != nullptr);
    if (cursor == nullptr) {
        return;
    }
    cursor[0] = 'x';
    buffer.reserve_additional(ruvia::response_head_stack_bytes);
    bool rejected = false;
    try {
        buffer.commit_stack(cursor + 1);
    } catch (const std::logic_error&) {
        rejected = true;
    }
    EXPECT_TRUE(rejected);
    EXPECT_EQ(buffer.view(), std::string_view("prefix"));
    buffer.append("-retained");
    EXPECT_EQ(buffer.view(), std::string_view("prefix-retained"));
    buffer.reset();
    auto* const fresh = buffer.stack_cursor(1);
    EXPECT_TRUE(fresh != nullptr);
    if (fresh == nullptr) {
        return;
    }
    fresh[0] = 'y';
    buffer.commit_stack(fresh + 1);
    EXPECT_EQ(buffer.view(), std::string_view("y"));
}

TEST(Ruvia, http1_response_trailers_preserve_fields_borrowed_from_output) {
    for (const std::size_t size : {std::size_t{8}, std::size_t{32}, std::size_t{4096}}) {
        for (const bool reserve_first : {false, true}) {
            std::string output;
            output = "X-Tail";
            output.append(size, 'v');
            if (reserve_first) {
                output.reserve(output.size() * 4 + 64);
            }
            const std::string prefix(output);
            const std::array<ruvia::http_header_view, 2> fields{{
                {std::string_view(output).substr(0, 6), std::string_view(output).substr(6)},
                {"X-Again", std::string_view(output).substr(6)},
            }};
            const auto section = ruvia::validate_http_response_trailers(fields);
            const std::string expected = prefix + "X-Tail: " + std::string(size, 'v') + "\r\nX-Again: " + std::string(size, 'v') + "\r\n";
            ruvia::append_http1_response_trailers(output, section);
            EXPECT_EQ(std::string_view(output), std::string_view(expected));
        }
    }
}

TEST(Ruvia, http1_response_trailers_fit_the_exact_section_budget) {
    constexpr std::string_view name = "X-Tail";
    constexpr std::string_view opening = "0\r\n";
    constexpr std::string_view closing = "\r\n";
    constexpr auto value_size = ruvia::max_http_header_bytes - name.size() - std::string_view(": \r\n").size() - closing.size();
    const std::string value(value_size + 1, 'v');
    const std::array over_budget{ruvia::http_header_view{name, value}};
    EXPECT_THROW((void)ruvia::validate_http_response_trailers(over_budget), std::invalid_argument);

    const auto exact = std::string_view(value).substr(0, value_size);
    const std::array within_budget{ruvia::http_header_view{name, exact}};
    const auto section = ruvia::validate_http_response_trailers(within_budget);
    const auto expected_fields = std::string(name) + ": " + std::string(exact) + "\r\n";
    std::string fields;
    ruvia::append_http1_response_trailers(fields, section);
    EXPECT_EQ(fields, expected_fields);
    std::string chunk;
    ruvia::append_http1_final_chunk(chunk, section);
    EXPECT_EQ(chunk, std::string(opening) + expected_fields + std::string(closing));
}

TEST(Ruvia, http1_buffered_response_head_plan_owns_request_version_and_length) {
    using ruvia::plan_buffered_http_response_write;
    using ruvia::test::parse_http1_request_message;

    const auto emit_for = [&](std::string_view request) {
        http_response response;
        response.body("hello");
        const auto connection_plan = parse_http1_request_message(request).state_.take_parsed_request().connection_plan_;
        if (connection_plan.protocol_version() == ruvia::http_protocol_version::http10) {
            response.header("Connection", "keep-alive");
        }
        const auto write_plan = plan_buffered_http_response_write(http_known_method::get, response);
        const auto response_plan = plan_http1_buffered_response_head(write_plan, connection_plan);
        EXPECT_TRUE(response_plan.content_source() == ruvia::http1_response_content_source::buffered);
        EXPECT_EQ(response_plan.framing().content_length(), write_plan.content_length());
        return std::pair(emit_head(response, response_plan), response_plan.protocol_version());
    };

    const auto [http10_head, http10_version] = emit_for("GET / HTTP/1.0\r\nConnection: keep-alive\r\n\r\n");
    EXPECT_TRUE(http10_version == ruvia::http_protocol_version::http10);
    EXPECT_TRUE(http10_head.starts_with("HTTP/1.1 200 OK\r\n"));
    EXPECT_TRUE((http10_head.find("Content-Length: 5\r\n") != std::string_view::npos));
    EXPECT_TRUE((http10_head.find("Connection: keep-alive\r\n") != std::string_view::npos));

    const auto [http11_head, http11_version] = emit_for("GET / HTTP/1.1\r\nHost: x\r\n\r\n");
    EXPECT_TRUE(http11_version == ruvia::http_protocol_version::http11);
    EXPECT_TRUE(http11_head.starts_with("HTTP/1.1 200 OK\r\n"));
    EXPECT_TRUE(!(http11_head.find("Connection:") != std::string_view::npos));
}

TEST(Ruvia, http1_response_head_rejects_status_plan_mismatch) {
    http_response response;
    response.status(ruvia::http_status::multi_status);
    response.body("planned");
    const auto plan = plan_http1_buffered_response_head(ruvia::plan_buffered_http_response_write(http_known_method::get, response), connection_plan_for(ruvia::http_protocol_version::http11));

    response.status(ruvia::http_status::already_reported);
    EXPECT_TRUE(throws_invalid([&] {
        (void)emit_head(response, plan);
    }));
    EXPECT_EQ(plan.body_plan().response_status(), ruvia::http_status::multi_status);
}

TEST(Ruvia, http1_response_head_rejects_representation_plan_mismatch) {
    http_response response;
    response.status(ruvia::http_status::multi_status);
    response.body("old");
    const auto plan = plan_http1_buffered_response_head(ruvia::plan_buffered_http_response_write(http_known_method::get, response), connection_plan_for(ruvia::http_protocol_version::http11));

    response.body("longer");
    EXPECT_TRUE(throws_invalid([&] {
        (void)emit_head(response, plan);
    }));
    EXPECT_EQ(plan.framing().content_length(), std::uint64_t{3});
}

TEST(Ruvia, http1_response_head_requires_upgrade_connection_option) {
    for (const std::string_view connection : {"", "keep-alive", "close"}) {
        http_response response;
        response.header("Upgrade", "example/1");
        if (!connection.empty()) {
            response.header("Connection", connection);
        }
        const auto plan = plan_http1_buffered_response_head(ruvia::plan_buffered_http_response_write(http_known_method::get, response), connection_plan_for(ruvia::http_protocol_version::http11));
        ruvia::http_response_head_buffer buffer;
        buffer.append("existing output");

        EXPECT_FALSE(ruvia::append_http1_response_head(response, buffer, plan).has_value());
        EXPECT_EQ(buffer.view(), std::string_view("existing output"));
    }
}

TEST(Ruvia, http1_response_head_upgrade_connection_fields_round_trip) {
    for (unsigned int combination = 0; combination != 3; ++combination) {
        http_response response;
        response.header("uPgRaDe", "example/1");
        response.body("hello");
        if (combination == 0) {
            response.header("cOnNeCtIoN", "keep-alive, UpGrAdE");
        } else {
            response.header("Connection", combination == 1 ? "keep-alive" : "UpGrAdE");
            response.header("cOnNeCtIoN", combination == 1 ? "UpGrAdE" : "keep-alive", ruvia::http_response_header_mode::append);
        }
        const auto head = emit_buffered_head(response);
        EXPECT_TRUE(head.find("UpGrAdE") != std::string_view::npos);

        std::array<char, 256> request_buffer;
        auto request = ruvia::prepare_http1_client_request(ruvia::http_origin_view::http({.host_ = "example.test"}), {}, request_buffer);
        auto* prepared_req = std::get_if<ruvia::prepared_http1_client_request>(&request);
        EXPECT_TRUE(prepared_req != nullptr);
        if (prepared_req == nullptr) {
            continue;
        }
        ruvia::http1_client_response_parser parser(std::move(*prepared_req).take_exchange_state());
        const auto parsed = parser.parse(head);
        const auto* accepted = parsed.get_if<ruvia::http1_parsed_client_response_head>();
        EXPECT_TRUE(accepted != nullptr);
        if (accepted != nullptr) {
            EXPECT_EQ(accepted->head().status(), ruvia::http_status::ok);
            EXPECT_EQ(parsed.consumed_bytes(), head.size());
            const auto* framing = accepted->plan().framing();
            const bool known_length = framing != nullptr && framing->kind() == ruvia::http1_framing_kind::known_length;
            EXPECT_TRUE(known_length);
            if (known_length) {
                EXPECT_EQ(framing->content_length(), std::size_t{5});
                EXPECT_EQ(accepted->plan().close_policy(), ruvia::http1_close_policy::allow_reuse);
            }
        }
    }
}

TEST(Ruvia, http1_partial_response_round_trips_digest_trailers_separately_from_headers) {
    // RFC 9530 Appendix B.3: the range content and full representation have
    // different digests. The SHA-512 header covers the same range as the
    // SHA-256 trailer, but remains available in the head independently.
    constexpr std::string_view content = "\"world\"}\n";
    constexpr std::string_view content_sha512 = "sha-512=:LjiUF7XppOtGZfy5jRBXQiTTfXDN7/vwKQUi130tWGaJG4rTF27+eUIcPxZ9CSqa0SlwONCI3UNKulgXFR5r7w==:";
    constexpr std::string_view content_sha256 = "sha-256=:jjcgBDWNAtbYUXI37CVG3gRuGOAjaaDRGpIUFsdyepQ=:";
    constexpr std::string_view repr_sha256 = "sha-256=:RK/0qy18MlBSVnWgjwz6lZEWjP/lF5HF9bvEF8FabDg=:";
    constexpr std::string_view declaration = "Repr-Digest, Content-Digest";
    constexpr std::string_view next = "HTTP/1.1 204 No Content\r\n\r\n";

    http_response response;
    response.status(ruvia::http_status::partial_content);
    response.header("Content-Type", "application/json");
    response.content_range({.offset_ = 10, .length_ = content.size(), .total_ = 19});
    response.header("Content-Digest", content_sha512);
    response.header("Trailer", declaration);
    std::string wire = emit_chunked_stream_head(response);
    const auto head_size = wire.size();
    const std::array trailers{ruvia::http_header_view{"Repr-Digest", repr_sha256}, ruvia::http_header_view{"Content-Digest", content_sha256}};
    ruvia::append_http1_chunk(wire, content);
    ruvia::append_http1_final_chunk(wire, ruvia::validate_http_response_trailers(trailers));
    wire.append(next);

    const std::array request_headers{ruvia::http_header_view{"Range", "bytes=10-18"}, ruvia::http_header_view{"TE", "trailers"}, ruvia::http_header_view{"Connection", "TE"}};
    const auto parsed = ruvia::test::parse_wire("GET", wire, ruvia::http1_close_policy::allow_reuse, request_headers);
    const auto* accepted = parsed.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_NE(accepted, nullptr);
    ASSERT_EQ(parsed.consumed_bytes(), head_size);
    EXPECT_EQ(accepted->head().status(), ruvia::http_status::partial_content);
    EXPECT_EQ(accepted->head().header("Trailer"), declaration);
    EXPECT_EQ(accepted->head().header("Content-Range"), "bytes 10-18/19");
    const auto* framing = accepted->plan().framing();
    ASSERT_NE(framing, nullptr);
    ASSERT_EQ(framing->kind(), ruvia::http1_framing_kind::chunked);

    ruvia::http1_body_decoder decoder(*framing, {.trailer_message_ = ruvia::http1_trailer_message::response});
    auto available = std::string_view(wire).substr(head_size);
    const auto body = decoder.decode(available, {});
    const auto* output = body.get_if<ruvia::decode_output>();
    ASSERT_NE(output, nullptr);
    EXPECT_EQ(output->text(), content);
    available.remove_prefix(body.consumed_bytes());
    const auto end = decoder.decode(available, {});
    const auto* terminal = end.get_if<ruvia::http1_body_trailers>();
    ASSERT_NE(terminal, nullptr);
    const auto& fields = terminal->fields();
    ASSERT_EQ(fields.size(), 2U);
    EXPECT_EQ(fields[0].name(), "repr-digest");
    EXPECT_EQ(fields[0].value(), repr_sha256);
    EXPECT_EQ(fields[1].name(), "content-digest");
    EXPECT_EQ(fields[1].value(), content_sha256);
    EXPECT_EQ(available.substr(end.consumed_bytes()), next);
    EXPECT_EQ(accepted->head().header("Content-Digest"), content_sha512);
    EXPECT_FALSE(accepted->head().header("Repr-Digest").has_value());
}

TEST(Ruvia, http1_content_range_reports_full_length_above_four_gibibytes) {
    constexpr std::uint64_t representation_size = 4'294'967'299;
    http_response partial;
    partial.status(ruvia::http_status::partial_content);
    partial.body("xy");
    partial.content_range({.offset_ = representation_size - 2, .length_ = 2, .total_ = representation_size});

    const auto partial_wire = emit_buffered_head(partial);
    EXPECT_TRUE(partial_wire.starts_with("HTTP/1.1 206 "));
    EXPECT_NE(partial_wire.find("\r\nContent-Range: bytes 4294967297-4294967298/4294967299\r\n"), std::string::npos);
    EXPECT_NE(partial_wire.find("\r\nContent-Length: 2\r\n"), std::string::npos);

    http_response unsatisfied;
    unsatisfied.status(ruvia::http_status::range_not_satisfiable);
    unsatisfied.content_range_unsatisfied(representation_size);

    const auto unsatisfied_wire = emit_buffered_head(unsatisfied);
    EXPECT_TRUE(unsatisfied_wire.starts_with("HTTP/1.1 416 "));
    EXPECT_NE(unsatisfied_wire.find("\r\nContent-Range: bytes */4294967299\r\n"), std::string::npos);
}

TEST(Ruvia, http1_response_head_rejects_non_empty_trailer_without_chunked_framing) {
    http_response buffered;
    buffered.header("Trailer", "ETag");
    EXPECT_TRUE(throws_invalid([&] {
        (void)emit_buffered_head(buffered);
    }));

    http_response close_delimited;
    close_delimited.header("Trailer", "ETag");
    EXPECT_TRUE(throws_invalid([&] {
        (void)emit_close_delimited_stream_head(close_delimited);
    }));

    http_response head;
    head.header("Trailer", "ETag");
    EXPECT_TRUE(throws_invalid([&] {
        (void)emit_chunked_stream_head(head, http_known_method::head);
    }));

    http_response chunked;
    chunked.header("Trailer", "ETag");
    EXPECT_TRUE(!throws_invalid([&] {
        (void)emit_chunked_stream_head(chunked);
    }));
}

TEST(Ruvia, response_head_emits_well_formed_normal) {
    http_response response;
    response.status(ruvia::http_status::ok);
    response.header("X-Foo", "bar");
    response.body("hello");
    const auto clockless_head = emit_buffered_head(response);
    EXPECT_TRUE(clockless_head.starts_with("HTTP/1.1 200 OK\r\n"));
    EXPECT_TRUE((clockless_head.find("X-Foo: bar\r\n") != std::string_view::npos));
    EXPECT_TRUE(!(clockless_head.find("Server:") != std::string_view::npos));  // product policy is explicit
    EXPECT_TRUE(!(clockless_head.find("Date:") != std::string_view::npos));    // omitted without clock
    EXPECT_TRUE((clockless_head.find("Content-Length: 5\r\n") != std::string_view::npos));

    const auto head = emit_buffered_head(response, http_known_method::get, ruvia::http_protocol_version::http11, std::time_t{1'700'000'000});

    EXPECT_TRUE(head.starts_with("HTTP/1.1 200 OK\r\n"));
    EXPECT_TRUE((head.find("X-Foo: bar\r\n") != std::string_view::npos));
    EXPECT_TRUE(!(head.find("Server:") != std::string_view::npos));  // product policy is explicit
    EXPECT_TRUE((head.find("Date: Tue, 14 Nov 2023 22:13:20 GMT\r\n") != std::string_view::npos));
    EXPECT_TRUE((head.find("Content-Length: 5\r\n") != std::string_view::npos));  // auto, body size
    EXPECT_TRUE(head.ends_with("\r\n\r\n"));                                      // blank-line terminator

    // Out-of-range timestamps must omit the whole field line, including its CRLF.
    for (const auto timestamp : {std::int64_t{-2'208'988'801}, std::int64_t{253'402'300'800}}) {
        if (std::in_range<std::time_t>(timestamp)) {
            EXPECT_EQ(emit_buffered_head(response, http_known_method::get, ruvia::http_protocol_version::http11, static_cast<std::time_t>(timestamp)), clockless_head);
        }
    }
}

TEST(Ruvia, response_head_extension_status_uses_an_empty_reason_phrase) {
    http_response response;
    response.status(ruvia::http_status_code(299));
    const auto head = emit_buffered_head(response);

    // RFC 9112 section 4 keeps the SP before the optional reason-phrase.
    // An unregistered status must not be mislabeled as a generic client error.
    EXPECT_TRUE(head.starts_with("HTTP/1.1 299 \r\n"));
    EXPECT_TRUE(!(head.find("Bad Request") != std::string_view::npos));
}

TEST(Ruvia, response_head_preserves_explicit_server_and_does_not_duplicate_date) {
    http_response response;
    response.header("Server", "custom");
    response.header("Date", "Wed, 21 Oct 2015 07:28:00 GMT");
    response.body("x");
    const auto head = emit_buffered_head(response, http_known_method::get, ruvia::http_protocol_version::http11, std::time_t{1'700'000'000});

    EXPECT_TRUE((head.find("Server: custom\r\n") != std::string_view::npos));
    EXPECT_EQ(count_occurrences(head, "Server: "), std::size_t{1});
    EXPECT_NE(head.find("Date: Wed, 21 Oct 2015 07:28:00 GMT\r\n"), std::string_view::npos);
    EXPECT_EQ(count_occurrences(head, "Date: "), std::size_t{1});  // exactly one Date
}

TEST(Ruvia, http1_retry_after_preserves_delta_seconds_and_http_date) {
    http_response response;
    response.status(ruvia::http_status::service_unavailable);
    response.header("Date", "Thu, 01 Jan 1970 00:00:00 GMT");
    constexpr std::pair<std::string_view, std::string_view> retries[]{
        {"Retry-After", "1"},
        {"retry-after", "0"},
        {"RETRY-AFTER", "Thu, 01 Jan 1970 00:02:00 GMT"},
        {"Retry-After", "1"},
    };
    for (const auto& [name, value] : retries) {
        SCOPED_TRACE(value);
        response.header(name, value);
        const auto wire = emit_buffered_head(response);
        const auto parsed = ruvia::test::parse_wire("GET", wire);
        const auto* accepted = parsed.get_if<ruvia::http1_parsed_client_response_head>();
        ASSERT_NE(accepted, nullptr);
        EXPECT_EQ(accepted->head().status(), ruvia::http_status::service_unavailable);
        const auto retry = accepted->head().unique_header("Retry-After");
        EXPECT_EQ(retry.status_, ruvia::unique_lookup_status::found);
        EXPECT_EQ(retry.value_, value);
    }
}

TEST(Ruvia, response_head_canonicalizes_managed_framing_fields_across_case) {
    std::uint64_t state_value = 0x5d28'c4f1'9e73'ab06ULL;
    const auto next_value = [&state_value] {
        state_value ^= state_value << 13U;
        state_value ^= state_value >> 7U;
        state_value ^= state_value << 17U;
        return state_value;
    };
    const auto random_case = [&next_value](std::string_view name) {
        std::string out;
        out.reserve(name.size());
        for (const char c : name) {
            if (c >= 'A' && c <= 'Z') {
                out.push_back((next_value() & 1U) != 0 ? static_cast<char>(c - 'A' + 'a') : c);
            } else if (c >= 'a' && c <= 'z') {
                out.push_back((next_value() & 1U) != 0 ? static_cast<char>(c - 'a' + 'A') : c);
            } else {
                out.push_back(c);
            }
        }
        return out;
    };
    const auto ascii_lower = [](std::string_view text) {
        std::string out(text);
        for (auto& c : out) {
            if (c >= 'A' && c <= 'Z') {
                c = static_cast<char>(c - 'A' + 'a');
            }
        }
        return out;
    };

    for (std::size_t sample = 0; sample < 512; ++sample) {
        http_response buffered;
        buffered.body("payload");
        buffered.header(random_case("Content-Length"), "999");
        buffered.header(random_case("Transfer-Encoding"), random_case("chunked"));
        buffered.header("X-Sample", std::to_string(sample));
        const auto buffered_head = emit_buffered_head(buffered);
        EXPECT_EQ(count_occurrences(buffered_head, "Content-Length: "), std::size_t{1});
        EXPECT_TRUE((buffered_head.find("Content-Length: 7\r\n") != std::string_view::npos));
        EXPECT_TRUE(!(buffered_head.find("Content-Length: 999\r\n") != std::string_view::npos));
        EXPECT_TRUE(!(buffered_head.find("Transfer-Encoding:") != std::string_view::npos));
        EXPECT_EQ(count_occurrences(ascii_lower(buffered_head), "chunked"), std::size_t{0});
        EXPECT_TRUE(buffered_head.ends_with("\r\n\r\n"));

        http_response chunked;
        chunked.header(random_case("Content-Length"), "999");
        chunked.header(random_case("Transfer-Encoding"), random_case("chunked"));
        chunked.header("X-Sample", std::to_string(sample));
        const auto chunked_head = emit_chunked_stream_head(chunked);
        EXPECT_TRUE(!(chunked_head.find("Content-Length:") != std::string_view::npos));
        EXPECT_EQ(count_occurrences(chunked_head, "Transfer-Encoding: "), std::size_t{1});
        EXPECT_TRUE((chunked_head.find("Transfer-Encoding: chunked\r\n") != std::string_view::npos));
        EXPECT_EQ(count_occurrences(ascii_lower(chunked_head), "transfer-encoding:"), std::size_t{1});
        EXPECT_EQ(count_occurrences(ascii_lower(chunked_head), "chunked"), std::size_t{1});
        EXPECT_TRUE(chunked_head.ends_with("\r\n\r\n"));
    }
}

TEST(Ruvia, http1_response_head_counts_generated_fields_in_the_wire_limit) {
    for (const bool explicit_date : {false, true}) {
        for (const bool chunked : {false, true}) {
            SCOPED_TRACE(explicit_date);
            SCOPED_TRACE(chunked);
            http_response response;
            response.body("hello");
            if (explicit_date) {
                response.header("Date", "Sun, 06 Nov 1994 08:49:37 GMT");
            }
            for (std::size_t i = 0; i < ruvia::max_http_header_fields - 2; ++i) {
                response.header("X-Test", "x", ruvia::http_response_header_mode::append);
            }
            const auto connection = connection_plan_for(ruvia::http_protocol_version::http11);
            const auto plan = chunked
                ? plan_http1_response_stream_head(plan_http_response_body(http_known_method::get, response.status()), connection, http1_message_framing::chunked())
                : plan_http1_buffered_response_head(ruvia::plan_buffered_http_response_write(http_known_method::get, response), connection);
            ruvia::http_response_head_buffer buffer;
            ASSERT_TRUE(ruvia::append_http1_response_head(response, buffer, plan, std::time_t{1'700'000'000}).has_value());
            EXPECT_EQ(count_occurrences(buffer.view(), "\r\n"), ruvia::max_http_header_fields + 2);
            EXPECT_TRUE(buffer.view().find("Date: ") != std::string_view::npos);
            EXPECT_TRUE(buffer.view().find(chunked ? "Transfer-Encoding: chunked\r\n" : "Content-Length: 5\r\n") != std::string_view::npos);

            response.header("X-Extra", "x");
            buffer.reset();
            buffer.append("existing output");
            const auto rejected = ruvia::append_http1_response_head(response, buffer, plan, std::time_t{1'700'000'000});
            ASSERT_FALSE(rejected.has_value());
            EXPECT_EQ(rejected.error(), ruvia::http_response_head_error::invalid_message);
            EXPECT_EQ(buffer.view(), "existing output");
        }
    }
}

TEST(Ruvia, http1_response_head_rejects_http10_chunked_payload_plan) {
    http_response response;
    response.body("hello");
    const auto plan = plan_http1_response_stream_head(plan_http_response_body(http_known_method::get, response.status()), connection_plan_for(ruvia::http_protocol_version::http10), http1_message_framing::chunked());

    EXPECT_TRUE(throws_invalid([&] {
        (void)emit_head(response, plan);
    }));
}

// RFC 9112 section 6.1: the writer alone frames a response. A handler-set
// Transfer-Encoding other than exactly `chunked` names a coding the writer
// never applies, so every final head rejects it before any output or mutation.
TEST(Ruvia, http1_response_head_rejects_transfer_encoding_other_than_chunked) {
    const auto rejected_without_output = [](const http_response& response, const http1_response_head_plan& plan) {
        ruvia::http_response_head_buffer buffer;
        buffer.append("existing output");
        const auto appended = ruvia::append_http1_response_head(response, buffer, plan);
        return !appended && buffer.view() == std::string_view("existing output");
    };
    for (const std::string_view coding : {"gzip", "gzip, chunked", "identity", "", "chunked, chunked", "chunked;q=1"}) {
        for (const auto status : {ruvia::http_status::ok, ruvia::http_status::no_content, ruvia::http_status::reset_content, ruvia::http_status::not_modified}) {
            for (const auto method : {http_known_method::get, http_known_method::head}) {
                http_response response;
                response.status(status);
                response.header("Transfer-Encoding", coding);
                const auto body_plan = plan_http_response_body(method, response.status());
                const auto buffered = plan_http1_buffered_response_head(ruvia::plan_buffered_http_response_write(method, response), connection_plan_for(ruvia::http_protocol_version::http11));
                EXPECT_TRUE(rejected_without_output(response, buffered));
                EXPECT_TRUE(rejected_without_output(response, plan_http1_response_stream_head(body_plan, connection_plan_for(ruvia::http_protocol_version::http11), http1_message_framing::chunked())));
                EXPECT_TRUE(rejected_without_output(response, plan_http1_response_stream_head(body_plan, connection_plan_for(ruvia::http_protocol_version::http10), http1_message_framing::close_delimited())));
            }
        }

        http_response committed;
        committed.header("Transfer-Encoding", coding);
        EXPECT_FALSE(ruvia::commit_http1_final_response(committed, ruvia::plan_http1_request_connection(ruvia::http_protocol_version::http11, {.close_ = true})).has_value());
        EXPECT_TRUE(!committed.header("Connection").has_value());

        for (const auto framing : {ruvia::http_response_stream_framing(ruvia::http1_framing_kind::chunked), ruvia::http_response_stream_framing(ruvia::http1_framing_kind::close_delimited), ruvia::http_response_stream_framing(ruvia::http_multiplexed_frames{})}) {
            http_response streamed;
            streamed.header("Transfer-Encoding", coding);
            const auto plan = ruvia::plan_http_response_stream_commit(framing, http_known_method::get, streamed.status(), ruvia::http_response_trailer_intent::none);
            const auto prepared = ruvia::prepare_http_response_stream_head(std::move(streamed), plan);
            EXPECT_FALSE(prepared.has_value());
        }
    }
}

// The chunked hint never reaches a wire that cannot carry it: only the HTTP/1
// chunk writer keeps it, as its own canonical field.
TEST(Ruvia, response_stream_head_replaces_chunked_transfer_encoding_hint_with_writer_framing) {
    for (const auto framing : {ruvia::http_response_stream_framing(ruvia::http1_framing_kind::chunked), ruvia::http_response_stream_framing(ruvia::http1_framing_kind::close_delimited), ruvia::http_response_stream_framing(ruvia::http_multiplexed_frames{})}) {
        http_response response;
        response.header("Transfer-Encoding", "CHUNKED");
        const auto plan = ruvia::plan_http_response_stream_commit(framing, http_known_method::get, response.status(), ruvia::http_response_trailer_intent::none);
        const auto prepared = ruvia::prepare_http_response_stream_head(std::move(response), plan);
        ASSERT_TRUE(prepared.has_value());
        const auto transfer_encoding = prepared->response().header("Transfer-Encoding");
        if (framing == ruvia::http_response_stream_framing(ruvia::http1_framing_kind::chunked)) {
            EXPECT_EQ(transfer_encoding.value_or(""), std::string_view("chunked"));
        } else {
            EXPECT_TRUE(!transfer_encoding.has_value());
        }
    }
}

TEST(Ruvia, http1_chunked_stream_does_not_invent_framing_for_head) {
    http_response metadata;
    metadata.header("Content-Length", "5");
    metadata.header("Transfer-Encoding", "chunked");
    const auto metadata_wire = emit_chunked_stream_head(metadata, http_known_method::head);
    EXPECT_TRUE((metadata_wire.find("Content-Length: 5\r\n") != std::string_view::npos));
    EXPECT_TRUE(!(metadata_wire.find("Transfer-Encoding:") != std::string_view::npos));

    http_response unknown;
    const auto unknown_wire = emit_chunked_stream_head(unknown, http_known_method::head);
    EXPECT_TRUE(!(unknown_wire.find("Content-Length:") != std::string_view::npos));
    EXPECT_TRUE(!(unknown_wire.find("Transfer-Encoding:") != std::string_view::npos));
}

TEST(Ruvia, http1_buffered_head_keeps_declared_length_without_body) {
    // RFC 9110 section 8.6: HEAD Content-Length is what GET would send.
    http_response metadata;
    metadata.header("Content-Length", "1048576");
    const auto metadata_wire = emit_buffered_head(metadata, http_known_method::head);
    EXPECT_EQ(count_occurrences(metadata_wire, "Content-Length: "), std::size_t{1});
    EXPECT_TRUE((metadata_wire.find("Content-Length: 1048576\r\n") != std::string_view::npos));

    // A materialized representation remains authoritative.
    http_response materialized;
    materialized.body("hello");
    materialized.header("Content-Length", "999");
    const auto materialized_wire = emit_buffered_head(materialized, http_known_method::head);
    EXPECT_EQ(count_occurrences(materialized_wire, "Content-Length: "), std::size_t{1});
    EXPECT_TRUE((materialized_wire.find("Content-Length: 5\r\n") != std::string_view::npos));

    // A zero-byte buffered response without apply_content_encoding emits Content-Length: 0 on HEAD.
    http_response zero_representation;
    zero_representation.body("");
    const auto zero_wire = emit_buffered_head(zero_representation, http_known_method::head);
    EXPECT_EQ(count_occurrences(zero_wire, "Content-Length: "), std::size_t{1});
    EXPECT_TRUE((zero_wire.find("Content-Length: 0\r\n") != std::string_view::npos));

    // Applying a content coding without an encoded body removes Content-Length on HEAD.
    http_response coded_head;
    coded_head.header("Content-Length", "1024");
    coded_head.apply_content_encoding("gzip");
    const auto coded_wire = emit_buffered_head(coded_head, http_known_method::head);
    EXPECT_EQ(count_occurrences(coded_wire, "Content-Length: "), std::size_t{0});
    EXPECT_TRUE((coded_wire.find("Content-Encoding: gzip\r\n") != std::string_view::npos));
}

TEST(Ruvia, http1_buffered_head_uses_zero_length_for_an_empty_file_representation) {
    http_response response;
    response.body("hello");
    response.header("Content-Length", "5");
    response.file_representation_body(std::string{});
    response.header("ETag", "\"empty-file\"");

    for (const auto method : {http_known_method::get, http_known_method::head}) {
        const auto wire = emit_buffered_head(response, method);
        EXPECT_EQ(count_occurrences(wire, "Content-Length:"), std::size_t{1});
        EXPECT_NE(wire.find("Content-Length: 0\r\n"), std::string_view::npos);
        EXPECT_NE(wire.find("ETag: \"empty-file\"\r\n"), std::string_view::npos);
    }
}

TEST(Ruvia, http1_head_reports_the_coded_length_of_an_empty_representation) {
    auto gzip = ruvia::test::gzip_compress("");
    ASSERT_FALSE(gzip.empty());
    const auto coded_length = "Content-Length: " + std::to_string(gzip.size()) + "\r\n";

    http_response response;
    response.body("");
    response.replace_body_with_content_encoding(std::move(gzip), "gzip");

    // Even an empty decoded representation has bytes on the wire after coding
    // (RFC 9110 §§8.6, 9.3.2). Both forms of HEAD describe the matching GET.
    const auto expect_coded_metadata = [&](std::string_view wire) {
        EXPECT_EQ(count_occurrences(wire, "Content-Length:"), std::size_t{1});
        EXPECT_NE(wire.find(coded_length), std::string_view::npos);
        EXPECT_NE(wire.find("Content-Encoding: gzip\r\n"), std::string_view::npos);
    };
    EXPECT_TRUE(ruvia::plan_buffered_http_response_write(http_known_method::get, response).send_body());
    expect_coded_metadata(emit_buffered_head(response, http_known_method::get));

    EXPECT_FALSE(ruvia::plan_buffered_http_response_write(http_known_method::head, response).send_body());
    expect_coded_metadata(emit_buffered_head(response, http_known_method::head));

    response.mark_head_metadata_only();
    expect_coded_metadata(emit_buffered_head(response, http_known_method::head));
}

TEST(Ruvia, response_head_close_delimited_stream_rejects_declared_framing) {
    http_response response;
    response.body("streamed");
    response.header("Transfer-Encoding", "chunked");
    response.header("Content-Length", "8");

    const auto head = emit_close_delimited_stream_head(response);
    EXPECT_TRUE(!(head.find("Transfer-Encoding:") != std::string_view::npos));
    EXPECT_TRUE(!(head.find("Content-Length:") != std::string_view::npos));

    // A HEAD response has no payload and may retain representation length
    // metadata, but HTTP/1.0 still cannot carry Transfer-Encoding.
    const auto metadata_head = emit_close_delimited_stream_head(response, http_known_method::head);
    EXPECT_TRUE(!(metadata_head.find("Transfer-Encoding:") != std::string_view::npos));
    EXPECT_TRUE((metadata_head.find("Content-Length: 8\r\n") != std::string_view::npos));

    http_response not_modified;
    not_modified.status(ruvia::http_status::not_modified);
    not_modified.header("Transfer-Encoding", "chunked");
    not_modified.header("Content-Length", "123");
    const auto not_modified_head = emit_close_delimited_stream_head(not_modified);
    EXPECT_TRUE(!(not_modified_head.find("Transfer-Encoding:") != std::string_view::npos));
    EXPECT_TRUE((not_modified_head.find("Content-Length: 123\r\n") != std::string_view::npos));
}

TEST(Ruvia, response_head_validates_explicit_content_length_metadata) {
    http_response malformed;
    malformed.status(ruvia::http_status::not_modified);
    malformed.header("Content-Length", "invalid");
    EXPECT_TRUE(throws_invalid([&] {
        (void)emit_buffered_head(malformed);
    }));

    http_response conflicting;
    conflicting.status(ruvia::http_status::not_modified);
    conflicting.header("Content-Length", "7, 8");
    EXPECT_TRUE(throws_invalid([&] {
        (void)emit_buffered_head(conflicting);
    }));

    http_response equivalent;
    equivalent.status(ruvia::http_status::not_modified);
    equivalent.header("Content-Length", "0007, 7");
    const auto canonical = emit_buffered_head(equivalent);
    EXPECT_EQ(count_occurrences(canonical, "Content-Length: "), std::size_t{1});
    EXPECT_TRUE((canonical.find("Content-Length: 7\r\n") != std::string_view::npos));

    http_response head_metadata;
    head_metadata.header("Content-Length", "bad");
    EXPECT_TRUE(throws_invalid([&] {
        (void)emit_close_delimited_stream_head(head_metadata, http_known_method::head);
    }));
}

TEST(Ruvia, response_head_bodyless_status_omits_auto_content_length) {
    http_response response;
    response.status(ruvia::http_status::no_content);
    const auto head = emit_buffered_head(response);
    EXPECT_TRUE(head.starts_with("HTTP/1.1 204 No Content\r\n"));
    EXPECT_TRUE(!(head.find("Content-Length:") != std::string_view::npos));
    EXPECT_TRUE(head.ends_with("\r\n\r\n"));
}

TEST(Ruvia, response_head_reset_content_canonicalizes_zero_length) {
    // RFC 9110 §15.3.6 forbids 205 content. Even if the application supplies a
    // body and contradictory framing, both buffered and streaming head emission
    // must suppress it and retain an unambiguous persistent HTTP/1 message.
    for (const bool streaming : {false, true}) {
        http_response response;
        response.status(ruvia::http_status::reset_content);
        response.body("must-not-be-sent");
        response.header("Content-Length", "16");
        response.header("Transfer-Encoding", "chunked");
        const auto head = streaming ? emit_chunked_stream_head(response) : emit_buffered_head(response);
        EXPECT_TRUE(head.starts_with("HTTP/1.1 205 Reset Content\r\n"));
        EXPECT_EQ(count_occurrences(head, "Content-Length: "), std::size_t{1});
        EXPECT_TRUE((head.find("Content-Length: 0\r\n") != std::string_view::npos));
        EXPECT_TRUE(!(head.find("Content-Length: 16\r\n") != std::string_view::npos));
        EXPECT_TRUE(!(head.find("Transfer-Encoding:") != std::string_view::npos));
        EXPECT_TRUE(head.ends_with("\r\n\r\n"));
    }
}

TEST(Ruvia, response_head_heap_spill_preserves_full_output) {
    // Force the emitted head well past the 512-byte stack buffer so the heap
    // (reserve_additional) emit path runs. Every header must survive intact and
    // the precomputed size bound must not undercount -- an undercount would let
    // the unchecked raw stack sink overflow or the output truncate.
    http_response response;
    response.status(ruvia::http_status::ok);
    const std::string big(200, 'v');
    for (int i = 0; i < 10; ++i) {
        response.header(std::string("X-Pad-") + std::to_string(i).c_str(), big);
    }
    response.body("body");
    const auto head = emit_buffered_head(response);

    EXPECT_TRUE(head.starts_with("HTTP/1.1 200 OK\r\n"));
    for (int i = 0; i < 10; ++i) {
        EXPECT_TRUE(head.find(std::string("X-Pad-") + std::to_string(i).c_str() + ": " + big + "\r\n") != std::string_view::npos);
    }
    EXPECT_TRUE((head.find("Content-Length: 4\r\n") != std::string_view::npos));
    EXPECT_TRUE(head.ends_with("\r\n\r\n"));
}

TEST(Ruvia, response_head_rejects_oversized_field_section) {
    http_response oversized;
    oversized.header("X-Oversized", std::string(ruvia::max_http_header_bytes, 'v'));
    EXPECT_TRUE(throws_invalid([&] {
        (void)emit_buffered_head(oversized);
    }));

    http_response many;
    for (std::size_t i = 0; i < 80; ++i) {
        many.header(std::string("X-Field-") + std::to_string(i).c_str(), "value");
    }
    EXPECT_TRUE(!emit_buffered_head(many).empty());
}

TEST(Ruvia, commit_http1_final_response_preserves_custom_connection_options_when_closing) {
    http_response response;
    response.status(ruvia::http_status::ok);
    response.header("X-Custom-Hop", "secret-hop");
    response.header("Connection", "keep-alive, X-Custom-Hop");
    const auto committed = ruvia::commit_http1_final_response(response, ruvia::plan_http1_request_connection(ruvia::http_protocol_version::http11, {.close_ = true}));
    ASSERT_TRUE(committed.has_value());
    EXPECT_EQ(committed->close_policy(), ruvia::http1_close_policy::close_after_response);
    EXPECT_EQ(response.header("Connection").value_or(""), std::string_view("close, X-Custom-Hop"));

    http_response upgrade_response;
    upgrade_response.status(ruvia::http_status::upgrade_required);
    upgrade_response.header("Upgrade", "example/1");
    upgrade_response.header("X-Hop-2", "v");
    upgrade_response.header("Connection", "X-Hop-2");
    const auto upgrade_committed = ruvia::commit_http1_final_response(upgrade_response, ruvia::plan_http1_request_connection(ruvia::http_protocol_version::http11, {.close_ = true}));
    ASSERT_TRUE(upgrade_committed.has_value());
    EXPECT_EQ(upgrade_committed->close_policy(), ruvia::http1_close_policy::close_after_response);
    EXPECT_EQ(upgrade_response.header("Connection").value_or(""), std::string_view("close, Upgrade, X-Hop-2"));

    http_response large_response;
    const auto long_option = "X-" + std::string(300, 'a');
    large_response.header("Connection", "keep-alive, X-First, " + long_option + ", X-Last");
    const auto large_committed = ruvia::commit_http1_final_response(large_response, ruvia::plan_http1_request_connection(ruvia::http_protocol_version::http11, {.close_ = true}));
    ASSERT_TRUE(large_committed.has_value());
    EXPECT_EQ(large_response.header("Connection").value_or(""), "close, X-First, " + long_option + ", X-Last");
}

TEST(Ruvia, response_write_plan_unifies_method_status_and_body_size) {
    ruvia::http_response response;
    response.status(ruvia::http_status::ok);
    response.body("hello");

    const auto get_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    EXPECT_TRUE(get_plan.body_plan().request_method() == ruvia::http_known_method::get);
    EXPECT_TRUE(get_plan.matches_response(response));
    EXPECT_EQ(get_plan.body_plan().response_status(), ruvia::http_status::ok);
    EXPECT_TRUE(get_plan.body_plan().status_allows_body());
    EXPECT_TRUE(get_plan.body_plan().content_semantics() == ruvia::http_response_content_semantics::with_content);
    EXPECT_TRUE(!get_plan.body_plan().body_suppressed());
    EXPECT_TRUE(get_plan.send_body());
    EXPECT_EQ(get_plan.content_length(), static_cast<std::uint64_t>(5));

    const auto head_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::head, response);
    EXPECT_EQ(head_plan.body_plan().response_status(), ruvia::http_status::ok);
    EXPECT_TRUE(head_plan.body_plan().status_allows_body());
    EXPECT_TRUE(head_plan.body_plan().content_semantics() == ruvia::http_response_content_semantics::without_content);
    EXPECT_TRUE(head_plan.body_plan().body_suppressed());
    EXPECT_TRUE(!head_plan.send_body());
    EXPECT_EQ(head_plan.content_length(), static_cast<std::uint64_t>(5));

    response.status(ruvia::http_status::no_content);
    const auto no_content_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    EXPECT_EQ(no_content_plan.body_plan().response_status(), ruvia::http_status::no_content);
    EXPECT_TRUE(!no_content_plan.body_plan().status_allows_body());
    EXPECT_TRUE(no_content_plan.body_plan().content_semantics() == ruvia::http_response_content_semantics::without_content);
    EXPECT_TRUE(no_content_plan.body_plan().body_suppressed());
    EXPECT_TRUE(!no_content_plan.send_body());
    EXPECT_EQ(no_content_plan.content_length(), static_cast<std::uint64_t>(0));

    response.status(ruvia::http_status::reset_content);
    const auto reset_content_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    EXPECT_TRUE(!reset_content_plan.body_plan().status_allows_body());
    EXPECT_TRUE(reset_content_plan.body_plan().content_semantics() == ruvia::http_response_content_semantics::with_content);
    EXPECT_TRUE(reset_content_plan.body_plan().body_suppressed());
    EXPECT_TRUE(!reset_content_plan.send_body());
    EXPECT_EQ(reset_content_plan.content_length(), static_cast<std::uint64_t>(0));

    response.status(ruvia::http_status::ok);
    const auto connect_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::connect, response);
    EXPECT_TRUE(connect_plan.body_plan().status_allows_body());
    EXPECT_TRUE(connect_plan.body_plan().content_semantics() == ruvia::http_response_content_semantics::connect_tunnel);
    EXPECT_TRUE(connect_plan.body_plan().body_suppressed());
    EXPECT_TRUE(!connect_plan.send_body());
    EXPECT_EQ(connect_plan.content_length(), static_cast<std::uint64_t>(0));
}

TEST(Ruvia, response_body_plan_classifies_protocol_response_states) {
    const auto informational = ruvia::plan_http_response_body(ruvia::http_known_method::get, ruvia::http_status_code(199));
    EXPECT_TRUE(informational.content_semantics() == ruvia::http_response_content_semantics::informational);
    EXPECT_TRUE(informational.body_suppressed());
    EXPECT_TRUE(!informational.status_allows_body());

    const auto protocol_switch = ruvia::plan_http_response_body(ruvia::http_known_method::get, ruvia::http_status::switching_protocols);
    EXPECT_TRUE(protocol_switch.content_semantics() == ruvia::http_response_content_semantics::protocol_switch);
    EXPECT_TRUE(protocol_switch.body_suppressed());

    const auto connect_tunnel = ruvia::plan_http_response_body(ruvia::http_known_method::connect, ruvia::http_status::ok);
    EXPECT_TRUE(connect_tunnel.content_semantics() == ruvia::http_response_content_semantics::connect_tunnel);
    EXPECT_TRUE(connect_tunnel.body_suppressed());
    EXPECT_TRUE(connect_tunnel.status_allows_body());

    const auto failed_connect = ruvia::plan_http_response_body(ruvia::http_known_method::connect, ruvia::http_status::bad_request);
    EXPECT_TRUE(failed_connect.content_semantics() == ruvia::http_response_content_semantics::with_content);
    EXPECT_TRUE(!failed_connect.body_suppressed());
}

TEST(Ruvia, response_stream_plan_restricts_trailers_by_status_and_method) {
    for (const auto status : {ruvia::http_status_code(199), ruvia::http_status::no_content, ruvia::http_status::not_modified}) {
        const auto plan = ruvia::plan_http_response_stream_commit(ruvia::http1_framing_kind::chunked, ruvia::http_known_method::get, status, ruvia::http_response_trailer_intent::present);
        EXPECT_TRUE(!plan.trailer_intent_allowed());
    }

    const auto head_plan = ruvia::plan_http_response_stream_commit(ruvia::http1_framing_kind::chunked, ruvia::http_known_method::head, ruvia::http_status::ok, ruvia::http_response_trailer_intent::present);
    EXPECT_TRUE(head_plan.trailer_intent_allowed());
    EXPECT_TRUE(!head_plan.trailers_available());
    EXPECT_TRUE(head_plan.head_disposition() == ruvia::http_response_stream_head_disposition::message_ended);
}

TEST(Ruvia, response_write_plan_rejects_mutated_response_snapshot) {
    ruvia::http_response response;
    response.status(ruvia::http_status::multi_status);
    response.body("old");
    const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    EXPECT_TRUE(plan.matches_response(response));

    response.body("longer");
    EXPECT_TRUE(!plan.matches_response(response));
    response.body("old");
    response.status(ruvia::http_status::already_reported);
    EXPECT_TRUE(!plan.matches_response(response));
}

TEST(Ruvia, http1_response_head_framing_is_an_exclusive_plan) {
    ruvia::http_response response;
    response.body("hello");
    const auto body_plan = ruvia::plan_http_response_body(ruvia::http_known_method::get, ruvia::http_status::ok);
    const auto connection_plan = ruvia::plan_http1_request_connection(ruvia::http_protocol_version::http11);
    const auto write_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    const auto buffered = ruvia::plan_http1_buffered_response_head(write_plan, connection_plan);
    const auto chunked = ruvia::plan_http1_response_stream_head(body_plan, connection_plan, ruvia::http1_message_framing::chunked());
    const auto close_delimited = ruvia::plan_http1_response_stream_head(body_plan, connection_plan, ruvia::http1_message_framing::close_delimited());

    EXPECT_TRUE(buffered.content_source() == ruvia::http1_response_content_source::buffered);
    EXPECT_TRUE(buffered.framing().kind() == ruvia::http1_framing_kind::known_length);
    EXPECT_TRUE(chunked.content_source() == ruvia::http1_response_content_source::streamed);
    EXPECT_TRUE(chunked.framing().kind() == ruvia::http1_framing_kind::chunked);
    EXPECT_TRUE(close_delimited.content_source() == ruvia::http1_response_content_source::streamed);
    EXPECT_TRUE(close_delimited.framing().kind() == ruvia::http1_framing_kind::close_delimited);
    EXPECT_TRUE(close_delimited.body_plan().content_semantics() == ruvia::http_response_content_semantics::with_content);
    EXPECT_EQ(buffered.framing().content_length(), std::uint64_t{5});
    EXPECT_EQ(buffered.body_plan().response_status(), ruvia::http_status::ok);
    EXPECT_TRUE(buffered.send_body());
    EXPECT_TRUE(buffered.body_plan().request_method() == ruvia::http_known_method::get);
    EXPECT_TRUE(buffered.protocol_version() == ruvia::http_protocol_version::http11);

    EXPECT_EQ(buffered.framing().content_length(), write_plan.content_length());
}

namespace {

ruvia::prepared_http1_response_stream prepare_stream_for(std::string_view request_wire, http_response response, ruvia::http_response_trailer_intent trailers = ruvia::http_response_trailer_intent::none) {
    ruvia::http1_server_request_parser parsed;
    if (!parsed.parse(request_wire).holds<ruvia::decode_complete>()) {
        throw std::logic_error("test request did not parse");
    }
    const auto plan = ruvia::plan_http1_response_stream(parsed, ruvia::http1_close_policy::allow_reuse, ruvia::http1_request_body_consumption::complete);
    auto prepared = ruvia::prepare_http1_response_stream_head(std::move(response), plan, trailers);
    if (prepared) {
        return std::move(*prepared);
    }
    throw std::logic_error("test stream head preparation failed");
}

}  // namespace

// A declared length outranks a trailer intent: the trailers have no chunked
// section to travel in, so the head does not announce them (RFC 9110 §6.6.2).
TEST(Ruvia, http1_stream_with_declared_content_length_is_length_delimited_and_reusable) {
    http_response response;
    response.header("Content-Length", "5");
    response.header("Trailer", "X-Checksum");
    auto prepared = prepare_stream_for("GET / HTTP/1.1\r\nHost: a\r\n\r\n", std::move(response), ruvia::http_response_trailer_intent::present);
    const auto& head_plan = prepared.response_head_plan();
    EXPECT_TRUE(head_plan.content_source() == ruvia::http1_response_content_source::streamed);
    ASSERT_TRUE(head_plan.framing().kind() == ruvia::http1_framing_kind::known_length);
    EXPECT_EQ(head_plan.framing().content_length(), std::uint64_t{5});
    EXPECT_TRUE(prepared.commit_plan().framing() == ruvia::http_response_stream_framing(ruvia::http1_framing_kind::known_length));
    EXPECT_FALSE(prepared.commit_plan().trailers_available());
    EXPECT_EQ(prepared.connection_plan().close_policy(), ruvia::http1_close_policy::allow_reuse);
    const auto wire = emit_head(prepared.response(), prepared.response_head_plan());
    EXPECT_EQ(count_occurrences(wire, "Content-Length: 5\r\n"), std::size_t{1});
    EXPECT_EQ(wire.find("Transfer-Encoding:"), std::string::npos);
    EXPECT_EQ(wire.find("Trailer:"), std::string::npos);
}

TEST(Ruvia, http1_stream_head_matches_the_committed_length_before_appending) {
    for (const std::string_view request : {"GET / HTTP/1.0\r\nHost: a\r\n\r\n", "GET / HTTP/1.1\r\nHost: a\r\n\r\n"}) {
        http_response response;
        response.header("Content-Length", "5");
        auto prepared = prepare_stream_for(request, std::move(response));
        auto& current = prepared.response();
        const auto& plan = prepared.response_head_plan();
        ruvia::http_response_head_buffer output;
        output.append("previous");
        const auto expect_rejection = [&](ruvia::http_response_head_error error) {
            const auto appended = ruvia::append_http1_response_head(current, output, plan);
            ASSERT_FALSE(appended);
            EXPECT_EQ(appended.error(), error);
            EXPECT_EQ(output.view(), "previous");
        };
        current.header("Content-Length", "6");
        expect_rejection(ruvia::http_response_head_error::response_plan_mismatch);
        current.remove_header("Content-Length");
        expect_rejection(ruvia::http_response_head_error::response_plan_mismatch);
        current.header("Content-Length", "5, 6");
        expect_rejection(ruvia::http_response_head_error::invalid_message);

        // Equivalent decimal spellings still describe the committed stream.
        current.header("Content-Length", "005, 5");
        ASSERT_TRUE(ruvia::append_http1_response_head(current, output, plan));
        EXPECT_TRUE(output.view().ends_with("Content-Length: 5\r\n\r\n"));
    }
}

TEST(Ruvia, http1_stream_transfer_encoding_hint_overrides_declared_content_length) {
    http_response response;
    response.header("Content-Length", "5");
    response.header("Transfer-Encoding", "chunked");
    auto prepared = prepare_stream_for("GET / HTTP/1.1\r\nHost: a\r\n\r\n", std::move(response));
    EXPECT_TRUE(prepared.response_head_plan().framing().kind() == ruvia::http1_framing_kind::chunked);
    const auto wire = emit_head(prepared.response(), prepared.response_head_plan());
    EXPECT_EQ(wire.find("Content-Length:"), std::string::npos);
    EXPECT_NE(wire.find("Transfer-Encoding: chunked\r\n"), std::string::npos);
}

TEST(Ruvia, http10_keep_alive_stream_with_content_length_stays_reusable) {
    http_response response;
    response.header("Content-Length", "5");
    auto prepared = prepare_stream_for("GET / HTTP/1.0\r\nHost: a\r\nConnection: keep-alive\r\n\r\n", std::move(response));
    EXPECT_TRUE(prepared.response_head_plan().content_source() == ruvia::http1_response_content_source::streamed);
    ASSERT_TRUE(prepared.response_head_plan().framing().kind() == ruvia::http1_framing_kind::known_length);
    EXPECT_EQ(prepared.connection_plan().close_policy(), ruvia::http1_close_policy::allow_reuse);
    const auto wire = emit_head(prepared.response(), prepared.response_head_plan());
    EXPECT_NE(wire.find("Content-Length: 5\r\n"), std::string::npos);
    EXPECT_EQ(wire.find("Transfer-Encoding:"), std::string::npos);
}

TEST(Ruvia, http1_head_stream_with_content_length_is_not_length_delimited) {
    http_response response;
    response.header("Content-Length", "5");
    auto prepared = prepare_stream_for("HEAD / HTTP/1.1\r\nHost: a\r\n\r\n", std::move(response));
    EXPECT_TRUE(prepared.response_head_plan().framing().kind() != ruvia::http1_framing_kind::known_length);
    EXPECT_TRUE(prepared.commit_plan().framing() != ruvia::http_response_stream_framing(ruvia::http1_framing_kind::known_length));
}

TEST(Ruvia, http1_request_publishes_digest_trailer_lines_in_received_order) {
    constexpr std::string_view sha256 = "sha-256=:uU0nuZNNPgilLlLX2n2r+sSE7+N6U4DukIj3rOLvzek=:";
    constexpr std::string_view sha512 = "sha-512=:MJ7MSJwS1utMxA9QyQLytNDtd+5RGnx6m808qG1M2G+YndNbxf9JlnDaNCVbRbDP2DDoH2Bdz33FVC6TrpzXbw==:";
    constexpr std::string_view next = "GET / HTTP/1.1\r\nHost: example.test\r\n\r\n";
    std::string wire =
        "PUT /item HTTP/1.1\r\n"
        "Host: example.test\r\n"
        "Content-Type: text/plain\r\n"
        "Transfer-Encoding: chunked\r\n"
        "Trailer: Content-Digest, Repr-Digest\r\n\r\n"
        "b\r\nhello world\r\n"
        "0\r\n";
    wire.append("Content-Digest: ").append(sha512).append("\r\n");
    wire.append("Repr-Digest: ").append(sha256).append("\r\n");
    wire.append("content-digest: ").append(sha256).append("\r\n\r\n");
    wire.append(next);

    ruvia::http1_server_request_parser parser;
    const auto parsed = parser.parse(wire);
    ASSERT_TRUE(parsed.holds<ruvia::decode_complete>());
    const auto& framing = parser.body_plan().framing();
    ASSERT_EQ(framing.kind(), ruvia::http1_framing_kind::chunked);
    EXPECT_EQ(parser.request().header("Trailer"), "Content-Digest, Repr-Digest");
    ruvia::http1_body_decoder decoder(framing);
    auto available = std::string_view(wire).substr(parsed.consumed_bytes());
    const auto body = decoder.decode(available, {});
    const auto* output = body.get_if<ruvia::decode_output>();
    ASSERT_NE(output, nullptr);
    EXPECT_EQ(output->text(), "hello world");
    available.remove_prefix(body.consumed_bytes());

    // Withhold the final LF: late metadata must not be published until the
    // trailer section is complete, and must not consume the next request.
    const auto partial = decoder.decode(available.substr(0, available.size() - next.size() - 1), {});
    ASSERT_TRUE(partial.holds<ruvia::decode_need_input>());
    available.remove_prefix(partial.consumed_bytes());
    const auto end = decoder.decode(available, {});
    ASSERT_TRUE(end.holds<ruvia::http1_body_trailers>());
    ruvia::http_request_trailers received;
    ASSERT_EQ(received.append_received(decoder.extract_trailers()), ruvia::http_request_trailer_status::accepted);
    const auto& fields = received.fields();
    ASSERT_EQ(fields.size(), 3U);
    EXPECT_EQ(fields[0].name(), "content-digest");
    EXPECT_EQ(fields[0].value(), sha512);
    EXPECT_EQ(fields[1].name(), "repr-digest");
    EXPECT_EQ(fields[1].value(), sha256);
    EXPECT_EQ(fields[2].name(), "content-digest");
    EXPECT_EQ(fields[2].value(), sha256);
    EXPECT_EQ(available.substr(end.consumed_bytes()), next);
    EXPECT_FALSE(parser.request().header("Content-Digest").has_value());
    EXPECT_FALSE(parser.request().header("Repr-Digest").has_value());
}

TEST(Ruvia, response_commit_headers_leaves_staged_response_independent) {
    ruvia::http_response response;
    auto staged = response.headers().clone();
    staged.header("Content-Type", "text/plain");
    response.commit_headers(std::move(staged));
    EXPECT_EQ(response.header("Content-Type").value_or(""), "text/plain");

    // The moved-from staging block must not resolve headers into committed storage.
    EXPECT_TRUE(!staged.header("Content-Type").has_value());
    staged.header("Content-Type", "application/json");
    EXPECT_EQ(staged.header("Content-Type").value_or(""), "application/json");
    EXPECT_EQ(response.header("Content-Type").value_or(""), "text/plain");
    EXPECT_EQ(response.headers().size(), std::size_t{1});
}

TEST(Ruvia, response_vary_token_ignores_surrounding_whitespace) {
    ruvia::http_response fresh;
    fresh.add_vary_token(" Origin ");
    fresh.add_vary_token("Origin");
    fresh.add_vary_token("  ");
    EXPECT_EQ(fresh.headers().size(), std::size_t{1});
    EXPECT_EQ(fresh.header("Vary").value_or(""), "Origin");

    ruvia::http_response existing;
    existing.header("Vary", "Origin");
    existing.add_vary_token(" Origin");
    existing.add_vary_token("\t");
    existing.add_vary_token(" Accept\t");
    EXPECT_EQ(existing.headers().size(), std::size_t{1});
    EXPECT_EQ(existing.header("Vary").value_or(""), "Origin, Accept");
}

TEST(Ruvia, response_vary_membership_checks_wildcards_and_tokens_in_one_field_walk) {
    ruvia::http_response response;
    const auto append = ruvia::http_response_header_mode::append;
    response.header("Vary", "Accept-Encoding, \"Origin, *\"");
    response.header("Vary", "Accept-Language, oRiGiN", append);
    response.add_vary_token("Origin");
    EXPECT_EQ(response.headers().size(), std::size_t{1});
    EXPECT_EQ(response.header("Vary").value_or(""), "Accept-Encoding, \"Origin, *\", Accept-Language, oRiGiN");

    response.add_vary_token("Cookie");
    EXPECT_EQ(response.headers().size(), std::size_t{1});
    EXPECT_EQ(response.header("Vary").value_or(""), "Accept-Encoding, \"Origin, *\", Accept-Language, oRiGiN, Cookie");

    response.header("Vary", "Accept, *", append);
    response.add_vary_token("X-New");
    EXPECT_EQ(response.headers().size(), std::size_t{1});
    EXPECT_EQ(response.header("Vary").value_or(""), "*");

    // 101 Switching Protocols rejects Connection: close without modifying response.
    const std::array upgrade_req_headers{
        ruvia::http_header_view{"Host", "example.test"},
        ruvia::http_header_view{"Connection", "Upgrade"},
        ruvia::http_header_view{"Upgrade", "custom/1"},
    };
    const auto upgrade_req = ruvia::make_http_request("GET", "/ws", upgrade_req_headers, {}).value();
    ruvia::http_response closing_upgrade;
    closing_upgrade.header("Connection", "close");
    EXPECT_FALSE(ruvia::prepare_http1_upgrade_response_head(closing_upgrade, upgrade_req).has_value());
    EXPECT_EQ(closing_upgrade.status(), ruvia::http_status::ok);
    EXPECT_FALSE(closing_upgrade.header("Upgrade").has_value());

    ruvia::http_response wildcard;
    wildcard.header("Vary", "Origin, Accept");
    wildcard.add_vary_token("*");
    EXPECT_EQ(wildcard.header("Vary").value_or(""), "*");

    ruvia::http_response large;
    const auto extension = "X-" + std::string(300, 'a');
    large.header("Vary", "Origin");
    large.header("Vary", extension, append);
    large.add_vary_token("Accept-Encoding");
    EXPECT_EQ(large.header("Vary"), "Origin, " + extension + ", Accept-Encoding");
    EXPECT_EQ(large.headers().size(), 1U);
}

TEST(Ruvia, response_header_transfer_appends_disjoint_fields_with_their_rules) {
    const auto append = ruvia::http_response_header_mode::append;
    for (const auto mode : {ruvia::http_response_header_transfer::merge, ruvia::http_response_header_transfer::assign, ruvia::http_response_header_transfer::apply}) {
        ruvia::http_response source_value;
        source_value.header("X-Source", "one");
        source_value.header("Vary", "Origin", append);
        source_value.header("Vary", "Accept", append);
        source_value.header("Set-Cookie", "a=1");
        source_value.header("Set-Cookie", "b=2", append);
        source_value.header("Content-Type", "text/csv");

        ruvia::http_response destination;
        destination.header("X-Existing", "kept");
        destination.transfer_headers_from(source_value, mode);

        // Assignment keeps the destination's (absent) Content-Type.
        const bool assign = mode == ruvia::http_response_header_transfer::assign;
        EXPECT_EQ(destination.headers().size(), std::size_t{assign ? 6U : 7U});
        EXPECT_EQ(destination.header("X-Existing").value_or(""), "kept");
        EXPECT_EQ(destination.header("x-source").value_or(""), "one");
        EXPECT_EQ(destination.header("Vary").value_or(""), "Origin");
        EXPECT_EQ(destination.headers().begin()[3].value(), "Accept");
        EXPECT_EQ(destination.header("Set-Cookie").value_or(""), "a=1");
        EXPECT_EQ(destination.headers().begin()[5].value(), "b=2");
        EXPECT_EQ(destination.header("Content-Type").value_or(""), assign ? "" : "text/csv");

        // Transferred fields keep their rules: cookies still upsert by name, and
        // a replacement collapses the appended field.
        destination.header("Set-Cookie", "a=3", append);
        EXPECT_EQ(destination.headers().size(), std::size_t{assign ? 6U : 7U});
        EXPECT_EQ(destination.header("Set-Cookie").value_or(""), "a=3");
        destination.header("Vary", "Cookie");
        EXPECT_EQ(destination.headers().size(), std::size_t{assign ? 5U : 6U});
        EXPECT_EQ(destination.header("Vary").value_or(""), "Cookie");
        EXPECT_EQ(source_value.headers().size(), std::size_t{6});
    }

    // A field the destination already holds resolves by mode.
    ruvia::http_response source_value;
    source_value.header("Content-Type", "text/csv");
    source_value.header("X-Added", "yes");
    ruvia::http_response merged;
    merged.content_type(ruvia::http_content_type::application_json);
    merged.transfer_headers_from(source_value, ruvia::http_response_header_transfer::merge);
    EXPECT_EQ(merged.header("Content-Type").value_or(""), "application/json");
    EXPECT_EQ(merged.header("X-Added").value_or(""), "yes");
    ruvia::http_response applied;
    applied.content_type(ruvia::http_content_type::application_json);
    applied.transfer_headers_from(source_value, ruvia::http_response_header_transfer::apply);
    EXPECT_EQ(applied.header("Content-Type").value_or(""), "text/csv");
    EXPECT_EQ(applied.headers().size(), std::size_t{2});
}

TEST(Ruvia, response_header_transfer_to_self_preserves_cookie_order_and_opaque_lines) {
    ruvia::http_response_headers fields;
    fields.header("Set-Cookie", "a=first; Path=/");
    fields.header("Vary", "Origin");
    fields.header("Set-Cookie", "opaque", ruvia::http_response_header_mode::append);
    fields.header("X-End", "tail");
    for (const auto mode : {ruvia::http_response_header_transfer::merge, ruvia::http_response_header_transfer::assign, ruvia::http_response_header_transfer::apply}) {
        fields.transfer_from(fields, mode);
        ASSERT_EQ(fields.size(), 4U);
        EXPECT_EQ(fields.begin()[0].value(), "a=first; Path=/");
        EXPECT_EQ(fields.begin()[1].value(), "Origin");
        EXPECT_EQ(fields.begin()[2].value(), "opaque");
        EXPECT_EQ(fields.begin()[3].value(), "tail");
    }
    EXPECT_THROW(fields.transfer_from(fields, static_cast<ruvia::http_response_header_transfer>(255)), std::invalid_argument);
}

TEST(Ruvia, response_header_transfer_pairs_occurrences_across_cookie_removal_and_replacement) {
    using enum ruvia::http_response_header_mode;
    ruvia::http_response_headers destination;
    destination.header("Set-Cookie", "a=old");
    destination.header("Link", "first", append);
    destination.header("X-Tag", "one");
    destination.header("Link", "second", append);
    destination.header("Set-Cookie", "b=old", append);
    destination.header("Vary", "Origin");

    ruvia::http_response_headers source;
    source.header("link", "final");
    source.header("Set-Cookie", "c=new");
    source.header("x-tag", "one", append);
    source.header("X-Tag", "One", append);
    source.header("Vary", "Origin", append);
    source.header("X-Tag", "one", append);
    source.header("Vary", "Accept", append);
    destination.transfer_from(source, ruvia::http_response_header_transfer::assign);

    constexpr std::array<std::string_view, 7> expected{"final", "one", "Origin", "c=new", "One", "one", "Accept"};
    ASSERT_EQ(destination.size(), expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) {
        EXPECT_EQ(destination.begin()[i].value(), expected[i]);
    }
    EXPECT_EQ(destination.header("Set-Cookie"), "c=new");
    EXPECT_EQ(destination.header("Vary"), "Origin");
    destination.header("X-Tag", "single");
    destination.header("Vary", "Cookie");
    EXPECT_EQ(destination.size(), 4U);
    EXPECT_EQ(destination.header("Vary"), "Cookie");
    EXPECT_EQ(destination.header("X-Tag"), "single");
}

TEST(Ruvia, response_header_transfer_matches_extensions_against_original_occurrences_only) {
    using enum ruvia::http_response_header_mode;
    for (const auto count : {32U, 300U}) {
        ruvia::http_response_headers destination;
        destination.header("X-Tag", "old");
        ruvia::http_response_headers source;
        for (std::size_t i = 0; i < count; ++i) {
            destination.header("X-Key-" + std::to_string(i), "old");
            source.header("x-key-" + std::to_string(count - 1 - i), std::to_string(i));
        }
        destination.header("x-tag", "obsolete", append);
        source.header("x-tag", "single");
        source.header("X-New", "same", append);
        source.header("x-new", "same", append);
        destination.transfer_from(source, ruvia::http_response_header_transfer::apply);
        ASSERT_EQ(destination.size(), count + 3U);
        EXPECT_EQ(destination.begin()->value(), "single");
        for (std::size_t i = 0; i < count; ++i) {
            const auto& field = destination.begin()[i + 1];
            EXPECT_EQ(field.name(), "x-key-" + std::to_string(i));
            EXPECT_EQ(field.value(), std::to_string(count - 1 - i));
        }
        EXPECT_EQ(destination.begin()[count + 1].name(), "X-New");
        EXPECT_EQ(destination.begin()[count + 2].name(), "x-new");
    }
}

TEST(Ruvia, response_header_transfer_replaces_only_matching_cookie_scopes_in_place) {
    const auto append = ruvia::http_response_header_mode::append;
    for (const auto mode : {ruvia::http_response_header_transfer::merge, ruvia::http_response_header_transfer::apply}) {
        ruvia::http_response_headers destination;
        destination.header("Set-Cookie", "sid2=long; Path=/");
        destination.header("Set-Cookie", "sid =old; Path=/", append);
        destination.header("Set-Cookie", "sid=local; Path=/shop", append);
        destination.header("Set-Cookie", "sid=prior; Domain=.EXAMPLE.test", append);
        ruvia::http_response_headers source;
        source.header("Set-Cookie", "sid=fresh; Path=/");
        source.header("Set-Cookie", "sid=next; Domain=example.test", append);
        source.header("Set-Cookie", "sid=separate; Path=/; Secure; Partitioned", append);
        destination.transfer_from(source, mode);
        source.remove_header("Set-Cookie");

        ASSERT_EQ(destination.size(), 5U);
        EXPECT_EQ(destination.begin()[0].value(), "sid2=long; Path=/");
        EXPECT_EQ(destination.begin()[1].value(), "sid=fresh; Path=/");
        EXPECT_EQ(destination.begin()[2].value(), "sid=local; Path=/shop");
        EXPECT_EQ(destination.begin()[3].value(), "sid=next; Domain=example.test");
        EXPECT_EQ(destination.begin()[4].value(), "sid=separate; Path=/; Secure; Partitioned");
        destination.header("Set-Cookie", "single=value");
        ASSERT_EQ(destination.size(), 1U);
        EXPECT_EQ(destination.header("Set-Cookie"), "single=value");
    }
}

TEST(Ruvia, response_header_transfer_rejects_unknown_modes_without_mutation) {
    for (const std::string_view source_name : {"X-Added", "X-Existing", ""}) {
        SCOPED_TRACE(source_name);
        ruvia::http_response source_value;
        if (!source_name.empty()) {
            source_value.header(source_name, "new");
        }
        ruvia::http_response destination;
        destination.header("X-Existing", "old");

        EXPECT_THROW(destination.transfer_headers_from(source_value, static_cast<ruvia::http_response_header_transfer>(255)), std::invalid_argument);
        EXPECT_EQ(destination.headers().size(), std::size_t{1});
        EXPECT_EQ(destination.header("X-Existing").value_or(""), "old");
        EXPECT_FALSE(destination.header("X-Added").has_value());
    }
}

TEST(Ruvia, response_header_clone_outlives_caller_storage) {
    const auto cloned = [] {
        ruvia::http_response response;
        std::string storage = "X-Originoriginal";
        const std::string_view field = storage;
        response.header(field.substr(0, 8), field.substr(8));
        auto headers = response.headers().clone();
        storage.assign(storage.size(), 'x');
        EXPECT_EQ(response.header("X-Origin"), "original");
        return headers;
    }();
    EXPECT_EQ(cloned.header("X-Origin"), "original");
}

TEST(Ruvia, response_header_and_allow_methods_handle_self_aliasing) {
    ruvia::http_response response;
    response.header("X-Owned", "X-CopyValue");
    const auto existing = response.header("X-Owned").value_or("");
    EXPECT_EQ(existing, "X-CopyValue");

    // A contiguous slice inside an existing owned header must be copied before
    // any table growth or replacement could release the source descriptor.
    response.header(existing.substr(0, 6), existing.substr(6));
    response.header("X-Owned", "replaced-with-longer-owned-header-value");
    EXPECT_EQ(response.header("X-Copy").value_or(""), "Value");
    const auto owned = response.header("X-Owned");
    ASSERT_TRUE(owned.has_value());
    response.header("X-Owned", owned->substr(std::string_view("replaced-with-").size()));
    EXPECT_EQ(response.header("X-Owned"), "longer-owned-header-value");

    response.header("Allow", "GET, WEBDAX");
    const auto current_allow = response.header("Allow").value_or("");
    EXPECT_EQ(current_allow, "GET, WEBDAX");
    const std::array<std::string_view, 1> borrowed_ext{current_allow.substr(5)};
    response.allow_methods(ruvia::http_known_method_bit(ruvia::http_known_method::get), borrowed_ext);
    EXPECT_EQ(response.header("Allow").value_or(""), "GET, WEBDAX");
}

namespace {

using ruvia::http_response;

http_response make_response() {
    return http_response();
}

}  // namespace

TEST(Ruvia, response_header_transfer_is_atomic_and_keeps_body) {
    auto destination = make_response();
    destination.header("Content-Type", "application/json");
    destination.body("payload");
    destination.header("X-Existing", "old");

    auto source_value = make_response();
    source_value.header("Content-Type", "text/plain");
    source_value.header("X-Existing", "new");
    source_value.header("X-Added", "yes");

    destination.transfer_headers_from(source_value, ruvia::http_response_header_transfer::assign);
    EXPECT_EQ(destination.header("Content-Type").value_or(""), "application/json");
    EXPECT_EQ(destination.header("X-Existing").value_or(""), "new");
    EXPECT_EQ(destination.header("X-Added").value_or(""), "yes");
    EXPECT_EQ(destination.header("Content-Length").value_or(""), "");
}

TEST(Ruvia, response_public_trailer_validation_returns_borrowed_section) {
    const std::array trailers{ruvia::http_header_view{"ETag", "\"v1\""}, ruvia::http_header_view{"X-Trace", "trace-1"}};
    const auto section = ruvia::validate_http_response_trailers(trailers);
    EXPECT_TRUE(!section.empty());
    EXPECT_EQ(section.fields().size(), std::size_t{2});
    EXPECT_EQ(ruvia::response_trailer_intent(section), ruvia::http_response_trailer_intent::present);

    const std::array invalid_trailers{ruvia::http_header_view{"Content-Type", "text/plain"}};
    bool rejected = false;
    try {
        (void)ruvia::validate_http_response_trailers(invalid_trailers);
    } catch (const std::exception&) {
        rejected = true;
    }
    EXPECT_TRUE(rejected);
}

TEST(Ruvia, response_public_cookie_and_metadata_capabilities) {
    auto response = make_response();
    const ruvia::cookie_options options{.path_ = "/"};
    const ruvia::set_cookie_plan plan("sid", "first", options);
    response.set_cookie(plan);
    const ruvia::set_cookie_plan replacement("sid", "second", options);
    response.set_cookie(replacement);
    EXPECT_EQ(response.headers().size(), std::size_t{1});
    EXPECT_TRUE(response.header("Set-Cookie").value_or("").find("second") != std::string_view::npos);

    response.content_range({.offset_ = 5, .length_ = 3, .total_ = 10});
    response.add_vary_token("Accept-Encoding");
    EXPECT_EQ(response.header("Content-Range").value_or(""), "bytes 5-7/10");
    EXPECT_EQ(response.header("Vary").value_or(""), "Accept-Encoding");
    for (const auto invalid : {std::numeric_limits<std::int64_t>::min(), std::int64_t{-1}}) {
        EXPECT_TRUE(ruvia::test::throws_on([&] {
            response.content_range({.offset_ = invalid, .length_ = 3, .total_ = 10});
        }));
        EXPECT_TRUE(ruvia::test::throws_on([&] {
            response.content_range({.offset_ = 5, .length_ = invalid, .total_ = 10});
        }));
        EXPECT_TRUE(ruvia::test::throws_on([&] {
            response.content_range({.offset_ = 5, .length_ = 3, .total_ = invalid});
        }));
        EXPECT_TRUE(ruvia::test::throws_on([&] {
            response.content_range_unsatisfied(invalid);
        }));
    }
    EXPECT_EQ(response.header("Content-Range").value_or(""), "bytes 5-7/10");
    response.add_vary_token(" Accept-Encoding ");
    EXPECT_EQ(response.header("Vary").value_or(""), "Accept-Encoding");
    bool invalid_vary_rejected = false;
    try {
        response.add_vary_token("bad token");
    } catch (const std::invalid_argument&) {
        invalid_vary_rejected = true;
    }
    EXPECT_TRUE(invalid_vary_rejected);

    auto staged = response.headers().clone();
    staged.reserve(12);
    staged.allow_methods(ruvia::http_known_method_bit(ruvia::http_known_method::get));
    staged.content_range({.offset_ = 0, .length_ = 4, .total_ = 10});
    staged.add_vary_token("Origin");
    EXPECT_EQ(staged.header("Allow").value_or(""), "GET");
    EXPECT_EQ(staged.header("Content-Range").value_or(""), "bytes 0-3/10");
    staged.content_range_unsatisfied(10);
    EXPECT_EQ(staged.header("Content-Range").value_or(""), "bytes */10");
    auto merged = response.headers().clone();
    merged.transfer_from(staged, ruvia::http_response_header_transfer::apply);
    EXPECT_EQ(merged.header("Allow").value_or(""), "GET");
    EXPECT_EQ(merged.header("Content-Range").value_or(""), "bytes */10");
}

namespace {

using ruvia::http_known_method;
using ruvia::http_response;

constexpr std::uint32_t method_bit(http_known_method method) {
    return ruvia::http_known_method_bit(method);
}

}  // namespace

// Response fields Ruvia formats itself: Content-Range and Allow.

TEST(Ruvia, allow_header_lists_methods_in_canonical_order) {
    // The Allow header (405/OPTIONS) lists the mask's methods in method-enum
    // order, comma-separated.
    auto many = make_response();
    many.allow_methods(method_bit(http_known_method::get) | method_bit(http_known_method::post) | method_bit(http_known_method::head));
    EXPECT_EQ(many.header("Allow").value_or(""), std::string_view("GET, POST, HEAD"));

    // A single method has no separator.
    auto one = make_response();
    one.allow_methods(method_bit(http_known_method::delete_));
    EXPECT_EQ(one.header("Allow").value_or(""), std::string_view("DELETE"));

    std::string extension = "PROPFIND";
    const std::string_view extension_methods[]{extension};
    one.allow_methods(method_bit(http_known_method::get), extension_methods);
    extension.assign("CHANGED!");
    EXPECT_EQ(one.header("Allow").value_or(""), std::string_view("GET, PROPFIND"));
}

TEST(Ruvia, allow_header_rejects_invalid_extension_methods_without_mutation) {
    const std::array invalid_methods{std::string_view{}, std::string_view("BAD METHOD"), std::string_view("GET, POST"), std::string_view("BAD\r\nX-Injected: yes"), std::string_view("BAD\0METHOD", 10), std::string_view("BAD\xff", 4)};
    for (const auto method : invalid_methods) {
        auto response = make_response();
        response.header("Allow", "GET");
        response.header("X-Keep", "unchanged");
        const std::array extension_methods{std::string_view("PROPFIND"), method};
        bool rejected = false;
        try {
            response.allow_methods(method_bit(http_known_method::post), extension_methods);
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        EXPECT_TRUE(rejected);
        EXPECT_EQ(response.header("Allow").value_or(""), std::string_view("GET"));
        EXPECT_EQ(response.header("X-Keep").value_or(""), std::string_view("unchanged"));
    }
}

TEST(Ruvia, allow_header_reorders_methods_borrowed_from_current_field) {
    auto response = make_response();
    response.header("Allow", "FOO, BAR");
    const auto current = response.header("Allow").value();
    const std::array extension_methods{current.substr(5), current.substr(0, 3)};
    response.allow_methods(0, extension_methods);
    EXPECT_EQ(response.header("Allow").value_or(""), std::string_view("BAR, FOO"));
}

TEST(Ruvia, allow_header_lists_connect_with_other_supported_methods) {
    auto response = make_response();
    response.allow_methods(method_bit(http_known_method::connect));
    EXPECT_EQ(response.header("Allow").value_or(""), std::string_view("CONNECT"));
    const std::array extension_methods{std::string_view("PROPFIND")};
    response.allow_methods(method_bit(http_known_method::get) | method_bit(http_known_method::options) | method_bit(http_known_method::connect), extension_methods);
    EXPECT_EQ(response.header("Allow").value_or(""), std::string_view("GET, OPTIONS, CONNECT, PROPFIND"));
}

TEST(Ruvia, allow_header_accepts_extension_tokens_and_empty_method_set) {
    auto response = make_response();
    const std::array extension_methods{std::string_view("custom"), std::string_view("!#$%&'*+-.^_`|~")};
    response.allow_methods(method_bit(http_known_method::get), extension_methods);
    EXPECT_EQ(response.header("Allow").value_or(""), std::string_view("GET, custom, !#$%&'*+-.^_`|~"));
    response.allow_methods(0);
    EXPECT_EQ(response.header("Allow"), std::optional(std::string_view{}));

    response.status(ruvia::http_status::method_not_allowed);
    const auto wire = emit_buffered_head(response);
    const auto parsed = ruvia::test::parse_wire("GET", wire);
    const auto* accepted = parsed.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_NE(accepted, nullptr);
    EXPECT_EQ(accepted->head().status(), ruvia::http_status::method_not_allowed);
    EXPECT_EQ(accepted->head().unique_header("Allow").status_, ruvia::unique_lookup_status::found);
    EXPECT_EQ(accepted->head().header("Allow"), std::optional(std::string_view{}));
}

TEST(Ruvia, allow_header_preserves_case_sensitive_methods_on_405) {
    auto response = make_response();
    response.status(ruvia::http_status::method_not_allowed);
    const std::array extension_methods{std::string_view("get"), std::string_view("PROPFIND"), std::string_view("PropFind")};
    response.allow_methods(method_bit(http_known_method::get), extension_methods);

    const auto wire = emit_buffered_head(response);
    EXPECT_TRUE(wire.starts_with("HTTP/1.1 405 "));
    EXPECT_NE(wire.find("\r\nAllow: GET, get, PROPFIND, PropFind\r\n"), std::string::npos);
}

TEST(Ruvia, response_cookie_plan_and_raw_headers_share_replacement_semantics) {
    ruvia::http_response response;
    response.header("Set-Cookie", "first=one");
    const ruvia::cookie_options options;
    response.set_cookie(ruvia::set_cookie_plan("second", "two", options));
    EXPECT_EQ(response.headers().size(), std::size_t{2});

    response.header("Set-Cookie", "final=three");
    EXPECT_EQ(response.headers().size(), std::size_t{1});
    EXPECT_EQ(response.header("Set-Cookie").value_or(""), "final=three");
}

TEST(Ruvia, response_cookie_plan_replaces_itself_at_parser_limits) {
    ruvia::http_response response;
    const std::string path(1024, '/');
    const std::string value(4096 - 9 - 3, 'v');
    ruvia::cookie_options options;
    options.secure_ = ruvia::cookie_attribute_policy::emit;
    options.prefix_ = ruvia::cookie_prefix::secure;
    options.path_ = path;
    response.set_cookie(ruvia::set_cookie_plan("sid", value, options));
    response.set_cookie(ruvia::set_cookie_plan("sid", value, options));
    EXPECT_EQ(response.headers().size(), std::size_t{1});
}

TEST(Ruvia, response_cookie_partitioned_and_unpartitioned_storage_keys_are_distinct) {
    ruvia::http_response response;
    const ruvia::cookie_options partitioned{.secure_ = ruvia::cookie_attribute_policy::emit, .partitioned_ = ruvia::cookie_attribute_policy::emit};
    const ruvia::cookie_options ordinary{.secure_ = ruvia::cookie_attribute_policy::emit};
    response.set_cookie(ruvia::set_cookie_plan("session", "partitioned-first", partitioned));
    response.set_cookie(ruvia::set_cookie_plan("session", "ordinary-first", ordinary));
    response.set_cookie(ruvia::set_cookie_plan("session", "partitioned-middle", partitioned));
    EXPECT_EQ(response.headers().size(), std::size_t{2});
    response.header("Set-Cookie", "session=ordinary-final; Path=/; Secure", ruvia::http_response_header_mode::append);
    response.header("Set-Cookie", "session=partitioned-final; Path=/; Secure; Partitioned", ruvia::http_response_header_mode::append);

    std::size_t partitioned_count = 0;
    std::size_t ordinary_count = 0;
    for (const auto& header : response.headers()) {
        const auto cookie = ruvia::parse_set_cookie(header.value());
        EXPECT_TRUE(cookie.has_value());
        if (!cookie) {
            continue;
        }
        EXPECT_EQ(cookie->name(), "session");
        if (cookie->has(ruvia::http_set_cookie_attribute::partitioned)) {
            ++partitioned_count;
            EXPECT_EQ(cookie->value(), "partitioned-final");
        } else {
            ++ordinary_count;
            EXPECT_EQ(cookie->value(), "ordinary-final");
        }
    }
    EXPECT_EQ(partitioned_count, std::size_t{1});
    EXPECT_EQ(ordinary_count, std::size_t{1});
}

TEST(Ruvia, response_appended_values_can_borrow_existing_header_storage) {
    ruvia::http_response response;
    response.header("X-Source", "borrowed");
    const auto value = *response.header("X-Source");
    response.header("Link", std::string_view{}, ruvia::http_response_header_mode::append);
    for (std::size_t i = 0; i < 64; ++i) {
        response.header("Link", value, ruvia::http_response_header_mode::append);
    }
    EXPECT_EQ(response.headers().size(), std::size_t{66});
    std::size_t populated = 0;
    for (const auto& header : response.headers()) {
        if (header.name() == "Link" && !header.value().empty()) {
            ++populated;
            EXPECT_EQ(header.value(), "borrowed");
        }
    }
    EXPECT_EQ(populated, std::size_t{64});
}

// RFC 6265 section 5.2.4: an empty Path selects the default-path, the same
// storage key as an absent Path, so each later field replaces the earlier one.

namespace {

using ruvia::http1_framing_kind;
using ruvia::http_known_method;
using ruvia::http_multiplexed_frames;
using ruvia::http_response;
using ruvia::http_response_stream_framing;
using ruvia::http_response_trailer_intent;

}  // namespace

TEST(Ruvia, response_stream_commit_discards_trailers_without_wire_framing) {
    const std::array framings{http_response_stream_framing(http1_framing_kind::close_delimited), http_response_stream_framing(http1_framing_kind::chunked), http_response_stream_framing(http_multiplexed_frames{})};
    constexpr std::array methods{http_known_method::get, http_known_method::head};
    for (const auto framing : framings) {
        for (const auto method : methods) {
            if ((framing == http_response_stream_framing(http1_framing_kind::chunked) || std::holds_alternative<http_multiplexed_frames>(framing)) && method == http_known_method::get) {
                continue;
            }
            http_response response;
            response.header("Trailer", "X-Checksum");
            const auto plan = ruvia::plan_http_response_stream_commit(framing, method, response.status(), http_response_trailer_intent::present);
            EXPECT_TRUE(plan.trailer_intent_allowed());
            EXPECT_TRUE(!plan.trailers_available());
            const auto prepared = ruvia::prepare_http_response_stream_head(std::move(response), plan);
            ASSERT_TRUE(prepared.has_value());
            const auto& head = *prepared;
            EXPECT_TRUE(!head.response().header("Trailer").has_value());
            if (method == http_known_method::head) {
                EXPECT_EQ(head.commit_plan().head_disposition(), ruvia::http_response_stream_head_disposition::message_ended);
            }
        }
    }
}

TEST(Ruvia, response_stream_commit_keeps_allowed_trailers_open) {
    const std::array framings{http_response_stream_framing(http1_framing_kind::chunked), http_response_stream_framing(http_multiplexed_frames{})};
    for (const auto framing : framings) {
        http_response response;
        response.header("Trailer", "X-Checksum");
        const auto plan = ruvia::plan_http_response_stream_commit(framing, http_known_method::get, response.status(), http_response_trailer_intent::present);
        EXPECT_TRUE(plan.trailer_intent_allowed());
        EXPECT_TRUE(plan.trailers_available());
        const auto prepared = ruvia::prepare_http_response_stream_head(std::move(response), plan);
        ASSERT_TRUE(prepared.has_value());
        const auto& head = *prepared;
        EXPECT_TRUE(head.response().header("Trailer").has_value());
        EXPECT_EQ(head.commit_plan().head_disposition(), ruvia::http_response_stream_head_disposition::body_open);
    }
}

TEST(Ruvia, response_stream_commit_rejects_trailers_for_bodyless_statuses) {
    const std::array framings{http_response_stream_framing(http1_framing_kind::chunked), http_response_stream_framing(http_multiplexed_frames{})};
    constexpr std::array statuses{ruvia::http_status::no_content, ruvia::http_status::reset_content, ruvia::http_status::not_modified};
    for (const auto framing : framings) {
        for (const auto status : statuses) {
            http_response response;
            response.status(status);
            const auto plan = ruvia::plan_http_response_stream_commit(framing, http_known_method::get, status, http_response_trailer_intent::present);
            EXPECT_TRUE(!plan.trailer_intent_allowed());
            const auto prepared = ruvia::prepare_http_response_stream_head(std::move(response), plan);
            EXPECT_FALSE(prepared.has_value());
        }
    }
}

TEST(Ruvia, http1_connect_head_transfers_to_tunnel_without_message_framing_for_every_successful_status) {
    for (const auto version : {ruvia::http_protocol_version::http10, ruvia::http_protocol_version::http11}) {
        for (unsigned status = 200; status != 300; ++status) {
            ruvia::http_response response;
            response.status(ruvia::http_status_code(status));
            response.header("x-tunnel", "established");
            const auto plan = ruvia::prepare_http1_connect_response_head(response, version);
            ASSERT_TRUE(plan.has_value());
            ruvia::http_response_head_buffer head;
            ASSERT_TRUE(ruvia::append_http1_response_head(response, head, *plan).has_value());
            EXPECT_TRUE(head.view().starts_with("HTTP/1.1 "));
            EXPECT_TRUE(head.view().find("x-tunnel: established\r\n") != std::string_view::npos);
            EXPECT_TRUE(head.view().find("Content-Length:") == std::string_view::npos);
            EXPECT_TRUE(head.view().find("Transfer-Encoding:") == std::string_view::npos);
            EXPECT_TRUE(head.view().ends_with("\r\n\r\n"));
        }
    }
}

TEST(Ruvia, http1_connect_head_rejects_failed_status_payload_and_framing_fields_before_commit) {
    for (const auto name : {"Content-Length", "Transfer-Encoding"}) {
        ruvia::http_response response;
        response.header(name, name == std::string_view("Content-Length") ? "0" : "chunked");
        EXPECT_FALSE(ruvia::prepare_http1_connect_response_head(response, ruvia::http_protocol_version::http11).has_value());
    }
    ruvia::http_response response;
    response.status(ruvia::http_status::forbidden);
    EXPECT_FALSE(ruvia::prepare_http1_connect_response_head(response, ruvia::http_protocol_version::http11).has_value());
    response.status(ruvia::http_status::ok);
    response.body("HTTP payload");
    EXPECT_FALSE(ruvia::prepare_http1_connect_response_head(response, ruvia::http_protocol_version::http11).has_value());
}

namespace {

using ruvia::test::parse_http1_request_message;

[[nodiscard]] bool offers_upgrade(std::string_view wire) {
    const auto parsed = parse_http1_request_message(wire);
    EXPECT_TRUE(parsed.complete()) << wire;
    return parsed.complete() && ruvia::http1_request_offers_upgrade(parsed.state_.request());
}

[[nodiscard]] std::size_t field_count(const ruvia::http_response& response, std::string_view name) {
    std::size_t count = 0;
    for (const auto& header : response.headers()) {
        count += ruvia::http_ascii_equals_ignore_case(header.name(), name) ? 1 : 0;
    }
    return count;
}

// The 101 head `response` becomes for `request_wire`, or nothing when
// preparing it returns http_response_head_error.
[[nodiscard]] std::string upgrade_head(ruvia::http_response& response, std::string_view request_wire) {
    const auto parsed = parse_http1_request_message(request_wire);
    EXPECT_TRUE(parsed.complete()) << request_wire;
    const auto plan = ruvia::prepare_http1_upgrade_response_head(response, parsed.state_.request());
    if (!plan) {
        return {};
    }
    EXPECT_TRUE(plan->framing().kind() == ruvia::http1_framing_kind::close_delimited);
    ruvia::http_response_head_buffer head;
    if (!ruvia::append_http1_response_head(response, head, *plan)) {
        return {};
    }
    return std::string(head.view());
}

constexpr std::string_view offering_request = "GET /chat HTTP/1.1\r\nHost: example.test\r\nConnection: keep-alive, Upgrade\r\nUpgrade: echo/1, other\r\n\r\n";

}  // namespace

// RFC 9110 §7.8: only an HTTP/1.1 request that lists the Upgrade connection
// option beside an Upgrade field naming a protocol asks to switch; CONNECT
// establishes a tunnel through its 2xx instead.
TEST(Ruvia, http1_upgrade_offer_needs_http11_the_upgrade_option_and_a_protocol) {
    EXPECT_TRUE(offers_upgrade(offering_request));
    EXPECT_TRUE(offers_upgrade("GET / HTTP/1.1\r\nHost: x\r\nconnection: UPGRADE\r\nupgrade: Echo\r\n\r\n"));
    EXPECT_TRUE(
        offers_upgrade("GET / HTTP/1.1\r\nHost: x\r\nConnection: keep-alive\r\nConnection: upgrade\r\n"
                       "Upgrade: , echo\r\n\r\n"));
    EXPECT_FALSE(offers_upgrade("GET / HTTP/1.1\r\nHost: x\r\nUpgrade: echo\r\n\r\n"));
    EXPECT_FALSE(offers_upgrade("GET / HTTP/1.1\r\nHost: x\r\nConnection: upgrade\r\n\r\n"));
    EXPECT_FALSE(offers_upgrade("GET / HTTP/1.1\r\nHost: x\r\nConnection: upgrade\r\nUpgrade: ,\r\n\r\n"));
    EXPECT_FALSE(offers_upgrade("GET / HTTP/1.0\r\nHost: x\r\nConnection: upgrade\r\nUpgrade: echo\r\n\r\n"));
    EXPECT_FALSE(
        offers_upgrade("CONNECT example.test:443 HTTP/1.1\r\nHost: example.test:443\r\n"
                       "Connection: upgrade\r\nUpgrade: echo\r\n\r\n"));
}

// Without an application Upgrade field the 101 names the first offered
// protocol; the head carries no framing and the connection option is added
// once, beside the application's own options.
TEST(Ruvia, http1_upgrade_head_switches_to_an_offered_protocol_without_framing) {
    {
        ruvia::http_response response;
        response.header("x-tunnel", "echo");
        const auto head = upgrade_head(response, offering_request);
        EXPECT_EQ(response.status().value(), 101);
        EXPECT_TRUE(head.starts_with("HTTP/1.1 101 Switching Protocols\r\n")) << head;
        EXPECT_NE(head.find("\r\nUpgrade: echo/1\r\n"), std::string::npos) << head;
        EXPECT_NE(head.find("\r\nConnection: Upgrade\r\n"), std::string::npos) << head;
        EXPECT_NE(head.find("\r\nx-tunnel: echo\r\n"), std::string::npos) << head;
        EXPECT_EQ(head.find("Content-Length:"), std::string::npos) << head;
        EXPECT_EQ(head.find("Transfer-Encoding:"), std::string::npos) << head;
        EXPECT_TRUE(head.ends_with("\r\n\r\n")) << head;
    }
    {
        ruvia::http_response response;
        response.header("Upgrade", "OTHER");
        response.header("Connection", "upgrade");
        const auto head = upgrade_head(response, offering_request);
        EXPECT_NE(head.find("\r\nUpgrade: OTHER\r\n"), std::string::npos) << head;
        EXPECT_EQ(head.find("echo/1"), std::string::npos) << head;
        EXPECT_EQ(field_count(response, "Upgrade"), 1U);
        EXPECT_EQ(field_count(response, "Connection"), 1U);
    }
    {
        ruvia::http_response response;
        response.header("Connection", "x-hop");
        response.header("x-hop", "1");
        const auto head = upgrade_head(response, offering_request);
        EXPECT_TRUE(head.starts_with("HTTP/1.1 101 Switching Protocols\r\n")) << head;
        EXPECT_NE(head.find("\r\nConnection: x-hop\r\n"), std::string::npos) << head;
        EXPECT_NE(head.find("\r\nConnection: Upgrade\r\n"), std::string::npos) << head;
    }
}

// A request without an offer, a protocol the client did not offer, content
// and framing fields are refused before the response changes.
TEST(Ruvia, http1_upgrade_head_rejects_unoffered_switches_content_and_framing_unchanged) {
    const auto refused_unchanged = [&](ruvia::http_response& response, std::string_view request_wire) {
        const auto fields = response.headers().size();
        const auto refused = upgrade_head(response, request_wire).empty();
        return refused && response.status().value() == 200 && response.headers().size() == fields;
    };
    {
        ruvia::http_response response;
        EXPECT_TRUE(refused_unchanged(response, "GET / HTTP/1.1\r\nHost: x\r\nUpgrade: echo\r\n\r\n"));
    }
    {
        ruvia::http_response response;
        response.header("Upgrade", "echo/2");
        EXPECT_TRUE(refused_unchanged(response, offering_request));
    }
    {
        ruvia::http_response response;
        response.header("Upgrade", "other, unoffered");
        EXPECT_TRUE(refused_unchanged(response, offering_request));
    }
    {
        ruvia::http_response response;
        response.body("payload");
        EXPECT_TRUE(refused_unchanged(response, offering_request));
    }
    for (const auto& [name, value] : {std::pair<std::string_view, std::string_view>{"Content-Length", "0"}, std::pair<std::string_view, std::string_view>{"Transfer-Encoding", "chunked"}}) {
        ruvia::http_response response;
        response.header(name, value);
        EXPECT_TRUE(refused_unchanged(response, offering_request)) << name;
    }
}

namespace {

using ruvia::http1_interim_connection_disposition;
using ruvia::http1_interim_response_buffer_too_small;
using ruvia::http_header_view;
using ruvia::http_interim_response_head;
using ruvia::http_response_head_error;
using ruvia::prepare_http1_interim_response_head;
using ruvia::prepared_http1_interim_response;

[[nodiscard]] bool unchanged(const std::array<char, 64>& buffer, char sentinel) {
    return std::ranges::all_of(buffer, [sentinel](char value) {
        return value == sentinel;
    });
}

// Rejection returns http_response_head_error before the head buffer is touched.
[[nodiscard]] bool rejects_without_writing(std::span<const http_header_view> fields_value, char sentinel) {
    std::array<char, 64> buffer;
    buffer.fill(sentinel);
    const auto result = prepare_http1_interim_response_head(http_interim_response_head(ruvia::http_status::early_hints, fields_value), buffer);
    return std::holds_alternative<http_response_head_error>(result) && unchanged(buffer, sentinel);
}

}  // namespace

TEST(Ruvia, http1_interim_response_writer_emits_exact_typed_head) {
    std::array<char, 64> buffer{};
    const auto result_value = prepare_http1_interim_response_head(http_interim_response_head(ruvia::http_status::continue_), buffer);
    const auto* const prepared = std::get_if<prepared_http1_interim_response>(&result_value);
    EXPECT_TRUE(prepared != nullptr);
    if (prepared != nullptr) {
        EXPECT_EQ(prepared->head(), std::string_view("HTTP/1.1 100 Continue\r\n\r\n"));
        EXPECT_EQ(prepared->connection_disposition(), http1_interim_connection_disposition::unchanged);
    }

    const http_header_view hints[] = {
        {"Link", R"(</style.css>; rel=preload; as=style; title="screen, print")"},
        {"Content-Type", "text/html; charset=utf-8"},
        {"Link", R"(</app.js>; rel=preload; as=script)"},
        {"X-Hint", "warm"},
    };
    std::array<char, 256> hints_buffer{};
    const auto hints_result = prepare_http1_interim_response_head(http_interim_response_head(ruvia::http_status::early_hints, hints), hints_buffer);
    const auto* const prepared_hints = std::get_if<prepared_http1_interim_response>(&hints_result);
    EXPECT_TRUE(prepared_hints != nullptr);
    if (prepared_hints != nullptr) {
        EXPECT_EQ(prepared_hints->head(),
            std::string_view("HTTP/1.1 103 Early Hints\r\n"
                             "Link: </style.css>; rel=preload; as=style; title=\"screen, print\"\r\n"
                             "Content-Type: text/html; charset=utf-8\r\n"
                             "Link: </app.js>; rel=preload; as=script\r\n"
                             "X-Hint: warm\r\n\r\n"));
        EXPECT_TRUE(!(prepared_hints->head().find("Server:") != std::string_view::npos));
        EXPECT_TRUE(!(prepared_hints->head().find("Date:") != std::string_view::npos));
    }
}

TEST(Ruvia, http1_interim_response_writer_preserves_required_status_line_space) {
    std::array<char, 32> buffer{};
    const auto result_value = prepare_http1_interim_response_head(http_interim_response_head(ruvia::http_status_code(199)), buffer);
    const auto* const prepared = std::get_if<prepared_http1_interim_response>(&result_value);
    EXPECT_TRUE(prepared != nullptr);
    if (prepared != nullptr) {
        // RFC 9112 section 4 requires the SP after status-code even when the
        // optional reason phrase is absent.
        EXPECT_EQ(prepared->head(), std::string_view("HTTP/1.1 199 \r\n\r\n"));
    }
}

TEST(Ruvia, http1_interim_response_writer_closes_after_containing_response) {
    const http_header_view fields_value[] = {
        {"Connection", "close, Upgrade"},
        {"Upgrade", "example/1"},
    };
    std::array<char, 128> buffer{};
    const auto result_value = prepare_http1_interim_response_head(http_interim_response_head(ruvia::http_status::early_hints, fields_value), buffer);
    const auto* const prepared = std::get_if<prepared_http1_interim_response>(&result_value);
    EXPECT_TRUE(prepared != nullptr);
    if (prepared != nullptr) {
        EXPECT_EQ(prepared->connection_disposition(), http1_interim_connection_disposition::close_after_interim_response);
        EXPECT_TRUE((prepared->head().find("Upgrade: example/1\r\n") != std::string_view::npos));
    }
}

TEST(Ruvia, http1_interim_response_writer_buffer_too_small_is_transactional) {
    std::array<char, 8> buffer;
    buffer.fill('#');
    const auto result_value = prepare_http1_interim_response_head(http_interim_response_head(ruvia::http_status::continue_), buffer);
    const auto* const too_small = std::get_if<http1_interim_response_buffer_too_small>(&result_value);
    EXPECT_TRUE(too_small != nullptr);
    if (too_small != nullptr) {
        EXPECT_EQ(too_small->required_head_bytes(), std::size_t{25});
    }
    EXPECT_TRUE(std::ranges::all_of(buffer, [](char value) {
        return value == '#';
    }));
}

TEST(Ruvia, http1_interim_response_writer_preserves_fields_borrowed_from_output) {
    constexpr std::string_view expected = "HTTP/1.1 103 Early Hints\r\nX-Hint: warm\r\nX-Next: ready\r\n\r\n";
    for (const std::size_t offset : {std::size_t{0}, std::size_t{24}, std::size_t{32}}) {
        std::array<char, 128> buffer;
        buffer.fill('#');
        constexpr std::string_view borrowed = "X-HintwarmX-Nextready";
        std::ranges::copy(borrowed, buffer.begin() + offset);
        const auto input = std::string_view(buffer.data() + offset, borrowed.size());
        const std::array fields_value{
            http_header_view(input.substr(0, 6), input.substr(6, 4)),
            http_header_view(input.substr(10, 6), input.substr(16, 5)),
        };
        const auto result_value = prepare_http1_interim_response_head(http_interim_response_head(ruvia::http_status::early_hints, fields_value), buffer);
        const auto* const prepared = std::get_if<prepared_http1_interim_response>(&result_value);
        EXPECT_TRUE(prepared != nullptr);
        if (prepared != nullptr) {
            EXPECT_EQ(prepared->head(), expected);
            EXPECT_EQ(prepared->head().data(), buffer.data());
            EXPECT_EQ(buffer[expected.size()], '#');
        }
    }
}

TEST(Ruvia, http1_interim_response_writer_rejects_invalid_fields_transactionally) {
    const http_header_view malformed_name[] = {{"Bad Name", "value"}};
    const http_header_view malformed_value[] = {{"X-Test", "a\r\nb"}};
    const http_header_view malformed_content_encoding[] = {{"Content-Encoding", "gzip;level=9"}};
    const http_header_view empty_content_encoding[] = {{"Content-Encoding", ""}};
    const http_header_view malformed_content_type[] = {{"Content-Type", "not a media type"}};
    const http_header_view empty_content_type[] = {{"Content-Type", ""}};
    const http_header_view content_length[] = {{"Content-Length", "0"}};
    const http_header_view transfer_encoding[] = {{"Transfer-Encoding", "chunked"}};
    const http_header_view trailer[] = {{"Trailer", "X-Checksum"}};
    const http_header_view te[] = {{"TE", "trailers"}};
    const http_header_view duplicate_server[] = {
        {"Server", "one"},
        {"server", "two"},
    };
    const http_header_view invalid_connection[] = {{"Connection", ","}};
    const http_header_view managed_connection[] = {
        {"Connection", "close, date"},
    };
    const http_header_view invalid_upgrade[] = {
        {"Connection", "Upgrade"},
        {"Upgrade", "bad protocol"},
    };
    const http_header_view unlisted_upgrade[] = {{"Upgrade", "example/1"}};

    for (const std::span<const http_header_view> fields_value : {std::span<const http_header_view>(malformed_name), std::span<const http_header_view>(malformed_value), std::span<const http_header_view>(malformed_content_encoding), std::span<const http_header_view>(empty_content_encoding), std::span<const http_header_view>(malformed_content_type), std::span<const http_header_view>(empty_content_type), std::span<const http_header_view>(content_length), std::span<const http_header_view>(transfer_encoding), std::span<const http_header_view>(trailer), std::span<const http_header_view>(te), std::span<const http_header_view>(duplicate_server), std::span<const http_header_view>(invalid_connection), std::span<const http_header_view>(managed_connection), std::span<const http_header_view>(invalid_upgrade), std::span<const http_header_view>(unlisted_upgrade)}) {
        EXPECT_TRUE(rejects_without_writing(fields_value, '@'));
    }
}

TEST(Ruvia, http1_interim_response_writer_enforces_size_limit) {
    std::vector<http_header_view> many(80, http_header_view("X-Hint", "value"));
    std::array<char, 2048> many_buffer{};
    const auto many_result = prepare_http1_interim_response_head(http_interim_response_head(ruvia::http_status::early_hints, many), many_buffer);
    EXPECT_TRUE(std::holds_alternative<prepared_http1_interim_response>(many_result));

    const std::string oversized_value(ruvia::max_http_header_bytes, 'x');
    const http_header_view oversized[] = {{"X-Hint", oversized_value}};
    EXPECT_TRUE(rejects_without_writing(oversized, '!'));
}

static_assert(std::is_constructible_v<ruvia::borrowed_http_headers, std::vector<http_header_view>&>);
static_assert(std::is_constructible_v<ruvia::borrowed_http_headers, const std::vector<http_header_view>&>);
static_assert(std::is_constructible_v<ruvia::borrowed_http_headers, const std::array<http_header_view, 1>&>);
static_assert(!std::is_constructible_v<ruvia::borrowed_http_headers, std::vector<http_header_view>>);
static_assert(!std::is_constructible_v<ruvia::borrowed_http_headers, std::array<http_header_view, 1>>);
static_assert(!std::is_constructible_v<ruvia::borrowed_http_headers, std::initializer_list<http_header_view>>);
static_assert(std::is_constructible_v<http_interim_response_head, ruvia::http_status_code, const std::vector<http_header_view>&>);
static_assert(!std::is_constructible_v<http_interim_response_head, ruvia::http_status_code, std::vector<http_header_view>>);
static_assert(!std::is_constructible_v<http_interim_response_head, ruvia::http_status_code, std::array<http_header_view, 1>>);

namespace {

struct message_with_copied_headers final {
    std::vector<ruvia::http_header> headers() const;
};

template <typename source_type>
concept unique_header_lookup_available = requires(source_type&& source) {
    ruvia::find_unique_http_header(std::forward<source_type>(source), "X-Test");
};

template <typename source_type>
concept first_header_lookup_available = requires(source_type&& source) {
    ruvia::find_first_http_header(std::forward<source_type>(source), "X-Test");
};

template <typename decoder_type>
concept body_decode_available = requires(decoder_type&& decoder) {
    std::forward<decoder_type>(decoder).decode(std::string_view{}, std::span<char>{});
};

template <typename decoder_type>
concept body_finish_input_available = requires(decoder_type&& decoder) {
    std::forward<decoder_type>(decoder).finish_input(std::string_view{}, std::span<char>{});
};

template <typename list_type>
concept argument_span_available = requires(list_type&& list) { std::forward<list_type>(list).span(); };

static_assert(argument_span_available<ruvia::argument_list<http_header_view>&>);
static_assert(!argument_span_available<ruvia::argument_list<http_header_view>>);

}  // namespace

static_assert(unique_header_lookup_available<std::vector<ruvia::http_header>&>);
static_assert(unique_header_lookup_available<const std::vector<ruvia::http_header>&>);
static_assert(!unique_header_lookup_available<std::vector<ruvia::http_header>>);
static_assert(!unique_header_lookup_available<const std::vector<ruvia::http_header>>);
static_assert(!unique_header_lookup_available<std::array<http_header_view, 1>>);
static_assert(!unique_header_lookup_available<std::initializer_list<http_header_view>>);
static_assert(unique_header_lookup_available<std::span<const ruvia::http_header>>);
static_assert(unique_header_lookup_available<std::span<const http_header_view>>);
static_assert(unique_header_lookup_available<ruvia::http_header_range_view>);
static_assert(unique_header_lookup_available<ruvia::borrowed_http_headers>);
static_assert(unique_header_lookup_available<ruvia::borrowed_span<ruvia::http_header>>);
static_assert(unique_header_lookup_available<ruvia::http_interim_response_head>);
static_assert(!unique_header_lookup_available<ruvia::argument_list<http_header_view>>);
static_assert(unique_header_lookup_available<ruvia::http_response&>);
static_assert(unique_header_lookup_available<const ruvia::http_response&>);
static_assert(unique_header_lookup_available<ruvia::http_request&>);
static_assert(unique_header_lookup_available<const ruvia::http_request&>);
static_assert(!unique_header_lookup_available<ruvia::http_request>);
static_assert(unique_header_lookup_available<ruvia::http_client_response_head&>);
static_assert(unique_header_lookup_available<const ruvia::http_client_response_head&>);
static_assert(!unique_header_lookup_available<ruvia::http_client_response_head>);
static_assert(!unique_header_lookup_available<ruvia::http_response>);
static_assert(!unique_header_lookup_available<const ruvia::http_response>);
static_assert(first_header_lookup_available<std::vector<ruvia::http_header>&>);
static_assert(first_header_lookup_available<const std::vector<ruvia::http_header>&>);
static_assert(!first_header_lookup_available<std::vector<ruvia::http_header>>);
static_assert(!first_header_lookup_available<const std::vector<ruvia::http_header>>);
static_assert(!first_header_lookup_available<std::array<http_header_view, 1>>);
static_assert(!first_header_lookup_available<std::initializer_list<http_header_view>>);
static_assert(first_header_lookup_available<std::span<const ruvia::http_header>>);
static_assert(first_header_lookup_available<std::span<const http_header_view>>);
static_assert(first_header_lookup_available<ruvia::http_header_range_view>);
static_assert(first_header_lookup_available<ruvia::borrowed_http_headers>);
static_assert(first_header_lookup_available<ruvia::borrowed_span<ruvia::http_header>>);
static_assert(first_header_lookup_available<ruvia::http_interim_response_head>);
static_assert(!first_header_lookup_available<ruvia::argument_list<http_header_view>>);
static_assert(first_header_lookup_available<ruvia::http_response&>);
static_assert(first_header_lookup_available<const ruvia::http_response&>);
static_assert(first_header_lookup_available<ruvia::http_request&>);
static_assert(first_header_lookup_available<const ruvia::http_request&>);
static_assert(!first_header_lookup_available<ruvia::http_request>);
static_assert(first_header_lookup_available<ruvia::http_client_response_head&>);
static_assert(first_header_lookup_available<const ruvia::http_client_response_head&>);
static_assert(!first_header_lookup_available<ruvia::http_client_response_head>);
static_assert(!first_header_lookup_available<ruvia::http_response>);
static_assert(!first_header_lookup_available<const ruvia::http_response>);
// Read-only operations returning owned values still accept temporary owners.
static_assert(std::is_constructible_v<ruvia::http_header_range_view, std::vector<ruvia::http_header>>);
static_assert(std::is_constructible_v<ruvia::http_header_range_view, ruvia::http_response>);
static_assert(!std::is_constructible_v<ruvia::http_header_range_view, const message_with_copied_headers&>);
static_assert(!first_header_lookup_available<const message_with_copied_headers&>);
static_assert(!unique_header_lookup_available<const message_with_copied_headers&>);
static_assert(std::is_constructible_v<ruvia::http_header_range_view, ruvia::http_interim_response_head>);
static_assert(body_decode_available<ruvia::http1_body_decoder&>);
static_assert(!body_decode_available<ruvia::http1_body_decoder>);
static_assert(body_finish_input_available<ruvia::http1_body_decoder&>);
static_assert(!body_finish_input_available<ruvia::http1_body_decoder>);

TEST(Ruvia, http_header_lookups_borrow_owner_storage_through_temporary_spans) {
    const std::vector<ruvia::http_header> fields{
        {"X-Test", std::string(128, 't')},
        {"x-test", "second"},
        {"X-Other", "other"},
    };
    const auto first = ruvia::find_first_http_header(std::span<const ruvia::http_header>(fields), "x-TEST");
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->data(), fields.front().value().data());
    const ruvia::http_header_range_view wrapped{std::span<const ruvia::http_header>(fields)};
    const auto wrapped_first = ruvia::find_first_http_header(wrapped, "x-TEST");
    ASSERT_TRUE(wrapped_first.has_value());
    EXPECT_EQ(wrapped_first->data(), fields.front().value().data());
    const auto unique = ruvia::find_unique_http_header(std::span<const ruvia::http_header>(fields).first(1), "x-TEST");
    EXPECT_EQ(unique.status_, ruvia::unique_lookup_status::found);
    EXPECT_EQ(unique.value_.data(), fields.front().value().data());
    EXPECT_EQ(ruvia::find_unique_http_header(fields, "X-Test").status_, ruvia::unique_lookup_status::repeated);
    EXPECT_FALSE(ruvia::find_first_http_header(fields, "missing").has_value());
    EXPECT_EQ(ruvia::find_unique_http_header(fields, "missing").status_, ruvia::unique_lookup_status::absent);
}

TEST(Ruvia, http_header_lookups_accept_temporary_borrowed_messages) {
    const std::array fields{http_header_view("X-Test", "value")};
    const auto first = ruvia::find_first_http_header(ruvia::http_interim_response_head(ruvia::http_status::early_hints, fields), "x-test");
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->data(), fields.front().value().data());
    const auto unique = ruvia::find_unique_http_header(ruvia::http_interim_response_head(ruvia::http_status::early_hints, fields), "x-test");
    EXPECT_EQ(unique.status_, ruvia::unique_lookup_status::found);
    EXPECT_EQ(unique.value_.data(), fields.front().value().data());
}

TEST(Ruvia, http_header_owned_readers_accept_temporary_owners) {
    const auto parsed = ruvia::parse_cache_control(std::vector<ruvia::http_header>{{"Cache-Control", "public, max-age=60"}});
    EXPECT_TRUE(parsed.is_public());
    EXPECT_EQ(parsed.max_age(), std::optional<std::uint64_t>{60});

    ruvia::http_response response;
    response.header("Cache-Control", "no-store");
    const auto moved = ruvia::parse_cache_control(std::move(response));
    EXPECT_TRUE(moved.no_store());
}

TEST(Ruvia, http_client_response_head_uses_contiguous_field_block) {
    auto parsed = ruvia::test::parse_wire("GET",
        "HTTP/1.1 200 OK\r\n"
        "Content-Length: 4\r\n"
        "X-Long: " +
            std::string(128, 'z') + "\r\n\r\n");
    auto* received = parsed.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_NE(received, nullptr);
    auto head = std::move(*received).take_head();
    static_assert(std::same_as<decltype(head.headers()), const ruvia::http_header_block&>);
    ASSERT_EQ(head.headers().size(), std::size_t{2});
    const char* const raw_value = head.headers()[1].value().data();
    const auto taken = std::move(head).take_headers();
    ASSERT_EQ(taken.size(), std::size_t{2});
    EXPECT_EQ(taken[1].value().data(), raw_value);
    EXPECT_TRUE(head.headers().empty());
}
