#if defined(RUVIA_ENABLE_HTTP3)

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <stdexcept>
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

[[nodiscard]] bool parses(std::span<const http3_wire_field> fields, bool stream_ended = true) {
    http3_peers peers;
    const auto received = receive_request(peers, fields, stream_ended);
    if (received.head_.has_value()) {
        EXPECT_TRUE(received.log_.transport_actions_.empty());
        return true;
    }
    EXPECT_TRUE(rejected(received, peers.server_));
    return false;
}

[[nodiscard]] std::optional<ruvia::http_server_expectation_plan> expectation_plan(std::span<const http3_wire_field> fields, bool stream_ended, ruvia::http_unsupported_expectation_policy policy) {
    http3_peers peers;
    const auto received = receive_request(peers, fields, stream_ended);
    return received.head_ ? std::optional{received.head_->expectation_plan(policy)} : std::nullopt;
}

}  // namespace

TEST(Ruvia, http3_request_head_parses_get_received_over_nghttp3) {
    http3_peers peers;
    constexpr std::array request_fields{
        ruvia::http_header_view{"cookie", "session=abc"},
        ruvia::http_header_view{"accept", "text/html"},
        ruvia::http_header_view{"cookie", "theme=dark"},
    };
    const auto head = peers.deliver_request_head(0, {.authority_ = "example.test", .target_ = "/search?q=h3&page=2", .headers_ = request_fields});
    ASSERT_TRUE(head.has_value());
    EXPECT_EQ(head->stream_id(), 0U);
    EXPECT_EQ(head->method(), "GET");
    EXPECT_EQ(head->scheme(), "https");
    EXPECT_EQ(head->authority(), "example.test");
    EXPECT_EQ(head->path(), "/search?q=h3&page=2");
    EXPECT_FALSE(head->connect());
    EXPECT_TRUE(head->stream_ended());
    EXPECT_FALSE(head->early_data());
    EXPECT_EQ(head->content(), ruvia::http_request_content_indication::no_content);

    const auto req = head->build_request();
    EXPECT_EQ(req.known_method(), ruvia::http_known_method::get);
    EXPECT_EQ(req.protocol_version(), ruvia::http_protocol_version::http3);
    EXPECT_EQ(req.target_form(), ruvia::http_request_target_form::http3);
    EXPECT_EQ(req.target(), "/search?q=h3&page=2");
    EXPECT_EQ(req.path(), "/search");
    EXPECT_EQ(req.raw_query(), "q=h3&page=2");
    EXPECT_EQ(req.last_raw_query_value("page"), "2");
    EXPECT_EQ(req.header("host"), "example.test");
    EXPECT_EQ(req.header("accept"), "text/html");
    EXPECT_EQ(req.header("cookie"), "session=abc; theme=dark");
    EXPECT_EQ(req.cookie("session"), "abc");
    EXPECT_EQ(req.cookie("theme"), "dark");
    EXPECT_TRUE(req.body().empty());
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
    for (const auto& tc : cases) {
        SCOPED_TRACE(tc.expected_);
        std::optional<ruvia::http_stream_request_head_event> head;
        {
            http3_peers peers;
            const auto fields = std::to_array<http3_wire_field>({{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, {"cookie", tc.crumbs_[0]}, {"cookie", tc.crumbs_[1]}, {"cookie", tc.crumbs_[2]}});
            auto received = receive_request(peers, fields, true);
            ASSERT_TRUE(received.head_.has_value());
            head.emplace(std::move(*received.head_));
        }
        const auto req = head->build_request();
        EXPECT_EQ(req.header("cookie"), tc.expected_.empty() ? std::nullopt : std::optional<std::string_view>{tc.expected_});
    }
}

TEST(Ruvia, http3_request_head_keeps_wide_fields_and_host_past_64_kib) {
    http3_peers peers({.settings_ = {.max_field_section_size_ = 2 * ruvia::max_http_header_bytes}});
    const std::string name(256, 'n');
    const auto prefix = std::string_view(name).substr(0, 255);
    const std::string value(ruvia::max_http_header_bytes, 'v');
    const auto fields = std::to_array<http3_wire_field>({
        {":method", "GET"},
        {":scheme", "https"},
        {":path", "/"},
        {prefix, prefix},
        {name, ""},
        {"x-large", value},
        {"host", "example.test"},
        {"x-last", "end"},
    });
    const auto received = receive_request(peers, fields, true);
    ASSERT_TRUE(received.head_);
    const auto req = received.head_->build_request();
    EXPECT_EQ(req.header(prefix), prefix);
    EXPECT_EQ(req.header(name), "");
    EXPECT_EQ(req.header("x-large"), value);
    EXPECT_EQ(req.authority(), "example.test");
    EXPECT_EQ(req.header("x-last"), "end");
}

TEST(Ruvia, http3_request_head_bounds_single_and_joined_cookie_values) {
    for (const bool split : {false, true}) {
        for (const std::size_t excess : {std::size_t{0}, std::size_t{1}}) {
            http3_peers peers({.settings_ = {.max_field_section_size_ = 4 * ruvia::max_http_header_bytes}});
            const std::string first = "a=" + std::string(ruvia::max_http_header_bytes - 2 - (split ? 5 : 0) + excess, 'x');
            std::vector<http3_wire_field> fields{{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, {"cookie", first}};
            if (split) {
                fields.push_back({"cookie", "b=2"});
            }
            const auto received = receive_request(peers, fields, true);
            if (excess != 0 && !split) {
                EXPECT_EQ(received.result_.status_, ruvia::http3_transport_status::protocol_error);
                EXPECT_FALSE(received.log_.names_message(0));
            } else if (excess != 0) {
                EXPECT_TRUE(rejected(received, peers.server_));
                EXPECT_TRUE(has_local_message_error(received.log_, 0, true));
            } else {
                ASSERT_TRUE(received.head_.has_value());
                const auto req = received.head_->build_request();
                EXPECT_EQ(req.header("cookie"), first + (split ? "; b=2" : ""));
            }
        }
    }
}

TEST(Ruvia, http3_request_head_parses_connect_authority_and_validates_semantics) {
    // CONNECT head over nghttp3 carries authority form only.
    {
        http3_peers peers;
        const auto head = peers.deliver_request_head(0, {.method_ = "CONNECT", .authority_ = "proxy.test:443"});
        ASSERT_TRUE(head.has_value());
        EXPECT_TRUE(head->connect());
        EXPECT_FALSE(head->stream_ended());
        EXPECT_EQ(head->authority(), "proxy.test:443");
        EXPECT_TRUE(head->scheme().empty() && head->path().empty());
        const auto req = head->build_request("tunnel");
        EXPECT_EQ(req.known_method(), ruvia::http_known_method::connect);
        EXPECT_EQ(req.protocol_version(), ruvia::http_protocol_version::http3);
        EXPECT_EQ(req.target(), "proxy.test:443");
        EXPECT_EQ(req.body(), "tunnel");

        http3_peers outgoing;
        ruvia::http_request_head_view forwarded{.method_ = req.method(), .authority_ = "PROXY.test:443", .headers_ = req.headers(), .field_source_ = ruvia::http_request_field_source::forwarded};
        EXPECT_EQ(outgoing.client_.submit_request_head(0, forwarded), ruvia::http_submit_status::invalid_message);
        forwarded.authority_ = req.authority();
        const auto received = outgoing.deliver_request_head(0, forwarded);
        ASSERT_TRUE(received);
        EXPECT_TRUE(received->connect());
        EXPECT_EQ(received->authority(), "proxy.test:443");
        const auto relayed = received->build_request();
        EXPECT_EQ(relayed.header("host"), "proxy.test:443");
    }

    // Host-only https request synthesizes authority; open POST preserves Content-Length.
    {
        http3_peers peers;
        const auto host_only = std::to_array<http3_wire_field>({{":method", "GET"}, {":scheme", "https"}, {":path", "/"}, {"host", "example.test"}});
        const auto received = receive_request(peers, host_only, true);
        ASSERT_TRUE(received.head_.has_value());
        const auto req = received.head_->build_request();
        EXPECT_EQ(req.authority(), "example.test");
        EXPECT_EQ(req.header("host"), "example.test");
    }
    {
        http3_peers peers;
        const auto post_cl = std::to_array<http3_wire_field>({{":method", "POST"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/upload"}, {"content-length", "5"}});
        const auto received = receive_request(peers, post_cl, false);
        ASSERT_TRUE(received.head_.has_value());
        EXPECT_EQ(received.head_->declared_content_length(), 5U);
        EXPECT_EQ(received.head_->content(), ruvia::http_request_content_indication::will_follow);
    }

    // Valid & malformed RFC 9114 request head matrix.
    struct wire_case final {
        std::vector<http3_wire_field> fields_;
        bool fin_;
        bool ok_;
    };
    const wire_case cases[]{
        {{{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, {"host", "example.test"}}, true, true},
        {{{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, {"host", "other.test"}}, true, false},
        {{{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test:443"}, {":path", "/"}, {"host", "example.test"}}, true, false},
        {{{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, {"host", "EXAMPLE.test"}}, true, false},
        {{{":method", "OPTIONS"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "*"}}, true, true},
        {{{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "*"}}, true, false},
        {{{":method", "GET"}, {":scheme", "https"}, {":path", "/"}}, true, false},
        {{{":method", "GET"}, {":scheme", "https"}, {":path", "/"}, {"host", ""}}, true, false},
        {{{":method", "GET"}, {":scheme", "custom"}, {":authority", "example.test"}, {":path", "relative"}}, true, false},
        {{{":method", "GET"}, {":scheme", "custom"}, {":authority", "example.test"}, {":path", "//nested"}}, true, true},
        {{{":method", "GET"}, {":scheme", "custom"}, {":authority", ""}, {":path", "/"}}, true, false},
        {{{":method", "GET"}, {":scheme", "custom"}, {":path", "/"}, {"host", ""}}, true, false},
        {{{":method", "POST"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/upload"}, {"content-length", "5"}}, true, false},
        {{{":method", "POST"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/upload"}, {"content-length", "0"}}, true, true},
        {{{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, {"x-trace", "valid value"}}, true, true},
        {{{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, {"X-Trace", "value"}}, true, false},
        {{{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, {"connection", "keep-alive"}}, true, false},
        {{{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, {"transfer-encoding", "chunked"}}, true, false},
        {{{":method", "GET"}, {":scheme", "https"}, {"accept", "*/*"}, {":authority", "example.test"}, {":path", "/"}}, true, false},
        {{{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, {":status", "200"}}, true, false},
        {{{":method", "CONNECT"}, {":scheme", "https"}, {":authority", "proxy.test:443"}}, false, false},
        {{{":method", "CONNECT"}, {":authority", "proxy.test:443"}, {":path", "/"}}, false, false},
        {{{":method", "CONNECT"}}, false, false},
        {{{":method", "CONNECT"}, {":authority", "proxy.test"}}, false, false},
        {{{":method", "CONNECT"}, {":authority", ":443"}}, false, false},
        {{{":method", "CONNECT"}, {":authority", "user@proxy.test:443"}}, false, false},
        {{{":method", "CONNECT"}, {":authority", "example.test:443"}, {"content-length", "0"}}, false, true},
        {{{":method", "CONNECT"}, {":authority", "example.test:443"}, {"content-length", "5"}}, false, false},
        {{{":method", "CONNECT"}, {":authority", "example.test:443"}, {"content-length", ""}}, false, false},
        {{{":method", "CONNECT"}, {":authority", "example.test:443"}, {"content-length", "0x0"}}, false, false},
        {{{":method", "CONNECT"}, {":authority", "example.test:443"}, {"content-length", "0"}, {"content-length", "0"}}, false, false},
    };
    for (std::size_t i = 0; i < std::size(cases); ++i) {
        EXPECT_EQ(parses(cases[i].fields_, cases[i].fin_), cases[i].ok_) << i;
    }

    // Extended CONNECT with nonzero Content-Length is also rejected.
    http3_peers ext_peers({.enable_connect_protocol_ = true});
    const auto extended_nonzero = std::to_array<http3_wire_field>({
        {":method", "CONNECT"},
        {":protocol", "connect-udp"},
        {":scheme", "https"},
        {":authority", "example.test"},
        {":path", "/.well-known/masque/udp/192.0.2.1/443/"},
        {"capsule-protocol", "?1"},
        {"content-length", "5"},
    });
    EXPECT_TRUE(rejected(receive_request(ext_peers, extended_nonzero, false), ext_peers.server_));
}

TEST(Ruvia, http3_connect_preserves_zero_length_and_rejects_fragmented_nonzero_on_its_stream) {
    http3_observation obs;
    http3_peers peers({.enable_connect_protocol_ = true, .observers_ = {.field_observer_ = &http3_observation::field, .context_ = &obs}});
    const auto bad = wire_headers({{":method", "CONNECT"}, {":authority", "example.test:443"}, {"content-length", "01"}});
    http3_event_log log;
    const std::string_view wire(bad);
    ASSERT_EQ(receive_http3_wire(peers.server_, 0, wire.substr(0, wire.size() - 1), false, peers.timestamp_, log).status_, ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(peers.server_.header_block_in_progress());
    ASSERT_EQ(receive_http3_wire(peers.server_, 0, wire.substr(wire.size() - 1), false, peers.timestamp_, log).status_, ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(has_local_message_error(log, 0, false));
    EXPECT_FALSE(log.names_message(0) || peers.server_.header_block_in_progress() || peers.server_.connection_error());

    obs.fields_.clear();
    const auto fields = std::to_array<http3_wire_field>({{":method", "CONNECT"}, {":protocol", "example"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/tunnel"}, {"content-length", "00"}, {"x-tunnel", "demo"}});
    const auto accepted = receive_request(peers, fields, false, 4);
    ASSERT_TRUE(accepted.head_);
    EXPECT_EQ(accepted.head_->declared_content_length(), 0U);
    const auto request = accepted.head_->build_request();
    EXPECT_EQ(request.header("content-length"), "00");
    ASSERT_EQ(obs.fields_.size(), fields.size() + 2);
    for (std::size_t i = 0; i < fields.size(); ++i) {
        EXPECT_EQ(obs.fields_[i + 1].field_index_, i);
        EXPECT_EQ(obs.fields_[i + 1].name_, fields[i].name_);
        EXPECT_EQ(obs.fields_[i + 1].value_, fields[i].value_);
    }
}

TEST(Ruvia, http3_masque_requires_a_path_component_before_the_query) {
    http3_peers peers({.enable_connect_protocol_ = true});
    ASSERT_TRUE(peers.exchange_settings());
    const auto invalid = std::to_array<http3_wire_field>({{":method", "CONNECT"}, {":protocol", "connect-udp"}, {":scheme", "custom"}, {":authority", "proxy.test"}, {":path", "?h=host&p=53"}});
    EXPECT_TRUE(rejected(receive_request(peers, invalid, false), peers.server_));
    ruvia::http_request_head_view request{.method_ = "CONNECT", .protocol_ = "connect-ip", .scheme_ = "custom", .authority_ = "proxy.test", .target_ = "?target=*"};
    EXPECT_EQ(peers.client_.submit_request_head(4, request), ruvia::http_submit_status::invalid_message);
    request.target_ = "/?target=*";
    const auto head = peers.deliver_request_head(4, request);
    ASSERT_TRUE(head);
    EXPECT_EQ(head->path(), "/?target=*");
}

TEST(Ruvia, http3_masque_protocol_matching_preserves_capsule_restrictions_across_case) {
    for (const std::string_view protocol : {"Connect-Udp", "CONNECT-IP"}) {
        http3_peers peers({.enable_connect_protocol_ = true});
        ASSERT_TRUE(peers.exchange_settings());
        const auto fields = std::to_array<http3_wire_field>({{":method", "CONNECT"}, {":protocol", protocol}, {":scheme", "https"}, {":authority", "proxy.test"}, {":path", "/tunnel"}, {"content-length", "0"}});
        EXPECT_TRUE(rejected(receive_request(peers, fields, false), peers.server_));
        const auto accepted = receive_request(peers, std::span(fields).first(5), false, 4);
        ASSERT_TRUE(accepted.head_);
        EXPECT_EQ(accepted.head_->protocol(), protocol);
        EXPECT_EQ(accepted.head_->connect_protocol(), protocol == "Connect-Udp" ? "connect-udp" : "connect-ip");
    }
}

TEST(Ruvia, http3_capsule_tunnels_reject_content_fields_and_incompatible_success_codes) {
    http3_peers peers({.enable_connect_protocol_ = true});
    ASSERT_TRUE(peers.exchange_settings());
    const auto invalid = std::to_array<http3_wire_field>({{":method", "CONNECT"}, {":protocol", "connect-udp"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/tunnel"}, {"content-length", "00"}});
    EXPECT_TRUE(rejected(receive_request(peers, invalid, false), peers.server_));
    constexpr std::array content{ruvia::http_header_view{"Content-Type", "application/octet-stream"}};
    ruvia::http_request_head_view request{.method_ = "CONNECT", .protocol_ = "connect-udp", .authority_ = "proxy.test", .target_ = "/udp", .headers_ = content};
    EXPECT_EQ(peers.client_.submit_request_head(4, request), ruvia::http_submit_status::invalid_message);
    request.headers_ = std::span<const ruvia::http_header_view>{};
    ASSERT_TRUE(peers.deliver_request_head(4, request));
    for (auto status : {ruvia::http_status::no_content, ruvia::http_status::reset_content, ruvia::http_status::partial_content}) {
        ruvia::http_response response;
        response.status(status);
        EXPECT_TRUE(rejected_with(peers.server_.submit_connect_response_head(4, response), ruvia::http_response_head_error::invalid_message));
    }
    ruvia::http_response response;
    response.header("Content-Type", "text/plain");
    EXPECT_TRUE(rejected_with(peers.server_.submit_connect_response_head(4, response), ruvia::http_response_head_error::invalid_message));
    response.remove_header("Content-Type");
    ASSERT_TRUE(peers.server_.submit_connect_response_head(4, response));
    http3_event_log client;
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(client.headers_.size(), 1U);
    EXPECT_EQ(client.headers_.front().stream_id_, 4U);
    ASSERT_TRUE(peers.deliver_request_head(8, request));
    const auto wire = wire_headers({{":status", "200"}, {"content-type", "application/octet-stream"}});
    EXPECT_EQ(receive_http3_wire_response(peers, 8, wire, false, client).status_, ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(has_local_message_error(client, 8, false));
    EXPECT_FALSE(client.header(8));
}

TEST(Ruvia, http3_masque_failure_cancels_open_directions_but_not_other_capsule_requests) {
    http3_peers peers({.enable_connect_protocol_ = true});
    ASSERT_TRUE(peers.exchange_settings());
    http3_event_log client;
    ASSERT_TRUE(peers.deliver_request_head(0, {.method_ = "CONNECT", .protocol_ = "connect-ip", .authority_ = "proxy.test", .target_ = "/ip"}));
    const auto wire = wire_headers({{":status", "103"}}) + wire_headers({{":status", "302"}}) + wire_data("late");
    ASSERT_EQ(receive_http3_wire_response(peers, 0, wire, false, client).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(client.headers_.size(), 2U);
    EXPECT_EQ(client.headers_.back().status_, ruvia::http_received_status{302});
    EXPECT_TRUE(has_local_reset_pair(client, 0, ruvia::http3_error_code::request_cancelled));
    EXPECT_TRUE(client.data(0).empty());
    EXPECT_FALSE(client.ended(0));

    client.clear();
    ASSERT_TRUE(peers.deliver_request_head(4, {.method_ = "CONNECT", .protocol_ = "connect-udp", .authority_ = "proxy.test", .target_ = "/udp"}));
    ASSERT_EQ(receive_http3_wire_response(peers, 4, wire_headers({{":status", "403"}}), true, client).status_, ruvia::http3_transport_status::accepted);
    ASSERT_EQ(client.transport_actions_.size(), 1U);
    EXPECT_TRUE(has_local_cancel(client, 4, ruvia::http3_transport_action::reset_stream));

    client.clear();
    constexpr std::array fields{ruvia::http_header_view{"capsule-protocol", "?1"}};
    ASSERT_TRUE(peers.deliver_request_head(8, {.method_ = "CONNECT", .protocol_ = "example", .authority_ = "proxy.test", .target_ = "/other", .headers_ = fields}));
    ASSERT_EQ(receive_http3_wire_response(peers, 8, wire, true, client).status_, ruvia::http3_transport_status::accepted);
    EXPECT_TRUE(client.transport_actions_.empty());
    EXPECT_EQ(client.data(8), "late");
    EXPECT_TRUE(client.ended(8));
}

TEST(Ruvia, http3_capsule_response_rejects_filtered_content_length_only_on_the_tunnel_stream) {
    http3_peers peers({.enable_connect_protocol_ = true});
    ASSERT_TRUE(peers.exchange_settings());
    http3_event_log client;
    for (const auto id : {0U, 4U}) {
        const bool masque = id == 0;
        ASSERT_TRUE(peers.deliver_request_head(id, {.method_ = "CONNECT", .protocol_ = masque ? "connect-udp" : "example", .authority_ = "proxy.test", .target_ = "/tunnel"}));
        // The final response can be the first indication of Capsule Protocol.
        const auto success = masque ? wire_headers({{":status", "200"}, {"content-length", "0"}})
                                    : wire_headers({{":status", "200"}, {"content-length", "1"}, {"capsule-protocol", "?1"}});
        const auto wire = wire_headers({{":status", "103"}}) + success + wire_data("x");
        ASSERT_EQ(receive_http3_wire_response(peers, id, wire, false, client).status_, ruvia::http3_transport_status::accepted);
        ASSERT_EQ(client.headers_.size(), 1U);
        EXPECT_EQ(client.headers_.front().status_, ruvia::http_received_status{103});
        EXPECT_TRUE(has_local_message_error(client, id, false));
        EXPECT_TRUE(client.data(id).empty());
        EXPECT_FALSE(peers.client_.connection_error());
        client.clear();
    }

    // Ordinary CONNECT ignores the length rather than framing the tunnel with it.
    ASSERT_TRUE(peers.deliver_request_head(8, {.method_ = "CONNECT", .authority_ = "proxy.test:443"}));
    const auto plain = wire_headers({{":status", "200"}, {"content-length", "0"}}) + wire_data("ok");
    ASSERT_EQ(receive_http3_wire_response(peers, 8, plain, true, client).status_, ruvia::http3_transport_status::accepted);
    EXPECT_EQ(client.data(8), "ok");
    EXPECT_TRUE(client.tunnel_ended(8));
}

TEST(Ruvia, http3_server_resets_only_the_stream_of_a_semantically_malformed_request) {
    const std::array<std::vector<http3_wire_field>, 2> malformed{{
        {{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, {"host", "other.test"}},
        {{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/%zz"}},
    }};
    for (const auto& fields : malformed) {
        http3_peers peers;
        const auto received = receive_request(peers, fields, false);
        EXPECT_EQ(received.result_.status_, ruvia::http3_transport_status::accepted);
        EXPECT_TRUE(has_local_message_error(received.log_, 0, false));
        EXPECT_FALSE(received.head_.has_value());
        EXPECT_EQ(received.log_.sequence_, "TT");
        EXPECT_FALSE(peers.server_.connection_error());

        http3_event_log late;
        EXPECT_EQ(receive_http3_wire(peers.server_, 0, wire_data("late"), true, peers.timestamp_, late).status_, ruvia::http3_transport_status::accepted);
        EXPECT_FALSE(late.names_message(0));
        const auto valid = std::to_array<http3_wire_field>({{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}});
        const auto next = receive_request(peers, valid, true, 4);
        ASSERT_TRUE(next.head_.has_value());
        EXPECT_EQ(next.head_->stream_id(), 4U);
        EXPECT_TRUE(next.log_.ended(4));
    }
}

TEST(Ruvia, http3_request_head_plans_expectations_and_enforces_field_count_limit) {
    const auto continue_body = std::to_array<http3_wire_field>({{":method", "PUT"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/object"}, {"content-length", "10"}, {"expect", "100-continue"}});
    const auto continue_empty = std::to_array<http3_wire_field>({{":method", "PUT"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/object"}, {"expect", "100-continue"}});
    const auto unknown = std::to_array<http3_wire_field>({{":method", "PUT"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/object"}, {"content-length", "10"}, {"expect", "x-unknown-expectation"}});
    EXPECT_EQ(expectation_plan(continue_body, false, ruvia::http_unsupported_expectation_policy::reject), ruvia::http_server_expectation_plan::send_continue);
    EXPECT_EQ(expectation_plan(continue_empty, true, ruvia::http_unsupported_expectation_policy::reject), ruvia::http_server_expectation_plan::no_action);
    EXPECT_EQ(expectation_plan(unknown, false, ruvia::http_unsupported_expectation_policy::reject), ruvia::http_server_expectation_plan::reject_unsupported);
    EXPECT_EQ(expectation_plan(unknown, false, ruvia::http_unsupported_expectation_policy::ignore), ruvia::http_server_expectation_plan::no_action);

    for (const bool with_cookie : {false, true}) {
        const auto limit = ruvia::max_http_header_fields - 1 - static_cast<std::size_t>(with_cookie);
        for (const std::size_t count : {limit, limit + 1}) {
            http3_peers peers;
            std::vector<http3_wire_field> fields{{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}};
            fields.resize(fields.size() + count, {"x-field", "v"});
            if (with_cookie) {
                fields.push_back({"cookie", "a=1"});
            }
            const auto received = receive_request(peers, fields, true);
            if (count == limit) {
                ASSERT_TRUE(received.head_.has_value());
                const auto req = received.head_->build_request();
                EXPECT_EQ(req.headers().size(), ruvia::max_http_header_fields);
            } else {
                EXPECT_TRUE(rejected(received, peers.server_));
            }
        }
    }
}

TEST(Ruvia, http3_http_targets_require_authority_or_nonempty_host_even_for_asterisk) {
    http3_peers peers({.enable_connect_protocol_ = true});
    ASSERT_TRUE(peers.exchange_settings());
    constexpr std::array empty_host{ruvia::http_header_view{"Host", ""}};
    constexpr std::array host{ruvia::http_header_view{"Host", "example.test"}};
    EXPECT_EQ(peers.client_.submit_request_head(0, {.scheme_ = "custom", .authority_ = ""}), ruvia::http_submit_status::invalid_message);
    EXPECT_EQ(peers.client_.submit_request_head(0, {.scheme_ = "file", .authority_ = "", .headers_ = empty_host}), ruvia::http_submit_status::invalid_message);
    EXPECT_EQ(peers.client_.submit_request_head(0, {.scheme_ = "file", .headers_ = empty_host}), ruvia::http_submit_status::invalid_message);
    EXPECT_EQ(peers.client_.submit_request_head(0, {.method_ = "CONNECT", .protocol_ = "example", .scheme_ = "custom"}), ruvia::http_submit_status::invalid_message);
    ruvia::http_request_head_view options{.method_ = "OPTIONS", .target_ = "*"};
    EXPECT_EQ(peers.client_.submit_request_head(0, options), ruvia::http_submit_status::invalid_message);
    options.headers_ = empty_host;
    EXPECT_EQ(peers.client_.submit_request_head(0, options), ruvia::http_submit_status::invalid_message);
    options.headers_ = host;
    options.authority_ = "example.test:443";
    EXPECT_EQ(peers.client_.submit_request_head(0, options), ruvia::http_submit_status::invalid_message);
    options.authority_.reset();
    const auto asterisk = peers.deliver_request_head(0, options);
    ASSERT_TRUE(asterisk);
    EXPECT_EQ(asterisk->path(), "*");
    EXPECT_EQ(asterisk->authority(), "example.test");
    constexpr std::array fields{ruvia::http_header_view{"Accept", "*/*"}, host[0]};
    const auto regular = peers.deliver_request_head(4, {.headers_ = fields});
    ASSERT_TRUE(regular);
    EXPECT_EQ(regular->authority(), "example.test");
    const auto request = regular->build_request();
    ASSERT_EQ(request.headers().size(), 2U);
    EXPECT_EQ(request.headers()[0].name(), "host");
    EXPECT_EQ(request.headers()[1].name(), "accept");
}

TEST(Ruvia, http3_mandatory_websocket_uri_authority_is_not_generic_userinfo) {
    http3_peers peers;
    for (const std::string_view scheme : {"ws", "WsS"}) {
        EXPECT_EQ(peers.client_.submit_request_head(0, {.scheme_ = scheme}), ruvia::http_submit_status::invalid_message);
        EXPECT_EQ(peers.client_.submit_request_head(0, {.scheme_ = scheme, .authority_ = "user@example.test"}), ruvia::http_submit_status::invalid_message);
    }
    EXPECT_EQ(peers.client_.submit_request_head(0, {.scheme_ = "custom", .target_ = "//nested"}), ruvia::http_submit_status::invalid_message);
    constexpr std::array host{ruvia::http_header_view{"host", "example.test"}};
    const auto head = peers.deliver_request_head(0, {.scheme_ = "wss", .target_ = "//nested", .headers_ = host});
    ASSERT_TRUE(head);
    EXPECT_EQ(head->authority(), "example.test");
    EXPECT_EQ(head->path(), "//nested");
}

TEST(Ruvia, http3_file_target_validates_host_fallback_before_opening_stream) {
    http3_peers peers;
    constexpr std::array port{ruvia::http_header_view{"host", "example.test:80"}};
    EXPECT_EQ(peers.client_.submit_request_head(0, {.scheme_ = "file", .target_ = "/item", .headers_ = port}), ruvia::http_submit_status::invalid_message);
    const auto bad = std::to_array<http3_wire_field>({{":method", "GET"}, {":scheme", "file"}, {":path", "/item"}, {"host", "example.test:80"}});
    EXPECT_FALSE(parses(bad));
    constexpr std::array host{ruvia::http_header_view{"host", "example.test"}};
    const auto head = peers.deliver_request_head(0, {.scheme_ = "file", .target_ = "/Item%3F", .headers_ = host});
    ASSERT_TRUE(head);
    EXPECT_EQ(head->authority(), "example.test");
    EXPECT_EQ(head->path(), "/Item%3F");
}

TEST(Ruvia, http3_ftp_requires_a_host_in_authority_or_host) {
    http3_peers peers;
    EXPECT_EQ(peers.client_.submit_request_head(0, {.scheme_ = "FtP"}), ruvia::http_submit_status::invalid_message);
    EXPECT_EQ(peers.client_.submit_request_head(0, {.scheme_ = "ftp", .authority_ = "user@:21"}), ruvia::http_submit_status::invalid_message);
    constexpr std::array host{ruvia::http_header_view{"host", "example.test"}};
    const auto head = peers.deliver_request_head(0, {.scheme_ = "ftp", .headers_ = host});
    ASSERT_TRUE(head);
    EXPECT_EQ(head->authority(), "example.test");

    // nghttp3 excludes '@' on input; a URI with userinfo is still valid to send.
    EXPECT_EQ(peers.client_.submit_request_head(4, {.scheme_ = "ftp", .authority_ = "user@example.test"}), ruvia::http_submit_status::accepted);
    const auto bad = std::to_array<http3_wire_field>({{":method", "GET"}, {":authority", ":21"}, {":scheme", "FTP"}, {":path", "/"}});
    EXPECT_FALSE(parses(bad, true));
}

TEST(Ruvia, http3_regular_request_submission_rejects_invalid_heads_without_consuming_stream_ids) {
    http3_peers peers;
    constexpr std::array forbidden{ruvia::http_header_view{"Connection", "close"}};
    constexpr std::array pseudo{ruvia::http_header_view{":path", "/injected"}};
    constexpr std::array unpaired{ruvia::http_header_view{"if-range", "\"unpaired\""}};
    constexpr std::array response_only{ruvia::http_header_view{"Set-Cookie", "sid=1"}};
    const std::array<ruvia::http_request_head_view, 11> bad_heads{{
        {.authority_ = "example.test", .headers_ = response_only},
        {.authority_ = "example.test", .headers_ = unpaired},
        {.method_ = "QUERY", .authority_ = "example.test"},
        {.method_ = "GET\r\n", .authority_ = "example.test", .target_ = "/search?q=h3"},
        {.method_ = "CONNECT", .authority_ = "example.test", .target_ = "/search?q=h3"},
        {.scheme_ = "1https", .authority_ = "example.test", .target_ = "/search?q=h3"},
        {.authority_ = "user@example.test", .target_ = "/search?q=h3"},
        {.authority_ = "example.test", .target_ = "https://other.test/resource"},
        {.method_ = "TRACE", .authority_ = "example.test", .target_ = "/search?q=h3", .content_ = ruvia::http_request_content_plan::known_length(1)},
        {.authority_ = "example.test", .target_ = "/search?q=h3", .headers_ = forbidden},
        {.authority_ = "example.test", .target_ = "/search?q=h3", .headers_ = pseudo},
    }};
    for (const auto& bad : bad_heads) {
        EXPECT_EQ(peers.client_.submit_request_head(0, bad), ruvia::http_submit_status::invalid_message);
    }

    std::vector<ruvia::http_header_view> fields{{"cookie", "a=1"}, {"cookie", "b=2"}};
    fields.resize(fields.size() + ruvia::max_http_header_fields - 1, {"x-note", "value"});
    EXPECT_EQ(peers.client_.submit_request_head(0, {.authority_ = "example.test", .target_ = "/search?q=h3", .headers_ = fields}), ruvia::http_submit_status::invalid_message);
    fields.pop_back();
    http3_event_log server;
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_TRUE(server.headers_.empty());
    ASSERT_EQ(peers.client_.submit_request_head(0, {.authority_ = "example.test", .target_ = "/search?q=h3", .headers_ = fields}), ruvia::http_submit_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    ASSERT_EQ(server.headers_.size(), 1U);
    EXPECT_EQ(server.headers_[0].field(":path"), "/search?q=h3");
    EXPECT_EQ(server.headers_[0].field("host"), "example.test");
    EXPECT_EQ(server.headers_[0].field("cookie"), "a=1; b=2");
    EXPECT_TRUE(server.ended(0));
}

TEST(Ruvia, http3_request_te_list_round_trips_with_exact_wire_budget) {
    constexpr auto limit = std::string_view(":methodGET:schemehttps:authorityexample.test:path/tetrailers").size() + 5U * 32U;
    http3_peers peers({.settings_ = {.max_field_section_size_ = limit}});
    ASSERT_TRUE(peers.exchange_settings());
    constexpr std::array mixed{ruvia::http_header_view{"TE", "trailers, gzip"}};
    EXPECT_EQ(peers.client_.submit_request_head(0, {.authority_ = "example.test", .headers_ = mixed}), ruvia::http_submit_status::invalid_message);

    constexpr std::array repeated{ruvia::http_header_view{"TE", "TRAILERS , trailers"}};
    const auto head = peers.deliver_request_head(0, {.authority_ = "example.test", .headers_ = repeated});
    ASSERT_TRUE(head);
    const auto request = head->build_request();
    EXPECT_EQ(request.header("te"), "trailers");
}

TEST(Ruvia, http3_all_request_head_forms_obey_peer_but_not_local_section_budgets) {
    // Peer MAX_FIELD_SECTION_SIZE clamps outbound requests; local receive
    // MAX_FIELD_SECTION_SIZE does not restrict what this endpoint sends (RFC 9114 §4.2.2).
    {
        ruvia::http3_server_options s_opts{.settings_ = {.max_field_section_size_ = 512}, .enable_connect_protocol_ = true};
        http3_peers peers(s_opts);
        ASSERT_TRUE(peers.exchange_settings());
        const std::string large(1024, 'x');
        const std::array oversized{ruvia::http_header_view{"x-large", large}};
        ruvia::http_request_head_view ordinary{.authority_ = "example.test", .headers_ = oversized};
        ruvia::http_request_head_view connect{.method_ = "CONNECT", .authority_ = "example.test:443", .headers_ = oversized};
        ruvia::http_request_head_view extended{.method_ = "CONNECT", .protocol_ = "connect-udp", .authority_ = "example.test", .target_ = "/ws", .headers_ = oversized};
        EXPECT_EQ(peers.client_.submit_request_head(0, ordinary), ruvia::http_submit_status::invalid_message);
        EXPECT_EQ(peers.client_.submit_request_head(4, connect), ruvia::http_submit_status::invalid_message);
        EXPECT_EQ(peers.client_.submit_request_head(8, extended), ruvia::http_submit_status::invalid_message);
        http3_event_log server;
        ASSERT_TRUE(peers.to_server(server));
        EXPECT_TRUE(server.headers_.empty());
        ordinary.headers_ = std::span<const ruvia::http_header_view>{};
        connect.headers_ = std::span<const ruvia::http_header_view>{};
        extended.headers_ = std::span<const ruvia::http_header_view>{};
        ASSERT_EQ(peers.client_.submit_request_head(0, ordinary), ruvia::http_submit_status::accepted);
        ASSERT_EQ(peers.client_.submit_request_head(4, connect), ruvia::http_submit_status::accepted);
        ASSERT_EQ(peers.client_.submit_request_head(8, extended), ruvia::http_submit_status::accepted);
        ASSERT_TRUE(peers.to_server(server));
        ASSERT_EQ(server.headers_.size(), 3U);
        EXPECT_TRUE(server.ended(0));
        EXPECT_FALSE(server.ended(4));
        EXPECT_FALSE(server.ended(8));
        EXPECT_EQ(server.headers_[1].field(":authority"), "example.test:443");
        EXPECT_FALSE(server.headers_[1].field(":scheme"));
        EXPECT_EQ(server.headers_[2].field(":protocol"), "connect-udp");
        EXPECT_EQ(server.headers_[2].field(":path"), "/ws");
    }
    {
        ruvia::http3_client_options c_opts{.settings_ = {.max_field_section_size_ = 512}};
        http3_peers peers({}, c_opts);
        ASSERT_TRUE(peers.exchange_settings());
        const std::string large(1024, 'x');
        const std::array oversized{ruvia::http_header_view{"x-large", large}};
        const ruvia::http_request_head_view ordinary{.authority_ = "example.test", .headers_ = oversized};
        ASSERT_EQ(peers.client_.submit_request_head(0, ordinary), ruvia::http_submit_status::accepted);
        std::vector<ruvia::http_request_pseudo_header> observed_pseudos;
        ASSERT_TRUE(peers.to_server([&](const ruvia::http3_event& ev) {
            if (const auto* head = ev.request_head()) {
                const auto order = head->request_view().pseudo_header_order_;
                observed_pseudos.assign(order.begin(), order.end());
            }
        }));
        EXPECT_EQ(observed_pseudos.size(), 4U);
    }
}

TEST(Ruvia, http3_connect_request_submission_validates_authority_and_preserves_tunnel_bytes) {
    http3_peers peers;
    for (const std::string_view authority : {"example.test", ":443", "user@example.test:443", "example.test:99999"}) {
        EXPECT_EQ(peers.client_.submit_request_head(0, {.method_ = "CONNECT", .authority_ = authority}), ruvia::http_submit_status::invalid_message);
    }
    constexpr std::array framing{ruvia::http_header_view{"Content-Length", "3"}};
    EXPECT_EQ(peers.client_.submit_request_head(0, {.method_ = "CONNECT", .authority_ = "example.test:443", .headers_ = framing}), ruvia::http_submit_status::invalid_message);
    ASSERT_EQ(peers.client_.submit_request_head(0, {.method_ = "CONNECT", .authority_ = "example.test:443"}), ruvia::http_submit_status::accepted);
    http3_event_log server, client;
    ASSERT_TRUE(peers.to_server(server));
    ruvia::http_response accepted;
    ASSERT_TRUE(peers.server_.submit_connect_response_head(0, accepted).has_value());
    EXPECT_TRUE(rejected_with(peers.server_.submit_connect_response_head(0, accepted), ruvia::http_response_head_error::invalid_state));
    ASSERT_TRUE(peers.to_client(client));
    EXPECT_EQ(peers.client_.submit_data(0, "tunnel").consumed_bytes_, 6U);
    ASSERT_EQ(peers.client_.finish_stream(0), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_server([&](const ruvia::http3_event& event) {
        server(event);
        if (const auto* d = event.data()) {
            EXPECT_EQ(d->kind(), ruvia::http_stream_data_kind::tunnel);
        }
    }));
    EXPECT_EQ(server.headers_[0].field(":authority"), "example.test:443");
    EXPECT_FALSE(server.headers_[0].field("content-length"));
    EXPECT_EQ(server.data(0), "tunnel");
    EXPECT_TRUE(server.tunnel_ended(0));
    EXPECT_FALSE(server.ended(0));
}

TEST(Ruvia, http3_extended_connect_request_submission_requires_negotiation_and_valid_fields) {
    EXPECT_TRUE(ruvia::http3_server_options{}.enable_connect_protocol_);
    EXPECT_EQ(ruvia::http3_settings{}.max_concurrent_streams_, 128U);
    ruvia::http_request_head_view request{.method_ = "CONNECT", .protocol_ = "websocket", .authority_ = "example.test", .target_ = "/ws"};
    {
        http3_peers peers({.enable_connect_protocol_ = false});
        ASSERT_TRUE(peers.exchange_settings());
        EXPECT_EQ(peers.client_.submit_request_head(0, request), ruvia::http_submit_status::peer_capability_unavailable);
    }
    http3_peers peers({.enable_connect_protocol_ = true});
    EXPECT_EQ(peers.client_.submit_request_head(0, request), ruvia::http_submit_status::peer_settings_pending);
    ASSERT_TRUE(peers.exchange_settings());
    for (const auto& bad : std::array<ruvia::http_request_head_view, 3>{{{.method_ = "CONNECT", .protocol_ = "bad protocol", .authority_ = "example.test", .target_ = "/ws"}, {.method_ = "CONNECT", .protocol_ = "websocket", .authority_ = "example.test", .target_ = "https://other.test/ws"}, {.method_ = "CONNECT", .protocol_ = "websocket", .scheme_ = "1https", .authority_ = "example.test", .target_ = "/ws"}}}) {
        EXPECT_EQ(peers.client_.submit_request_head(0, bad), ruvia::http_submit_status::invalid_message);
    }
    constexpr std::array fields{ruvia::http_header_view{"Sec-WebSocket-Version", "13"}};
    request.headers_ = fields;
    ASSERT_EQ(peers.client_.submit_request_head(0, request), ruvia::http_submit_status::accepted);
    http3_event_log server;
    ASSERT_TRUE(peers.to_server(server));
    ASSERT_EQ(server.headers_.size(), 1U);
    EXPECT_EQ(server.headers_[0].field(":protocol"), "websocket");
    EXPECT_EQ(server.headers_[0].field("sec-websocket-version"), "13");
    EXPECT_FALSE(server.ended(0));
}

TEST(Ruvia, http3_extended_connect_negotiation_only_gates_its_own_tunnel_stream) {
    constexpr ruvia::http_stream_id ordinary_stream = 0, tunnel_stream = 4;
    constexpr std::array fields{ruvia::http_header_view{"capsule-protocol", "?1"}};
    const ruvia::http_request_head_view tunnel{.method_ = "CONNECT", .protocol_ = "connect-udp", .authority_ = "proxy.example.test", .target_ = "/.well-known/masque/udp/echo.example.test/443/", .headers_ = fields};
    http3_peers peers({.enable_connect_protocol_ = true});

    EXPECT_EQ(peers.client_.submit_request_head(tunnel_stream, tunnel), ruvia::http_submit_status::peer_settings_pending);
    http3_event_log server, client;
    ASSERT_TRUE(peers.send_request(ordinary_stream, get_request_head, true, server));
    EXPECT_TRUE(server.ended(ordinary_stream));
    EXPECT_FALSE(server.names_message(tunnel_stream));

    ASSERT_TRUE(peers.to_client(client));
    ASSERT_EQ(peers.client_.submit_request_head(tunnel_stream, tunnel), ruvia::http_submit_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    const auto* head = server.header(tunnel_stream);
    ASSERT_NE(head, nullptr);
    EXPECT_EQ(head->field(":protocol"), "connect-udp");
    EXPECT_EQ(head->field(":path"), "/.well-known/masque/udp/echo.example.test/443/");
    EXPECT_EQ(head->field("capsule-protocol"), "?1");
    EXPECT_FALSE(server.ended(tunnel_stream));

    ASSERT_TRUE(submit_no_content_response(peers.server_, ordinary_stream).has_value());
    ruvia::http_response accepted;
    accepted.status(ruvia::http_status::created);
    accepted.header("Capsule-Protocol", "?1");
    ASSERT_TRUE(peers.server_.submit_connect_response_head(tunnel_stream, accepted).has_value());
    ASSERT_TRUE(peers.to_client(client));
    const auto* resp = client.header(tunnel_stream);
    ASSERT_TRUE(resp && resp->status_);
    EXPECT_EQ(resp->status_->status(), ruvia::http_status::created);
    EXPECT_EQ(resp->field("capsule-protocol"), "?1");
    EXPECT_FALSE(resp->field("content-length"));
    EXPECT_TRUE(client.ended(ordinary_stream));
    EXPECT_FALSE(client.ended(tunnel_stream));

    constexpr std::string_view ping("\x00\x05\x00ping", 7), pong("\x00\x05\x00pong", 7);
    ASSERT_EQ(peers.client_.submit_data(tunnel_stream, ping).consumed_bytes_, ping.size());
    ASSERT_TRUE(peers.to_server([&](const ruvia::http3_event& ev) {
        if (const auto* d = ev.data()) {
            EXPECT_EQ(d->kind(), ruvia::http_stream_data_kind::tunnel);
        }
        server(ev);
    }));
    EXPECT_EQ(server.data(tunnel_stream), ping);
    EXPECT_FALSE(server.tunnel_ended(tunnel_stream));

    ASSERT_EQ(peers.server_.submit_data(tunnel_stream, pong).consumed_bytes_, pong.size());
    ASSERT_EQ(peers.server_.finish_stream(tunnel_stream), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_client([&](const ruvia::http3_event& ev) {
        if (const auto* d = ev.data()) {
            EXPECT_EQ(d->kind(), ruvia::http_stream_data_kind::tunnel);
        }
        client(ev);
    }));
    EXPECT_EQ(client.data(tunnel_stream), pong);
    EXPECT_TRUE(client.tunnel_ended(tunnel_stream));
    ASSERT_EQ(peers.client_.finish_stream(tunnel_stream), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_TRUE(server.tunnel_ended(tunnel_stream));
}

TEST(Ruvia, http3_retired_request_ids_stay_used_without_blocking_out_of_order_requests) {
    http3_peers peers;
    ASSERT_TRUE(peers.exchange_settings());
    http3_event_log server, client;
    for (const auto id : {20U, 8U, 0U, 16U, 4U, 12U, 24U}) {
        ASSERT_TRUE(peers.send_request(id, get_request_head, true, server));
        ASSERT_TRUE(server.ended(id));
        ASSERT_TRUE(submit_no_content_response(peers.server_, id));
        ASSERT_TRUE(peers.to_client(client));
        ASSERT_TRUE(client.ended(id));
        ASSERT_EQ(peers.client_.close_stream(id, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
        ASSERT_EQ(peers.server_.close_stream(id, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
        EXPECT_EQ(peers.client_.submit_request_head(id, get_request_head), ruvia::http_submit_status::invalid_state);
        EXPECT_EQ(peers.client_.submit_priority_update(id, {}), ruvia::http_submit_status::closed);
        for (auto* endpoint : {&peers.client_, &peers.server_}) {
            constexpr auto cancelled = ruvia::http3_error_code::request_cancelled;
            constexpr auto accepted = ruvia::http3_transport_status::accepted;
            ASSERT_EQ(endpoint->shutdown_stream_read(id, cancelled), accepted);
            ASSERT_EQ(endpoint->shutdown_stream_write(id, cancelled), accepted);
            ASSERT_EQ(endpoint->close_stream(id, cancelled, cancelled), accepted);
            EXPECT_FALSE(endpoint->next_event());
            EXPECT_EQ(endpoint->read_stream(id, ruvia::as_bytes("late"), ruvia::http_stream_end::end_stream, peers.timestamp_++).status_, ruvia::http3_transport_status::invalid_state);
        }
    }
    server.clear();
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_TRUE(server.headers_.empty());
}

TEST(Ruvia, http3_transport_termination_before_submission_consumes_only_that_request_id) {
    http3_peers peers;
    ASSERT_TRUE(peers.exchange_settings());
    auto& client = peers.client_;
    constexpr auto cancelled = ruvia::http3_error_code::request_cancelled;
    constexpr auto accepted = ruvia::http3_transport_status::accepted;
    ASSERT_EQ(client.close_stream(8, std::nullopt, cancelled), accepted);
    ASSERT_EQ(client.shutdown_stream_write(4, cancelled), accepted);
    ASSERT_EQ(client.shutdown_stream_write(4, cancelled), accepted);
    http3_event_log events;
    drain_events(client, events);
    ASSERT_EQ(events.sequence_, "T");
    EXPECT_EQ(events.transport_actions_.front().action(), ruvia::http3_transport_action::stop_sending);
    EXPECT_EQ(client.submit_request_head(4, get_request_head), ruvia::http_submit_status::invalid_state);
    EXPECT_EQ(client.submit_priority_update(4, {}), ruvia::http_submit_status::closed);
    // A RESET_STREAM first reported at retirement must not emit a QPACK
    // cancellation for a request that never reached the HTTP/3 encoder.
    ASSERT_EQ(client.close_stream(4, cancelled, cancelled), accepted);
    ASSERT_EQ(client.shutdown_stream_write(4, cancelled), accepted);
    EXPECT_FALSE(client.next_event());
    ruvia::http3_stream_output output;
    EXPECT_EQ(client.peek_output(64, output).status_, ruvia::http3_transport_status::would_block);
    // A reset before request submission consumes the ID even if the
    // transport has not yet reported the other direction as closed.
    ASSERT_EQ(client.shutdown_stream_read(12, cancelled), accepted);
    EXPECT_EQ(client.submit_data(12, "late").status_, ruvia::http_data_submit_status::closed);
    EXPECT_EQ(client.finish_request(12), ruvia::http_finish_status::closed);
    ASSERT_EQ(client.close_stream(12, cancelled, std::nullopt), accepted);
    drain_events(client, events);
    for (const auto id : {4U, 8U, 12U}) {
        EXPECT_EQ(client.submit_request_head(id, get_request_head), ruvia::http_submit_status::invalid_state);
        EXPECT_EQ(client.submit_priority_update(id, {}), ruvia::http_submit_status::closed);
    }
    EXPECT_EQ(client.submit_priority_update(0, {}), ruvia::http_submit_status::invalid_state);
    http3_event_log server;
    ASSERT_TRUE(peers.send_request(0, get_request_head, true, server));
    EXPECT_TRUE(server.ended(0));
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
    http3_event_log server, client;
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_EQ(server.data(upload_id), "abc");

    ASSERT_TRUE(submit_no_content_response(peers.server_, 0).has_value());
    ASSERT_TRUE(peers.to_client(client));
    ASSERT_TRUE(client.ended(0));
    ASSERT_EQ(peers.client_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(peers.server_.close_stream(0, std::nullopt, std::nullopt), ruvia::http3_transport_status::accepted);

    EXPECT_EQ(peers.client_.submit_request_head(upload_id, upload), ruvia::http_submit_status::invalid_state);
    ASSERT_EQ(peers.client_.submit_request_head(upload_id + 4, get_request_head), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.client_.submit_data(upload_id, "def").consumed_bytes_, 3U);
    ASSERT_EQ(peers.client_.finish_stream(upload_id), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_EQ(server.data(upload_id), "abcdef");
    EXPECT_TRUE(server.ended(upload_id));
    EXPECT_TRUE(server.ended(upload_id + 4));
}

TEST(Ruvia, http3_expect_continuation_uses_batched_content_without_rewriting_initial_headers) {
    for (const std::string_view body : {"a", "abc"}) {
        http3_peers peers;
        const auto wire = wire_headers({{":method", "POST"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, {"expect", "100-continue"}, {"content-length", "3"}}) + wire_data(body);
        ASSERT_EQ(peers.server_.read_stream(0, ruvia::as_bytes(wire), ruvia::http_stream_end::keep_open, peers.timestamp_++).status_, ruvia::http3_transport_status::accepted);
        const auto event = peers.server_.next_event();
        ASSERT_TRUE(event && event->request_head());
        const auto& head = *event->request_head();
        EXPECT_TRUE(head.snapshot().body_open_);
        EXPECT_FALSE(head.stream_ended());
        EXPECT_EQ(head.declared_content_length(), 3U);
        const bool complete = body.size() == 3;
        EXPECT_EQ(head.content(), complete ? ruvia::http_request_content_indication::no_content : ruvia::http_request_content_indication::will_follow);
        EXPECT_EQ(head.expectation_plan(ruvia::http_unsupported_expectation_policy::reject), complete ? ruvia::http_server_expectation_plan::no_action : ruvia::http_server_expectation_plan::send_continue);
        http3_event_log log;
        drain_events(peers.server_, log);
        EXPECT_EQ(log.data(0), body);
        EXPECT_FALSE(log.ended(0));
        auto tail = wire_data(std::string_view("abc").substr(body.size()));
        append_http3_wire_headers(tail, {{"x-final", "yes"}});
        ASSERT_EQ(receive_http3_wire(peers.server_, 0, tail, true, peers.timestamp_, log).status_, ruvia::http3_transport_status::accepted);
        EXPECT_EQ(log.data(0), "abc");
        ASSERT_TRUE(log.end(0));
        EXPECT_EQ(log.end(0)->field("x-final"), "yes");
    }

    // Without Content-Length, the end of the message establishes completion.
    http3_peers peers;
    const auto wire = wire_headers({{":method", "POST"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}, {"expect", "100-continue"}}) + wire_data("body");
    ASSERT_EQ(peers.server_.read_stream(0, ruvia::as_bytes(wire), ruvia::http_stream_end::end_stream, peers.timestamp_++).status_, ruvia::http3_transport_status::accepted);
    const auto event = peers.server_.next_event();
    ASSERT_TRUE(event && event->request_head());
    EXPECT_TRUE(event->request_head()->snapshot().body_open_);
    EXPECT_FALSE(event->request_head()->stream_ended());
    EXPECT_EQ(event->request_head()->expectation_plan(ruvia::http_unsupported_expectation_policy::reject), ruvia::http_server_expectation_plan::no_action);
    http3_event_log log;
    drain_events(peers.server_, log);
    EXPECT_EQ(log.sequence_, "DE");
    EXPECT_EQ(log.data(0), "body");
}

TEST(Ruvia, http3_expect_continue_gates_data_and_fin_until_the_peer_answers) {
    http3_peers peers;
    const ruvia::http_request_head_view upload{.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::streaming(4), .expectation_ = ruvia::http_client_request_expectation::continue_};
    ASSERT_EQ(peers.client_.submit_request_head(0, upload), ruvia::http_submit_status::accepted);
    ASSERT_EQ(peers.client_.submit_request_head(4, upload), ruvia::http_submit_status::accepted);
    const auto pending = peers.client_.submit_data(0, "held");
    EXPECT_EQ(pending.status_, ruvia::http_data_submit_status::expectation_pending);
    EXPECT_EQ(pending.consumed_bytes_, 0U);
    EXPECT_EQ(peers.client_.finish_stream(0), ruvia::http_finish_status::expectation_pending);

    http3_event_log server, client;
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_TRUE(server.data(0).empty() && !server.ended(0));
    ASSERT_TRUE(peers.server_.submit_interim_response_head(0, ruvia::http_interim_response_head(ruvia::http_status::continue_)).has_value());
    ruvia::http_response rejection;
    rejection.status(ruvia::http_status::expectation_failed);
    ASSERT_TRUE(submit_buffered_response(peers.server_, 4, rejection));
    ASSERT_TRUE(peers.to_client(client));

    EXPECT_EQ(peers.client_.available_output_bytes(4), 0U);
    EXPECT_EQ(peers.client_.submit_data(4, "late").status_, ruvia::http_data_submit_status::closed);
    EXPECT_EQ(peers.client_.finish_stream(4), ruvia::http_finish_status::closed);
    ASSERT_EQ(peers.client_.submit_data(0, "body").consumed_bytes_, 4U);
    ASSERT_EQ(peers.client_.finish_stream(0), ruvia::http_finish_status::accepted);
    ASSERT_TRUE(peers.to_server(server));
    EXPECT_EQ(server.data(0), "body");
    EXPECT_TRUE(server.ended(0));
}

TEST(Ruvia, http3_typed_streaming_request_and_zero_length_trailers) {
    // 1. Streaming known-length upload validates trailer count & forbidden names.
    {
        http3_peers peers;
        constexpr std::array headers{ruvia::http_header_view{"Content-Type", "application/octet-stream"}, ruvia::http_header_view{"ETag", "\"head\""}};
        ASSERT_EQ(peers.client_.submit_request_head(0, {.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .headers_ = headers, .content_ = ruvia::http_request_content_plan::streaming(3)}), ruvia::http_submit_status::accepted);
        constexpr auto trailers = std::to_array<ruvia::http_header_view>({{"X-Checksum", "sha-256=abc"}, {"Server-Timing", "db;dur=5"}});
        EXPECT_EQ(peers.client_.finish_request(0, trailers), ruvia::http_finish_status::invalid_message);
        ASSERT_EQ(peers.client_.submit_data(0, "abc").consumed_bytes_, 3U);
        constexpr auto repeated = std::to_array<ruvia::http_header_view>({{"Repr-Digest", "a=:YQ==:"}, {"repr-digest", "a=:Yg==:"}});
        EXPECT_EQ(peers.client_.finish_request(0, repeated), ruvia::http_finish_status::invalid_message);
        constexpr std::array duplicate{ruvia::http_header_view{"etag", "W/\"tail\""}};
        EXPECT_EQ(peers.client_.finish_request(0, duplicate), ruvia::http_finish_status::invalid_message);
        for (const std::string_view bad : {":path", "Content-Length", "Connection", "Host"}) {
            const std::array invalid{ruvia::http_header_view{bad, "invalid"}};
            EXPECT_EQ(peers.client_.finish_request(0, invalid), ruvia::http_finish_status::invalid_message);
        }
        ASSERT_EQ(peers.client_.finish_request(0, trailers), ruvia::http_finish_status::accepted);
        http3_event_log server;
        ASSERT_TRUE(peers.to_server(server));
        EXPECT_EQ(server.sequence_, "HDE");
        EXPECT_EQ(server.headers_[0].field("content-length"), "3");
        EXPECT_EQ(server.data(0), "abc");
        ASSERT_NE(server.end(0), nullptr);
        EXPECT_EQ(server.end(0)->trailers_.size(), 2U);
        EXPECT_EQ(server.end(0)->field("x-checksum"), "sha-256=abc");
        EXPECT_EQ(server.end(0)->field("server-timing"), "db;dur=5");
    }
    // 2. Zero-length request and response both deliver trailers without DATA.
    {
        http3_peers peers;
        constexpr std::string_view empty_digest = "sha-256=:47DEQpj8HBSa+/TImW+5JCeuQeRkm5NMpJWZG3hSuFU=:";
        constexpr auto headers = std::to_array<ruvia::http_header_view>({{"Trailer", "Content-Digest"}, {"TE", "trailers"}});
        constexpr std::array trailers{ruvia::http_header_view{"Content-Digest", empty_digest}};
        http3_event_log server, client;
        ASSERT_TRUE(peers.send_request(0, {.method_ = "POST", .authority_ = "example.test", .target_ = "/upload", .headers_ = headers, .content_ = ruvia::http_request_content_plan::streaming(0)}, false, server));
        ASSERT_EQ(server.sequence_, "H");
        EXPECT_EQ(server.headers_.front().field("content-length"), "0");
        ASSERT_EQ(peers.client_.finish_request(0, trailers), ruvia::http_finish_status::accepted);
        ASSERT_TRUE(peers.to_server(server));
        ASSERT_EQ(server.sequence_, "HE");
        EXPECT_EQ(server.ends_.front().field("content-digest"), empty_digest);

        ruvia::http_response response;
        response.header("Content-Length", "0");
        response.header("Trailer", "Content-Digest");
        ASSERT_TRUE(peers.server_.submit_streaming_response_head(0, std::move(response), ruvia::http_response_trailer_intent::present).has_value());
        ASSERT_TRUE(peers.to_client(client));
        ASSERT_EQ(client.sequence_, "H");
        EXPECT_EQ(peers.server_.submit_data(0, "x").status_, ruvia::http_data_submit_status::invalid_message);
        ASSERT_EQ(peers.server_.finish_response(0, ruvia::validate_http_response_trailers(trailers)), ruvia::http_finish_status::accepted);
        ASSERT_TRUE(peers.to_client(client));
        ASSERT_EQ(client.sequence_, "HE");
        EXPECT_EQ(client.ends_.front().field("content-digest"), empty_digest);
    }
}

TEST(Ruvia, http3_connect_defers_optimistic_fin_until_the_server_decides) {
    for (const bool accept : {false, true}) {
        http3_credit_sink sink;
        http3_peers peers(ruvia::http3_connection::server({}, {.received_data_credit_sink_ = &http3_credit_sink::record, .received_data_credit_context_ = &sink}), ruvia::http3_connection::client());
        const auto wire = wire_headers({{":method", "CONNECT"}, {":authority", "example.test:443"}, {"content-length", "0"}}) + wire_data("early");
        ASSERT_EQ(peers.server_.read_stream(0, ruvia::as_bytes(wire), ruvia::http_stream_end::end_stream, peers.timestamp_++).status_, ruvia::http3_transport_status::accepted);
        const auto head = peers.server_.next_event();
        ASSERT_TRUE(head && head->request_head() && head->request_head()->snapshot().connect_pending_);
        auto data = peers.server_.next_event();
        ASSERT_TRUE(data && data->data());
        EXPECT_EQ(data->data()->kind(), ruvia::http_stream_data_kind::tunnel);
        EXPECT_EQ(data->data()->text(), "early");
        EXPECT_FALSE(peers.server_.next_event());
        ruvia::http_response response;
        if (accept) {
            ASSERT_TRUE(peers.server_.submit_connect_response_head(0, response).has_value());
            const auto end = peers.server_.next_event();
            ASSERT_TRUE(end && end->tunnel_end() && end->tunnel_end()->stream_id() == 0);
            EXPECT_TRUE(rejected_with(peers.server_.submit_connect_response_head(0, response), ruvia::http_response_head_error::invalid_state));
        } else {
            response.status(ruvia::http_status::forbidden);
            ASSERT_TRUE(submit_buffered_response(peers.server_, 0, response));
        }
        EXPECT_FALSE(peers.server_.next_event());
        EXPECT_EQ(sink.total(0), 0U);
        data.reset();
        EXPECT_EQ(sink.total(0), 5U);
    }
}

TEST(Ruvia, http3_read_shutdown_preserves_a_completed_connect_half) {
    for (const bool peer_reset : {false, true}) {
        http3_peers peers;
        ASSERT_TRUE(peers.exchange_settings());
        ASSERT_TRUE(peers.deliver_request_head(0, {.method_ = "CONNECT", .authority_ = "example.test:443"}));
        ASSERT_EQ(peers.client_.finish_stream(0), ruvia::http_finish_status::accepted);
        http3_event_log server;
        ASSERT_TRUE(peers.to_server(server));
        ASSERT_FALSE(server.tunnel_ended(0));

        // The request has finished decoding. Its FIN is waiting only for
        // the CONNECT decision, not for another read or QPACK instruction.
        const auto error = peer_reset ? std::optional{ruvia::http3_error_code::request_cancelled} : std::nullopt;
        ASSERT_EQ(peers.server_.shutdown_stream_read(0, error), ruvia::http3_transport_status::accepted);
        EXPECT_FALSE(peers.server_.next_event());
        ruvia::http_response response;
        ASSERT_TRUE(peers.server_.submit_connect_response_head(0, response));
        drain_events(peers.server_, server);
        EXPECT_EQ(server.sequence_, "E");
        EXPECT_TRUE(server.tunnel_ended(0));
    }
}

TEST(Ruvia, http3_connect_fin_is_directional_and_rejection_finishes_a_stalled_writer) {
    for (const bool accept : {false, true}) {
        http3_peers peers;
        ASSERT_TRUE(peers.exchange_settings());
        ASSERT_EQ(peers.client_.submit_request_head(0, {.method_ = "CONNECT", .authority_ = "example.test:443"}), ruvia::http_submit_status::accepted);
        http3_event_log server, client;
        ASSERT_TRUE(peers.to_server(server));
        ruvia::http_response response;
        if (accept) {
            ASSERT_EQ(peers.client_.finish_stream(0), ruvia::http_finish_status::accepted);
            ASSERT_TRUE(peers.to_server(server));
            EXPECT_EQ(server.sequence_, "H");
            ASSERT_TRUE(peers.server_.submit_connect_response_head(0, response).has_value());
            drain_events(peers.server_, server);
            EXPECT_EQ(server.sequence_, "HE");
            EXPECT_TRUE(server.tunnel_ended(0));
            ASSERT_TRUE(peers.to_client(client));
            EXPECT_EQ(peers.client_.available_output_bytes(0), 0U);
            EXPECT_THROW((void)peers.client_.submit_data(0, "late"), std::logic_error);
            ASSERT_EQ(peers.server_.submit_data(0, "reply", ruvia::http_stream_end::end_stream).status_, ruvia::http_data_submit_status::complete);
            ASSERT_TRUE(peers.to_client(client));
            EXPECT_EQ(client.data(0), "reply");
            EXPECT_TRUE(client.tunnel_ended(0));
        } else {
            response.status(ruvia::http_status::forbidden);
            ASSERT_TRUE(submit_buffered_response(peers.server_, 0, response));
            ASSERT_TRUE(peers.to_client(client));
            EXPECT_TRUE(client.ended(0));
            EXPECT_FALSE(peers.client_.output_flushed(0));
            std::optional<ruvia::http_stream_id> fin;
            ASSERT_TRUE(relay_http3(peers.client_, peers.server_, server, peers.timestamp_, nullptr, 65536, &fin));
            ASSERT_EQ(fin, 0U);
            EXPECT_TRUE(peers.client_.output_flushed(0));
            ASSERT_EQ(receive_http3_wire(peers.server_, 0, {}, true, peers.timestamp_, server).status_, ruvia::http3_transport_status::accepted);
            EXPECT_EQ(server.sequence_, "H");
        }
    }
}

TEST(Ruvia, http3_connected_stream_rejects_headers_before_charging_their_fields) {
    const auto forbidden = wire_headers({{"x-large", std::string(256, 'x')}});
    for (const bool client : {false, true}) {
        http3_peers peers({.settings_ = {.max_field_section_size_ = 256}}, {.settings_ = {.max_field_section_size_ = 256}});
        ASSERT_TRUE(peers.exchange_settings());
        ASSERT_TRUE(peers.deliver_request_head(0, {.method_ = "CONNECT", .authority_ = "proxy.test:443"}));
        http3_event_log log;
        if (client) {
            const auto wire = wire_headers({{":status", "103"}}) + wire_headers({{":status", "200"}}) + forbidden;
            EXPECT_EQ(receive_http3_wire_response(peers, 0, wire, false, log).error_code_, ruvia::http3_error_code::frame_unexpected);
        } else {
            ruvia::http_response response;
            ASSERT_TRUE(peers.server_.submit_connect_response_head(0, response));
            EXPECT_EQ(receive_http3_wire(peers.server_, 0, forbidden, false, peers.timestamp_, log).error_code_, ruvia::http3_error_code::frame_unexpected);
        }
    }
}

TEST(Ruvia, http3_connected_stream_rejects_push_promise_without_waiting_for_its_id) {
    for (const bool split : {false, true}) {
        http3_peers peers;
        ASSERT_TRUE(peers.exchange_settings());
        ASSERT_TRUE(peers.deliver_request_head(0, {.method_ = "CONNECT", .authority_ = "proxy.test:443"}));
        http3_event_log client;
        auto response = wire_headers({{":status", "200"}});
        if (split) {
            ASSERT_EQ(receive_http3_wire_response(peers, 0, response, false, client).status_, ruvia::http3_transport_status::accepted);
            response.clear();
        }
        response.append("\x05\x08");  // PUSH_PROMISE header, payload still in flight.
        const auto result = receive_http3_wire_response(peers, 0, response, false, client);
        EXPECT_EQ(result.status_, ruvia::http3_transport_status::protocol_error);
        EXPECT_EQ(peers.client_.connection_error(), ruvia::http3_error_code::frame_unexpected);
    }
}

TEST(Ruvia, http3_unblocking_connect_rejects_queued_headers_and_push_promises) {
    for (const bool promise : {false, true}) {
        http3_peers peers({}, {.settings_ = {.max_field_section_size_ = 256}});
        ASSERT_TRUE(peers.exchange_settings());
        ASSERT_TRUE(peers.deliver_request_head(0, {.method_ = "CONNECT", .authority_ = "proxy.test:443"}));
        http3_event_log client;
        // Required Insert Count 1, Base 1, static :status 200 and dynamic index 0.
        std::string blocked;
        append_http3_wire_frame(blocked, 1, std::string_view("\x02\0\xd9\x80", 4));
        blocked += promise ? "\x05\x08" : wire_headers({{"x-large", std::string(256, 'x')}});
        ASSERT_EQ(receive_http3_wire_response(peers, 0, blocked, false, client).status_, ruvia::http3_transport_status::accepted);
        ASSERT_TRUE(client.headers_.empty());
        std::string encoder;
        append_qpack_integer(encoder, 4096, 5, 0x20);
        encoder.append("\x41x\x01y");
        const auto result = receive_http3_wire(peers.client_, 7, encoder, false, peers.timestamp_, client);
        EXPECT_EQ(result.error_code_, ruvia::http3_error_code::frame_unexpected);
    }
}

TEST(Ruvia, http3_rejected_connect_trailers_and_data_handling) {
    // 1. CONNECT may advertise TE: trailers for a non-2xx streaming response.
    {
        http3_peers peers;
        constexpr std::array te{ruvia::http_header_view{"TE", "trailers"}};
        ASSERT_EQ(peers.client_.submit_request_head(0, {.method_ = "CONNECT", .authority_ = "example.test:443", .headers_ = te}), ruvia::http_submit_status::accepted);
        EXPECT_EQ(peers.client_.submit_data(0, {}).status_, ruvia::http_data_submit_status::complete);
        EXPECT_THROW((void)peers.client_.submit_data(0, "pending"), std::logic_error);
        http3_event_log server, client;
        ASSERT_TRUE(peers.to_server(server));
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
        ASSERT_TRUE(peers.to_client(client));
        EXPECT_EQ(client.headers_.front().status_->value(), 403);
        ASSERT_EQ(peers.server_.finish_response(0, ruvia::validate_http_response_trailers(trailers)), ruvia::http_finish_status::accepted);
        ASSERT_TRUE(peers.to_client(client));
        ASSERT_EQ(client.sequence_, "HE");
        EXPECT_EQ(client.ends_.front().field("content-digest"), digest);
    }
    // 2. Rejected CONNECT discards late DATA+FIN and rejects client trailers.
    const auto reject_connect = [](http3_peers& peers, http3_event_log& server) {
        ASSERT_EQ(peers.client_.submit_request_head(0, {.method_ = "CONNECT", .authority_ = "example.test:443"}), ruvia::http_submit_status::accepted);
        ASSERT_TRUE(peers.to_server(server));
        ruvia::http_response forbidden;
        forbidden.status(ruvia::http_status::forbidden);
        ASSERT_TRUE(submit_buffered_response(peers.server_, 0, forbidden));
    };
    {
        http3_peers peers;
        http3_event_log server;
        ASSERT_NO_FATAL_FAILURE(reject_connect(peers, server));
        ASSERT_EQ(receive_http3_wire(peers.server_, 0, wire_data("discarded"), true, peers.timestamp_, server).status_, ruvia::http3_transport_status::accepted);
        EXPECT_EQ(server.sequence_, "H");
        EXPECT_TRUE(server.data(0).empty());
        EXPECT_FALSE(peers.server_.connection_error());
    }
    for (const bool with_fin : {false, true}) {
        http3_peers peers;
        http3_event_log server;
        ASSERT_NO_FATAL_FAILURE(reject_connect(peers, server));
        const auto res = receive_http3_wire(peers.server_, 0, wire_headers({{"x-checksum", "abc"}}), with_fin, peers.timestamp_, server);
        const bool transport_rej = res.status_ == ruvia::http3_transport_status::protocol_error && res.error_code_ == ruvia::http3_error_code::frame_unexpected && peers.server_.connection_error() == ruvia::http3_error_code::frame_unexpected;
        const bool codec_rej = res.status_ == ruvia::http3_transport_status::accepted && has_local_message_error(server, 0, with_fin);
        EXPECT_TRUE(transport_rej || codec_rej);
        EXPECT_FALSE(server.ended(0) || server.tunnel_ended(0));
    }
}

#endif  // defined(RUVIA_ENABLE_HTTP3)
