#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "http/http3_fixture.h"
#include "ruvia/byte_view.h"
#include "ruvia/http3_connection.h"
#include "ruvia/http_field_section_budget.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"

namespace {

using namespace ruvia::test::http3;

static_assert(std::is_nothrow_move_constructible_v<ruvia::http_stream_request_head_event>);
static_assert(!std::is_move_assignable_v<ruvia::http_stream_request_head_event>);

using field_list = std::initializer_list<http3_wire_field>;

[[nodiscard]] bool parses(field_list fields, bool stream_ended = true) {
    http3_peers peers;
    const auto received = receive_request(peers, std::span(fields.begin(), fields.size()), stream_ended);
    if (received.head_.has_value()) {
        EXPECT_TRUE(received.log_.transport_actions_.empty());
        return true;
    }
    EXPECT_TRUE(rejected(received, peers.server_));
    return false;
}

[[nodiscard]] std::optional<ruvia::http_server_expectation_plan> expectation_plan(field_list fields, bool stream_ended, ruvia::http_unsupported_expectation_policy policy) {
    http3_peers peers;
    const auto received = receive_request(peers, std::span(fields.begin(), fields.size()), stream_ended);
    if (!received.head_) {
        return std::nullopt;
    }
    return received.head_->expectation_plan(policy);
}

}  // namespace

// A GET decoded by nghttp3 maps to an http_request: the query is split from
// :path, Host comes from :authority, and split Cookie crumbs are rejoined
// with "; " (RFC 9114 §4.2.1).
TEST(Ruvia, http3_request_head_parses_get_received_over_nghttp3) {
    http3_peers peers;
    constexpr std::array request_fields{
        ruvia::http_header_view{"cookie", "session=abc"},
        ruvia::http_header_view{"accept", "text/html"},
        ruvia::http_header_view{"cookie", "theme=dark"},
    };
    EXPECT_TRUE(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.authority_ = "example.test", .target_ = "/search?q=h3&page=2", .headers_ = request_fields}) == ruvia::http_submit_status::accepted);
    std::optional<ruvia::http_stream_request_head_event> head;
    EXPECT_TRUE(peers.to_server([&](ruvia::http3_event& event) {
        if (auto* received = event.request_head()) {
            EXPECT_EQ(received->stream_id(), ruvia::http_stream_id{0});
            head.emplace(std::move(*received));
        }
    }));
    ASSERT_TRUE(head.has_value());
    EXPECT_EQ(head->stream_id(), ruvia::http_stream_id{0});
    EXPECT_TRUE(head->method() == "GET");
    EXPECT_TRUE(head->scheme() == "https");
    EXPECT_TRUE(head->authority() == "example.test");
    EXPECT_TRUE(head->path() == "/search?q=h3&page=2");
    EXPECT_TRUE(!head->connect());
    EXPECT_TRUE(head->stream_ended());
    EXPECT_FALSE(head->early_data());
    EXPECT_TRUE(head->content() == ruvia::http_request_content_indication::no_content);

    const auto request = head->build_request();
    EXPECT_TRUE(request.method() == "GET");
    EXPECT_TRUE(request.known_method() == ruvia::http_known_method::get);
    EXPECT_TRUE(request.protocol_version() == ruvia::http_protocol_version::http3);
    EXPECT_TRUE(request.target_form() == ruvia::http_request_target_form::http3);
    EXPECT_TRUE(request.target() == "/search?q=h3&page=2");
    EXPECT_TRUE(request.path() == "/search");
    EXPECT_TRUE(request.query_string() == "q=h3&page=2");
    EXPECT_TRUE(request.last_raw_query_value("page") == std::string_view("2"));
    EXPECT_TRUE(request.scheme() == "https");
    EXPECT_TRUE(request.authority() == "example.test");
    EXPECT_TRUE(request.header("host") == std::string_view("example.test"));
    EXPECT_TRUE(request.header("accept") == std::string_view("text/html"));
    EXPECT_TRUE(request.header("cookie") == std::string_view("session=abc; theme=dark"));
    EXPECT_TRUE(request.cookie("session") == std::string_view("abc"));
    EXPECT_TRUE(request.cookie("theme") == std::string_view("dark"));
    EXPECT_TRUE(request.body().empty());
}

TEST(Ruvia, http3_request_head_keeps_cookie_crumbs_after_moving) {
    const std::string long_cookie = "session=" + std::string(128, 'x');
    const std::string long_joined = long_cookie + "; b=2";
    struct cookie_case final {
        std::array<std::string_view, 3> crumbs_;
        std::string_view expected_;
    };
    const std::array cases{
        cookie_case{{"", "", ""}, ""},
        cookie_case{{"", long_cookie, ""}, long_cookie},
        cookie_case{{long_cookie, "", "b=2"}, long_joined},
        cookie_case{{"", "a=1", "b=2"}, "a=1; b=2"},
        cookie_case{{"a=1", "", "a=2"}, "a=1; a=2"},
        cookie_case{{"a=1", "b=2", ""}, "a=1; b=2"},
    };
    for (const auto& test_case : cases) {
        SCOPED_TRACE(test_case.expected_);
        {
            std::optional<ruvia::http_stream_request_head_event> head;
            {
                http3_peers peers;
                const std::array fields{
                    http3_wire_field{":method", "GET"},
                    http3_wire_field{":scheme", "https"},
                    http3_wire_field{":authority", "example.test"},
                    http3_wire_field{":path", "/"},
                    http3_wire_field{"cookie", test_case.crumbs_[0]},
                    http3_wire_field{"cookie", test_case.crumbs_[1]},
                    http3_wire_field{"cookie", test_case.crumbs_[2]},
                };
                auto received = receive_request(peers, fields, true);
                ASSERT_TRUE(received.head_.has_value());
                head.emplace(std::move(*received.head_));
            }
            // The head outlives the connection that produced it.
            const auto request = head->build_request();
            if (test_case.expected_.empty()) {
                EXPECT_TRUE(!request.header("cookie").has_value());
            } else {
                EXPECT_TRUE(request.header("cookie") == test_case.expected_);
            }
        }
    }
}

TEST(Ruvia, http3_request_head_keeps_wide_fields_and_host_past_64_kib) {
    http3_peers peers({.max_field_section_size_ = 2 * ruvia::max_http_header_bytes});
    const std::string name(256, 'n');
    const auto prefix = std::string_view(name).substr(0, 255);
    const std::string value(ruvia::max_http_header_bytes, 'v');
    const std::array fields{
        http3_wire_field{":method", "GET"},
        http3_wire_field{":scheme", "https"},
        http3_wire_field{":path", "/"},
        http3_wire_field{prefix, prefix},
        http3_wire_field{name, ""},
        http3_wire_field{"x-large", value},
        http3_wire_field{"host", "example.test"},
        http3_wire_field{"x-last", "end"},
    };
    const auto received = receive_request(peers, fields, true);
    ASSERT_TRUE(received.head_);
    const auto request = received.head_->build_request();
    EXPECT_EQ(request.header(prefix), prefix);
    EXPECT_EQ(request.header(name), "");
    EXPECT_EQ(request.header("x-large"), value);
    EXPECT_EQ(request.authority(), "example.test");
    EXPECT_EQ(request.header("x-last"), "end");
}

TEST(Ruvia, http3_request_head_bounds_single_and_joined_cookie_values) {
    for (const bool split : {false, true}) {
        for (const std::size_t excess : {std::size_t{0}, std::size_t{1}}) {
            SCOPED_TRACE(split);
            SCOPED_TRACE(excess);
            // The field section limit stays above the per-field bound.
            http3_peers peers({.max_field_section_size_ = 4 * ruvia::max_http_header_bytes});
            const std::string first = "a=" + std::string(ruvia::max_http_header_bytes - 2 - (split ? 5 : 0) + excess, 'x');
            std::vector<http3_wire_field> fields{{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, {"cookie", first}};
            if (split) {
                fields.push_back({"cookie", "b=2"});
            }
            const auto received = receive_request(peers, fields, true);
            if (excess != 0 && !split) {
                // nghttp3's QPACK decoder refuses a single value above 64 KiB
                // as a connection error before the codec sees the field.
                EXPECT_EQ(received.result_.status_, ruvia::http3_transport_status::protocol_error);
                EXPECT_FALSE(received.log_.names_message(0));
            } else if (excess != 0) {
                EXPECT_TRUE(rejected(received, peers.server_));
                EXPECT_TRUE(has_local_message_error(received.log_, 0));
            } else {
                ASSERT_TRUE(received.head_.has_value());
                const auto request = received.head_->build_request();
                EXPECT_TRUE(request.header("cookie") == first + (split ? "; b=2" : ""));
            }
        }
    }
}

// RFC 9114 §4.4: CONNECT carries only :method and :authority, and its target
// is the authority form.
TEST(Ruvia, http3_request_head_parses_connect_authority_target) {
    http3_peers peers;
    ASSERT_EQ(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "CONNECT", .authority_ = "proxy.test:443"}), ruvia::http_submit_status::accepted);
    std::optional<ruvia::http_stream_request_head_event> head;
    ASSERT_TRUE(peers.to_server([&](ruvia::http3_event& event) {
        if (auto* received = event.request_head()) {
            head.emplace(std::move(*received));
        }
    }));
    ASSERT_TRUE(head.has_value());
    EXPECT_TRUE(head->connect());
    EXPECT_FALSE(head->stream_ended());
    EXPECT_TRUE(head->authority() == "proxy.test:443");
    EXPECT_TRUE(head->scheme().empty());
    EXPECT_TRUE(head->path().empty());

    const auto request = head->build_request("tunnel");
    EXPECT_TRUE(request.known_method() == ruvia::http_known_method::connect);
    EXPECT_TRUE(request.protocol_version() == ruvia::http_protocol_version::http3);
    EXPECT_TRUE(request.target() == "proxy.test:443");
    EXPECT_TRUE(request.authority() == "proxy.test:443");
    EXPECT_TRUE(request.query_string().empty());
    EXPECT_TRUE(request.body() == "tunnel");

    // A CONNECT that names a scheme or path, or lacks its authority, is malformed.
    EXPECT_TRUE(!parses({{":method", "CONNECT"}, {":scheme", "https"}, {":authority", "proxy.test:443"}}, false));
    EXPECT_TRUE(!parses({{":method", "CONNECT"}, {":authority", "proxy.test:443"}, {":path", "/"}}, false));
    EXPECT_TRUE(!parses({{":method", "CONNECT"}}, false));
    EXPECT_TRUE(!parses({{":method", "CONNECT"}, {":authority", "proxy.test"}}, false));
    EXPECT_TRUE(!parses({{":method", "CONNECT"}, {":authority", ":443"}}, false));
    EXPECT_TRUE(!parses({{":method", "CONNECT"}, {":authority", "user@proxy.test:443"}}, false));
}

TEST(Ruvia, http3_request_head_rejects_authority_and_host_disagreement) {
    EXPECT_TRUE(parses({{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, {"host", "example.test"}}));
    EXPECT_TRUE(!parses({{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, {"host", "other.test"}}));
}

// The asterisk form names the server itself and exists only for OPTIONS.
TEST(Ruvia, http3_request_head_rejects_asterisk_path_outside_options) {
    EXPECT_TRUE(parses({{":method", "OPTIONS"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "*"}}));
    EXPECT_TRUE(!parses({{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "*"}}));
}

// The connection answers a request its own validation rejects (nghttp3
// accepts both heads below) with H3_MESSAGE_ERROR on that stream alone (RFC 9114 §4.1.2): local
// STOP_SENDING and RESET_STREAM, no message event, and the connection keeps
// serving other streams.
TEST(Ruvia, http3_server_resets_only_the_stream_of_a_semantically_malformed_request) {
    const std::array<std::vector<http3_wire_field>, 2> malformed{{
        {{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, {"host", "other.test"}},
        {{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/%zz"}},
    }};
    for (const auto& fields : malformed) {
        http3_peers peers;
        const auto received = receive_request(peers, fields, false);
        EXPECT_EQ(received.result_.status_, ruvia::http3_transport_status::accepted);
        EXPECT_TRUE(has_local_message_error(received.log_, 0));
        EXPECT_FALSE(received.head_.has_value());
        EXPECT_EQ(received.log_.sequence_, std::string("TT"));
        EXPECT_FALSE(peers.server_.connection_error().has_value());
        // Content and the end of the rejected stream stay unpublished.
        std::string tail;
        append_http3_wire_frame(tail, 0, "late");
        http3_event_log late;
        EXPECT_EQ(receive_http3_wire(peers.server_, 0, tail, true, peers.timestamp_, late).status_, ruvia::http3_transport_status::accepted);
        EXPECT_FALSE(late.names_message(0));
        const std::array valid{
            http3_wire_field{":method", "GET"},
            http3_wire_field{":scheme", "https"},
            http3_wire_field{":authority", "example.test"},
            http3_wire_field{":path", "/"},
        };
        const auto next = receive_request(peers, valid, true, 4);
        ASSERT_TRUE(next.head_.has_value());
        EXPECT_EQ(next.head_->stream_id(), 4);
        EXPECT_TRUE(next.log_.ended(4));
    }
}

// RFC 9114 §4.3.1: an https request needs :authority or Host.
TEST(Ruvia, http3_request_head_requires_authority_or_host_for_https) {
    EXPECT_TRUE(!parses({{":method", "GET"}, {":scheme", "https"}, {":path", "/"}}));
    EXPECT_FALSE(parses({{":method", "GET"}, {":scheme", "https"}, {":path", "/"}, {"host", ""}}));

    http3_peers peers;
    const std::array fields{
        http3_wire_field{":method", "GET"},
        http3_wire_field{":scheme", "https"},
        http3_wire_field{":path", "/"},
        http3_wire_field{"host", "example.test"},
    };
    const auto received = receive_request(peers, fields, true);
    ASSERT_TRUE(received.head_.has_value());
    const auto request = received.head_->build_request();
    EXPECT_TRUE(request.authority() == "example.test");
    EXPECT_TRUE(request.header("host") == std::string_view("example.test"));
}

// A HEADERS frame that ended the stream carries no content, so a nonzero
// Content-Length contradicts the framing.
TEST(Ruvia, http3_request_head_rejects_content_length_on_ended_stream) {
    const field_list fields{{":method", "POST"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/upload"}, {"content-length", "5"}};
    EXPECT_TRUE(!parses(fields, true));
    EXPECT_TRUE(parses(fields, false));
    EXPECT_TRUE(parses({{":method", "POST"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/upload"}, {"content-length", "0"}}, true));

    http3_peers peers;
    const auto received = receive_request(peers, std::span(fields.begin(), fields.size()), false);
    ASSERT_TRUE(received.head_.has_value());
    EXPECT_TRUE(received.head_->declared_content_length() == std::optional<std::uint64_t>(5));
    EXPECT_TRUE(received.head_->content() == ruvia::http_request_content_indication::will_follow);
}

TEST(Ruvia, http3_request_head_rejects_invalid_fields) {
    const auto with_field = [](std::string_view name, std::string_view value) {
        return parses({{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, {name, value}});
    };
    EXPECT_TRUE(with_field("x-trace", "valid value"));
    // RFC 9114 §4.2: uppercase names and connection-specific fields are malformed.
    EXPECT_TRUE(!with_field("X-Trace", "value"));
    EXPECT_TRUE(!with_field("connection", "keep-alive"));
    EXPECT_TRUE(!with_field("transfer-encoding", "chunked"));
    // Pseudo-header fields after a regular field, or unknown ones, are malformed.
    EXPECT_TRUE(!parses({{":method", "GET"}, {":scheme", "https"}, {"accept", "*/*"}, {":authority", "example.test"}, {":path", "/"}}));
    EXPECT_TRUE(!parses({{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, {":status", "200"}}));
}

// RFC 9110 §10.1.1: 100-continue is answered only when content follows; an
// unknown expectation is refused under the reject policy.
TEST(Ruvia, http3_request_head_plans_expectations) {
    const field_list continue_with_content{{":method", "PUT"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/object"}, {"content-length", "10"}, {"expect", "100-continue"}};
    EXPECT_TRUE(expectation_plan(continue_with_content, false, ruvia::http_unsupported_expectation_policy::reject) == ruvia::http_server_expectation_plan::send_continue);

    const field_list continue_without_content{{":method", "PUT"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/object"}, {"expect", "100-continue"}};
    EXPECT_TRUE(expectation_plan(continue_without_content, true, ruvia::http_unsupported_expectation_policy::reject) == ruvia::http_server_expectation_plan::no_action);

    const field_list unknown{{":method", "PUT"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/object"}, {"content-length", "10"}, {"expect", "x-unknown-expectation"}};
    EXPECT_TRUE(expectation_plan(unknown, false, ruvia::http_unsupported_expectation_policy::reject) == ruvia::http_server_expectation_plan::reject_unsupported);
    EXPECT_TRUE(expectation_plan(unknown, false, ruvia::http_unsupported_expectation_policy::ignore) == ruvia::http_server_expectation_plan::no_action);
}

TEST(Ruvia, http3_request_head_enforces_materialized_field_count_limit) {
    // Host synthesis and a nonempty Cookie each consume one materialized field.
    for (const bool with_cookie : {false, true}) {
        const auto regular_limit = ruvia::max_http_header_fields - 1 - static_cast<std::size_t>(with_cookie);
        for (const std::size_t regular_count : {regular_limit, regular_limit + 1}) {
            SCOPED_TRACE(regular_count);
            http3_peers peers;
            std::vector<http3_wire_field> fields{{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}};
            fields.resize(fields.size() + regular_count, {"x-field", "v"});
            if (with_cookie) {
                fields.push_back({"cookie", "a=1"});
            }
            const auto received = receive_request(peers, fields, true);
            if (regular_count == regular_limit) {
                ASSERT_TRUE(received.head_.has_value());
                const auto request = received.head_->build_request();
                EXPECT_EQ(request.headers().size(), ruvia::max_http_header_fields);
            } else {
                EXPECT_TRUE(rejected(received, peers.server_));
            }
        }
    }
}

TEST(Ruvia, http3_regular_request_submission_rejects_invalid_heads_without_consuming_stream_ids) {
    http3_peers peers;
    const ruvia::http_request_head_view valid{.authority_ = "example.test", .target_ = "/search?q=h3"};
    auto invalid = valid;
    invalid.method_ = "GET\r\n";
    EXPECT_TRUE(peers.client_.submit_request_head(0, invalid) == ruvia::http_submit_status::invalid_message);
    invalid = valid;
    invalid.method_ = "CONNECT";
    EXPECT_TRUE(peers.client_.submit_request_head(0, invalid) == ruvia::http_submit_status::invalid_message);
    invalid = valid;
    invalid.scheme_ = "1https";
    EXPECT_TRUE(peers.client_.submit_request_head(0, invalid) == ruvia::http_submit_status::invalid_message);
    invalid = valid;
    invalid.authority_ = "user@example.test";
    EXPECT_TRUE(peers.client_.submit_request_head(0, invalid) == ruvia::http_submit_status::invalid_message);
    invalid = valid;
    invalid.target_ = "https://other.test/resource";
    EXPECT_TRUE(peers.client_.submit_request_head(0, invalid) == ruvia::http_submit_status::invalid_message);
    invalid = valid;
    invalid.method_ = "TRACE";
    invalid.content_ = ruvia::http_request_content_plan::known_length(1);
    EXPECT_TRUE(peers.client_.submit_request_head(0, invalid) == ruvia::http_submit_status::invalid_message);
    constexpr std::array forbidden_fields{ruvia::http_header_view{"Connection", "close"}};
    invalid = valid;
    invalid.headers_ = forbidden_fields;
    EXPECT_TRUE(peers.client_.submit_request_head(0, invalid) == ruvia::http_submit_status::invalid_message);
    constexpr std::array pseudo_fields{ruvia::http_header_view{":path", "/injected"}};
    invalid.headers_ = pseudo_fields;
    EXPECT_TRUE(peers.client_.submit_request_head(0, invalid) == ruvia::http_submit_status::invalid_message);
    std::vector<ruvia::http_header_view> fields{{"cookie", "a=1"}, {"cookie", "b=2"}};
    fields.resize(fields.size() + ruvia::max_http_header_fields - 1, {"x-note", "value"});
    invalid.headers_ = fields;
    EXPECT_EQ(peers.client_.submit_request_head(0, invalid), ruvia::http_submit_status::invalid_message);
    fields.pop_back();
    auto at_limit = valid;
    at_limit.headers_ = fields;
    http3_event_log server;
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_TRUE(server.headers_.empty());
    ASSERT_EQ(peers.client_.submit_request_head(0, at_limit), ruvia::http_submit_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    ASSERT_EQ(server.headers_.size(), std::size_t{1});
    EXPECT_TRUE(server.headers_[0].field(":method") == "GET");
    EXPECT_TRUE(server.headers_[0].field(":authority") == "example.test");
    EXPECT_TRUE(server.headers_[0].field(":path") == "/search?q=h3");
    EXPECT_EQ(server.headers_[0].field("host"), "example.test");
    EXPECT_EQ(server.headers_[0].field("cookie"), "a=1; b=2");
    EXPECT_TRUE(server.ended(0));
}

TEST(Ruvia, http3_all_request_head_forms_obey_local_and_negotiated_section_budgets) {
    for (const bool local_limit : {false, true}) {
        SCOPED_TRACE(local_limit);
        ruvia::http3_server_options server_options;
        server_options.enable_connect_protocol_ = true;
        ruvia::http3_client_options client_options;
        if (local_limit) {
            client_options.max_field_section_size_ = 512;
        } else {
            server_options.max_field_section_size_ = 512;
        }
        http3_peers peers(server_options, client_options);
        http3_event_log client;
        ASSERT_TRUE(peers.to_client(client));
        const std::string large_value(1024, 'x');
        const std::array oversized{ruvia::http_header_view{"x-large", large_value}};
        ruvia::http_request_head_view ordinary{.authority_ = "example.test", .headers_ = oversized};
        ruvia::http_request_head_view connect{.method_ = "CONNECT", .authority_ = "example.test:443", .headers_ = oversized};
        ruvia::http_request_head_view extended{.method_ = "CONNECT", .protocol_ = "connect-udp", .authority_ = "example.test", .target_ = "/ws", .headers_ = oversized};
        EXPECT_TRUE(peers.client_.submit_request_head(0, ordinary) == ruvia::http_submit_status::invalid_message);
        EXPECT_TRUE(peers.client_.submit_request_head(4, connect) == ruvia::http_submit_status::invalid_message);
        EXPECT_TRUE(peers.client_.submit_request_head(8, extended) == ruvia::http_submit_status::invalid_message);
        http3_event_log server;
        ASSERT_TRUE(peers.to_server(server));
        EXPECT_TRUE(server.headers_.empty());
        ordinary.headers_ = std::span<const ruvia::http_header_view>{};
        connect.headers_ = std::span<const ruvia::http_header_view>{};
        extended.headers_ = std::span<const ruvia::http_header_view>{};
        ASSERT_TRUE(peers.client_.submit_request_head(0, ordinary) == ruvia::http_submit_status::accepted);
        ASSERT_TRUE(peers.client_.submit_request_head(4, connect) == ruvia::http_submit_status::accepted);
        ASSERT_TRUE(peers.client_.submit_request_head(8, extended) == ruvia::http_submit_status::accepted);
        ASSERT_TRUE(peers.to_server(server));
        ASSERT_EQ(server.headers_.size(), std::size_t{3});
        EXPECT_TRUE(server.ended(0));
        EXPECT_FALSE(server.ended(4));
        EXPECT_FALSE(server.ended(8));
        EXPECT_TRUE(server.headers_[1].field(":method") == "CONNECT");
        EXPECT_TRUE(server.headers_[1].field(":authority") == "example.test:443");
        EXPECT_FALSE(server.headers_[1].field(":scheme").has_value());
        EXPECT_FALSE(server.headers_[1].field(":path").has_value());
        EXPECT_TRUE(server.headers_[2].field(":protocol") == "connect-udp");
        EXPECT_TRUE(server.headers_[2].field(":path") == "/ws");
    }
}

TEST(Ruvia, http3_connect_request_submission_validates_authority_and_preserves_tunnel_bytes) {
    http3_peers peers;
    for (const std::string_view authority : {"example.test", ":443", "user@example.test:443", "example.test:99999"}) {
        SCOPED_TRACE(authority);
        EXPECT_TRUE(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "CONNECT", .authority_ = authority}) == ruvia::http_submit_status::invalid_message);
    }
    constexpr std::array framing{ruvia::http_header_view{"Content-Length", "3"}};
    EXPECT_TRUE(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "CONNECT", .authority_ = "example.test:443", .headers_ = framing}) == ruvia::http_submit_status::invalid_message);
    ASSERT_TRUE(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "CONNECT", .authority_ = "example.test:443"}) == ruvia::http_submit_status::accepted);
    http3_event_log server;
    ASSERT_TRUE(peers.to_server(server));
    ruvia::http_response accepted;
    ASSERT_EQ(peers.server_.submit_connect_response_head(0, accepted), ruvia::http_submit_status::accepted);
    EXPECT_EQ(peers.server_.submit_connect_response_head(0, accepted), ruvia::http_submit_status::invalid_state);
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    EXPECT_EQ(peers.client_.submit_data(0, "tunnel").consumed_bytes_, std::size_t{6});
    ASSERT_TRUE(peers.client_.finish_stream(0) == ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_server([&](const ruvia::http3_event& event) {
        server(event);
        if (const auto* data = event.data()) {
            EXPECT_EQ(data->kind(), ruvia::http_stream_data_kind::tunnel);
        }
    }));
    ASSERT_EQ(server.headers_.size(), std::size_t{1});
    EXPECT_TRUE(server.headers_[0].field(":authority") == "example.test:443");
    EXPECT_FALSE(server.headers_[0].field("content-length").has_value());
    EXPECT_EQ(server.data(0), "tunnel");
    EXPECT_TRUE(server.tunnel_ended(0));
    EXPECT_FALSE(server.ended(0));
}

TEST(Ruvia, http3_extended_connect_request_submission_requires_negotiation_and_valid_fields) {
    ruvia::http_request_head_view request{.method_ = "CONNECT", .protocol_ = "websocket", .authority_ = "example.test", .target_ = "/ws"};
    {
        http3_peers peers;
        http3_event_log client;
        ASSERT_TRUE(peers.to_client(client));
        EXPECT_TRUE(peers.client_.submit_request_head(0, request) == ruvia::http_submit_status::peer_capability_unavailable);
    }
    http3_peers peers({.enable_connect_protocol_ = true});
    EXPECT_TRUE(peers.client_.submit_request_head(0, request) == ruvia::http_submit_status::peer_settings_pending);
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    auto invalid = request;
    invalid.protocol_ = "bad protocol";
    EXPECT_TRUE(peers.client_.submit_request_head(0, invalid) == ruvia::http_submit_status::invalid_message);
    invalid = request;
    invalid.target_ = "https://other.test/ws";
    EXPECT_TRUE(peers.client_.submit_request_head(0, invalid) == ruvia::http_submit_status::invalid_message);
    invalid = request;
    invalid.scheme_ = "1https";
    EXPECT_TRUE(peers.client_.submit_request_head(0, invalid) == ruvia::http_submit_status::invalid_message);
    constexpr std::array fields{ruvia::http_header_view{"Sec-WebSocket-Version", "13"}};
    request.headers_ = fields;
    ASSERT_TRUE(peers.client_.submit_request_head(0, request) == ruvia::http_submit_status::accepted);
    http3_event_log server;
    ASSERT_TRUE(peers.to_server(server));
    ASSERT_EQ(server.headers_.size(), std::size_t{1});
    EXPECT_TRUE(server.headers_[0].field(":method") == "CONNECT");
    EXPECT_TRUE(server.headers_[0].field(":protocol") == "websocket");
    EXPECT_TRUE(server.headers_[0].field("sec-websocket-version") == "13");
    EXPECT_FALSE(server.ended(0));
}

TEST(Ruvia, http3_extended_connect_negotiation_only_gates_its_own_tunnel_stream) {
    constexpr ruvia::http_stream_id ordinary_stream = 0;
    constexpr ruvia::http_stream_id tunnel_stream = 4;
    constexpr std::array fields{ruvia::http_header_view{"capsule-protocol", "?1"}};
    const ruvia::http_request_head_view tunnel{
        .method_ = "CONNECT",
        .protocol_ = "connect-udp",
        .authority_ = "proxy.example.test",
        .target_ = "/.well-known/masque/udp/echo.example.test/443/",
        .headers_ = fields,
    };
    http3_peers peers({.enable_connect_protocol_ = true});

    // Server SETTINGS are still in flight. The ordinary request can proceed.
    EXPECT_EQ(peers.client_.submit_request_head(tunnel_stream, tunnel), ruvia::http_submit_status::peer_settings_pending);
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(ordinary_stream, get_request_head, true, server));
    ASSERT_EQ(server.headers_.size(), std::size_t{1});
    EXPECT_TRUE(server.ended(ordinary_stream));
    EXPECT_FALSE(server.names_message(tunnel_stream));

    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(peers.client_.submit_request_head(tunnel_stream, tunnel), ruvia::http_submit_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    ASSERT_EQ(server.headers_.size(), std::size_t{2});
    const auto& head = server.headers_.back();
    EXPECT_EQ(head.stream_id_, tunnel_stream);
    EXPECT_EQ(head.field(":method"), "CONNECT");
    EXPECT_EQ(head.field(":protocol"), "connect-udp");
    EXPECT_EQ(head.field(":scheme"), "https");
    EXPECT_EQ(head.field(":authority"), "proxy.example.test");
    EXPECT_EQ(head.field(":path"), "/.well-known/masque/udp/echo.example.test/443/");
    EXPECT_EQ(head.field("capsule-protocol"), "?1");
    EXPECT_FALSE(server.ended(tunnel_stream));

    // A non-200 success accepts the tunnel without affecting the ordinary
    // response on the other stream.
    ASSERT_TRUE(submit_no_content_response(peers.server_, ordinary_stream).has_value());
    ruvia::http_response accepted;
    accepted.status(ruvia::http_status::created);
    accepted.header("Capsule-Protocol", "?1");
    ASSERT_EQ(peers.server_.submit_connect_response_head(tunnel_stream, accepted), ruvia::http_submit_status::accepted);
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.headers_.size(), std::size_t{2});
    const auto response = std::ranges::find(client.headers_, tunnel_stream, &http3_headers_record::stream_id_);
    ASSERT_NE(response, client.headers_.end());
    ASSERT_TRUE(response->status_.has_value());
    EXPECT_EQ(response->status_->status(), ruvia::http_status::created);
    EXPECT_EQ(response->field("capsule-protocol"), "?1");
    EXPECT_FALSE(response->field("content-length").has_value());
    EXPECT_TRUE(client.ended(ordinary_stream));
    EXPECT_FALSE(client.ended(tunnel_stream));

    // DATAGRAM capsules: type 0, length 5, context ID 0 and the UDP payload.
    constexpr std::string_view ping("\x00\x05\x00ping", 7);
    constexpr std::string_view pong("\x00\x05\x00pong", 7);
    ASSERT_EQ(peers.client_.submit_data(tunnel_stream, ping).consumed_bytes_, ping.size());
    ASSERT_TRUE(peers.to_server([&](const ruvia::http3_event& event) {
        if (const auto* data = event.data()) {
            EXPECT_EQ(data->kind(), ruvia::http_stream_data_kind::tunnel);
        }
        server(event);
    }));
    EXPECT_EQ(server.data(tunnel_stream), ping);
    EXPECT_FALSE(server.tunnel_ended(tunnel_stream));

    ASSERT_EQ(peers.server_.submit_data(tunnel_stream, pong).consumed_bytes_, pong.size());
    ASSERT_EQ(peers.server_.finish_stream(tunnel_stream), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_client([&](const ruvia::http3_event& event) {
        if (const auto* data = event.data()) {
            EXPECT_EQ(data->kind(), ruvia::http_stream_data_kind::tunnel);
        }
        client(event);
    }));
    EXPECT_EQ(client.data(tunnel_stream), pong);
    EXPECT_TRUE(client.tunnel_ended(tunnel_stream));
    EXPECT_FALSE(server.tunnel_ended(tunnel_stream));
    ASSERT_EQ(peers.client_.finish_stream(tunnel_stream), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_TRUE(server.tunnel_ended(tunnel_stream));
}

TEST(Ruvia, http3_duplicate_request_preserves_live_upload_after_another_stream_retires) {
    http3_peers peers;
    constexpr ruvia::http_stream_id upload_id = 32;
    for (ruvia::http_stream_id id = 0; id < upload_id; id += 4) {
        ASSERT_EQ(peers.client_.submit_request_head(id, get_request_head), ruvia::http_submit_status::accepted);
    }
    constexpr std::array headers{ruvia::http_header_view{"Content-Type", "application/octet-stream"}};
    const ruvia::http_request_head_view upload{.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .headers_ = headers, .content_ = ruvia::http_request_content_plan::streaming(6)};
    ASSERT_EQ(peers.client_.submit_request_head(upload_id, upload), ruvia::http_submit_status::accepted);
    EXPECT_EQ(peers.client_.submit_request_head(upload_id, upload), ruvia::http_submit_status::invalid_state);
    ASSERT_EQ(peers.client_.submit_data(upload_id, "abc").consumed_bytes_, 3U);
    http3_event_log server;
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_EQ(server.data(upload_id), "abc");

    ASSERT_TRUE(submit_no_content_response(peers.server_, 0).has_value());
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_TRUE(client.ended(0));
    ASSERT_EQ(peers.client_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.server_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);

    EXPECT_EQ(peers.client_.submit_request_head(upload_id, upload), ruvia::http_submit_status::invalid_state);
    constexpr ruvia::http_stream_id next_id = upload_id + 4;
    ASSERT_EQ(peers.client_.submit_request_head(next_id, get_request_head), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.client_.submit_data(upload_id, "def").consumed_bytes_, 3U);
    ASSERT_EQ(peers.client_.finish_stream(upload_id), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_EQ(server.data(upload_id), "abcdef");
    EXPECT_TRUE(server.ended(upload_id));
    EXPECT_TRUE(server.ended(next_id));
}

TEST(Ruvia, http3_expect_continue_gates_data_and_fin_until_the_peer_answers) {
    http3_peers peers;
    const ruvia::http_request_head_view upload{
        .method_ = "POST",
        .authority_ = "example.test",
        .target_ = "/upload",
        .content_ = ruvia::http_request_content_plan::streaming(4),
        .expectation_ = ruvia::http_client_request_expectation::continue_,
    };
    ASSERT_EQ(peers.client_.submit_request_head(0, upload), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.client_.submit_request_head(4, upload), ruvia::http_submit_status::accepted);
    const auto pending = peers.client_.submit_data(0, "held");
    EXPECT_EQ(pending.status_, ruvia::http_data_submit_status::expectation_pending);
    EXPECT_EQ(pending.consumed_bytes_, std::size_t{0});
    EXPECT_THROW((void)peers.client_.finish_stream(0), std::logic_error);

    http3_event_log server;
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_TRUE(server.data(0).empty());
    EXPECT_FALSE(server.ended(0));
    ASSERT_EQ(peers.server_.submit_interim_response_head(0, ruvia::http_interim_response_head(ruvia::http_status::continue_)), ruvia::http_submit_status::accepted);
    ruvia::http_response rejection;
    rejection.status(ruvia::http_status::expectation_failed);
    const auto rejection_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::post, rejection);
    ASSERT_TRUE(peers.server_.submit_response_head(4, rejection, rejection_plan).has_value());
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));

    EXPECT_EQ(peers.client_.available_output_bytes(4), 0U);
    EXPECT_EQ(peers.client_.submit_data(4, "late").status_, ruvia::http_data_submit_status::closed);
    EXPECT_EQ(peers.client_.finish_stream(4), ruvia::http_finish_status::closed);
    ASSERT_EQ(peers.client_.submit_data(0, "body").consumed_bytes_, std::size_t{4});
    ASSERT_EQ(peers.client_.finish_stream(0), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_EQ(server.data(0), "body");
    EXPECT_TRUE(server.ended(0));
}

TEST(Ruvia, http3_typed_streaming_request_sends_validated_trailers_after_exact_content_length) {
    http3_peers peers;
    constexpr std::array headers{ruvia::http_header_view{"Content-Type", "application/octet-stream"}};
    ASSERT_TRUE(peers.client_.submit_request_head(0, ruvia::http_request_head_view{.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .headers_ = headers, .content_ = ruvia::http_request_content_plan::streaming(3)}) == ruvia::http_submit_status::accepted);
    constexpr std::array trailers{
        ruvia::http_header_view{"X-Checksum", "sha-256=abc"},
        ruvia::http_header_view{"Server-Timing", "db;dur=5"},
    };
    // Content short of the declared length rejects the trailers as a value.
    EXPECT_TRUE(peers.client_.finish_request(0, trailers) == ruvia::http_finish_status::invalid_message);
    EXPECT_EQ(peers.client_.submit_data(0, "abc").consumed_bytes_, std::size_t{3});
    for (const std::string_view name : {":path", "Content-Length", "Connection", "Host"}) {
        SCOPED_TRACE(name);
        const std::array invalid{ruvia::http_header_view{name, "invalid"}};
        EXPECT_TRUE(peers.client_.finish_request(0, invalid) == ruvia::http_finish_status::invalid_message);
    }
    ASSERT_TRUE(peers.client_.finish_request(0, trailers) == ruvia::http_finish_status::accepted);
    http3_event_log server;
    ASSERT_TRUE(peers.to_server(server));
    ASSERT_EQ(server.headers_.size(), std::size_t{1});
    EXPECT_TRUE(server.headers_[0].field("content-length") == "3");
    EXPECT_EQ(server.data(0), "abc");
    // The server receives the decoded trailer section with the message end.
    const auto* end = server.end(0);
    ASSERT_NE(end, nullptr);
    EXPECT_EQ(end->trailers_.size(), std::size_t{2});
    EXPECT_TRUE(end->field("x-checksum") == "sha-256=abc");
    EXPECT_TRUE(end->field("server-timing") == "db;dur=5");
    EXPECT_EQ(server.sequence_, "HDE");
}

TEST(Ruvia, http3_zero_length_request_and_response_deliver_trailers_without_data) {
    http3_peers peers;
    constexpr std::string_view empty_digest = "sha-256=:47DEQpj8HBSa+/TImW+5JCeuQeRkm5NMpJWZG3hSuFU=:";
    constexpr std::array headers{
        ruvia::http_header_view{"Trailer", "Content-Digest"},
        ruvia::http_header_view{"TE", "trailers"},
    };
    constexpr std::array trailers{ruvia::http_header_view{"Content-Digest", empty_digest}};
    const ruvia::http_request_head_view upload{
        .method_ = "POST",
        .authority_ = "example.test",
        .target_ = "/upload",
        .headers_ = headers,
        .content_ = ruvia::http_request_content_plan::streaming(0),
    };
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, upload, false, server));
    ASSERT_EQ(server.sequence_, "H");
    EXPECT_EQ(server.headers_.front().field("content-length"), "0");
    EXPECT_EQ(server.headers_.front().field("trailer"), "Content-Digest");
    ASSERT_EQ(peers.client_.finish_request(0, trailers), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    ASSERT_EQ(server.sequence_, "HE");
    EXPECT_EQ(server.ends_.front().field("content-digest"), empty_digest);

    ruvia::http_response response;
    response.header("Content-Length", "0");
    response.header("Trailer", "Content-Digest");
    ASSERT_TRUE(peers.server_.submit_streaming_response_head(0, std::move(response), ruvia::http_response_trailer_intent::present).has_value());
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.sequence_, "H");
    EXPECT_EQ(client.headers_.front().field("content-length"), "0");
    EXPECT_EQ(client.headers_.front().field("trailer"), "Content-Digest");
    EXPECT_EQ(peers.server_.submit_data(0, "x").status_, ruvia::http_data_submit_status::invalid_message);
    ASSERT_EQ(peers.server_.finish_response(0, ruvia::validate_http_response_trailers(trailers)), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.sequence_, "HE");
    EXPECT_EQ(client.ends_.front().field("content-digest"), empty_digest);
}

TEST(Ruvia, http3_typed_connect_can_advertise_trailers_for_a_non_2xx_response) {
    http3_peers peers;
    constexpr std::array fields{ruvia::http_header_view{"TE", "trailers"}};
    const ruvia::http_request_head_view request{.method_ = "CONNECT", .authority_ = "example.test:443", .headers_ = fields};
    http3_event_log server;
    ASSERT_EQ(peers.client_.submit_request_head(0, request), ruvia::http_submit_status::accepted);
    EXPECT_EQ(peers.client_.submit_data(0, {}).status_, ruvia::http_data_submit_status::complete);
    EXPECT_THROW((void)peers.client_.submit_data(0, "pending"), std::logic_error);
    ASSERT_TRUE(peers.to_server(server));
    ASSERT_EQ(server.sequence_, "H");
    EXPECT_EQ(server.headers_.front().field("te"), "trailers");
    ASSERT_EQ(peers.client_.submit_data(0, {}, ruvia::http_stream_end::end_stream).status_, ruvia::http_data_submit_status::complete);

    constexpr std::string_view digest = "sha-256=:47DEQpj8HBSa+/TImW+5JCeuQeRkm5NMpJWZG3hSuFU=:";
    constexpr std::array trailers{ruvia::http_header_view{"Content-Digest", digest}};
    ruvia::http_response response;
    response.status(ruvia::http_status::forbidden);
    response.header("Content-Length", "0");
    response.header("Trailer", "Content-Digest");
    ASSERT_TRUE(peers.server_.submit_streaming_response_head(0, std::move(response), ruvia::http_response_trailer_intent::present).has_value());
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_EQ(server.sequence_, "H");
    EXPECT_FALSE(server.ended(0));
    EXPECT_FALSE(server.tunnel_ended(0));
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.sequence_, "H");
    EXPECT_EQ(client.headers_.front().status_->value(), 403);
    EXPECT_EQ(client.headers_.front().field("trailer"), "Content-Digest");
    ASSERT_EQ(peers.server_.finish_response(0, ruvia::validate_http_response_trailers(trailers)), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.sequence_, "HE");
    EXPECT_EQ(client.ends_.front().field("content-digest"), digest);
}

TEST(Ruvia, http3_rejected_connect_rejects_client_trailers_and_omits_message_end_on_fin) {
    const auto reject_connect = [](http3_peers& peers, http3_event_log& server) {
        ASSERT_EQ(peers.client_.submit_request_head(0, {.method_ = "CONNECT", .authority_ = "example.test:443"}), ruvia::http_submit_status::accepted);
        ASSERT_TRUE(peers.to_server(server));
        ASSERT_EQ(server.sequence_, "H");

        ruvia::http_response forbidden;
        forbidden.status(ruvia::http_status::forbidden);
        const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::connect, forbidden);
        ASSERT_TRUE(peers.server_.submit_response_head(0, forbidden, plan).has_value());
    };

    // Stream 0: DATA and FIN after a 403 rejection are discarded without
    // emitting either message_end or tunnel_end.
    {
        http3_peers peers;
        http3_event_log server;
        ASSERT_NO_FATAL_FAILURE(reject_connect(peers, server));
        std::string data_wire;
        append_http3_wire_frame(data_wire, 0, "discarded");
        ASSERT_EQ(receive_http3_wire(peers.server_, 0, data_wire, true, peers.timestamp_, server).status_, ruvia::http3_transport_status::accepted);
        EXPECT_TRUE(server.data(0).empty());
        EXPECT_FALSE(server.ended(0));
        EXPECT_FALSE(server.tunnel_ended(0));
        EXPECT_EQ(server.sequence_, "H");
        EXPECT_FALSE(peers.server_.connection_error().has_value());
    }

    // Client trailers on a rejected CONNECT stream (with or without FIN) are
    // rejected as protocol errors (RFC 9114 §4.1 H3_FRAME_UNEXPECTED) and
    // never emit message_end or tunnel_end.
    for (const bool with_fin : {false, true}) {
        SCOPED_TRACE(with_fin);
        http3_peers peers;
        http3_event_log server;
        ASSERT_NO_FATAL_FAILURE(reject_connect(peers, server));
        std::string trailer_wire;
        append_http3_wire_headers(trailer_wire, {{"x-checksum", "abc"}});
        const auto result = receive_http3_wire(peers.server_, 0, trailer_wire, with_fin, peers.timestamp_, server);
        const bool rejected_by_transport = result.status_ == ruvia::http3_transport_status::protocol_error &&
            result.error_code_ == ruvia::http3_error_code::frame_unexpected &&
            peers.server_.connection_error() == ruvia::http3_error_code::frame_unexpected;
        const bool rejected_by_codec = result.status_ == ruvia::http3_transport_status::accepted && has_local_message_error(server, 0);
        EXPECT_TRUE(rejected_by_transport || rejected_by_codec);
        EXPECT_FALSE(server.ended(0));
        EXPECT_FALSE(server.tunnel_ended(0));
    }
}

TEST(Ruvia, http3_connect_rejects_nonzero_content_length_with_open_stream) {
    EXPECT_TRUE(parses(
        {
            {":method", "CONNECT"},
            {":authority", "example.test:443"},
            {"content-length", "0"},
        },
        false));
    EXPECT_FALSE(parses(
        {
            {":method", "CONNECT"},
            {":authority", "example.test:443"},
            {"content-length", "5"},
        },
        false));

    http3_peers peers({.enable_connect_protocol_ = true});
    const std::array extended_nonzero{
        http3_wire_field{":method", "CONNECT"},
        http3_wire_field{":protocol", "connect-udp"},
        http3_wire_field{":scheme", "https"},
        http3_wire_field{":authority", "example.test"},
        http3_wire_field{":path", "/.well-known/masque/udp/192.0.2.1/443/"},
        http3_wire_field{"capsule-protocol", "?1"},
        http3_wire_field{"content-length", "5"},
    };
    const auto received = receive_request(peers, extended_nonzero, false);
    EXPECT_TRUE(rejected(received, peers.server_));
}
