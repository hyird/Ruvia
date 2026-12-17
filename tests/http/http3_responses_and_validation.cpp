#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "http/http3_fixture.h"
#include "quic_fixture.h"
#include "ruvia/byte_view.h"
#include "ruvia/http3_connection.h"
#include "ruvia/http3_quic_connection.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_field_section_budget.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "ruvia/websocket_handshake.h"

namespace {

using namespace ruvia::test::http3;

constexpr ruvia::http_request_head_view head_request_head{.method_ = "HEAD", .authority_ = "example.test", .target_ = "/resource"};

template <typename error_type>
[[nodiscard]] bool throws_as(auto&& operation) {
    try {
        operation();
    } catch (const error_type&) {
        return true;
    } catch (...) {
        return false;
    }
    return false;
}

[[nodiscard]] bool rejected_with(const auto& result, ruvia::http_response_head_error error) {
    return !result && result.error() == error;
}

[[nodiscard]] ruvia::http3_transport_result receive_http3_wire_response(http3_peers& peers, ruvia::http_stream_id stream_id, std::string_view bytes, bool fin, http3_event_log& log) {
    return receive_http3_wire(peers.client_, stream_id, bytes, fin, peers.timestamp_, log);
}

}  // namespace

// RFC 9114 §4.1-§4.2: a buffered response becomes :status, lowercase regular
// fields, a generated Date and the planned Content-Length, followed by DATA.
TEST(Ruvia, http3_buffered_response_head_maps_status_fields_and_content_length) {
    http3_peers peers;
    http3_event_log request;
    EXPECT_TRUE(peers.send_request(0, get_request_head, true, request));
    EXPECT_TRUE(request.ended(0));

    ruvia::http_response response;
    response.status(ruvia::http_status::ok);
    response.header("X-Trace-Id", "trace-7");
    response.body("hello world");
    const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    EXPECT_TRUE(plan.send_body());
    EXPECT_EQ(plan.content_length(), std::uint64_t{11});

    const auto submitted = peers.server_.submit_response_head(0, response, plan, std::time_t{1'700'000'000});
    EXPECT_TRUE(submitted && submitted->content_length() == 11);
    // A second final head on the same stream is refused.
    EXPECT_TRUE(rejected_with(peers.server_.submit_response_head(0, response, plan, std::time_t{1'700'000'000}), ruvia::http_response_head_error::invalid_state));

    const auto data = peers.server_.submit_data(0, response.body());
    EXPECT_TRUE(data.status_ == ruvia::http_data_submit_status::complete);
    EXPECT_EQ(data.consumed_bytes_, std::size_t{11});
    EXPECT_TRUE(peers.server_.finish_stream(0) == ruvia::http_finish_status::accepted);

    http3_event_log client;
    EXPECT_TRUE(peers.to_client(client));
    EXPECT_EQ(client.sequence_, std::string("HDE"));
    EXPECT_EQ(client.headers_.size(), std::size_t{1});
    if (client.headers_.size() != 1) {
        return;
    }
    const auto& head = client.headers_[0];
    EXPECT_TRUE(!head.stream_ended_);
    EXPECT_TRUE(head.status_ && head.status_->value() == 200);
    EXPECT_FALSE(head.field(":status").has_value());
    EXPECT_TRUE(head.field("x-trace-id") == std::string_view("trace-7"));
    EXPECT_TRUE(!head.field("X-Trace-Id").has_value());
    EXPECT_TRUE(head.field("content-length") == std::string_view("11"));
    const auto date = head.field("date");
    EXPECT_EQ(date, std::optional<std::string_view>("Tue, 14 Nov 2023 22:13:20 GMT"));
    for (const auto& field : head.fields_) {
        for (const char byte : field.name_) {
            EXPECT_TRUE(byte < 'A' || byte > 'Z');
        }
    }
    EXPECT_EQ(client.data(0), std::string("hello world"));
    EXPECT_TRUE(client.ended(0));
}

TEST(Ruvia, http3_response_field_count_includes_generated_regular_fields) {
    http3_peers peers;
    http3_event_log request;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));

    std::array<ruvia::http_header_view, ruvia::max_http_header_fields + 1> hints;
    hints.fill({"link", "</style.css>; rel=preload; as=style"});
    const auto all_hints = std::span<const ruvia::http_header_view>(hints);
    EXPECT_EQ(peers.server_.submit_interim_response_head(0, ruvia::http_interim_response_head(ruvia::http_status::early_hints, all_hints)), ruvia::http_submit_status::invalid_message);
    ASSERT_EQ(peers.server_.submit_interim_response_head(0, ruvia::http_interim_response_head(ruvia::http_status::early_hints, all_hints.first(ruvia::max_http_header_fields))), ruvia::http_submit_status::accepted);

    ruvia::http_response response;
    response.body("hello");
    for (std::size_t i = 0; i < ruvia::max_http_header_fields - 2; ++i) {
        response.header("X-Extra", "value", ruvia::http_response_header_mode::append);
    }
    response.header("X-Overflow", "one extra regular field");
    const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    ASSERT_TRUE(rejected_with(peers.server_.submit_response_head(0, response, plan, std::time_t{1'700'000'000}), ruvia::http_response_head_error::invalid_message));
    response.remove_header("X-Overflow");
    ASSERT_TRUE(peers.server_.submit_response_head(0, response, plan, std::time_t{1'700'000'000}).has_value());
    ASSERT_EQ(peers.server_.submit_data(0, response.body()).status_, ruvia::http_data_submit_status::complete);
    ASSERT_EQ(peers.server_.finish_stream(0), ruvia::http_finish_status::accepted);

    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.headers_.size(), 2U);
    ASSERT_TRUE(client.headers_[0].status_.has_value());
    EXPECT_EQ(client.headers_[0].status_->status(), ruvia::http_status::early_hints);
    EXPECT_EQ(client.headers_[0].fields_.size(), ruvia::max_http_header_fields);
    EXPECT_EQ(client.headers_[1].fields_.size(), ruvia::max_http_header_fields);
    EXPECT_EQ(client.headers_[1].field("content-length"), "5");
    EXPECT_EQ(client.data(0), "hello");
    EXPECT_TRUE(client.ended(0));
}

TEST(Ruvia, http3_field_sections_keep_interleaved_names_and_values_after_submission) {
    for (const std::size_t extra_fields : {std::size_t{0}, std::size_t{34}}) {
        SCOPED_TRACE(extra_fields);
        http3_peers peers;
        http3_event_log request;
        EXPECT_TRUE(peers.send_request(0, get_request_head, true, request));

        std::vector<std::string> names{std::string(80, 'a'), "X-Small", std::string(64, 'b'), std::string(31, 'c') + "Z" + std::string(31, 'c'), "Z" + std::string(63, 'd'), std::string(64, 'e') + "Z"};
        std::vector<std::string> normalized{std::string(80, 'a'), "x-small", std::string(64, 'b'), std::string(31, 'c') + "z" + std::string(31, 'c'), "z" + std::string(63, 'd'), std::string(64, 'e') + "z"};
        std::vector<std::string> values{"value-0", "value-1", "value-2", "value-3", "value-4", "value-5"};
        for (std::size_t index = 0; index < extra_fields; ++index) {
            names.push_back(std::string("X-Extra-") + std::to_string(index).c_str());
            normalized.push_back(std::string("x-extra-") + std::to_string(index).c_str());
            values.push_back(std::string("value-extra-") + std::to_string(index).c_str());
        }
        const auto expected_values = values;
        std::vector<ruvia::http_header_view> fields;
        for (std::size_t index = 0; index < names.size(); ++index) {
            fields.emplace_back(names[index], values[index]);
        }
        {
            const ruvia::http_interim_response_head hints(ruvia::http_status::early_hints, std::span<const ruvia::http_header_view>(fields));
            EXPECT_TRUE(peers.server_.submit_interim_response_head(0, hints) == ruvia::http_submit_status::accepted);
            ruvia::http_response response;
            for (const auto& field : fields) {
                response.header(field.name(), field.value());
            }
            response.header("Content-Type", "text/plain");
            response.header("Content-Length", "7");
            const auto submitted = peers.server_.submit_streaming_response_head(0, std::move(response), ruvia::http_response_trailer_intent::present, std::time_t{1'700'000'000});
            EXPECT_TRUE(submitted.has_value());
            const auto data = peers.server_.submit_data(0, "payload");
            EXPECT_TRUE(data.status_ == ruvia::http_data_submit_status::complete && data.consumed_bytes_ == 7);
            EXPECT_TRUE(peers.server_.finish_response(0, ruvia::validate_http_response_trailers(std::span<const ruvia::http_header_view>(fields))) == ruvia::http_finish_status::accepted);
        }
        // QPACK encoding happens after every source has been replaced.
        for (auto& name : names) {
            name.assign(name.size(), 'q');
        }
        for (auto& value : values) {
            value.assign(value.size(), 'r');
        }
        http3_event_log client;
        EXPECT_TRUE(peers.to_client(client));
        EXPECT_EQ(client.sequence_, std::string("HHDE"));
        EXPECT_EQ(client.data(0), std::string("payload"));
        const auto* end = client.end(0);
        ASSERT_NE(end, nullptr);
        EXPECT_EQ(client.headers_.size(), std::size_t{2});
        if (client.headers_.size() != 2) {
            return;
        }
        EXPECT_TRUE(client.headers_[0].status_ && client.headers_[0].status_->value() == 103);
        EXPECT_TRUE(client.headers_[1].status_ && client.headers_[1].status_->value() == 200);
        EXPECT_EQ(client.headers_[1].field("content-type"), "text/plain");
        EXPECT_EQ(client.headers_[1].field("content-length"), "7");
        EXPECT_EQ(client.headers_[1].field("date"), "Tue, 14 Nov 2023 22:13:20 GMT");
        for (std::size_t index = 0; index < normalized.size(); ++index) {
            for (const auto& section : client.headers_) {
                EXPECT_TRUE(section.field(normalized[index]) == expected_values[index]);
            }
            EXPECT_TRUE(end->field(normalized[index]) == expected_values[index]);
        }
    }
}

// RFC 9110 §9.3.2: a HEAD response is the head alone, ending the stream.
TEST(Ruvia, http3_buffered_response_head_to_head_request_ends_with_head) {
    http3_peers peers;
    http3_event_log request;
    EXPECT_TRUE(peers.send_request(0, head_request_head, true, request));

    ruvia::http_response response;
    response.body("hello world");
    const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::head, response);
    EXPECT_TRUE(!plan.send_body());
    EXPECT_TRUE(peers.server_.submit_response_head(0, response, plan).has_value());
    // The head ended the stream: content after it is a caller ordering error.
    EXPECT_TRUE(throws_as<std::logic_error>([&] {
        (void)peers.server_.submit_data(0, "x");
    }));
    EXPECT_TRUE(throws_as<std::logic_error>([&] {
        (void)peers.server_.finish_stream(0);
    }));

    http3_event_log client;
    ASSERT_TRUE(peers.to_client([&](const ruvia::http3_event& event) {
        client(event);
        if (const auto* end = event.message_end()) {
            EXPECT_EQ(end->content_semantics(), ruvia::http_message_content_semantics::metadata_only);
            EXPECT_TRUE(end->trailers().empty());
        }
    }));
    EXPECT_EQ(client.sequence_, std::string("HE"));
    EXPECT_TRUE(client.headers_.size() == 1 && client.headers_[0].stream_ended_ && client.headers_[0].status_ && client.headers_[0].status_->value() == 200);
    ASSERT_EQ(client.content_lengths_.size(), std::size_t{1});
    EXPECT_EQ(client.content_lengths_.front().second, 11);
    EXPECT_TRUE(client.data(0).empty());
    EXPECT_TRUE(client.ended(0));
}

// RFC 9110 §8.6: a 304 can report the corresponding 200's length, but a 204
// cannot report any length. Neither response has DATA (RFC 9114 §4.1).
TEST(Ruvia, http3_bodyless_responses_end_while_another_response_is_open) {
    http3_peers peers;
    constexpr std::string_view etag = "\"original\"";
    const std::array validators{ruvia::http_header_view{"if-none-match", etag}};
    auto conditional = get_request_head;
    conditional.headers_ = validators;

    http3_event_log request;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));
    ASSERT_TRUE(peers.send_request(4, conditional, true, request));
    ASSERT_TRUE(peers.send_request(8, {.method_ = "DELETE", .authority_ = "example.test", .target_ = "/expired"}, true, request));

    ruvia::http_response original;
    original.header("etag", etag);
    original.body("original");
    const auto original_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, original);
    ASSERT_TRUE(peers.server_.submit_response_head(0, original, original_plan).has_value());
    ASSERT_EQ(peers.server_.submit_data(0, "ori").consumed_bytes_, 3u);
    http3_event_log full;
    ASSERT_TRUE(peers.to_client(full));
    EXPECT_EQ(full.data(0), "ori");
    EXPECT_FALSE(full.ended(0));

    ruvia::http_response not_modified;
    not_modified.status(ruvia::http_status::not_modified);
    not_modified.header("etag", etag);
    not_modified.header("content-length", "8");
    const auto not_modified_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, not_modified);
    ASSERT_TRUE(peers.server_.submit_response_head(4, not_modified, not_modified_plan).has_value());
    ruvia::http_response deleted;
    deleted.status(ruvia::http_status::no_content);
    const auto deleted_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::delete_, deleted);
    ASSERT_TRUE(peers.server_.submit_response_head(8, deleted, deleted_plan).has_value());

    http3_event_log bodyless;
    ASSERT_TRUE(peers.to_client([&](const ruvia::http3_event& event) {
        bodyless(event);
        if (const auto* head = event.response_head()) {
            const bool is_not_modified = head->stream_id() == 4;
            EXPECT_TRUE(is_not_modified || head->stream_id() == 8);
            EXPECT_EQ(head->head().received_status().value(), is_not_modified ? 304 : 204);
            EXPECT_EQ(head->head().content_length(), is_not_modified ? std::optional<std::uint64_t>{8} : std::nullopt);
            EXPECT_TRUE(head->stream_ended());
        } else if (const auto* end = event.message_end()) {
            EXPECT_EQ(end->content_semantics(), ruvia::http_message_content_semantics::metadata_only);
            EXPECT_TRUE(end->trailers().empty());
        }
    }));
    ASSERT_EQ(bodyless.headers_.size(), 2u);
    const auto cached = std::ranges::find(bodyless.headers_, 4, &http3_headers_record::stream_id_);
    ASSERT_NE(cached, bodyless.headers_.end());
    EXPECT_EQ(cached->field("etag"), etag);
    EXPECT_EQ(cached->field("content-length"), "8");
    const auto empty = std::ranges::find(bodyless.headers_, 8, &http3_headers_record::stream_id_);
    ASSERT_NE(empty, bodyless.headers_.end());
    EXPECT_FALSE(empty->field("content-length").has_value());
    EXPECT_TRUE(bodyless.body_.empty());
    EXPECT_EQ(bodyless.ends_.size(), 2u);
    EXPECT_TRUE(bodyless.ended(4));
    EXPECT_TRUE(bodyless.ended(8));
    EXPECT_TRUE(bodyless.transport_actions_.empty());

    ASSERT_EQ(peers.server_.submit_data(0, "ginal").consumed_bytes_, 5u);
    ASSERT_EQ(peers.server_.finish_stream(0), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_client(full));
    EXPECT_EQ(full.data(0), "original");
    EXPECT_TRUE(full.ended(0));
}

// RFC 9114 §4.2: connection-specific fields have no HTTP/3 meaning.
TEST(Ruvia, http3_response_head_rejects_connection_specific_fields) {
    http3_peers peers;
    http3_event_log request;
    EXPECT_TRUE(peers.send_request(0, get_request_head, true, request));

    ruvia::http_response response;
    response.header("Connection", "close");
    response.body("bye");
    const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    EXPECT_TRUE(rejected_with(peers.server_.submit_response_head(0, response, plan), ruvia::http_response_head_error::invalid_message));

    ruvia::http_response streamed;
    streamed.header("Keep-Alive", "timeout=5");
    EXPECT_TRUE(rejected_with(peers.server_.submit_streaming_response_head(0, std::move(streamed), ruvia::http_response_trailer_intent::none), ruvia::http_response_head_error::invalid_message));

    // A rejected head sends nothing and leaves the stream able to answer.
    http3_event_log client;
    EXPECT_TRUE(peers.to_client(client));
    EXPECT_TRUE(client.headers_.empty());
    response.remove_header("Connection");
    const auto valid_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    EXPECT_TRUE(peers.server_.submit_response_head(0, response, valid_plan).has_value());
    EXPECT_TRUE(peers.server_.submit_data(0, "bye").consumed_bytes_ == 3);
    EXPECT_TRUE(peers.server_.finish_stream(0) == ruvia::http_finish_status::accepted);
    EXPECT_TRUE(peers.to_client(client));
    EXPECT_TRUE(client.headers_.size() == 1 && !client.headers_[0].field("connection").has_value());
    EXPECT_EQ(client.data(0), std::string("bye"));
    EXPECT_TRUE(client.ended(0));
}

// The planned Content-Length binds the DATA total exactly: excess is refused
// before anything is copied and an early end leaves the stream open, both as
// invalid_message values a forwarding caller can answer.
TEST(Ruvia, http3_response_content_length_mismatch_is_invalid_message) {
    http3_peers peers;
    http3_event_log request;
    EXPECT_TRUE(peers.send_request(0, get_request_head, true, request));
    EXPECT_TRUE(peers.send_request(4, get_request_head, true, request));

    ruvia::http_response response;
    response.body("hello");
    const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    EXPECT_TRUE(peers.server_.submit_response_head(0, response, plan).has_value());
    EXPECT_TRUE(peers.server_.submit_response_head(4, response, plan).has_value());

    EXPECT_TRUE(peers.server_.submit_data(0, "hello!").status_ == ruvia::http_data_submit_status::invalid_message);
    EXPECT_EQ(peers.server_.unacknowledged_data_bytes(0), std::size_t{0});
    EXPECT_TRUE(peers.server_.submit_data(0, "hello").consumed_bytes_ == 5);
    EXPECT_TRUE(peers.server_.submit_data(0, "!").status_ == ruvia::http_data_submit_status::invalid_message);
    EXPECT_TRUE(peers.server_.finish_stream(0) == ruvia::http_finish_status::accepted);

    EXPECT_TRUE(peers.server_.submit_data(4, "hel").consumed_bytes_ == 3);
    EXPECT_TRUE(peers.server_.finish_stream(4) == ruvia::http_finish_status::invalid_message);
    EXPECT_TRUE(peers.server_.submit_data(4, "lo").consumed_bytes_ == 2);
    EXPECT_TRUE(peers.server_.finish_stream(4) == ruvia::http_finish_status::accepted);

    http3_event_log client;
    EXPECT_TRUE(peers.to_client(client));
    EXPECT_EQ(client.data(0), std::string("hello"));
    EXPECT_EQ(client.data(4), std::string("hello"));
    EXPECT_TRUE(client.ended(0) && client.ended(4));
    EXPECT_TRUE(!peers.client_.connection_error().has_value());
}

// RFC 9114 §4.1: a streaming response carries its trailer section in a
// HEADERS frame after the DATA frames.
TEST(Ruvia, http3_streaming_response_head_sends_trailers_after_data) {
    http3_peers peers;
    http3_event_log request;
    EXPECT_TRUE(peers.send_request(0, get_request_head, true, request));

    ruvia::http_response head;
    head.header("Content-Type", "text/plain");
    const auto submitted = peers.server_.submit_streaming_response_head(0, std::move(head), ruvia::http_response_trailer_intent::present);
    EXPECT_TRUE(submitted.has_value());
    if (!submitted) {
        return;
    }
    EXPECT_TRUE(std::holds_alternative<ruvia::http_multiplexed_frames>(submitted->framing()));
    EXPECT_TRUE(submitted->trailers_available());
    EXPECT_TRUE(submitted->head_disposition() == ruvia::http_response_stream_head_disposition::body_open);

    EXPECT_TRUE(peers.server_.submit_data(0, "chunk-1;").consumed_bytes_ == 8);
    EXPECT_TRUE(peers.server_.submit_data(0, "chunk-2").consumed_bytes_ == 7);
    const std::array trailer_fields{ruvia::http_header_view{"X-Checksum", "c2f1"}};
    EXPECT_TRUE(peers.server_.finish_response(0, ruvia::validate_http_response_trailers(std::span<const ruvia::http_header_view>(trailer_fields))) == ruvia::http_finish_status::accepted);
    // The trailer section was the last thing the stream may carry.
    EXPECT_TRUE(throws_as<std::logic_error>([&] {
        (void)peers.server_.submit_data(0, "late");
    }));

    http3_event_log client;
    EXPECT_TRUE(peers.to_client(client));
    EXPECT_EQ(client.sequence_, std::string("HDE"));
    EXPECT_EQ(client.headers_.size(), std::size_t{1});
    if (client.headers_.size() != 1) {
        return;
    }
    EXPECT_TRUE(client.headers_[0].status_ && client.headers_[0].status_->value() == 200);
    EXPECT_TRUE(client.headers_[0].field("content-type") == std::string_view("text/plain"));
    EXPECT_TRUE(!client.headers_[0].field("content-length").has_value());
    EXPECT_TRUE(!client.headers_[0].stream_ended_);
    EXPECT_EQ(client.data(0), std::string("chunk-1;chunk-2"));
    // The trailer section arrives with the message end.
    const auto* end = client.end(0);
    ASSERT_NE(end, nullptr);
    EXPECT_EQ(end->trailers_.size(), std::size_t{1});
    EXPECT_TRUE(end->field("x-checksum") == std::string_view("c2f1"));
}

// RFC 9114 §4.1 and RFC 9530 §2: a Content-Digest trailer covers the DATA
// on its response stream, even when a separate response finishes in between.
TEST(Ruvia, http3_content_digest_trailer_stays_with_interleaved_streaming_response) {
    http3_peers peers;
    constexpr ruvia::http_stream_id digest_stream = 0;
    constexpr ruvia::http_stream_id other_stream = 4;
    constexpr std::array te{ruvia::http_header_view{"TE", "trailers"}};
    auto request = get_request_head;
    request.headers_ = te;
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(digest_stream, request, true, server));
    ASSERT_TRUE(peers.send_request(other_stream, get_request_head, true, server));

    ruvia::http_response streaming;
    streaming.header("Content-Length", "6");
    streaming.header("Trailer", "Content-Digest");
    ASSERT_TRUE(peers.server_.submit_streaming_response_head(digest_stream, std::move(streaming), ruvia::http_response_trailer_intent::present).has_value());
    ASSERT_EQ(peers.server_.submit_data(digest_stream, "abc").consumed_bytes_, std::size_t{3});
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.sequence_, "HD");
    EXPECT_EQ(client.headers_.front().stream_id_, digest_stream);
    EXPECT_EQ(client.headers_.front().field("content-length"), "6");
    EXPECT_EQ(client.headers_.front().field("trailer"), "Content-Digest");
    EXPECT_FALSE(client.headers_.front().field("content-digest").has_value());
    EXPECT_EQ(client.data(digest_stream), "abc");

    ruvia::http_response other;
    other.body("side");
    const auto other_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, other);
    ASSERT_TRUE(peers.server_.submit_response_head(other_stream, other, other_plan).has_value());
    ASSERT_EQ(peers.server_.submit_data(other_stream, other.body()).consumed_bytes_, std::size_t{4});
    ASSERT_EQ(peers.server_.finish_stream(other_stream), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.sequence_, "HDHDE");
    EXPECT_EQ(client.headers_.back().stream_id_, other_stream);
    EXPECT_EQ(client.data(other_stream), "side");
    ASSERT_NE(client.end(other_stream), nullptr);
    EXPECT_TRUE(client.end(other_stream)->trailers_.empty());
    EXPECT_FALSE(client.ended(digest_stream));

    // SHA-256 of "abcdef"; queue the trailer before the final DATA is relayed.
    constexpr std::string_view digest = "sha-256=:vvV+x/U6bUC+tkCngKY5yDvCmsipgW8fxsXG3Nk8RyE=:";
    constexpr std::array fields{ruvia::http_header_view{"Content-Digest", digest}};
    const auto trailers = ruvia::validate_http_response_trailers(fields);
    EXPECT_EQ(peers.server_.finish_response(digest_stream, trailers), ruvia::http_finish_status::invalid_message);
    ASSERT_EQ(peers.server_.submit_data(digest_stream, "def").consumed_bytes_, std::size_t{3});
    ASSERT_EQ(peers.server_.finish_response(digest_stream, trailers), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.sequence_, "HDHDEDE");
    EXPECT_EQ(client.data(digest_stream), "abcdef");
    ASSERT_NE(client.end(digest_stream), nullptr);
    EXPECT_EQ(client.end(digest_stream)->field("content-digest"), digest);
    EXPECT_TRUE(client.transport_actions_.empty());
    EXPECT_FALSE(peers.client_.connection_error().has_value());
}

// RFC 9114 §4.1: interim responses precede the final head on the same stream.
TEST(Ruvia, http3_interim_response_precedes_final_head) {
    http3_peers peers;
    http3_event_log request;
    EXPECT_TRUE(peers.send_request(0, get_request_head, true, request));

    const std::array links{ruvia::http_header_view{"Link", "</style.css>; rel=preload; as=style"}};
    const ruvia::http_interim_response_head early_hints(ruvia::http_status::early_hints, std::span<const ruvia::http_header_view>(links));
    EXPECT_TRUE(peers.server_.submit_interim_response_head(0, early_hints) == ruvia::http_submit_status::accepted);

    ruvia::http_response response;
    response.body("page");
    const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    EXPECT_TRUE(peers.server_.submit_response_head(0, response, plan).has_value());
    // Once the final head is committed no interim response may follow.
    EXPECT_TRUE(peers.server_.submit_interim_response_head(0, early_hints) == ruvia::http_submit_status::invalid_state);
    EXPECT_TRUE(peers.server_.submit_data(0, "page").consumed_bytes_ == 4);
    EXPECT_TRUE(peers.server_.finish_stream(0) == ruvia::http_finish_status::accepted);

    http3_event_log client;
    EXPECT_TRUE(peers.to_client(client));
    EXPECT_EQ(client.sequence_, std::string("HHDE"));
    EXPECT_EQ(client.headers_.size(), std::size_t{2});
    if (client.headers_.size() != 2) {
        return;
    }
    EXPECT_TRUE(client.headers_[0].status_ && client.headers_[0].status_->value() == 103);
    EXPECT_TRUE(client.headers_[0].field("link") == std::string_view("</style.css>; rel=preload; as=style"));
    EXPECT_TRUE(!client.headers_[0].stream_ended_);
    EXPECT_TRUE(client.headers_[1].status_ && client.headers_[1].status_->value() == 200);
    EXPECT_TRUE(client.headers_[1].field("content-length") == std::string_view("4"));
    EXPECT_EQ(client.data(0), std::string("page"));
}

TEST(Ruvia, http3_interim_response_is_closed_after_peer_stops_response) {
    http3_peers peers;
    http3_event_log request;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));
    ASSERT_EQ(peers.client_.shutdown_stream_read(0), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.server_.shutdown_stream_write(0, ruvia::http3_error_code::request_cancelled), ruvia::http3_transport_status::accepted);
    const auto peer_stop = peers.server_.next_event();
    ASSERT_TRUE(peer_stop);
    ASSERT_NE(peer_stop->transport_action(), nullptr);
    EXPECT_EQ(peer_stop->transport_action()->action(), ruvia::http3_transport_action::stop_sending);
    EXPECT_EQ(peers.server_.submit_interim_response_head(0, ruvia::http_interim_response_head(ruvia::http_status::early_hints)), ruvia::http_submit_status::closed);

    ASSERT_TRUE(peers.send_request(4, get_request_head, true, request));
    ASSERT_TRUE(submit_no_content_response(peers.server_, 4).has_value());
    http3_event_log response;
    ASSERT_TRUE(peers.to_client(response));
    EXPECT_EQ(response.sequence_, "HE");
    ASSERT_EQ(response.headers_.size(), 1u);
    EXPECT_EQ(response.headers_.front().stream_id_, 4u);
    EXPECT_NE(response.end(4), nullptr);
}

TEST(Ruvia, http3_early_complete_response_survives_stop_sending_for_request) {
    http3_peers peers;
    http3_event_log request;
    ASSERT_TRUE(peers.send_request(0, ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::streaming(6)}, false, request));
    ASSERT_EQ(peers.client_.submit_data(0, "abc").consumed_bytes_, 3u);
    std::vector<http3_withheld_acknowledgement> withheld;
    ASSERT_TRUE(relay_http3(peers.client_, peers.server_, request, peers.timestamp_, &withheld));
    EXPECT_EQ(request.sequence_, "HD");
    EXPECT_EQ(request.data(0), "abc");
    ASSERT_EQ(peers.client_.submit_data(0, "def").consumed_bytes_, 3U);
    ASSERT_EQ(peers.server_.shutdown_stream_read(0), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.client_.shutdown_stream_write(0, ruvia::http3_error_code::no_error), ruvia::http3_transport_status::accepted);
    EXPECT_EQ(peers.client_.unacknowledged_data_bytes(0), 3U);
    ASSERT_TRUE(acknowledge_http3(peers.client_, withheld));
    EXPECT_EQ(peers.client_.unacknowledged_data_bytes(0), 0U);

    http3_event_log response;
    while (auto event = peers.client_.next_event()) {
        response(*event);
    }
    EXPECT_EQ(response.sequence_, "T");
    ruvia::http_response head;
    head.status(ruvia::http_status::no_content);
    ASSERT_TRUE(peers.server_.submit_response_head(0, head, ruvia::plan_buffered_http_response_write(ruvia::http_known_method::post, head)).has_value());
    ASSERT_TRUE(peers.to_client(response));
    EXPECT_EQ(response.sequence_, "THE");
    ASSERT_EQ(response.headers_.size(), 1u);
    EXPECT_TRUE(response.headers_.front().status_ && response.headers_.front().status_->value() == 204);
    EXPECT_TRUE(response.headers_.front().stream_ended_);
    EXPECT_NE(response.end(0), nullptr);
}

// submit_data() holds at most max_stream_output_bytes_ unacknowledged DATA per
// stream; acknowledgements free the budget and delivery stays in order.
TEST(Ruvia, http3_submit_data_is_bounded_by_unacknowledged_output) {
    http3_peers peers({.max_stream_output_bytes_ = 8});
    http3_event_log request;
    EXPECT_TRUE(peers.send_request(0, get_request_head, true, request));

    ruvia::http_response head;
    EXPECT_TRUE(peers.server_.submit_streaming_response_head(0, std::move(head), ruvia::http_response_trailer_intent::none).has_value());

    constexpr std::string_view payload = "abcdefghijklmnopqrst";
    const auto first = peers.server_.submit_data(0, payload);
    EXPECT_TRUE(first.status_ == ruvia::http_data_submit_status::backpressured);
    EXPECT_EQ(first.consumed_bytes_, std::size_t{8});
    const auto blocked = peers.server_.submit_data(0, payload.substr(8));
    EXPECT_TRUE(blocked.status_ == ruvia::http_data_submit_status::backpressured);
    EXPECT_EQ(blocked.consumed_bytes_, std::size_t{0});
    EXPECT_EQ(peers.server_.unacknowledged_data_bytes(0), std::size_t{8});

    // Delivery alone frees nothing: the budget waits for the acknowledgement.
    http3_event_log client;
    std::vector<http3_withheld_acknowledgement> withheld;
    EXPECT_TRUE(peers.to_client(client, &withheld));
    EXPECT_EQ(client.data(0), std::string(payload.substr(0, 8)));
    EXPECT_EQ(peers.server_.unacknowledged_data_bytes(0), std::size_t{8});
    EXPECT_TRUE(peers.server_.submit_data(0, payload.substr(8)).status_ == ruvia::http_data_submit_status::backpressured);

    EXPECT_TRUE(acknowledge_http3(peers.server_, withheld));
    EXPECT_EQ(peers.server_.unacknowledged_data_bytes(0), std::size_t{0});
    const auto second = peers.server_.submit_data(0, payload.substr(8));
    EXPECT_TRUE(second.status_ == ruvia::http_data_submit_status::backpressured);
    EXPECT_EQ(second.consumed_bytes_, std::size_t{8});
    EXPECT_EQ(peers.server_.unacknowledged_data_bytes(0), std::size_t{8});

    EXPECT_TRUE(peers.to_client(client));
    EXPECT_EQ(peers.server_.unacknowledged_data_bytes(0), std::size_t{0});
    const auto third = peers.server_.submit_data(0, payload.substr(16));
    EXPECT_TRUE(third.status_ == ruvia::http_data_submit_status::complete);
    EXPECT_EQ(third.consumed_bytes_, std::size_t{4});
    EXPECT_TRUE(peers.server_.finish_stream(0) == ruvia::http_finish_status::accepted);
    EXPECT_TRUE(peers.to_client(client));

    EXPECT_EQ(client.data(0), std::string(payload));
    EXPECT_TRUE(client.ended(0));
    EXPECT_EQ(peers.server_.unacknowledged_data_bytes(0), std::size_t{0});
}

TEST(Ruvia, http3_appending_during_an_output_offer_preserves_the_borrow_and_fin) {
    http3_peers peers;
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, get_request_head, false, server));

    auto& client = peers.client_;
    const std::string prefix(80, 'a');
    ASSERT_EQ(client.submit_data(0, "abc").consumed_bytes_, 3U);
    ASSERT_EQ(client.submit_data(0, prefix).consumed_bytes_, prefix.size());
    ruvia::http3_stream_output offer;
    ASSERT_EQ(client.peek_output(1024, offer).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(offer.stream_id_, 0U);
    ASSERT_FALSE(offer.fin_);

    // QUIC has not committed this offer. Subsequent writes must not extend
    // it in place or invalidate its buffers, including on a storage spill.
    const std::string middle(256, 'b');
    ASSERT_EQ(client.submit_data(0, middle).consumed_bytes_, middle.size());
    ASSERT_EQ(client.submit_data(0, std::string("c\0d", 3)).consumed_bytes_, 3U);
    const std::string tail(4096, 'e');
    constexpr std::size_t write_size = 16;
    for (std::size_t offset = 0; offset < tail.size(); offset += write_size) {
        const auto end = offset + write_size == tail.size() ? ruvia::http_stream_end::end_stream : ruvia::http_stream_end::keep_open;
        ASSERT_EQ(client.submit_data(0, std::string_view(tail).substr(offset, write_size), end).consumed_bytes_, write_size);
    }

    const auto offered = offer.byte_size();
    ASSERT_EQ(client.commit_output(0, offered), ruvia::http3_transport_status::accepted);
    for (std::size_t i = 0; i < offer.buffer_count_; ++i) {
        ASSERT_EQ(receive_http3_wire(peers.server_, 0, ruvia::as_chars(offer.buffers_[i]), false, peers.timestamp_, server).status_, ruvia::http3_transport_status::accepted);
    }
    ASSERT_EQ(client.acknowledge_output(0, offered), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(relay_http3(client, peers.server_, server, peers.timestamp_, nullptr, 97));
    EXPECT_EQ(server.data(0), "abc" + prefix + middle + std::string("c\0d", 3) + tail);
    EXPECT_TRUE(server.ended(0));
    EXPECT_EQ(client.unacknowledged_data_bytes(0), 0U);
}

TEST(Ruvia, http3_partial_body_ack_preserves_later_chunks_and_reset_discards_only_unsent_data) {
    http3_peers peers({}, {.max_stream_output_bytes_ = 8});
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, get_request_head, false, server));

    std::string prefix("a\0b", 3);
    ASSERT_EQ(peers.client_.submit_data(0, prefix).consumed_bytes_, 3U);
    prefix.assign("xxx");
    ASSERT_EQ(peers.client_.submit_data(0, ruvia::outbound_bytes("cd")).consumed_bytes_, 2U);
    const auto suffix = ruvia::as_bytes("efg");
    ASSERT_EQ(peers.client_.submit_data(0, std::vector<std::byte>(suffix.begin(), suffix.end())).consumed_bytes_, 3U);
    std::vector<http3_withheld_acknowledgement> withheld;
    ASSERT_TRUE(relay_http3(peers.client_, peers.server_, server, peers.timestamp_, &withheld));
    ASSERT_EQ(server.data(0), std::string("a\0bcdefg", 8));

    std::size_t wire_bytes = 0;
    for (const auto& ack : withheld) {
        ASSERT_EQ(ack.stream_id_, 0U);
        wire_bytes += ack.bytes_;
    }
    // Leave two bytes of the vector in flight while queuing more data.
    ASSERT_GE(wire_bytes, 8U);
    ASSERT_EQ(peers.client_.acknowledge_output(0, wire_bytes - 2), ruvia::http3_transport_status::accepted);
    EXPECT_EQ(peers.client_.available_output_bytes(0), 6U);
    ASSERT_EQ(peers.client_.submit_data(0, "hij").consumed_bytes_, 3U);
    ASSERT_EQ(peers.client_.acknowledge_output(0, 2), ruvia::http3_transport_status::accepted);
    withheld.clear();
    ASSERT_TRUE(relay_http3(peers.client_, peers.server_, server, peers.timestamp_, &withheld));
    EXPECT_EQ(server.data(0), std::string("a\0bcdefghij", 11));

    ASSERT_EQ(peers.client_.submit_data(0, "kl").consumed_bytes_, 2U);
    ASSERT_EQ(peers.client_.shutdown_stream_write(0), ruvia::http3_transport_status::accepted);
    EXPECT_EQ(peers.client_.unacknowledged_data_bytes(0), 3U);
    ASSERT_TRUE(acknowledge_http3(peers.client_, withheld));
    EXPECT_EQ(peers.client_.unacknowledged_data_bytes(0), 0U);
}

TEST(Ruvia, http3_rolling_acks_keep_later_data_pinned_across_a_write_reset) {
    http3_peers peers;
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, get_request_head, false, server));
    auto& client = peers.client_;

    // Keep one delivery in flight. Grow the backlog after the ACK window
    // has slid, then cancel a second burst before the reader sees it.
    std::vector<http3_withheld_acknowledgement> in_flight;
    std::string expected;
    constexpr unsigned burst = 64;
    for (unsigned round = 0; round <= burst; ++round) {
        const auto count = round == burst ? burst : 1U;
        for (unsigned i = 0; i < count; ++i) {
            const auto value = static_cast<unsigned char>(expected.size());
            expected.push_back(static_cast<char>(value));
            ASSERT_EQ(client.submit_data(0, std::vector<std::byte>{std::byte{value}}).consumed_bytes_, 1U);
        }
        std::vector<http3_withheld_acknowledgement> next;
        ASSERT_TRUE(relay_http3(client, peers.server_, server, peers.timestamp_, &next));
        ASSERT_TRUE(acknowledge_http3(client, in_flight));
        in_flight = std::move(next);
        ASSERT_EQ(client.unacknowledged_data_bytes(0), count);
    }
    EXPECT_EQ(server.data(0), expected);

    for (unsigned i = 0; i < burst; ++i) {
        ASSERT_EQ(client.submit_data(0, std::string(64, 'x')).consumed_bytes_, 64U);
    }
    ASSERT_EQ(client.shutdown_stream_write(0), ruvia::http3_transport_status::accepted);
    EXPECT_EQ(client.unacknowledged_data_bytes(0), burst);
    ASSERT_TRUE(acknowledge_http3(client, in_flight));
    EXPECT_EQ(client.unacknowledged_data_bytes(0), 0U);
}

TEST(Ruvia, http3_transport_backpressure_preserves_data_trailers_and_fin) {
    http3_peers peers({.max_stream_output_bytes_ = 4}, {.qpack_max_dtable_capacity_ = 0});
    constexpr std::array te{ruvia::http_header_view{"TE", "trailers"}};
    auto request = get_request_head;
    request.headers_ = te;
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, request, true, server));
    ASSERT_TRUE(peers.send_request(4, get_request_head, true, server));

    ruvia::http_response response;
    response.header("Content-Length", "8");
    response.header("Trailer", "ETag");
    ASSERT_TRUE(peers.server_.submit_streaming_response_head(0, std::move(response), ruvia::http_response_trailer_intent::present).has_value());
    const auto first = peers.server_.submit_data(0, "abcdefgh");
    ASSERT_EQ(first.status_, ruvia::http_data_submit_status::backpressured);
    ASSERT_EQ(first.consumed_bytes_, std::size_t{4});
    http3_event_log client;
    std::vector<http3_withheld_acknowledgement> withheld;
    ASSERT_TRUE(peers.to_client(client, &withheld));
    EXPECT_EQ(client.data(0), "abcd");
    EXPECT_EQ(peers.server_.submit_data(0, "efgh").consumed_bytes_, std::size_t{0});
    ASSERT_TRUE(acknowledge_http3(peers.server_, withheld));
    withheld.clear();

    ASSERT_EQ(peers.server_.block_stream(0), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.server_.submit_data(0, "efgh").consumed_bytes_, std::size_t{4});
    ASSERT_TRUE(peers.to_client(client, &withheld));
    EXPECT_EQ(client.data(0), "abcd");
    ASSERT_EQ(peers.server_.unblock_stream(0), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.to_client(client, &withheld));
    EXPECT_EQ(client.data(0), "abcdefgh");

    constexpr std::array fields{ruvia::http_header_view{"ETag", "\"result\""}};
    ASSERT_EQ(peers.server_.block_stream(0), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.server_.finish_response(0, ruvia::validate_http_response_trailers(fields)), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(submit_no_content_response(peers.server_, 4).has_value());
    ASSERT_TRUE(peers.to_client(client, &withheld));
    EXPECT_TRUE(client.ended(4));
    ASSERT_FALSE(client.ended(0));

    // The transport accepts only a prefix of the trailing HEADERS offer.
    ASSERT_EQ(peers.server_.unblock_stream(0), ruvia::http3_transport_status::accepted);
    ruvia::http3_stream_output output;
    ASSERT_EQ(peers.server_.peek_output(64 * 1024, output).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(output.stream_id_, 0);
    ASSERT_GT(output.byte_size(), std::size_t{1});
    const auto first_trailer_byte = output.buffers_.front().first(1);
    ASSERT_EQ(peers.server_.commit_output(0, first_trailer_byte.size()), ruvia::http3_transport_status::accepted);
    withheld.push_back({0, first_trailer_byte.size()});
    ASSERT_EQ(peers.client_.read_stream(0, first_trailer_byte, ruvia::http_stream_end::keep_open, peers.timestamp_++).status_, ruvia::http3_transport_status::accepted);
    EXPECT_FALSE(peers.client_.next_event().has_value());
    ASSERT_EQ(peers.server_.block_stream(0), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.to_client(client, &withheld));
    ASSERT_FALSE(client.ended(0));
    ASSERT_EQ(peers.server_.unblock_stream(0), ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.to_client(client, &withheld));
    ASSERT_NE(client.end(0), nullptr);
    EXPECT_EQ(client.end(0)->field("etag"), "\"result\"");
    EXPECT_EQ(client.data(0), "abcdefgh");
    EXPECT_EQ(peers.server_.unacknowledged_data_bytes(0), std::size_t{4});
    ASSERT_TRUE(acknowledge_http3(peers.server_, withheld));
    EXPECT_EQ(peers.server_.unacknowledged_data_bytes(0), std::size_t{0});
}

TEST(Ruvia, http3_connect_response_has_no_content_framing_and_preserves_half_close) {
    http3_peers peers;
    ASSERT_TRUE(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "CONNECT", .authority_ = "echo.test:443"}) == ruvia::http_submit_status::accepted);
    http3_event_log server;
    ASSERT_TRUE(peers.to_server(server));
    ruvia::http_response response;
    response.status(ruvia::http_status::ok);
    response.header("content-length", "0");
    EXPECT_TRUE(peers.server_.submit_connect_response_head(0, response) == ruvia::http_submit_status::invalid_message);
    ruvia::http_response accepted;
    accepted.status(ruvia::http_status::ok);
    EXPECT_TRUE(peers.server_.submit_connect_response_head(0, accepted) == ruvia::http_submit_status::accepted);
    http3_event_log client;
    EXPECT_TRUE(peers.to_client(client));
    EXPECT_TRUE(client.headers_.size() == 1 && !client.headers_[0].stream_ended_ && !client.headers_[0].field("content-length") && !client.headers_[0].field("transfer-encoding"));
    constexpr std::array trailers{ruvia::http_header_view{"ETag", "\"tunnel\""}};
    const auto response_trailers = ruvia::validate_http_response_trailers(trailers);
    EXPECT_EQ(peers.client_.finish_request(0, trailers), ruvia::http_finish_status::invalid_message);
    EXPECT_EQ(peers.server_.finish_response(0, response_trailers), ruvia::http_finish_status::invalid_message);
    EXPECT_TRUE(peers.client_.submit_data(0, "request").consumed_bytes_ == 7);
    EXPECT_TRUE(peers.client_.finish_stream(0) == ruvia::http_finish_status::accepted);
    EXPECT_TRUE(peers.to_server(server));
    EXPECT_TRUE(server.data(0) == "request" && server.tunnel_ended(0));
    EXPECT_TRUE(peers.server_.submit_data(0, "reply").consumed_bytes_ == 5);
    EXPECT_TRUE(peers.server_.finish_stream(0) == ruvia::http_finish_status::accepted);
    EXPECT_TRUE(peers.to_client(client));
    EXPECT_TRUE(client.data(0) == "reply" && client.tunnel_ended(0));
}

TEST(Ruvia, http3_websocket_extended_connect_commits_negotiated_200) {
    http3_peers peers({.enable_connect_protocol_ = true});
    http3_event_log client;
    EXPECT_TRUE(peers.to_client(client));
    constexpr std::array fields{ruvia::http_header_view{"sec-websocket-version", "13"}};
    ASSERT_TRUE(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "CONNECT", .protocol_ = "websocket", .authority_ = "example.test", .target_ = "/ws", .headers_ = fields}) == ruvia::http_submit_status::accepted);
    std::optional<ruvia::http_stream_request_head_event> head;
    EXPECT_TRUE(peers.to_server([&](ruvia::http3_event& event) {
        if (auto* received = event.request_head()) {
            head.emplace(std::move(*received));
        }
    }));
    EXPECT_TRUE(head.has_value());
    if (!head) {
        return;
    }
    const auto request = head->build_request();
    const auto validation = peers.server_.validate_websocket_handshake(0, request);
    EXPECT_TRUE(validation.has_value());
    // RFC 9114 §4.2.2 charges names and values plus 32 bytes per field,
    // including :status, not the HTTP/1 status line and upgrade fields.
    constexpr std::string_view name = "x-budget";
    constexpr auto exact_size = ruvia::max_http_header_bytes - name.size() - std::string_view(":status").size() - std::string_view("200").size() - 2U * 32U;
    const std::string value(exact_size + 1, 'a');
    const std::array over_budget{ruvia::http_header_view{name, value}};
    const auto rejected = peers.server_.submit_websocket_handshake(0, request, validation, {.response_headers_ = over_budget});
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.error(), ruvia::http_response_head_error::invalid_message);
    const std::string_view exact(value.data(), exact_size);
    const std::array fits{ruvia::http_header_view{name, exact}};
    ASSERT_TRUE(peers.server_.submit_websocket_handshake(0, request, validation, {.response_headers_ = fits}).has_value());
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.headers_.size(), 1U);
    const auto& response = client.headers_.front();
    ASSERT_TRUE(response.status_.has_value());
    EXPECT_EQ(response.status_->value(), 200);
    EXPECT_FALSE(response.field("content-length"));
    EXPECT_FALSE(response.field("sec-websocket-accept"));
    EXPECT_EQ(response.field(name), exact);
}

TEST(Ruvia, http3_websocket_bootstrap_requires_a_pending_open_stream) {
    enum class termination : std::uint8_t { fin_with_head,
        fin_after_head,
        receive_reset,
        send_stop,
        send_stop_before_head,
        rejected };
    for (const auto cause : {termination::fin_with_head, termination::fin_after_head, termination::receive_reset, termination::send_stop, termination::send_stop_before_head, termination::rejected}) {
        SCOPED_TRACE(static_cast<unsigned>(cause));
        http3_peers peers({.enable_connect_protocol_ = true});
        http3_event_log client;
        ASSERT_TRUE(peers.to_client(client));
        const ruvia::websocket_client_negotiation negotiation(ruvia::websocket_client_negotiation_config_view{});
        ASSERT_EQ(peers.client_.submit_websocket_request_head(0, negotiation, "https", "example.test", "/ws"), ruvia::http_submit_status::accepted);
        if (cause == termination::fin_with_head) {
            ASSERT_EQ(peers.client_.finish_stream(0), ruvia::http_finish_status::accepted);
        } else if (cause == termination::send_stop_before_head) {
            ASSERT_EQ(peers.server_.shutdown_stream_write(0, ruvia::http3_error_code::no_error), ruvia::http3_transport_status::accepted);
            ASSERT_TRUE(peers.server_.next_event().has_value());
        }
        std::optional<ruvia::http_stream_request_head_event> head;
        ASSERT_TRUE(peers.to_server([&](ruvia::http3_event& event) {
            if (auto* received = event.request_head()) {
                head.emplace(std::move(*received));
            }
        }));
        ASSERT_TRUE(head.has_value());
        const auto request = head->build_request();
        const auto validation = peers.server_.validate_websocket_handshake(0, request);
        const bool open_before_transition = cause != termination::fin_with_head && cause != termination::send_stop_before_head;
        ASSERT_EQ(validation.has_value(), open_before_transition);
        switch (cause) {
            case termination::fin_with_head:
            case termination::send_stop_before_head:
                break;
            case termination::fin_after_head: {
                ASSERT_EQ(peers.client_.finish_stream(0), ruvia::http_finish_status::accepted);
                http3_event_log server;
                ASSERT_TRUE(peers.to_server(server));
                break;
            }
            case termination::receive_reset:
                ASSERT_EQ(peers.server_.shutdown_stream_read(0, ruvia::http3_error_code::no_error), ruvia::http3_transport_status::accepted);
                break;
            case termination::send_stop:
                ASSERT_EQ(peers.server_.shutdown_stream_write(0, ruvia::http3_error_code::no_error), ruvia::http3_transport_status::accepted);
                break;
            case termination::rejected: {
                ruvia::http_response response;
                response.status(ruvia::http_status::forbidden);
                const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::connect, response);
                ASSERT_TRUE(peers.server_.submit_response_head(0, response, plan).has_value());
                break;
            }
        }
        const auto revalidated = peers.server_.validate_websocket_handshake(0, request);
        ASSERT_FALSE(revalidated.has_value());
        EXPECT_EQ(revalidated.error(), ruvia::websocket_handshake_error::invalid_request);
        const auto submitted = peers.server_.submit_websocket_handshake(0, request, validation);
        ASSERT_FALSE(submitted.has_value());
        EXPECT_EQ(submitted.error(), cause == termination::send_stop || cause == termination::send_stop_before_head ? ruvia::http_response_head_error::closed : ruvia::http_response_head_error::invalid_state);
    }
}

TEST(Ruvia, http3_client_processes_600_to_999_statuses_as_server_errors) {
    for (const unsigned code : {600U, 999U}) {
        SCOPED_TRACE(code);
        http3_peers peers;
        http3_event_log server;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
        std::string digits(3, '0');
        digits[0] = static_cast<char>('0' + code / 100);
        digits[1] = static_cast<char>('0' + code / 10 % 10);
        digits[2] = static_cast<char>('0' + code % 10);
        std::string wire;
        append_http3_wire_headers(wire, {{":status", digits}, {"content-length", "3"}});
        append_http3_wire_frame(wire, 0, "err");
        http3_event_log client;
        ASSERT_TRUE(receive_http3_wire_response(peers, 0, wire, true, client).status_ == ruvia::http3_transport_status::accepted);
        ASSERT_EQ(client.headers_.size(), std::size_t{1});
        ASSERT_TRUE(client.headers_[0].status_.has_value());
        EXPECT_EQ(client.headers_[0].status_->value(), code);
        EXPECT_TRUE(client.headers_[0].status_->status() == ruvia::http_status::internal_server_error);
        EXPECT_FALSE(client.headers_[0].field(":status").has_value());
        EXPECT_EQ(client.data(0), "err");
        EXPECT_TRUE(client.ended(0));
        EXPECT_TRUE(client.transport_actions_.empty());
        EXPECT_FALSE(peers.client_.connection_error().has_value());
    }
}

// The official nghttp3 dependency rejects 000..099 before the application
// callback. Keep this explicitly accepted dependency exception visible.
TEST(Ruvia, http3_official_nghttp3_rejects_000_to_099_before_publishing_client_heads) {
    for (const std::string_view digits : {"000", "099"}) {
        SCOPED_TRACE(digits);
        http3_peers peers;
        http3_event_log server;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
        std::string wire;
        append_http3_wire_headers(wire, {{":status", digits}});
        http3_event_log client;
        const auto result = receive_http3_wire_response(peers, 0, wire, true, client);
        EXPECT_TRUE(client.headers_.empty());
        EXPECT_FALSE(client.ended(0));
        EXPECT_TRUE(rejected_http3_message(result, peers.client_, client, 0));
    }
}

TEST(Ruvia, http3_client_rejects_invalid_response_heads_before_publication) {
    const std::vector<std::vector<http3_wire_field>> invalid_heads{
        {{":status", "101"}},
        {{":status", "20"}},
        {{":status", "2x0"}},
        {{":status", " 200"}},
        {{"x-before", "value"}, {":status", "200"}},
        {{":status", "200"}, {":status", "204"}},
        {{":method", "GET"}, {":status", "200"}},
        {{"x-no-status", "value"}},
        {{":status", "200"}, {"connection", "close"}},
        {{":status", "200"}, {"transfer-encoding", "chunked"}},
        {{":status", "200"}, {"content-length", "bad"}},
        {{":status", "200"}, {"content-length", "2"}, {"content-length", "3"}},
    };
    for (std::size_t index = 0; index < invalid_heads.size(); ++index) {
        SCOPED_TRACE(index);
        http3_peers peers;
        http3_event_log server;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
        std::string wire;
        append_http3_wire_headers(wire, invalid_heads[index]);
        http3_event_log client;
        const auto result = receive_http3_wire_response(peers, 0, wire, true, client);
        EXPECT_TRUE(client.headers_.empty());
        EXPECT_FALSE(client.ended(0));
        EXPECT_TRUE(rejected_http3_message(result, peers.client_, client, 0));
    }
}

TEST(Ruvia, http3_client_validates_interim_final_and_retained_trailer_fields_on_wire) {
    http3_peers peers;
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
    std::string wire;
    append_http3_wire_headers(wire, {{":status", "103"}, {"link", "</style.css>; rel=preload"}});
    append_http3_wire_headers(wire, {{":status", "200"}, {"content-length", "3"}, {"x-head", "valid"}});
    append_http3_wire_frame(wire, 0, "abc");
    append_http3_wire_headers(wire, {{"content-length", "999"}, {"host", "wrong.test"}, {"x-checksum", "sha-256=abc"}, {"server-timing", "db;dur=5"}});
    http3_event_log client;
    ASSERT_TRUE(receive_http3_wire_response(peers, 0, wire, true, client).status_ == ruvia::http3_transport_status::accepted);
    ASSERT_EQ(client.headers_.size(), std::size_t{2});
    ASSERT_TRUE(client.headers_[0].status_.has_value());
    ASSERT_TRUE(client.headers_[1].status_.has_value());
    EXPECT_EQ(client.headers_[0].status_->value(), 103);
    EXPECT_EQ(client.headers_[1].status_->value(), 200);
    EXPECT_TRUE(client.headers_[1].field("x-head") == "valid");
    // RFC 9110 §6.5.1: fields forbidden in trailers are discarded.
    const auto* end = client.end(0);
    ASSERT_NE(end, nullptr);
    EXPECT_EQ(end->trailers_.size(), std::size_t{2});
    EXPECT_FALSE(end->field("content-length").has_value());
    EXPECT_FALSE(end->field("host").has_value());
    EXPECT_TRUE(end->field("x-checksum") == "sha-256=abc");
    EXPECT_TRUE(end->field("server-timing") == "db;dur=5");
    EXPECT_EQ(client.data(0), "abc");
    EXPECT_EQ(client.sequence_, "HHDE");
    EXPECT_TRUE(client.transport_actions_.empty());
}

TEST(Ruvia, http3_response_trailers_are_published_at_separate_fin) {
    http3_peers peers;
    constexpr std::array te{ruvia::http_header_view{"TE", "trailers"}};
    auto request = get_request_head;
    request.headers_ = te;
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, request, true, server));
    ASSERT_TRUE(peers.send_request(4, request, true, server));

    std::string wire;
    append_http3_wire_headers(wire, {{":status", "200"}, {"content-length", "3"}, {"trailer", "etag"}});
    append_http3_wire_frame(wire, 0, "abc");
    append_http3_wire_headers(wire, {{"etag", "\"abc\""}});
    http3_event_log client;
    ASSERT_EQ(receive_http3_wire_response(peers, 0, wire, false, client).status_, ruvia::http3_transport_status::accepted);
    EXPECT_EQ(client.sequence_, "HD");
    EXPECT_EQ(client.data(0), "abc");
    EXPECT_FALSE(client.ended(0));
    EXPECT_FALSE(peers.client_.header_block_in_progress());

    // Both sections are complete before either FIN. End the streams in
    // reverse order; each must retain its own trailers, not the last decoded.
    wire.clear();
    append_http3_wire_headers(wire, {{":status", "200"}, {"trailer", "etag"}});
    append_http3_wire_headers(wire, {{"etag", "\"other\""}});
    ASSERT_EQ(receive_http3_wire_response(peers, 4, wire, false, client).status_, ruvia::http3_transport_status::accepted);
    EXPECT_FALSE(peers.client_.header_block_in_progress());
    ASSERT_EQ(client.sequence_, "HDH");
    ASSERT_EQ(receive_http3_wire_response(peers, 4, {}, true, client).status_, ruvia::http3_transport_status::accepted);
    ASSERT_NE(client.end(4), nullptr);
    EXPECT_EQ(client.end(4)->field("etag"), "\"other\"");
    EXPECT_FALSE(client.ended(0));
    ASSERT_EQ(receive_http3_wire_response(peers, 0, {}, true, client).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(client.sequence_, "HDHEE");
    ASSERT_NE(client.end(0), nullptr);
    EXPECT_EQ(client.end(0)->field("etag"), "\"abc\"");
}

TEST(Ruvia, http3_client_rejects_invalid_trailer_sections_without_publishing_partial_fields) {
    const std::vector<std::vector<http3_wire_field>> invalid_trailers{
        {{"x-checksum", "valid"}, {":status", "200"}},
        {{"x-checksum", "valid"}, {":path", "/"}},
        {{"x-checksum", "valid"}, {"te", "trailers"}},
    };
    for (std::size_t index = 0; index < invalid_trailers.size(); ++index) {
        SCOPED_TRACE(index);
        http3_peers peers;
        http3_event_log server;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
        std::string wire;
        append_http3_wire_headers(wire, {{":status", "200"}, {"content-length", "3"}});
        append_http3_wire_frame(wire, 0, "abc");
        http3_event_log client;
        ASSERT_TRUE(receive_http3_wire_response(peers, 0, wire, false, client).status_ == ruvia::http3_transport_status::accepted);
        ASSERT_EQ(client.headers_.size(), std::size_t{1});
        wire.clear();
        append_http3_wire_headers(wire, invalid_trailers[index]);
        const auto result = receive_http3_wire_response(peers, 0, wire, true, client);
        EXPECT_EQ(client.headers_.size(), std::size_t{1});
        EXPECT_FALSE(client.ended(0));
        EXPECT_TRUE(rejected_http3_message(result, peers.client_, client, 0));
    }
}

TEST(Ruvia, http3_received_request_trailers_obey_shared_byte_budget) {
    for (const bool over_limit : {false, true}) {
        SCOPED_TRACE(over_limit);
        // The negotiated limit allows more than the shared trailer quota.
        http3_peers peers({.max_field_section_size_ = 2 * ruvia::max_http_header_bytes});
        http3_event_log server;
        ASSERT_TRUE(peers.send_request(0, ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::streaming()}, false, server));

        constexpr std::string_view first_name = "x-first";
        constexpr std::string_view last_name = "x-final";
        constexpr auto value_bytes = ruvia::max_http_header_bytes - first_name.size() - last_name.size() - 2 * ruvia::http_field_line_overhead - 2;
        const std::string first_value(value_bytes / 2, 'a');
        const std::string last_value(value_bytes - first_value.size() + static_cast<std::size_t>(over_limit), 'b');
        const std::array trailers{http3_wire_field{first_name, first_value}, http3_wire_field{last_name, last_value}};
        std::string wire;
        append_http3_wire_headers(wire, trailers);
        ASSERT_EQ(receive_http3_wire(peers.server_, 0, wire, true, peers.timestamp_, server).status_, ruvia::http3_transport_status::accepted);
        const auto* end = server.end(0);
        if (over_limit) {
            EXPECT_EQ(end, nullptr);
            EXPECT_TRUE(has_local_message_error(server, 0));
        } else {
            ASSERT_NE(end, nullptr);
            ASSERT_EQ(end->trailers_.size(), trailers.size());
            EXPECT_EQ(end->field(first_name), first_value);
            EXPECT_EQ(end->field(last_name), last_value);
        }
        EXPECT_FALSE(peers.server_.connection_error());
    }
}

TEST(Ruvia, http3_client_rejects_short_and_excess_content_without_publishing_completion) {
    for (const std::string_view declared : {"2", "4"}) {
        SCOPED_TRACE(declared);
        http3_peers peers;
        http3_event_log server;
        ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
        std::string wire;
        append_http3_wire_headers(wire, {{":status", "200"}, {"content-length", declared}});
        http3_event_log client;
        ASSERT_TRUE(receive_http3_wire_response(peers, 0, wire, false, client).status_ == ruvia::http3_transport_status::accepted);
        ASSERT_EQ(client.headers_.size(), std::size_t{1});
        wire.clear();
        append_http3_wire_frame(wire, 0, "abc");
        const auto result = receive_http3_wire_response(peers, 0, wire, true, client);
        EXPECT_FALSE(client.ended(0));
        EXPECT_TRUE(rejected_http3_message(result, peers.client_, client, 0));
    }
}

TEST(Ruvia, http3_core_response_validation_resets_only_the_malformed_stream) {
    http3_peers peers;
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
    ASSERT_TRUE(peers.send_request(4, get_request_head, true, server));
    std::string wire;
    // nghttp3 permits request-style TE: trailers in a response. The core's
    // response-specific rule rejects it without invalidating the codec.
    append_http3_wire_headers(wire, {{":status", "200"}, {"te", "trailers"}});
    http3_event_log client;
    const auto result = receive_http3_wire_response(peers, 0, wire, true, client);
    EXPECT_TRUE(result.status_ == ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(has_local_message_error(client, 0));
    EXPECT_TRUE(client.headers_.empty());
    EXPECT_FALSE(client.ended(0));
    EXPECT_FALSE(peers.client_.connection_error().has_value());
    wire.clear();
    append_http3_wire_headers(wire, {{":status", "200"}, {"content-length", "2"}});
    append_http3_wire_frame(wire, 0, "ok");
    EXPECT_TRUE(receive_http3_wire_response(peers, 4, wire, true, client).status_ == ruvia::http3_transport_status::accepted);
    EXPECT_EQ(client.data(4), "ok");
    EXPECT_TRUE(client.ended(4));
}

// RFC 9114 §4.1: a 1xx field section larger than the peer's
// SETTINGS_MAX_FIELD_SECTION_SIZE is a value the caller can answer, and the
// stream can still take its final response.
TEST(Ruvia, http3_interim_response_over_the_peer_field_limit_is_invalid_message) {
    http3_peers peers({}, {.max_field_section_size_ = 256});
    http3_event_log request;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, request));
    const std::string large(512, 'x');
    const std::array fields{ruvia::http_header_view{"link", large}};
    const ruvia::http_interim_response_head hints(ruvia::http_status::early_hints, std::span<const ruvia::http_header_view>(fields));
    EXPECT_EQ(peers.server_.submit_interim_response_head(0, hints), ruvia::http_submit_status::invalid_message);
    ruvia::http_response response;
    response.status(ruvia::http_status::no_content);
    ASSERT_TRUE(peers.server_.submit_response_head(0, response, ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response)).has_value());
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.headers_.size(), std::size_t{1});
    EXPECT_TRUE(client.headers_[0].status_ && client.headers_[0].status_->value() == 204);
}

// The streaming head applies the method the stream received: a HEAD
// response ends the stream with its head.
TEST(Ruvia, http3_streaming_response_head_uses_the_received_request_method) {
    http3_peers peers;
    http3_event_log request;
    ASSERT_TRUE(peers.send_request(0, head_request_head, true, request));
    ruvia::http_response head;
    head.header("content-length", "5");
    const auto submitted = peers.server_.submit_streaming_response_head(0, std::move(head));
    ASSERT_TRUE(submitted.has_value());
    EXPECT_TRUE(submitted->head_disposition() == ruvia::http_response_stream_head_disposition::message_ended);
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.headers_.size(), std::size_t{1});
    EXPECT_TRUE(client.headers_[0].stream_ended_);
    EXPECT_TRUE(client.headers_[0].field("content-length") == "5");
    EXPECT_TRUE(client.ended(0));
}

// RFC 9110 §10.1.1: the first 100 releases content held for
// Expect: 100-continue; a final head while it still waits ends the exchange.
TEST(Ruvia, http3_client_response_heads_carry_request_content_signals) {
    for (const bool continue_first : {true, false}) {
        SCOPED_TRACE(continue_first);
        http3_peers peers;
        http3_event_log request;
        ASSERT_TRUE(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::streaming(3), .expectation_ = ruvia::http_client_request_expectation::continue_}) == ruvia::http_submit_status::accepted);
        ASSERT_TRUE(peers.to_server(request));
        ASSERT_EQ(peers.server_.submit_interim_response_head(0, ruvia::http_interim_response_head(ruvia::http_status::early_hints)), ruvia::http_submit_status::accepted);
        if (continue_first) {
            ASSERT_EQ(peers.server_.submit_interim_response_head(0, ruvia::http_interim_response_head(ruvia::http_status::continue_)), ruvia::http_submit_status::accepted);
            ASSERT_EQ(peers.server_.submit_interim_response_head(0, ruvia::http_interim_response_head(ruvia::http_status::continue_)), ruvia::http_submit_status::accepted);
        }
        ruvia::http_response response;
        response.status(ruvia::http_status::no_content);
        ASSERT_TRUE(peers.server_.submit_response_head(0, response, ruvia::plan_buffered_http_response_write(ruvia::http_known_method::post, response)).has_value());
        std::vector<std::optional<ruvia::http_client_request_content_signal>> interim_signals;
        std::optional<ruvia::http_client_request_content_signal> final_signal;
        bool final_ended = false;
        ASSERT_TRUE(peers.to_client([&](ruvia::http3_event& event) {
            if (const auto* interim = event.informational_head()) {
                EXPECT_EQ(interim->head().protocol_version(), ruvia::http_protocol_version::http3);
                interim_signals.push_back(interim->request_content_signal());
            } else if (auto* head = event.response_head()) {
                final_signal = head->request_content_signal();
                final_ended = head->stream_ended();
                const auto taken = std::move(*head).take_head();
                EXPECT_EQ(taken.status(), ruvia::http_status::no_content);
            }
        }));
        EXPECT_TRUE(final_ended);
        if (continue_first) {
            ASSERT_EQ(interim_signals.size(), 3U);
            EXPECT_FALSE(interim_signals[0].has_value());
            EXPECT_EQ(interim_signals[1], ruvia::http_client_request_content_signal::continue_);
            EXPECT_FALSE(interim_signals[2].has_value());
            EXPECT_FALSE(final_signal.has_value());
        } else {
            ASSERT_EQ(interim_signals.size(), 1U);
            EXPECT_FALSE(interim_signals[0].has_value());
            EXPECT_TRUE(final_signal == ruvia::http_client_request_content_signal::exchange_complete);
        }
    }
}

// RFC 9220: the HTTP/3 convenience entry sends the negotiation's fields and
// the protocol-neutral validator accepts the server's selection.
TEST(Ruvia, http3_websocket_client_request_round_trips_the_negotiation) {
    http3_peers peers({.enable_connect_protocol_ = true});
    constexpr std::array<std::string_view, 1> subprotocols{"chat.v1"};
    const ruvia::websocket_client_negotiation negotiation({.subprotocols_ = subprotocols});
    EXPECT_EQ(peers.client_.submit_websocket_request_head(0, negotiation, "https", "example.test", "/ws"), ruvia::http_submit_status::peer_settings_pending);
    http3_event_log settings;
    ASSERT_TRUE(peers.to_client(settings));
    // A duplicate across the negotiation and application fields is still
    // one invalid offer. A rejected offer leaves this stream ID available.
    std::array<ruvia::http_header_view, 40> fields;
    fields.fill(ruvia::http_header_view{"X-Note", "note"});
    fields.front() = ruvia::http_header_view{"User-Agent", "client"};
    fields.back() = ruvia::http_header_view{"Sec-WebSocket-Protocol", "chat.v1"};
    EXPECT_EQ(peers.client_.submit_websocket_request_head(0, negotiation, "https", "example.test", "/ws", fields), ruvia::http_submit_status::invalid_message);

    std::string name = "X-Trace";
    std::string value = "request";
    fields.back() = ruvia::http_header_view{name, value};
    ASSERT_EQ(peers.client_.submit_websocket_request_head(0, negotiation, "https", "example.test", "/ws", fields), ruvia::http_submit_status::accepted);
    name.front() = 'Y';
    value.front() = 'X';
    std::optional<ruvia::http_stream_request_head_event> head;
    ASSERT_TRUE(peers.to_server([&](ruvia::http3_event& event) {
        if (auto* received = event.request_head()) {
            head.emplace(std::move(*received));
        }
    }));
    ASSERT_TRUE(head.has_value());
    const auto request = head->build_request();
    EXPECT_EQ(request.header("user-agent"), "client");
    EXPECT_EQ(request.header("x-trace"), "request");
    const auto validation = peers.server_.validate_websocket_handshake(0, request);
    ASSERT_TRUE(validation.has_value());
    ASSERT_TRUE(peers.server_.submit_websocket_handshake(0, request, validation, {.supported_subprotocols_ = subprotocols}).has_value());
    bool validated = false;
    ASSERT_TRUE(peers.to_client([&](ruvia::http3_event& event) {
        if (const auto* response = event.response_head()) {
            const auto selection = ruvia::validate_extended_connect_websocket_client_response(negotiation, response->head(), response->stream_ended() ? ruvia::http_stream_end::end_stream : ruvia::http_stream_end::keep_open);
            validated = selection && selection->selected_subprotocol_ == "chat.v1";
        }
    }));
    EXPECT_TRUE(validated);

    ASSERT_EQ(peers.client_.finish_stream(0), ruvia::http_finish_status::accepted);
    http3_event_log server;
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_TRUE(server.tunnel_ended(0));
    ASSERT_EQ(peers.server_.submit_data(0, "reply", ruvia::http_stream_end::end_stream).status_, ruvia::http_data_submit_status::complete);
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    EXPECT_EQ(client.data(0), "reply");
    EXPECT_TRUE(client.tunnel_ended(0));
}

TEST(Ruvia, http3_response_submission_validates_method_plan_and_connect_state) {
    {
        http3_peers peers;
        ASSERT_EQ(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "HEAD", .authority_ = "example.test", .target_ = "/doc"}), ruvia::http_submit_status::accepted);
        http3_event_log server;
        ASSERT_TRUE(peers.to_server(server));

        ruvia::http_response response;
        response.status(ruvia::http_status::ok);
        response.static_body(ruvia::static_text{"hello"});
        const auto mismatched_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
        const auto result = peers.server_.submit_response_head(0, response, mismatched_plan);
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error(), ruvia::http_response_head_error::response_plan_mismatch);
    }
    {
        http3_peers peers;
        ASSERT_EQ(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "CONNECT", .authority_ = "example.test:443"}), ruvia::http_submit_status::accepted);
        http3_event_log server;
        ASSERT_TRUE(peers.to_server(server));

        ruvia::http_response ok_response;
        ok_response.status(ruvia::http_status::ok);
        const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::connect, ok_response);
        const auto buffered = peers.server_.submit_response_head(0, ok_response, plan);
        ASSERT_FALSE(buffered.has_value());
        EXPECT_EQ(buffered.error(), ruvia::http_response_head_error::invalid_state);

        const auto streaming = peers.server_.submit_streaming_response_head(0, std::move(ok_response));
        ASSERT_FALSE(streaming.has_value());
        EXPECT_EQ(streaming.error(), ruvia::http_response_head_error::invalid_state);

        ruvia::http_response tunnel_ok;
        tunnel_ok.status(ruvia::http_status::ok);
        EXPECT_EQ(peers.server_.submit_connect_response_head(0, tunnel_ok), ruvia::http_submit_status::accepted);
    }
}

TEST(RuviaHttpPublicApi, http3_fingerprint_collector_formats_settings_and_pseudo_order) {
    using phase = ruvia::http3_field_observation_phase;
    ruvia::http3_fingerprint_collector collector;
    collector.observe_frame({.stream_id_ = 2, .type_ = ruvia::http3_frame_type::settings, .payload_length_ = 12});
    collector.observe_field({.stream_id_ = 0, .phase_ = phase::begin});
    for (const std::string_view pseudo : {":method", ":authority", ":scheme", ":path", ":protocol"}) {
        collector.observe_field({.stream_id_ = 0, .phase_ = phase::field, .name_ = pseudo, .value_ = "x"});
    }
    collector.observe_field({.stream_id_ = 0, .phase_ = phase::end});
    EXPECT_TRUE(collector.complete());
    EXPECT_FALSE(collector.failed());
    EXPECT_EQ(collector.fingerprint(), "4:12|0|m,a,s,p,pr");
}

TEST(Ruvia, http3_request_target_policy_preserves_utf8_and_rejects_unsafe_bytes) {
    constexpr std::string_view utf8_path = "/\xE6\x96\x87\xE6\xA1\xA3/[v1]?k=\xE5\x80\xBC|2";
    {
        http3_peers strict_peers;
        EXPECT_EQ(strict_peers.client_.submit_request_head(0, {.authority_ = "example.test", .target_ = utf8_path}), ruvia::http_submit_status::invalid_message);
        const std::vector<http3_wire_field> fields{{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", utf8_path}};
        const auto received = receive_request(strict_peers, fields, true);
        EXPECT_TRUE(rejected(received, strict_peers.server_));
    }
    {
        ruvia::http3_server_options server_opts{.request_target_policy_ = ruvia::http_request_target_policy::proxy_preserve_utf8};
        ruvia::http3_client_options client_opts{.request_target_policy_ = ruvia::http_request_target_policy::proxy_preserve_utf8};
        http3_peers proxy_peers(server_opts, client_opts);
        ASSERT_EQ(proxy_peers.client_.submit_request_head(0, {.authority_ = "example.test", .target_ = utf8_path}), ruvia::http_submit_status::accepted);
        bool saw_request = false;
        std::string received_raw_path;
        std::string received_path;
        std::string received_query;
        ASSERT_TRUE(proxy_peers.to_server([&](const ruvia::http3_event& event) {
            if (const auto* req = event.request_head()) {
                saw_request = true;
                received_raw_path.assign(req->path());
                const auto built = req->build_request();
                received_path.assign(built.path());
                received_query.assign(built.query_string());
            }
        }));
        ASSERT_TRUE(saw_request);
        EXPECT_EQ(received_raw_path, utf8_path);
        EXPECT_EQ(received_path, "/\xE6\x96\x87\xE6\xA1\xA3/[v1]");
        EXPECT_EQ(received_query, "k=\xE5\x80\xBC|2");
    }
    for (const std::string_view bad : {"relative", "/a b", "/a#frag", "/a\\b", "/%ZZ", "/%00", "/\x80"}) {
        ruvia::http3_server_options server_opts{.request_target_policy_ = ruvia::http_request_target_policy::proxy_preserve_utf8};
        ruvia::http3_client_options client_opts{.request_target_policy_ = ruvia::http_request_target_policy::proxy_preserve_utf8};
        http3_peers proxy_peers(server_opts, client_opts);
        const std::vector<http3_wire_field> fields{{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", bad}};
        const auto received = receive_request(proxy_peers, fields, true);
        EXPECT_TRUE(rejected(received, proxy_peers.server_)) << bad;
    }
    EXPECT_THROW((void)ruvia::http3_connection::server({.request_target_policy_ = static_cast<ruvia::http_request_target_policy>(99)}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http3_connection::client({.request_target_policy_ = static_cast<ruvia::http_request_target_policy>(99)}), std::invalid_argument);
}

TEST(Ruvia, http3_large_uppercase_outbound_field_names_205_data_discard_and_stream_progress) {
    http3_peers peers({.enable_connect_protocol_ = true});
    http3_event_log client_log;
    http3_event_log server_log;
    ASSERT_TRUE(peers.to_client(client_log));
    EXPECT_EQ(peers.server_.received_stream_progress(), std::uint64_t{0});

    // The caller can overwrite mixed-case names before QPACK emits the request.
    std::vector<std::string> names;
    std::vector<ruvia::http_header_view> views;
    names.reserve(24);
    views.reserve(24);
    for (std::size_t idx = 0; idx < 24; ++idx) {
        names.push_back("X-Mixed-Case-Long-Header-Name-" + std::to_string(idx));
        views.push_back({names.back(), "val"});
    }
    ASSERT_EQ(peers.client_.submit_request_head(0, {.method_ = "GET", .authority_ = "example.test", .target_ = "/reset-205", .headers_ = views}), ruvia::http_submit_status::accepted);
    for (auto& name : names) {
        std::ranges::fill(name, 'q');
    }
    ASSERT_TRUE(peers.to_server(server_log));
    EXPECT_GT(peers.server_.received_stream_progress(), std::uint64_t{0});
    ASSERT_EQ(server_log.headers_.size(), std::size_t{1});
    EXPECT_EQ(server_log.headers_[0].field("x-mixed-case-long-header-name-0"), std::optional<std::string_view>("val"));
    EXPECT_EQ(server_log.headers_[0].field("x-mixed-case-long-header-name-23"), std::optional<std::string_view>("val"));

    // RFC 9110 §15.3.6: a 205 Reset Content response produces no content on the client,
    // even if an empty DATA frame precedes stream end.
    std::string response_wire;
    const std::array<http3_wire_field, 2> fields{{{":status", "205"}, {"content-length", "0"}}};
    append_http3_wire_headers(response_wire, fields);
    append_http3_wire_frame(response_wire, 0, "");
    ASSERT_EQ(receive_http3_wire(peers.client_, 0, response_wire, true, peers.timestamp_, client_log).status_, ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(client_log.data(0).empty());
    EXPECT_TRUE(client_log.ended(0));
}

// The QUIC owner alone decides where DATA credit returns: its receive windows.
TEST(Ruvia, http3_quic_connection_rejects_a_caller_credit_sink) {
    static_assert(![]<typename options_type = ruvia::http3_quic_client_http_options> {
        return requires(options_type options) { options.received_data_credit_sink_; };
    }());
    static_assert(![]<typename options_type = ruvia::http3_quic_server_http_options> {
        return requires(options_type options) { options.received_data_credit_sink_; };
    }());
    static_assert([]<typename options_type = ruvia::http3_server_options> {
        return requires(options_type options) {
            options.received_data_credit_sink_ = static_cast<ruvia::http3_received_data_credit_sink>(nullptr);
        };
    }());
}

TEST(Ruvia, http3_fingerprint_collector_rejects_oversized_frame_without_wraparound) {
    ruvia::http3_fingerprint_collector collector({.max_frames_ = 32, .max_bytes_ = (~std::size_t{0})});
    collector.observe_frame({.stream_id_ = 2, .type_ = ruvia::http3_frame_type::settings, .payload_length_ = 16});
    ASSERT_FALSE(collector.failed());
    collector.observe_frame({.stream_id_ = 2, .type_ = ruvia::http3_frame_type::goaway, .payload_length_ = (~std::uint64_t{0})});
    EXPECT_TRUE(collector.failed());
}

TEST(Ruvia, http3_quic_connection_validates_transport_options) {
    using namespace std::chrono_literals;
    auto client = ruvia::test::quic_client_options();
    auto server = ruvia::test::quic_server_options(client);
    client.handshake_timeout_ = client.idle_timeout_ = std::nullopt;
    server.handshake_timeout_ = server.idle_timeout_ = std::nullopt;
    auto client_conn = ruvia::http3_quic_connection::client(client);
    const auto server_conn = ruvia::http3_quic_connection::server(server);
    EXPECT_FALSE(client_conn.handshake_completed());
    EXPECT_FALSE(server_conn.handshake_completed());
    EXPECT_EQ(client_conn.receive_datagram(client.initial_path_, 256, {}, client.initial_timestamp_).status_, ruvia::http3_quic_status::invalid_state);

    for (const auto size : {1199U, 65528U}) {
        auto invalid = client;
        invalid.max_udp_payload_size_ = size;
        EXPECT_THROW((void)ruvia::http3_quic_connection::client(invalid), std::invalid_argument);
    }
    auto invalid = client;
    invalid.initial_max_streams_uni_ = (std::uint64_t{1} << 60) + 1;
    EXPECT_THROW((void)ruvia::http3_quic_connection::client(invalid), std::invalid_argument);
    invalid = client;
    invalid.initial_max_data_ = std::uint64_t{1} << 62;
    EXPECT_THROW((void)ruvia::http3_quic_connection::client(invalid), std::invalid_argument);
    invalid = client;
    invalid.configure_crypto_callbacks_ = server.configure_crypto_callbacks_;
    EXPECT_THROW((void)ruvia::http3_quic_connection::client(invalid), std::invalid_argument);

    const auto check_timeouts = [](const auto& valid, auto connect) {
        for (const auto duration : {0ns, -1ns}) {
            SCOPED_TRACE(duration.count());
            auto options = valid;
            options.handshake_timeout_ = duration;
            EXPECT_THROW((void)connect(options), std::invalid_argument);
            options = valid;
            options.idle_timeout_ = duration;
            EXPECT_THROW((void)connect(options), std::invalid_argument);
        }
    };
    check_timeouts(client, ruvia::http3_quic_connection::client);
    check_timeouts(server, ruvia::http3_quic_connection::server);
}

TEST(Ruvia, http3_stop_sending_and_reset_callbacks_abort_partial_header_block_and_writes) {
    http3_peers peers;
    http3_event_log server_log;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, server_log));
    ASSERT_TRUE(submit_no_content_response(peers.server_, 0).has_value());
    http3_event_log client_log;
    ASSERT_TRUE(peers.to_client(client_log));

    // Open a POST request stream on 4 beyond a subsequent GOAWAY cutoff, leaving
    // both send and receive sides open, then begin a partial response header block.
    const ruvia::http_request_head_view post_head{.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::streaming(16)};
    ASSERT_EQ(peers.client_.submit_request_head(4, post_head), ruvia::http_submit_status::accepted);
    std::string response_wire;
    append_http3_wire_headers(response_wire, {{":status", "200"}, {"x-partial", "header-section"}});
    const std::size_t split = response_wire.size() / 2;
    ASSERT_EQ(peers.client_.read_stream(4, std::as_bytes(std::span(response_wire.data(), split)), ruvia::http_stream_end::keep_open, peers.timestamp_++).status_, ruvia::http3_transport_status::accepted);
    ASSERT_TRUE(peers.client_.header_block_in_progress());

    // Final GOAWAY(4) aborts unprocessed stream 4 via report_goaway_unprocessed,
    // abandoning the partial header block and closing the send side.
    ASSERT_EQ(peers.server_.finish_drain(), ruvia::http_submit_status::accepted);
    client_log.clear();
    ASSERT_TRUE(peers.to_client(client_log));
    EXPECT_TRUE(has_local_cancel(client_log, 4, ruvia::http3_transport_action::stop_sending));
    EXPECT_TRUE(has_local_cancel(client_log, 4, ruvia::http3_transport_action::reset_stream));
    EXPECT_FALSE(peers.client_.header_block_in_progress());

    client_log.clear();
    ASSERT_EQ(receive_http3_wire(peers.client_, 4, std::string_view(response_wire).substr(split), true, peers.timestamp_, client_log).status_, ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(client_log.headers_.empty());
    EXPECT_EQ(peers.client_.submit_data(4, "after-reset").status_, ruvia::http_data_submit_status::closed);

    // Receiving a request above the drained cutoff drives nghttp3's
    // stop_sending_callback and reset_stream_callback directly on the server.
    std::string post_wire;
    append_http3_wire_headers(post_wire, {{":method", "POST"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/rejected"}});
    server_log.clear();
    ASSERT_EQ(receive_http3_wire(peers.server_, 4, post_wire, false, peers.timestamp_, server_log).status_, ruvia::http3_transport_status::accepted);
    EXPECT_FALSE(peers.server_.header_block_in_progress());
    bool server_stop_sending = false;
    bool server_reset_stream = false;
    for (const auto& action : server_log.transport_actions_) {
        if (action.stream_id() == 4 && action.origin() == ruvia::http3_transport_action_origin::local && action.error() == ruvia::http3_error_code::request_rejected) {
            server_stop_sending = server_stop_sending || action.action() == ruvia::http3_transport_action::stop_sending;
            server_reset_stream = server_reset_stream || action.action() == ruvia::http3_transport_action::reset_stream;
        }
    }
    EXPECT_TRUE(server_stop_sending);
    EXPECT_TRUE(server_reset_stream);
}

TEST(Ruvia, http3_connection_exposes_native_memory_budget_and_unified_data_end_stream) {
    EXPECT_THROW((void)ruvia::http3_connection::server({.max_native_memory_bytes_ = 0}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http3_connection::server({.max_native_memory_bytes_ = 64}), std::bad_alloc);

    http3_peers peers({.max_native_memory_bytes_ = 512 * 1024}, {.max_stream_output_bytes_ = 4, .max_native_memory_bytes_ = 512 * 1024}, http3_peers::control_streams::unbound);
    EXPECT_GT(peers.server_.live_native_memory_bytes(), 0U);
    EXPECT_GT(peers.client_.live_native_memory_bytes(), 0U);
    peers.bind();

    constexpr std::array upload_headers{ruvia::http_header_view{"Content-Type", "application/octet-stream"}};
    const ruvia::http_request_head_view upload{
        .method_ = "POST",
        .authority_ = "example.test",
        .target_ = "/upload",
        .headers_ = upload_headers,
        .content_ = ruvia::http_request_content_plan::streaming(5),
    };
    ASSERT_EQ(peers.client_.submit_request_head(0, upload), ruvia::http_submit_status::accepted);
    // Backpressured submit_data with end_stream must not mark stream ended prematurely.
    const auto partial = peers.client_.submit_data(0, "hello", ruvia::http_stream_end::end_stream);
    EXPECT_EQ(partial.status_, ruvia::http_data_submit_status::backpressured);
    EXPECT_EQ(partial.consumed_bytes_, std::size_t{4});

    http3_event_log server;
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_EQ(server.data(0), "hell");
    EXPECT_FALSE(server.ended(0));

    const auto remainder = peers.client_.submit_data(0, "o", ruvia::http_stream_end::end_stream);
    EXPECT_EQ(remainder.status_, ruvia::http_data_submit_status::complete);
    EXPECT_EQ(remainder.consumed_bytes_, std::size_t{1});
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_EQ(server.data(0), "hello");
    EXPECT_TRUE(server.ended(0));

    // Empty terminal submit_data finishes an open unbounded stream cleanly.
    const ruvia::http_request_head_view second_upload{
        .method_ = "POST",
        .authority_ = "example.test",
        .target_ = "/empty-end",
        .headers_ = upload_headers,
        .content_ = ruvia::http_request_content_plan::streaming(),
    };
    ASSERT_EQ(peers.client_.submit_request_head(4, second_upload), ruvia::http_submit_status::accepted);
    const auto empty_end = peers.client_.submit_data(4, "", ruvia::http_stream_end::end_stream);
    EXPECT_EQ(empty_end.status_, ruvia::http_data_submit_status::complete);
    EXPECT_EQ(empty_end.consumed_bytes_, std::size_t{0});
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_TRUE(server.ended(4));
}

TEST(Ruvia, http3_inbound_rejects_invalid_request_and_response_fields_incrementally) {
    http3_observation observation;
    http3_peers peers({.field_observer_ = &http3_observation::field, .observer_context_ = &observation});

    const std::string trailing_noise(512, 'z');
    const std::array invalid_request{
        http3_wire_field{":method", "GET"},
        http3_wire_field{":scheme", "https"},
        http3_wire_field{":authority", "example.test"},
        http3_wire_field{":path", "/"},
        http3_wire_field{"host", "mismatch.test"},
        http3_wire_field{"x-trailing", trailing_noise},
    };
    const auto rejected_req = receive_request(peers, invalid_request, true, 0);
    EXPECT_TRUE(rejected(rejected_req, peers.server_, 0));
    EXPECT_FALSE(peers.server_.header_block_in_progress());
    EXPECT_FALSE(peers.server_.connection_error().has_value());
    ASSERT_EQ(observation.fields_.size(), invalid_request.size() + 2);
    for (std::size_t i = 0; i < invalid_request.size(); ++i) {
        EXPECT_EQ(observation.fields_[i + 1].field_index_, i);
    }
    EXPECT_EQ(observation.fields_.back().phase_, ruvia::http3_field_observation_phase::end);
    EXPECT_EQ(observation.fields_.back().field_index_, invalid_request.size());

    // The trailing field fits alone, not with the already rejected prefix.
    http3_peers limited({.max_field_section_size_ = 600});
    const auto excessive = receive_request(limited, invalid_request, true);
    EXPECT_EQ(excessive.result_.status_, ruvia::http3_transport_status::protocol_error);
    EXPECT_EQ(limited.server_.connection_error(), ruvia::http3_error_code::excessive_load);

    // Client also rejects invalid response field before end_headers while keeping connection usable.
    ASSERT_EQ(peers.client_.submit_request_head(4, get_request_head), ruvia::http_submit_status::accepted);
    http3_event_log server_log;
    ASSERT_TRUE(peers.to_server(server_log));
    EXPECT_TRUE(server_log.ended(4));

    std::string bad_response_wire;
    append_http3_wire_headers(bad_response_wire, {{":status", "200"}, {"te", "trailers"}, {"x-tail", trailing_noise}});
    http3_event_log client_log;
    const auto client_res = receive_http3_wire(peers.client_, 4, bad_response_wire, true, peers.timestamp_, client_log);
    EXPECT_EQ(client_res.status_, ruvia::http3_transport_status::accepted);
    EXPECT_FALSE(peers.client_.header_block_in_progress());
    EXPECT_FALSE(peers.client_.connection_error().has_value());
    EXPECT_FALSE(client_log.names_message(4));
    EXPECT_TRUE(has_local_message_error(client_log, 4));
}

TEST(Ruvia, http3_quic_next_datagram_writes_directly_into_caller_span) {
    const auto options = ruvia::test::quic_client_options();
    auto client = ruvia::http3_quic_connection::client(options);
    const auto empty_result = client.next_datagram({}, options.initial_timestamp_);
    EXPECT_EQ(empty_result.status_, ruvia::http3_quic_status::invalid_state);

    std::array<std::byte, 1350> packet_buf{};
    const auto initial = client.next_datagram(packet_buf, options.initial_timestamp_);
    EXPECT_EQ(initial.status_, ruvia::http3_quic_status::accepted);
    EXPECT_GT(initial.written_bytes_, 0U);
    EXPECT_LE(initial.written_bytes_, packet_buf.size());
    EXPECT_EQ(initial.path_, options.initial_path_);

    const ruvia::byte_view initial_packet(packet_buf.data(), initial.written_bytes_);
    const auto decoded_initial = ruvia::decode_quic_initial_packet(initial_packet);
    ASSERT_TRUE(decoded_initial.has_value());
    EXPECT_NE(decoded_initial->version_, 0U);
    EXPECT_EQ(decoded_initial->dcid_, options.destination_connection_id_);
    EXPECT_EQ(decoded_initial->scid_, options.source_connection_id_);
    EXPECT_TRUE(decoded_initial->token_.empty());

    // RFC 9000 §14.1: client UDP datagrams carrying Initial packets must be at least 1200 bytes.
    EXPECT_FALSE(ruvia::decode_quic_initial_packet(ruvia::byte_view{}).has_value());
    EXPECT_FALSE(ruvia::decode_quic_initial_packet(initial_packet.subspan(0, 1199)).has_value());

    // Short header packet (bit 7 clear) and Handshake long header packet are not Initial packets.
    auto short_header = packet_buf;
    short_header[0] &= std::byte{0x7f};
    EXPECT_FALSE(ruvia::decode_quic_initial_packet(ruvia::byte_view(short_header.data(), initial.written_bytes_)).has_value());

    auto handshake_header = packet_buf;
    handshake_header[0] = (handshake_header[0] & std::byte{0xcf}) | std::byte{0x20};
    EXPECT_FALSE(ruvia::decode_quic_initial_packet(ruvia::byte_view(handshake_header.data(), initial.written_bytes_)).has_value());
}

TEST(Ruvia, http3_connection_rejects_zero_max_field_section_size) {
    EXPECT_THROW((void)ruvia::http3_connection::server({.max_field_section_size_ = 0}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http3_connection::client({.max_field_section_size_ = 0}), std::invalid_argument);
}

TEST(Ruvia, http3_malformed_response_with_fin_publishes_stream_closed_and_qpack_cancellation) {
    http3_peers peers;
    http3_event_log server_log;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, server_log));
    ASSERT_TRUE(peers.send_request(4, get_request_head, true, server_log));

    // Stream 0: malformed response delivered with FIN, followed by transport close_stream
    // without QUIC RX/TX application error flags (both FINs already observed on wire).
    std::string bad_fin_wire;
    append_http3_wire_headers(bad_fin_wire, {{":status", "200"}, {"te", "trailers"}});
    http3_event_log client_log;
    EXPECT_EQ(receive_http3_wire(peers.client_, 0, bad_fin_wire, true, peers.timestamp_, client_log).status_, ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(has_local_message_error(client_log, 0));
    EXPECT_TRUE(client_log.closes_.empty());

    ASSERT_EQ(peers.client_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
    while (auto event = peers.client_.next_event()) {
        client_log(*event);
    }
    ASSERT_EQ(client_log.closes_.size(), 1U);
    EXPECT_EQ(client_log.closes_[0].stream_id(), ruvia::http_stream_id{0});
    EXPECT_EQ(client_log.closes_[0].try_http3_error(), std::optional{ruvia::http3_error_code::message_error});
    EXPECT_EQ(client_log.closes_[0].source(), ruvia::http_stream_close_source::local);

    // Stream 4: mid-stream malformed response without FIN notifies nghttp3 read shutdown.
    http3_event_log open_log;
    EXPECT_EQ(receive_http3_wire(peers.client_, 4, bad_fin_wire, false, peers.timestamp_, open_log).status_, ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(has_local_message_error(open_log, 4));
    EXPECT_FALSE(peers.client_.connection_error().has_value());
}

TEST(Ruvia, http3_qpack_cancel_overflow_poisoning_is_reported) {
    http3_peers peers;
    std::string bad_wire;
    append_http3_wire_headers(bad_wire, {{":status", "200"}, {"te", "trailers"}});

    // nghttp3 buffers QPACK decoder-stream cancellation instructions until the
    // QUIC owner consumes them. Once that bounded buffer is full, a further
    // stream rejection returns NGHTTP3_ERR_QPACK_FATAL.
    constexpr std::size_t max_rejected_streams = 1024;
    bool connection_failed = false;
    for (std::size_t index = 0; index < max_rejected_streams; ++index) {
        const auto stream_id = static_cast<ruvia::http_stream_id>(index * 4);
        ASSERT_EQ(peers.client_.submit_request_head(stream_id, get_request_head), ruvia::http_submit_status::accepted);
        http3_event_log client_log;
        const auto result = receive_http3_wire(peers.client_, stream_id, bad_wire, true, peers.timestamp_, client_log);
        if (peers.client_.connection_error()) {
            EXPECT_EQ(result.status_, ruvia::http3_transport_status::protocol_error);
            // nghttp3 maps its local QPACK output-buffer fatal error to
            // H3_INTERNAL_ERROR rather than H3_QPACK_DECOMPRESSION_FAILED.
            EXPECT_EQ(result.error_code_, ruvia::http3_error_code::internal_error);
            connection_failed = true;
            break;
        }
        EXPECT_EQ(result.status_, ruvia::http3_transport_status::accepted);
        EXPECT_TRUE(has_local_message_error(client_log, stream_id));
    }
    EXPECT_TRUE(connection_failed);
    EXPECT_EQ(peers.client_.connection_error(), ruvia::http3_error_code::internal_error);
}

TEST(Ruvia, http3_rejects_malformed_headers_nghttp3_would_silently_strip) {
    for (const bool with_observer : {false, true}) {
        for (const auto& bad_field : std::array<http3_wire_field, 4>{{
                 {"", "empty-name"},
                 {"bad name", "value"},
                 {"x-ctrl", "line1\r\nline2"},
                 {"host", "evil.test@victim.test"},
             }}) {
            SCOPED_TRACE(bad_field.name_);
            bool observed_bad = false;
            ruvia::http3_server_options server_opts;
            if (with_observer) {
                server_opts.field_observer_ = +[](void* ctx, const ruvia::http3_field_metadata& field) noexcept {
                    auto* flag = static_cast<bool*>(ctx);
                    if (field.phase_ == ruvia::http3_field_observation_phase::field &&
                        (field.name_.empty() || field.name_ == "bad name" || field.name_ == "x-ctrl" || field.name_ == "host")) {
                        *flag = true;
                    }
                };
                server_opts.observer_context_ = &observed_bad;
            }
            http3_peers peers(server_opts);
            const std::vector<http3_wire_field> fields{{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, bad_field};
            const auto received = receive_request(peers, fields, true);
            EXPECT_TRUE(rejected(received, peers.server_));
            EXPECT_EQ(observed_bad, with_observer);
        }
    }
}

TEST(Ruvia, http3_blocked_qpack_streams_unblock_incrementally_and_reject_malformed_headers) {
    http3_peers peers({.qpack_max_dtable_capacity_ = 4096, .qpack_blocked_streams_ = 16});
    http3_event_log server_log;
    // Deliver only client's control stream (stream 2) so SETTINGS arrives while
    // we drive the QPACK encoder stream (stream 6) directly.
    std::string control;
    control.push_back('\x00');
    append_http3_wire_frame(control, 4, "");
    ASSERT_EQ(receive_http3_wire(peers.server_, 2, control, false, peers.timestamp_, server_log).status_, ruvia::http3_transport_status::accepted);

    const auto make_blocked_headers = [](std::size_t required_insert_count, std::initializer_list<http3_wire_field> literals) {
        std::string section;
        // MaxEntries = 4096 / 32 = 128 => Encoded RIC = RIC + 1, Delta Base = 0.
        append_qpack_integer(section, required_insert_count + 1, 8, 0x00);
        append_qpack_integer(section, 0, 7, 0x00);
        for (const auto& field : literals) {
            append_qpack_integer(section, field.name_.size(), 3, 0x20);
            section.append(field.name_);
            append_qpack_integer(section, field.value_.size(), 7, 0x00);
            section.append(field.value_);
        }
        // Dynamic table relative index 0 (refers to Base - 1).
        section.push_back(static_cast<char>(0x80));
        std::string wire;
        append_http3_wire_frame(wire, 1, section);
        return wire;
    };

    const auto stream0_wire = make_blocked_headers(1, {{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/one"}});
    auto stream4_wire = make_blocked_headers(2, {{":method", "POST"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/two"}, {"host", "evil.test@victim.test"}});
    // Include DATA in the same chunk as the blocked HEADERS frame.
    append_http3_wire_frame(stream4_wire, 0, "payload");

    ASSERT_EQ(receive_http3_wire(peers.server_, 0, stream0_wire, true, peers.timestamp_, server_log).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(receive_http3_wire(peers.server_, 4, stream4_wire, true, peers.timestamp_, server_log).status_, ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(server_log.headers_.empty());

    // First QPACK encoder chunk: stream type 0x02 + Set Capacity 4096 + Insert #1.
    std::string encoder_part1;
    encoder_part1.push_back('\x02');
    append_qpack_integer(encoder_part1, 4096, 5, 0x20);
    append_qpack_integer(encoder_part1, 5, 5, 0x40);
    encoder_part1.append("x-one");
    append_qpack_integer(encoder_part1, 5, 7, 0x00);
    encoder_part1.append("alpha");
    ASSERT_EQ(receive_http3_wire(peers.server_, 6, encoder_part1, false, peers.timestamp_, server_log).status_, ruvia::http3_transport_status::accepted);

    ASSERT_EQ(server_log.headers_.size(), 1U);
    EXPECT_EQ(server_log.headers_[0].stream_id_, 0U);
    EXPECT_EQ(server_log.headers_[0].field("x-one"), "alpha");
    EXPECT_TRUE(server_log.ended(0));
    EXPECT_FALSE(server_log.names_message(4));
    EXPECT_FALSE(has_local_message_error(server_log, 4));

    // Second QPACK encoder chunk: Insert #2 unblocks stream 4, whose invalid
    // Host header must still be rejected fail-closed even though DATA arrived
    // in the same chunk while stream 4 was blocked.
    std::string encoder_part2;
    append_qpack_integer(encoder_part2, 5, 5, 0x40);
    encoder_part2.append("x-two");
    append_qpack_integer(encoder_part2, 4, 7, 0x00);
    encoder_part2.append("beta");
    ASSERT_EQ(receive_http3_wire(peers.server_, 6, encoder_part2, false, peers.timestamp_, server_log).status_, ruvia::http3_transport_status::accepted);

    EXPECT_EQ(server_log.headers_.size(), 1U);
    EXPECT_FALSE(server_log.names_message(4));
    EXPECT_TRUE(has_local_message_error(server_log, 4));
    EXPECT_FALSE(peers.server_.connection_error().has_value());
}

TEST(Ruvia, http3_malformed_qpack_encoder_stream_fails_connection) {
    for (const bool with_frame_observer : {false, true}) {
        http3_observation observation;
        ruvia::http3_server_options options{.qpack_max_dtable_capacity_ = 64};
        if (with_frame_observer) {
            options.frame_observer_ = &http3_observation::frame;
            options.observer_context_ = &observation;
        }
        auto server = ruvia::http3_connection::server(options);
        ASSERT_EQ(server.bind_control_streams(3, 7, 11), ruvia::http3_transport_status::accepted);
        std::string invalid_encoder;
        invalid_encoder.push_back('\x02');
        // Set Dynamic Table Capacity = 128 exceeds max capacity 64 (RFC 9204 §4.3.1).
        append_qpack_integer(invalid_encoder, 128, 5, 0x20);
        http3_event_log log;
        std::uint64_t timestamp = 1;
        const auto result = receive_http3_wire(server, 6, invalid_encoder, false, timestamp, log);
        EXPECT_EQ(result.status_, ruvia::http3_transport_status::protocol_error);
        EXPECT_EQ(result.error_code_, ruvia::http3_error_code::qpack_encoder_stream_error);
        EXPECT_EQ(server.connection_error(), ruvia::http3_error_code::qpack_encoder_stream_error);
    }
}
