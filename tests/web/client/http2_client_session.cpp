#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read_until.hpp>
#include <asio/redirect_error.hpp>
#include <asio/ssl/stream.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>
#include <openssl/ssl.h>

#include "content_decoding_fixture.h"
#include "http_client_fixture.h"
#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/function_ref.h"
#include "ruvia/http1_server_request.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http2_observation.h"
#include "ruvia/http_client.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_combinators.h"
#include "ruvia/task_group.h"
#include "ruvia/websocket_handshake.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "worker_task_fixture.h"

namespace http2_client_session_tests {
using namespace ruvia::http_client_test;
using namespace ruvia::http_client_test::http_client_pool_test;
using namespace std::chrono_literals;
using tls_stream = asio::ssl::stream<asio::ip::tcp::socket>;

struct alpn_selector_state final {
    std::atomic<bool> offer_h2_{true};
    std::vector<bool>* offered_h2_{nullptr};
};

int select_alpn_cb(SSL*, const unsigned char** out, unsigned char* outlen, const unsigned char* in, unsigned int inlen, void* arg) {
    auto* state = static_cast<alpn_selector_state*>(arg);
    const bool want_h2 = state->offer_h2_.load();
    bool saw_h2 = false;
    const unsigned char* h2 = nullptr;
    const unsigned char* h1 = nullptr;
    for (unsigned int pos = 0; pos < inlen;) {
        const unsigned int len = in[pos++];
        if (pos + len > inlen) {
            break;
        }
        const std::string_view proto(reinterpret_cast<const char*>(in + pos), len);
        if (proto == "h2") {
            saw_h2 = true;
            h2 = in + pos;
        } else if (proto == "http/1.1") {
            h1 = in + pos;
        }
        pos += len;
    }
    if (state->offered_h2_ != nullptr) {
        state->offered_h2_->push_back(saw_h2);
    }
    if (want_h2 && h2 != nullptr) {
        *out = h2;
        *outlen = 2;
        return SSL_TLSEXT_ERR_OK;
    }
    if (h1 != nullptr) {
        *out = h1;
        *outlen = 8;
        return SSL_TLSEXT_ERR_OK;
    }
    return SSL_TLSEXT_ERR_NOACK;
}

template <typename stream_type>
class http2_origin_connection final {
public:
    http2_origin_connection(scripted_origin& origin, stream_type stream, ruvia::http2_server_options options = {}) :
        stream_(std::move(stream)),
        watched_(origin.watch_scoped(stream_.lowest_layer())),
        connection_(ruvia::http2_connection::server(options)) {}

    [[nodiscard]] ruvia::http2_connection& connection() noexcept {
        return connection_;
    }
    [[nodiscard]] bool goaway_received() const noexcept {
        return goaway_received_;
    }
    [[nodiscard]] std::size_t pings_received() const noexcept {
        return pings_received_;
    }

    [[nodiscard]] asio::awaitable<bool> flush(std::optional<std::uint32_t> stream_limit = std::nullopt) {
        if (stream_limit && connection_.submit_max_concurrent_streams(*stream_limit) != ruvia::http_submit_status::accepted) {
            throw std::runtime_error("HTTP/2 scripted origin settings rejected");
        }
        ruvia::test::drain_output(connection_, output_);
        if (output_.empty()) {
            co_return true;
        }
        std::error_code error;
        co_await asio::async_write(stream_, asio::buffer(output_), asio::redirect_error(asio::use_awaitable, error));
        co_return !error;
    }

    [[nodiscard]] asio::awaitable<ruvia::http_stream_request_head_event> next_request(ruvia::function_ref<void(const ruvia::http2_event&)> receive = {}) {
        while (requests_.empty()) {
            if (!co_await read(receive)) {
                throw std::runtime_error("client ended HTTP/2 connection before request");
            }
        }
        auto request = std::move(requests_.front());
        requests_.pop_front();
        co_return request;
    }

    [[nodiscard]] asio::awaitable<std::string> read_request_body(ruvia::http_stream_id stream_id) {
        std::string body;
        bool ended = false;
        const auto receive = [&](const ruvia::http2_event& event) {
            if (const auto* data = event.data(); data != nullptr && data->stream_id() == stream_id) {
                body.append(data->text());
            }
            if (const auto* end = event.message_end(); end != nullptr && end->stream_id() == stream_id) {
                ended = true;
            }
        };
        while (!ended) {
            if (!co_await read(receive)) {
                throw std::runtime_error("client ended HTTP/2 connection before request EOF");
            }
        }
        co_return body;
    }

    [[nodiscard]] asio::awaitable<void> finish_drain() {
        while (!connection_.drain_final() || connection_.wants_write()) {
            if (!co_await read()) {
                throw std::runtime_error("client ended HTTP/2 connection during drain");
            }
        }
    }

    [[nodiscard]] asio::awaitable<void> read_until_end(ruvia::function_ref<void(const ruvia::http2_event&)> receive = {}) {
        while (co_await read(receive)) {
        }
    }

    void respond(ruvia::http_stream_request_head_event&& request, std::string_view body, ruvia::http_status_code status = ruvia::http_status::ok) {
        const auto sid = request.stream_id();
        ruvia::http_response response;
        response.status(status);
        response.body(body);
        const auto plan = connection_.submit_response_head(sid, response);
        if (!plan || (plan->send_body() && connection_.submit_data(sid, response.body(), ruvia::http_stream_end::end_stream, 65535).status_ != ruvia::http_data_submit_status::complete)) {
            throw std::runtime_error("scripted HTTP/2 response rejected");
        }
    }

    void refuse(ruvia::http_stream_request_head_event&& request, ruvia::http2_error_code error) {
        if (connection_.submit_reset(request.stream_id(), error) != ruvia::http_submit_status::accepted) {
            throw std::runtime_error("scripted HTTP/2 reset rejected");
        }
    }

    [[nodiscard]] asio::awaitable<void> write_frame(ruvia::http2_frame_type type, ruvia::http_stream_id stream_id, std::string_view payload) {
        std::string frame;
        ruvia::test::append_frame(frame, type, 0, stream_id, payload);
        co_await write_bytes(stream_, frame);
    }

    void close() {
        std::error_code ignored;
        stream_.lowest_layer().close(ignored);
    }

    void end_output() {
        std::error_code ignored;
        stream_.lowest_layer().shutdown(asio::socket_base::shutdown_send, ignored);
    }

    [[nodiscard]] asio::awaitable<bool> read(ruvia::function_ref<void(const ruvia::http2_event&)> receive = {}) {
        if (!co_await flush()) {
            co_return false;
        }
        std::error_code error;
        const auto count = co_await stream_.async_read_some(asio::buffer(input_), asio::redirect_error(asio::use_awaitable, error));
        if (error) {
            co_return false;
        }
        const std::string_view bytes(input_.data(), count);
        static constexpr std::string_view ping_header("\0\0\x08\x06\0", 5);
        for (auto at = bytes.find(ping_header); at != std::string_view::npos; at = bytes.find(ping_header, at + 1)) {
            ++pings_received_;
        }
        for (;;) {
            const auto status = connection_.feed(bytes);
            if (status == ruvia::http2_feed_status::protocol_failure) {
                throw std::runtime_error("invalid client HTTP/2 input");
            }
            while (auto event = connection_.next_event()) {
                if (event->goaway() != nullptr) {
                    goaway_received_ = true;
                }
                if (auto* request = event->request_head()) {
                    requests_.push_back(std::move(*request));
                }
                if (receive) {
                    receive(*event);
                }
            }
            if (status != ruvia::http2_feed_status::events_pending) {
                break;
            }
        }
        co_return co_await flush();
    }

    [[nodiscard]] asio::awaitable<void> drain_silently() {
        for (std::error_code ec; !ec;) {
            (void)co_await stream_.async_read_some(asio::buffer(input_), asio::redirect_error(asio::use_awaitable, ec));
        }
    }

private:
    stream_type stream_;
    scripted_origin::scoped_watch watched_;
    ruvia::http2_connection connection_;
    std::array<char, 16384> input_{};
    std::string output_;
    std::deque<ruvia::http_stream_request_head_event> requests_{};
    bool goaway_received_{false};
    std::size_t pings_received_{0};
};

using tcp_origin_connection = http2_origin_connection<asio::ip::tcp::socket>;

template <typename peer_fn, typename cfg_fn, typename client_fn>
void run_h2(peer_fn&& peer, cfg_fn&& configure, client_fn&& exercise) {
    run_scripted(
        std::forward<peer_fn>(peer),
        [&configure](ruvia::http_client_config& cfg, const scripted_origin& origin, std::string& url) {
        cfg.connection_limits_.max_open_ = 1;
        cfg.versions_ = ruvia::http_client_versions{.http1_ = false};
        cfg.request_timeout_ = 5s;
        if constexpr (std::is_invocable_v<cfg_fn&, ruvia::http_client_config&, const scripted_origin&, std::string&>) {
            configure(cfg, origin, url);
        } else {
            (void)origin;
            (void)url;
            configure(cfg);
        }
    },
        std::forward<client_fn>(exercise));
}

template <typename peer_fn, typename client_fn>
void run_negotiated(alpn_selector_state& alpn, peer_fn&& peer, client_fn&& exercise) {
    ruvia::test::tls_identity identity("localhost");
    SSL_CTX_set_alpn_select_cb(identity.context_.native_handle(), select_alpn_cb, &alpn);
    run_scripted(
        [&peer, &identity](scripted_origin& origin) {
        return peer(origin, identity);
    },
        [&identity](ruvia::http_client_config& cfg, const scripted_origin& origin, std::string& url) {
        url = origin.url(true, "localhost");
        cfg.base_url_ = url;
        cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_};
        cfg.connection_limits_.max_open_ = 1;
        cfg.request_timeout_ = 5s;
    },
        std::forward<client_fn>(exercise));
}

[[nodiscard]] ruvia::task<void> hold_until_shutdown(ruvia::http_client& client) {
    // Shutdown cancels the already admitted stream; this is not a new request.
    EXPECT_EQ(co_await client_error_code(client.executor().get("/hold").send()), std::make_error_code(std::errc::operation_canceled));
}

[[nodiscard]] ruvia::task<void> expect_body(ruvia::http_client& client, std::string_view target, std::string_view expected) {
    auto response = unwrap_client(co_await client.executor().get(target).send());
    EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), expected);
}

TEST(Ruvia, http2_client_multiplexing_capacity_and_cold_start_waiter_cancel) {
    // 1. Routes around saturated connection to available capacity across max_open_=2.
    run_h2(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        tcp_origin_connection c0(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        (void)co_await c0.flush(1U);
        tcp_origin_connection c1(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        (void)co_await c1.flush(2U);
        auto w0 = co_await c0.next_request();
        auto w1 = co_await c1.next_request();
        c1.respond(std::move(w1), "");
        (void)co_await c1.flush();
        c0.respond(std::move(w0), "");
        (void)co_await c0.flush();
        auto sat = co_await c0.next_request();
        auto avail = co_await c1.next_request();
        auto rerouted = co_await c1.next_request();
        const auto rerouted_req = rerouted.build_request();
        EXPECT_EQ(rerouted_req.target(), "/probe");
        c0.respond(std::move(sat), "");
        c1.respond(std::move(avail), "");
        c1.respond(std::move(rerouted), "");
        (void)co_await c0.flush();
        (void)co_await c1.flush();
        c0.close();
        c1.close();
    },
        [](ruvia::http_client_config& cfg) {
        cfg.connection_limits_.max_open_ = 2;
        cfg.max_concurrent_http2_streams_per_connection_ = 2;
        cfg.request_timeout_ = 2s;
    },
        [](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        const auto send = [](ruvia::http_client& c, std::string_view target) -> ruvia::task<void> {
            auto resp = unwrap_client(co_await c.executor().get(target).send());
            EXPECT_TRUE(resp.status() == ruvia::http_status::ok && unwrap_client(co_await resp.bytes()).empty());
        };
        {
            ruvia::task_group warm(worker);
            warm.spawn(send(client, "/warm-first"));
            warm.spawn(send(client, "/warm-second"));
            co_await warm.join();
        }
        ruvia::task_group reqs(worker);
        reqs.spawn(send(client, "/hold-saturated"));
        reqs.spawn(send(client, "/hold-available"));
        reqs.spawn(send(client, "/probe"));
        co_await reqs.join();
    });

    // 2. Cancelled cold-start waiter does not tear down active session.
    ruvia::stop_source cancel_second;
    run_h2(
        [&cancel_second](scripted_origin& origin) -> asio::awaitable<void> {
        tcp_origin_connection peer(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        cancel_second.request_stop();
        peer.respond(co_await peer.next_request(), "first-ok");
        (void)co_await peer.flush();
        co_await peer.read_until_end();
    },
        [](ruvia::http_client_config&) {},
        [&cancel_second](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::task_group tasks(worker);
        bool first_ok = false;
        std::optional<std::error_code> second_err;
        tasks.spawn([](ruvia::http_client& c, bool& ok) -> ruvia::task<void> {
            auto resp = unwrap_client(co_await c.executor().get("/first").send());
            ok = resp.status() == ruvia::http_status::ok && response_text(unwrap_client(co_await resp.bytes())) == "first-ok";
        }(client, first_ok));
        tasks.spawn([](ruvia::http_client& c, ruvia::stop_token tok, std::optional<std::error_code>& err) -> ruvia::task<void> {
            err = co_await client_error_code(c.executor().with_options({.stop_token_ = std::move(tok)}).get("/second").send());
        }(client, cancel_second.token(), second_err));
        co_await tasks.join();
        EXPECT_TRUE(first_ok && second_err == std::make_error_code(std::errc::operation_canceled));
    });
}

TEST(Ruvia, http_client_alpn_renegotiates_after_http2_disconnect_and_closes_on_mismatch) {
    ruvia::test::tls_identity identity("localhost");
    alpn_selector_state alpn;
    SSL_CTX_set_alpn_select_cb(identity.context_.native_handle(), select_alpn_cb, &alpn);
    bool mismatch_closed = false;
    run_scripted(
        [&](scripted_origin& origin) -> asio::awaitable<void> {
        {
            tls_stream stream(co_await origin.acceptor().async_accept(asio::use_awaitable), identity.context_);
            co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
            http2_origin_connection<tls_stream> h2(origin, std::move(stream));
            h2.respond(co_await h2.next_request(), "h2-ok");
            EXPECT_EQ(h2.connection().begin_drain(), ruvia::http_submit_status::accepted);
            co_await h2.finish_drain();
            alpn.offer_h2_.store(false);
            h2.close();
        }
        {
            tls_stream stream(co_await origin.acceptor().async_accept(asio::use_awaitable), identity.context_);
            auto watched = origin.watch_scoped(stream.lowest_layer());
            co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
            (void)co_await read_http_head(stream);
            co_await write_bytes(stream, http_ok("h1-ok", true));
        }
        {
            tls_stream stream(co_await origin.acceptor().async_accept(asio::use_awaitable), identity.context_);
            auto watched = origin.watch_scoped(stream.lowest_layer());
            co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
            const auto ec = co_await drain_until_error(stream.next_layer());
            mismatch_closed = ec == asio::error::eof || ec == asio::error::connection_reset;
        }
    },
        [&](ruvia::http_client_config& cfg, const scripted_origin& origin, std::string& url) {
        url = origin.url(true, "localhost");
        cfg.base_url_ = url;
        cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_};
        cfg.connection_limits_.max_open_ = 1;
    },
        [&](ruvia::http_client& negotiate_client, scripted_origin& origin, const ruvia::worker_ref& loop) -> ruvia::task<void> {
        auto first = unwrap_client(co_await negotiate_client.executor().get("/first").send());
        EXPECT_TRUE(first.protocol_version() == ruvia::http_protocol_version::http2 && response_text(unwrap_client(co_await first.bytes())) == "h2-ok");
        auto second = unwrap_client(co_await negotiate_client.executor().get("/second").send());
        EXPECT_TRUE(second.protocol_version() == ruvia::http_protocol_version::http11 && response_text(unwrap_client(co_await second.bytes())) == "h1-ok");
        const auto url = origin.url(true, "localhost");
        ruvia::http_client_config h2_only{.base_url_ = url, .connection_limits_ = {.max_open_ = 1}, .versions_ = {.http1_ = false}};
        h2_only.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_};
        co_await with_http_client(loop, h2_only, [](ruvia::http_client& h2_client) -> ruvia::task<void> {
            EXPECT_EQ(co_await client_error_code(h2_client.executor().get("/mismatch").send()), ruvia::make_error_code(ruvia::http_client_errc::protocol_unavailable));
        });
    });
    SSL_CTX_set_alpn_select_cb(identity.context_.native_handle(), nullptr, nullptr);
    EXPECT_TRUE(mismatch_closed);
}

TEST(Ruvia, http2_websocket_selects_upgrade_only_before_extended_connect_submission) {
    ruvia::test::tls_identity identity("localhost");
    std::vector<bool> offered_h2;
    alpn_selector_state alpn{.offered_h2_ = &offered_h2};
    SSL_CTX_set_alpn_select_cb(identity.context_.native_handle(), select_alpn_cb, &alpn);
    const auto serve_upgrade = [&identity](scripted_origin& origin) -> asio::awaitable<void> {
        tls_stream stream(co_await origin.acceptor().async_accept(asio::use_awaitable), identity.context_);
        auto watched = origin.watch_scoped(stream.lowest_layer());
        co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
        const auto head = co_await read_http_head(stream);
        ruvia::http1_server_request_parser parser;
        if (!parser.parse(head).holds<ruvia::decode_complete>()) {
            throw std::runtime_error("invalid HTTP/1.1 Upgrade request");
        }
        const auto& request = parser.request();
        EXPECT_EQ(request.target(), "/socket?room=1");
        EXPECT_EQ(request.header("x-client"), "edge");
        EXPECT_TRUE(ruvia::validate_http1_websocket_handshake(request, parser.body_plan()));
        constexpr std::array<std::string_view, 1> protocols{"chat"};
        const auto handshake = ruvia::prepare_http1_websocket_handshake(request, {.supported_subprotocols_ = protocols});
        std::string response;
        handshake.for_each_response_part([&response](std::string_view part) {
            response.append(part);
        });
        response.append("\x81\x05ready", 7);
        co_await write_bytes(stream, response);
        (void)co_await drain_until_error(stream);
    };
    for (const auto enabled : std::array<std::optional<bool>, 3>{std::nullopt, false, true}) {
        SCOPED_TRACE(enabled ? (*enabled ? "enabled" : "disabled") : "omitted");
        offered_h2.clear();
        run_scripted(
            [&](scripted_origin& origin) -> asio::awaitable<void> {
            tls_stream stream(co_await origin.acceptor().async_accept(asio::use_awaitable), identity.context_);
            co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
            if (!enabled) {
                auto watched = origin.watch_scoped(stream.lowest_layer());
                std::string settings;
                ruvia::test::append_frame(settings, ruvia::http2_frame_type::settings, 0, 0, {});
                co_await write_bytes(stream, settings);
                (void)co_await drain_until_error(stream);
                co_await serve_upgrade(origin);
                co_return;
            }
            http2_origin_connection<tls_stream> h2(origin, std::move(stream), {.enable_connect_protocol_ = *enabled});
            if (*enabled) {
                auto head = co_await h2.next_request();
                EXPECT_EQ(head.request_view().protocol_, "websocket");
                h2.respond(std::move(head), "denied", ruvia::http_status::forbidden);
                (void)co_await h2.flush();
            } else {
                auto before = co_await h2.next_request();
                EXPECT_EQ(before.stream_id(), 1U);
                EXPECT_EQ(before.request_view().path_, "/before");
                h2.respond(std::move(before), "first h2");
                (void)co_await h2.flush();
                co_await serve_upgrade(origin);
            }
            auto after = co_await h2.next_request();
            EXPECT_EQ(after.request_view().method_, "GET");
            EXPECT_EQ(after.request_view().path_, "/after");
            h2.respond(std::move(after), "still h2");
            co_await h2.read_until_end();
        },
            [&](ruvia::http_client_config& cfg, const scripted_origin& origin, std::string& url) {
            url = origin.url(true, "localhost");
            cfg.base_url_ = url;
            cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_};
            cfg.connection_limits_.max_open_ = enabled ? 2 : 1;
        },
            [enabled](ruvia::http_client& client) -> ruvia::task<void> {
            if (enabled == false) {
                const auto strict = co_await client.executor().websocket("/strict").configure({.versions_ = ruvia::http_client_versions{.http1_ = false}}).connect();
                EXPECT_FALSE(strict);
                if (!strict) {
                    EXPECT_EQ(strict.error().code(), ruvia::http_client_errc::protocol_unavailable);
                    EXPECT_FALSE(strict.error().request_written());
                }
                EXPECT_EQ(co_await client_error_code(client.executor().connect("proxy.test").protocol("custom").target("/tunnel").open()), ruvia::make_error_code(ruvia::http_client_errc::protocol_unavailable));
                auto before = unwrap_client(co_await client.executor().get("/before").send());
                EXPECT_EQ(response_text(unwrap_client(co_await before.bytes())), "first h2");
            }
            {
                auto result = co_await client.executor().websocket("/socket?room=1").set_header("X-Client", "edge").subprotocol("chat").configure({.allow_replay_ = false}).connect();
                if (enabled.value_or(false)) {
                    EXPECT_FALSE(result);
                    if (!result) {
                        EXPECT_EQ(result.error().code(), ruvia::http_client_errc::handshake_rejected);
                        EXPECT_EQ(result.error().status(), ruvia::http_status::forbidden);
                        EXPECT_TRUE(result.error().request_written());
                    }
                } else {
                    auto socket = unwrap_client(std::move(result));
                    EXPECT_EQ(socket.subprotocol(), "chat");
                    const auto greeting = unwrap_client(co_await socket.read());
                    EXPECT_TRUE(greeting && greeting->text() == "ready");
                }
            }
            if (enabled) {
                auto after = unwrap_client(co_await client.executor().get("/after").send());
                EXPECT_TRUE(after.protocol_version() == ruvia::http_protocol_version::http2 && after.connection_info().reused_);
                EXPECT_EQ(response_text(unwrap_client(co_await after.bytes())), "still h2");
            }
        });
        EXPECT_EQ(offered_h2, enabled.value_or(false) ? std::vector<bool>{true} : (std::vector<bool>{true, false}));
    }
    SSL_CTX_set_alpn_select_cb(identity.context_.native_handle(), nullptr, nullptr);
}

TEST(Ruvia, http2_push_outlives_parent_and_releases_the_last_pool_slot) {
    for (const bool fresh : {false, true}) {
        SCOPED_TRACE(fresh);
        run_h2(
            [](scripted_origin& origin) -> asio::awaitable<void> {
            tcp_origin_connection peer(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
            auto parent = co_await peer.next_request();
            auto push = peer.connection().submit_push_request(parent.stream_id(), {.scheme_ = "http", .authority_ = parent.request_view().authority_, .target_ = "/asset"});
            if (!push) {
                throw std::runtime_error("scripted push rejected");
            }
            peer.respond(std::move(parent), "parent");
            if (!co_await peer.flush()) {
                throw std::runtime_error("parent response failed");
            }
            co_await origin.wait_for_release();
            peer.respond(std::move(*push), "asset");
            co_await peer.read_until_end();
            tcp_origin_connection next(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
            next.respond(co_await next.next_request(), "next");
            co_await next.read_until_end();
        },
            [](ruvia::http_client_config& cfg) {
            cfg.push_.enabled_ = true;
            cfg.idle_timeout_ = std::nullopt;
        },
            [fresh](ruvia::http_client& client, scripted_origin& origin, const ruvia::worker_ref& worker) -> ruvia::task<void> {
            auto parent = unwrap_client(co_await client.executor().get("/parent").configure({.fresh_connection_ = fresh}).send());
            EXPECT_EQ(response_text(unwrap_client(co_await parent.bytes())), "parent");
            auto push = client.executor().next_push();
            if (!push) {
                throw std::runtime_error("missing server push");
            }
            ruvia::task_group requests(worker);
            requests.spawn([](ruvia::http_client& owner) -> ruvia::task<void> {
                auto next = unwrap_client(co_await owner.executor().get("/next").configure({.fresh_connection_ = true}).send());
                EXPECT_EQ(response_text(unwrap_client(co_await next.bytes())), "next");
            }(client));
            EXPECT_EQ(client.executor().stats().buffered_requests_, 1U);
            origin.release();
            co_await requests.join();
            auto asset = unwrap_client(co_await push->response());
            EXPECT_EQ(response_text(unwrap_client(co_await asset.bytes())), "asset");
        });
    }
}

TEST(Ruvia, http2_client_resets_foreign_push_with_protocol_error_only_on_promised_stream) {
    std::optional<ruvia::http2_error_code> reset;
    run_h2(
        [&](scripted_origin& origin) -> asio::awaitable<void> {
        tcp_origin_connection peer(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        auto parent = co_await peer.next_request();
        const auto promise = peer.connection().submit_push_request(parent.stream_id(), {.scheme_ = "http", .authority_ = "foreign.invalid", .target_ = "/other"});
        if (!promise) {
            throw std::runtime_error("scripted push rejected");
        }
        const auto receive = [&](const ruvia::http2_event& event) {
            if (const auto* close = event.stream_closed(); close && close->stream_id() == promise->stream_id() && close->source() == ruvia::http_stream_close_source::peer) {
                reset = close->error();
            }
        };
        while (!reset) {
            if (!co_await peer.read(receive)) {
                throw std::runtime_error("client disconnected before resetting foreign push");
            }
        }
        peer.respond(std::move(parent), "parent");
        co_await peer.read_until_end();
    },
        [](ruvia::http_client_config& cfg) {
        cfg.push_.enabled_ = true;
    },
        [](ruvia::http_client& client, scripted_origin&) -> ruvia::task<void> {
        auto response = unwrap_client(co_await client.executor().get("/parent").send());
        EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), "parent");
        EXPECT_FALSE(client.executor().next_push());
    });
    EXPECT_EQ(reset, ruvia::http2_error_code::protocol_error);
}

TEST(Ruvia, http2_client_distinguishes_bodyless_requests_from_zero_length_and_streamed_uploads) {
    run_h2(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        tcp_origin_connection peer(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        (void)co_await peer.flush(1U);
        const auto reply_204 = [&](const ruvia::http_stream_request_head_event& req) {
            ruvia::http_response resp;
            resp.status(ruvia::http_status::no_content);
            if (!peer.connection().submit_response_head(req.stream_id(), resp)) {
                throw std::runtime_error("204 rejected");
            }
        };
        auto bodyless = co_await peer.next_request();
        EXPECT_TRUE(bodyless.snapshot().initial_end_stream_ && !bodyless.snapshot().declared_content_length_.has_value());
        reply_204(bodyless);

        auto zero = co_await peer.next_request();
        EXPECT_TRUE(!zero.snapshot().initial_end_stream_ && zero.snapshot().declared_content_length_ == 0U);
        reply_204(zero);
        EXPECT_TRUE((co_await peer.read_request_body(zero.stream_id())).empty());

        auto streamed = co_await peer.next_request();
        EXPECT_EQ(streamed.snapshot().declared_content_length_, 6U);
        origin.advance();
        EXPECT_EQ(co_await peer.read_request_body(streamed.stream_id()), "abcdef");
        peer.respond(std::move(streamed), "received");
        reply_204(co_await peer.next_request());
        co_await peer.read_until_end();
    },
        [](ruvia::http_client_config&) {},
        [](ruvia::http_client& client, scripted_origin& origin) -> ruvia::task<void> {
        const auto check_204 = [](ruvia::http_client_response& r) -> ruvia::task<void> {
            EXPECT_TRUE(r.protocol_version() == ruvia::http_protocol_version::http2 && r.status() == ruvia::http_status::no_content);
            EXPECT_TRUE(!unwrap_client(co_await r.body().read()).has_value() && unwrap_client(r.body().verify_complete()));
        };
        auto bodyless = unwrap_client(co_await client.executor().post("/bodyless").send());
        co_await check_204(bodyless);
        const auto cid = bodyless.connection_info().id_;

        auto zero = unwrap_client(co_await client.executor().post("/zero").upload({.content_length_ = 0}));
        check_client(co_await zero.body().write(""));
        auto empty = unwrap_client(co_await zero.response());
        EXPECT_EQ(empty.connection_info().id_, cid);
        co_await check_204(empty);
        EXPECT_TRUE(zero.body().writable());
        check_client(co_await zero.body().finish());
        EXPECT_TRUE(zero.body().complete());

        auto upload = unwrap_client(co_await client.executor().post("/streamed").upload({.content_length_ = 6}));
        co_await origin.reach(1);
        check_client(co_await upload.body().write("abc"));
        check_client(co_await upload.body().write("def"));
        check_client(co_await upload.body().finish());
        auto streamed = unwrap_client(co_await upload.response());
        EXPECT_TRUE(streamed.connection_info().id_ == cid && response_text(unwrap_client(co_await streamed.bytes())) == "received");

        auto next = unwrap_client(co_await client.executor().post("/next").send());
        EXPECT_TRUE(next.connection_info().reused_ && next.connection_info().id_ == cid);
        co_await check_204(next);
    });
}

TEST(Ruvia, http2_client_expect_continue_and_early_hints_isolation_across_streams) {
    // 1. Expect: 100-continue with 103 Early Hints (accepted and rejected).
    constexpr std::string_view preload = "</upload.css>; rel=preload";
    for (const bool accept_upload : {true, false}) {
        const auto final_status = accept_upload ? ruvia::http_status::ok : ruvia::http_status::content_too_large;
        const std::string_view final_body = accept_upload ? "received" : "too large";
        std::size_t unexpected_data = 0;
        const auto observe = [&](const ruvia::http2_event& ev) {
            if (const auto* d = ev.data()) {
                unexpected_data += d->bytes().size();
            }
        };
        run_h2(
            [&](scripted_origin& origin) -> asio::awaitable<void> {
            tcp_origin_connection peer(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
            (void)co_await peer.flush(1U);
            auto upload = co_await peer.next_request(observe);
            const auto upload_req = upload.build_request();
            EXPECT_EQ(upload_req.header("expect"), "100-continue");
            const std::array fields{ruvia::http_header_view{"link", preload}};
            if (!peer.connection().submit_interim_response_head(upload.stream_id(), ruvia::http_interim_response_head(ruvia::http_status::early_hints, fields))) {
                throw std::runtime_error("103 rejected");
            }
            if (accept_upload) {
                if (!peer.connection().submit_interim_response_head(upload.stream_id(), ruvia::http_interim_response_head(ruvia::http_status::continue_))) {
                    throw std::runtime_error("100 rejected");
                }
                EXPECT_EQ(co_await peer.read_request_body(upload.stream_id()), "abcdef");
            }
            peer.respond(std::move(upload), final_body, final_status);
            peer.respond(co_await peer.next_request(observe), "next");
            co_await peer.read_until_end(observe);
        },
            [](ruvia::http_client_config&) {},
            [&](ruvia::http_client& client) -> ruvia::task<void> {
            const std::vector expected = accept_upload ? std::vector{ruvia::http_status::early_hints, ruvia::http_status::continue_} : std::vector{ruvia::http_status::early_hints};
            std::vector<ruvia::http_status_code> delivered;
            auto req = client.executor().post("/upload");
            req.configure({.informational_ = [&](ruvia::http_status_code status, const ruvia::http_header_block& fields, ruvia::stop_token) -> ruvia::task<void> {
                if (status == ruvia::http_status::early_hints) {
                    EXPECT_EQ(ruvia::find_unique_http_header(fields, "link").value_, preload);
                }
                delivered.push_back(status);
                co_return;
            }});
            auto ex = unwrap_client(co_await std::move(req).upload({.content_length_ = 6, .expectation_ = ruvia::http_client_request_expectation::continue_, .continue_timeout_ = 1min}));
            const auto first_write = co_await ex.body().write("abc");
            EXPECT_EQ(first_write.has_value(), accept_upload);
            if (!first_write) {
                EXPECT_EQ(first_write.error().code(), std::make_error_code(std::errc::operation_canceled));
            } else {
                check_client(co_await ex.body().write("def"));
                check_client(co_await ex.body().finish());
            }
            EXPECT_TRUE(ex.body().complete() == accept_upload && !ex.body().writable());
            auto resp = unwrap_client(co_await ex.response());
            EXPECT_TRUE(resp.status() == final_status && delivered == expected && resp.informational_responses().size() == expected.size() && !resp.header("link").has_value());
            EXPECT_EQ(response_text(unwrap_client(co_await resp.bytes())), final_body);
            auto next = unwrap_client(co_await client.executor().get("/next").send());
            EXPECT_TRUE(next.connection_info().reused_ && response_text(unwrap_client(co_await next.bytes())) == "next");
        });
        EXPECT_EQ(unexpected_data, 0U);
    }

    // 2. Multiple 103 Early Hints stay ordered and isolated from a concurrent sibling stream.
    constexpr std::array first_fields{ruvia::http_header_view{"link", "</main.css>; rel=preload; as=style"}, ruvia::http_header_view{"link", "</app.js>; rel=preload; as=script"}};
    constexpr std::array second_fields{ruvia::http_header_view{"link", "</font.woff2>; rel=preload; as=font"}};
    run_h2(
        [&](scripted_origin& origin) -> asio::awaitable<void> {
        tcp_origin_connection peer(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        const auto hinted = co_await peer.next_request();
        auto& conn = peer.connection();
        if (!conn.submit_interim_response_head(hinted.stream_id(), ruvia::http_interim_response_head(ruvia::http_status::early_hints, first_fields)) || !co_await peer.flush()) {
            throw std::runtime_error("first 103 rejected");
        }
        auto sibling = co_await peer.next_request();
        ruvia::http_response final;
        final.header("link", "</index>; rel=canonical");
        final.body("hinted response");
        if (!conn.submit_interim_response_head(hinted.stream_id(), ruvia::http_interim_response_head(ruvia::http_status::early_hints, second_fields)) ||
            !conn.submit_response_head(hinted.stream_id(), final) ||
            conn.submit_data(hinted.stream_id(), final.body(), ruvia::http_stream_end::end_stream, final.body().size()).status_ != ruvia::http_data_submit_status::complete ||
            !co_await peer.flush()) {
            throw std::runtime_error("remaining response rejected");
        }
        peer.respond(std::move(sibling), "sibling response");
        co_await peer.read_until_end();
    },
        [](ruvia::http_client_config& cfg) {
        cfg.max_concurrent_http2_streams_per_connection_ = 2;
    },
        [](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::worker_signal entered(worker), release(worker);
        std::size_t callbacks = 0;
        bool final_received = false;
        std::optional<std::uint64_t> sibling_cid;
        const auto hinted = [&]() -> ruvia::task<void> {
            try {
                auto req = client.executor().get("/hints");
                req.configure({.informational_ = [&callbacks, &entered, &release](ruvia::http_status_code status, const ruvia::http_header_block& fields, ruvia::stop_token) -> ruvia::task<void> {
                    EXPECT_EQ(status, ruvia::http_status::early_hints);
                    if (++callbacks == 1) {
                        entered.notify();
                        co_await release.wait();
                        EXPECT_EQ(fields.size(), 2U);
                    } else {
                        EXPECT_EQ(fields.size(), 1U);
                    }
                }});
                auto resp = unwrap_client(co_await std::move(req).send());
                final_received = true;
                entered.notify();
                EXPECT_TRUE(sibling_cid == resp.connection_info().id_ && resp.unique_header("link").value_ == "</index>; rel=canonical" && resp.informational_responses().size() == 2U);
                EXPECT_EQ(response_text(unwrap_client(co_await resp.bytes())), "hinted response");
            } catch (...) {
                entered.notify();
                throw;
            }
        };
        const auto sibling_request = [&]() -> ruvia::task<void> {
            co_await entered.wait();
            if (callbacks == 0) {
                co_return;
            }
            try {
                auto sibling = unwrap_client(co_await client.executor().get("/sibling").send());
                sibling_cid = sibling.connection_info().id_;
                EXPECT_TRUE(!sibling.header("link") && sibling.informational_responses().empty() && response_text(unwrap_client(co_await sibling.bytes())) == "sibling response");
                EXPECT_TRUE(callbacks == 1U && !final_received);
            } catch (...) {
                release.notify();
                throw;
            }
            release.notify();
        };
        co_await ruvia::when_all(worker, hinted(), sibling_request());
        EXPECT_TRUE(final_received && callbacks == 2U);
    });
}

TEST(Ruvia, http2_client_drains_trailered_stream_after_dropping_sibling) {
    const std::string tail(32 * 1024, 'b');
    std::optional<ruvia::http2_error_code> dropped_reset;
    run_h2(
        [&](scripted_origin& origin) -> asio::awaitable<void> {
        tcp_origin_connection peer(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        const auto dropped = co_await peer.next_request();
        origin.advance();
        const auto slow = co_await peer.next_request();
        auto& conn = peer.connection();
        ruvia::http_response head;
        head.header("Content-Length", std::to_string(tail.size() + 1));
        head.header("Trailer", "ETag");
        if (!conn.submit_streaming_response_head(slow.stream_id(), std::move(head), ruvia::http_response_trailer_intent::present) ||
            !conn.submit_streaming_response_head(dropped.stream_id(), ruvia::http_response{}) ||
            conn.submit_data(slow.stream_id(), "a", ruvia::http_stream_end::keep_open, 1).consumed_bytes_ != 1 ||
            conn.submit_data(dropped.stream_id(), "x", ruvia::http_stream_end::keep_open, 1).consumed_bytes_ != 1) {
            throw std::runtime_error("response prefixes rejected");
        }
        const auto receive = [&](const ruvia::http2_event& ev) {
            if (const auto* closed = ev.stream_closed(); closed != nullptr && closed->stream_id() == dropped.stream_id() && closed->source() == ruvia::http_stream_close_source::peer) {
                dropped_reset = closed->error();
            }
        };
        auto next = co_await peer.next_request(receive);
        constexpr std::array trailers{ruvia::http_header_view{"ETag", "\"finished\""}};
        if (conn.submit_data(slow.stream_id(), tail, ruvia::http_stream_end::keep_open, tail.size()).consumed_bytes_ != tail.size() ||
            conn.finish_response(slow.stream_id(), ruvia::validate_http_response_trailers(trailers)) != ruvia::http_finish_status::accepted ||
            !co_await peer.flush()) {
            throw std::runtime_error("trailing response rejected");
        }
        peer.respond(std::move(next), "reused");
        co_await peer.read_until_end(receive);
    },
        [](ruvia::http_client_config&) {},
        [&tail](ruvia::http_client& client, scripted_origin& origin, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        const auto drop = [&client]() -> ruvia::task<std::uint64_t> {
            struct app_drop final {
                std::uint64_t connection_;
            };
            try {
                auto resp = unwrap_client(co_await client.executor().get("/drop").send());
                EXPECT_EQ(unwrap_client(co_await resp.body().read_text()), "x");
                throw app_drop{resp.connection_info().id_};
            } catch (const app_drop& dropped) {
                co_return dropped.connection_;
            }
        };
        const auto read_prefix = [&client, &origin]() -> ruvia::task<ruvia::http_client_response> {
            co_await origin.reach(1);
            auto response = unwrap_client(co_await client.executor().get("/slow").send());
            EXPECT_TRUE(unwrap_client(co_await response.body().read_text()) == "a" && !response.trailer("etag"));
            co_return response;
        };
        auto [dropped_cid, slow] = co_await ruvia::when_all(worker, drop(), read_prefix());
        EXPECT_EQ(dropped_cid, slow.connection_info().id_);
        auto next = unwrap_client(co_await client.executor().get("/after-drop").send());
        EXPECT_TRUE(next.connection_info().id_ == slow.connection_info().id_ && response_text(unwrap_client(co_await next.bytes())) == "reused");
        EXPECT_TRUE(slow.trailer("etag") == "\"finished\"" && !slow.header("etag") && !unwrap_client(slow.body().verify_complete()));
        EXPECT_EQ(response_text(unwrap_client(co_await slow.bytes())), tail);
        EXPECT_TRUE(!unwrap_client(co_await slow.body().read_text()) && unwrap_client(slow.body().verify_complete()));
    });
    EXPECT_EQ(dropped_reset, ruvia::http2_error_code::cancel);
}

TEST(Ruvia, http2_client_upload_progress_renews_write_and_response_inactivity) {
    const std::string payload(128 * 1024, 'w');
    run_h2(
        [&payload](scripted_origin& origin) -> asio::awaitable<void> {
        tcp_origin_connection peer(origin, co_await origin.acceptor().async_accept(asio::use_awaitable), {.settings_ = {.initial_window_size_ = 8192}});
        std::string received;
        bool ended = false;
        const auto consume = [&received, &ended](const ruvia::http2_event& event) {
            if (const auto* data = event.data()) {
                received.append(data->text());
            }
            ended = ended || event.message_end() != nullptr;
        };
        auto request = co_await peer.next_request(consume);
        // The window bounds each round. The entire upload outlasts both
        // inactivity limits, but each individual window advances in time.
        asio::steady_timer delay(co_await asio::this_coro::executor);
        while (!ended) {
            delay.expires_after(30ms);
            co_await delay.async_wait(asio::use_awaitable);
            if (!co_await peer.read(consume)) {
                co_return;
            }
        }
        EXPECT_EQ(received, payload);
        peer.respond(std::move(request), "received");
        co_await peer.read_until_end();
    },
        [](ruvia::http_client_config& cfg) {
        cfg.write_timeout_ = cfg.read_timeout_ = 200ms;
    },
        [&payload](ruvia::http_client& client) -> ruvia::task<void> {
        auto exchange = unwrap_client(co_await client.executor().post("/upload").upload({.max_chunk_bytes_ = payload.size()}));
        check_client(co_await exchange.body().write(std::string_view(payload)));
        check_client(co_await exchange.body().finish());
        auto response = unwrap_client(co_await exchange.response());
        EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), "received");
    });
}

TEST(Ruvia, http2_client_stream_timeout_idle_goaway_and_ping_liveness) {
    // 1. Silent session is evicted on stream read timeout.
    unsigned connections = 0;
    run_h2(
        [&connections](scripted_origin& origin) -> asio::awaitable<void> {
        {
            tcp_origin_connection silent(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
            ++connections;
            (void)co_await silent.flush();
            silent.respond(co_await silent.next_request(), "prime");
            (void)co_await silent.flush();
            [[maybe_unused]] const auto held = co_await silent.next_request();
            co_await silent.read_until_end();
        }
        tcp_origin_connection fresh(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        ++connections;
        (void)co_await fresh.flush();
        fresh.respond(co_await fresh.next_request(), "fresh");
        (void)co_await fresh.flush();
        co_await fresh.read_until_end();
    },
        [](ruvia::http_client_config& cfg) {
        cfg.read_timeout_ = 200ms;
    },
        [](ruvia::http_client& client) -> ruvia::task<void> {
        auto prime = unwrap_client(co_await client.executor().get("/prime").send());
        EXPECT_EQ(response_text(unwrap_client(co_await prime.bytes())), "prime");
        EXPECT_EQ(co_await client_error_code(client.executor().get("/silent").send()), std::make_error_code(std::errc::timed_out));
        auto fresh = unwrap_client(co_await client.executor().get("/fresh").send());
        EXPECT_EQ(response_text(unwrap_client(co_await fresh.bytes())), "fresh");
    });
    EXPECT_EQ(connections, 2U);

    // 2. Active session answering another stream resets only the timed-out stream.
    run_h2(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        tcp_origin_connection only(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        (void)co_await only.flush();
        [[maybe_unused]] const auto stalled = co_await only.next_request();
        origin.advance();
        only.respond(co_await only.next_request(), "answered");
        (void)co_await only.flush();
        only.respond(co_await only.next_request(), "after");
        (void)co_await only.flush();
        co_await only.read_until_end();
    },
        [](ruvia::http_client_config& cfg) {
        cfg.read_timeout_ = 300ms;
    },
        [](ruvia::http_client& client, scripted_origin& origin, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        const auto stall = [&client]() -> ruvia::task<void> {
            EXPECT_EQ(co_await client_error_code(client.executor().get("/stall").send()), std::make_error_code(std::errc::timed_out));
        };
        const auto answer = [&client, &origin]() -> ruvia::task<void> {
            co_await origin.reach(1);
            co_await expect_body(client, "/answer", "answered");
        };
        co_await ruvia::when_all(worker, stall(), answer());
        auto after = unwrap_client(co_await client.executor().get("/after").send());
        EXPECT_EQ(response_text(unwrap_client(co_await after.bytes())), "after");
    });

    // 3. Idle timeout closes with GOAWAY; PING liveness detects silent peer & keeps acking peer alive.
    bool saw_goaway = false;
    run_h2(
        [&saw_goaway](scripted_origin& origin) -> asio::awaitable<void> {
        tcp_origin_connection peer(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        peer.respond(co_await peer.next_request(), "ok");
        (void)co_await peer.flush();
        co_await peer.read_until_end();
        saw_goaway = peer.goaway_received();
        origin.advance();
    },
        [](ruvia::http_client_config& cfg) {
        cfg.idle_timeout_ = 100ms;
    },
        [](ruvia::http_client& client, scripted_origin& origin) -> ruvia::task<void> {
        auto resp = unwrap_client(co_await client.executor().get("/ok").send());
        EXPECT_EQ(response_text(unwrap_client(co_await resp.bytes())), "ok");
        co_await origin.reach(1);
    });
    EXPECT_TRUE(saw_goaway);

    for (const bool ack_pings : {false, true}) {
        run_h2(
            [ack_pings](scripted_origin& origin) -> asio::awaitable<void> {
            tcp_origin_connection peer(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
            auto pending = co_await peer.next_request();
            if (!ack_pings) {
                co_await peer.drain_silently();
                co_return;
            }
            while (peer.pings_received() < 2) {
                if (!co_await peer.read()) {
                    throw std::runtime_error("client closed before two liveness PINGs");
                }
            }
            peer.respond(std::move(pending), "ok");
            (void)co_await peer.flush();
            co_await peer.read_until_end();
        },
            [](ruvia::http_client_config& cfg) {
            cfg.read_timeout_ = std::nullopt;
            cfg.http2_ping_interval_ = 100ms;
            cfg.request_timeout_ = 10s;
        },
            [ack_pings](ruvia::http_client& client) -> ruvia::task<void> {
            const auto started = std::chrono::steady_clock::now();
            if (!ack_pings) {
                EXPECT_EQ(co_await client_error_code(client.executor().get("/silent").send()), std::make_error_code(std::errc::timed_out));
                EXPECT_LT(std::chrono::steady_clock::now() - started, 5s);
            } else {
                auto resp = unwrap_client(co_await client.executor().get("/slow").send());
                EXPECT_EQ(response_text(unwrap_client(co_await resp.bytes())), "ok");
            }
        });
    }
}

TEST(Ruvia, http2_client_draining_session_bounds_acquire_and_yields_to_free_slot) {
    // 1. Draining single slot bounds new request by acquire_timeout_.
    run_h2(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        tcp_origin_connection first(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        (void)co_await first.flush();
        [[maybe_unused]] const auto held = co_await first.next_request();
        EXPECT_EQ(first.connection().begin_drain(), ruvia::http_submit_status::accepted);
        co_await first.finish_drain();
        origin.advance();
        co_await first.read_until_end();
    },
        [](ruvia::http_client_config& cfg) {
        cfg.request_timeout_ = std::nullopt;
        cfg.acquire_timeout_ = 200ms;
    },
        [](ruvia::http_client& client, scripted_origin& origin, ruvia::task_group& requests, asio::io_context&, const ruvia::worker_ref&) -> ruvia::task<void> {
        requests.spawn(hold_until_shutdown(client));
        co_await origin.reach(1);
        const auto started = std::chrono::steady_clock::now();
        EXPECT_EQ(co_await client_error_code(client.executor().with_options({.timeout_ = 5s}).get("/next").send()), std::make_error_code(std::errc::timed_out));
        EXPECT_LT(std::chrono::steady_clock::now() - started, 3s);
    });

    // 2. Draining slot yields to a free, unconnected slot.
    run_h2(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        tcp_origin_connection draining(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        (void)co_await draining.flush();
        [[maybe_unused]] const auto held = co_await draining.next_request();
        origin.advance();
        auto c = co_await draining.next_request();
        origin.advance();
        tcp_origin_connection closing(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        (void)co_await closing.flush();
        auto b = co_await closing.next_request();
        origin.advance();
        closing.respond(std::move(b), "b");
        (void)co_await closing.flush();
        closing.end_output();
        co_await origin.wait_for_release();
        draining.respond(std::move(c), "c");
        (void)co_await draining.flush();
        EXPECT_EQ(draining.connection().begin_drain(), ruvia::http_submit_status::accepted);
        co_await draining.finish_drain();
        origin.advance();
        tcp_origin_connection fresh(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        (void)co_await fresh.flush();
        fresh.respond(co_await fresh.next_request(), "next");
        (void)co_await fresh.flush();
        co_await closing.read_until_end();
        co_await fresh.read_until_end();
        co_await draining.read_until_end();
    },
        [](ruvia::http_client_config& cfg) {
        cfg.connection_limits_.max_open_ = 2;
        cfg.max_concurrent_http2_streams_per_connection_ = 2;
        cfg.acquire_timeout_ = 300ms;
    },
        [](ruvia::http_client& client, scripted_origin& origin, ruvia::task_group& requests, asio::io_context&, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        requests.spawn(hold_until_shutdown(client));
        co_await origin.reach(1);
        const auto close_second = [&client, &origin, &worker]() -> ruvia::task<void> {
            const release_on_exit release{origin};
            co_await origin.reach(2);
            co_await expect_body(client, "/b", "b");
            co_await origin.reach(3);
            (void)co_await ruvia::sleep_for(worker, 50ms);
        };
        co_await ruvia::when_all(worker, expect_body(client, "/c", "c"), close_second());
        co_await origin.reach(4);
        (void)co_await ruvia::sleep_for(worker, 100ms);
        auto next = unwrap_client(co_await client.executor().get("/next").send());
        EXPECT_EQ(response_text(unwrap_client(co_await next.bytes())), "next");
    });
}

TEST(Ruvia, http2_client_removal_retires_preface_without_submitting_a_request) {
    run_h2(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        // Withhold SETTINGS so removal must interrupt the preface itself.
        std::array<char, 64> bytes;
        (void)co_await socket.async_read_some(asio::buffer(bytes), asio::use_awaitable);
        origin.advance();
        const auto error = co_await drain_until_error(socket);
        EXPECT_TRUE(error == asio::error::eof || error == asio::error::connection_reset) << error.message();
    },
        [](ruvia::http_client_config&) {},
        [](ruvia::http_client& client, scripted_origin& origin, ruvia::task_group& requests) -> ruvia::task<void> {
        requests.spawn([](ruvia::http_client& owner, scripted_origin& peer) -> ruvia::task<void> {
            co_await peer.reach(1);
            EXPECT_TRUE(owner.remove("default"));
        }(client, origin));
        auto response = co_await client.executor().get("/preface").send();
        EXPECT_FALSE(response);
        if (!response) {
            EXPECT_EQ(response.error().code(), ruvia::make_error_code(ruvia::http_client_errc::closing));
            EXPECT_FALSE(response.error().request_written());
        }
    });
}

TEST(Ruvia, http2_client_preserves_protocol_failure_immediately_after_settings) {
    run_h2(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        origin.stop_accepting();
        // A full extension frame puts the invalid PING beyond the preface
        // read, but both can already be queued when the session reader starts.
        std::string wire;
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, {});
        ruvia::test::append_frame(wire, static_cast<ruvia::http2_frame_type>(0xf0), 0, 0, std::string(ruvia::http2_default_max_frame_size, 'x'));
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::ping, 0, 1, "12345678");
        co_await write_bytes(socket, wire);
        (void)co_await drain_until_error(socket);
    },
        [](ruvia::http_client_config&) {},
        [](ruvia::http_client& client) -> ruvia::task<void> {
        EXPECT_EQ(co_await client_error_code(client.executor().get("/first").send()), ruvia::make_error_code(ruvia::http_client_errc::protocol_error));
    });
}

TEST(Ruvia, http2_client_explicit_close_does_not_replay_a_reused_request) {
    run_h2(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        tcp_origin_connection peer(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        peer.respond(co_await peer.next_request(), "warm");
        [[maybe_unused]] const auto held = co_await peer.next_request();
        origin.stop_accepting();
        origin.advance();
        co_await peer.read_until_end();
    },
        [](ruvia::http_client_config&) {},
        [](ruvia::http_client& client, scripted_origin& origin, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        const auto executor = client.executor();
        auto prime = unwrap_client(co_await executor.get("/prime").send());
        EXPECT_EQ(response_text(unwrap_client(co_await prime.bytes())), "warm");
        const auto close = [&origin, &executor, id = prime.connection_info().id_]() -> ruvia::task<void> {
            co_await origin.reach(1);
            EXPECT_TRUE(executor.close_connection(id));
            EXPECT_FALSE(executor.close_connection(id));
        };
        const auto request = [&executor]() -> ruvia::task<void> {
            EXPECT_EQ(co_await client_error_code(executor.get("/held").send()), ruvia::make_error_code(ruvia::http_client_errc::closing));
        };
        co_await ruvia::when_all(worker, request(), close());
    });
}

TEST(Ruvia, http2_client_never_replays_incomplete_headers_on_a_reused_session) {
    run_h2(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        tcp_origin_connection peer(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        peer.respond(co_await peer.next_request(), "warm");
        const auto request = co_await peer.next_request();
        origin.stop_accepting();
        // :status 200, but no END_HEADERS or subsequent CONTINUATION.
        co_await peer.write_frame(ruvia::http2_frame_type::headers, request.stream_id(), "\x88");
        peer.end_output();
        co_await peer.drain_silently();
    },
        [](ruvia::http_client_config&) {},
        [](ruvia::http_client& client) -> ruvia::task<void> {
        auto prime = unwrap_client(co_await client.executor().get("/prime").send());
        EXPECT_EQ(response_text(unwrap_client(co_await prime.bytes())), "warm");
        const auto result = co_await client.executor().get("/partial").send();
        EXPECT_TRUE(!result && result.error().code() == ruvia::http_client_errc::io_error && result.error().request_written());
        if (!result) {
            const auto* connection = result.error().connection_info();
            EXPECT_TRUE(connection && connection->reused_ && connection->id_ == prime.connection_info().id_);
        }
    });
}

TEST(Ruvia, http2_client_replays_refused_post_only_with_permission) {
    run_h2(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        tcp_origin_connection peer(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        for (const auto path : {"/once", "/replay"}) {
            auto request = co_await peer.next_request();
            EXPECT_EQ(request.request_view().method_, "POST");
            EXPECT_EQ(request.request_view().path_, path);
            peer.refuse(std::move(request), ruvia::http2_error_code::refused_stream);
        }
        auto replay = co_await peer.next_request();
        EXPECT_EQ(replay.request_view().method_, "POST");
        EXPECT_EQ(replay.request_view().path_, "/replay");
        peer.respond(std::move(replay), "processed once");
        co_await peer.read_until_end();
    },
        [](ruvia::http_client_config&) {},
        [](ruvia::http_client& client) -> ruvia::task<void> {
        const auto once = co_await client.executor().post("/once").configure({.allow_replay_ = false}).send();
        EXPECT_TRUE(!once && once.error().code() == ruvia::http_client_errc::protocol_error && once.error().request_written());
        auto replay = unwrap_client(co_await client.executor().post("/replay").send());
        EXPECT_EQ(response_text(unwrap_client(co_await replay.bytes())), "processed once");
    });
}

TEST(Ruvia, http_client_retry_budget_survives_alpn_switch_to_http2) {
    alpn_selector_state alpn{.offer_h2_ = false};
    run_negotiated(alpn,
        [&alpn](scripted_origin& origin, ruvia::test::tls_identity& identity) -> asio::awaitable<void> {
        {
            tls_stream first(co_await origin.acceptor().async_accept(asio::use_awaitable), identity.context_);
            auto watched = origin.watch_scoped(first.lowest_layer());
            co_await first.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
            (void)co_await read_http_head(first);
            co_await write_bytes(first, http_ok("prime"));
            EXPECT_TRUE((co_await read_http_head(first)).starts_with("GET /retry "));
            alpn.offer_h2_.store(true);
        }
        tls_stream second(co_await origin.acceptor().async_accept(asio::use_awaitable), identity.context_);
        co_await second.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
        http2_origin_connection<tls_stream> peer(origin, std::move(second));
        auto retry = co_await peer.next_request();
        EXPECT_EQ(retry.request_view().path_, "/retry");
        peer.refuse(std::move(retry), ruvia::http2_error_code::refused_stream);
        auto next = co_await peer.next_request();
        EXPECT_EQ(next.request_view().path_, "/after");
        peer.respond(std::move(next), "after");
        co_await peer.read_until_end();
    },
        [](ruvia::http_client& client) -> ruvia::task<void> {
        auto prime = unwrap_client(co_await client.executor().get("/prime").send());
        EXPECT_EQ(prime.protocol_version(), ruvia::http_protocol_version::http11);
        EXPECT_EQ(response_text(unwrap_client(co_await prime.bytes())), "prime");
        const auto retry = co_await client.executor().get("/retry").send();
        EXPECT_TRUE(!retry && retry.error().code() == ruvia::http_client_errc::protocol_error && retry.error().request_written());
        // Failure is published after the driver retires. A successful body can
        // become readable before its background exchange has left the pool.
        const auto stats = client.executor().stats();
        EXPECT_EQ(stats.completed_requests_, 1U);
        EXPECT_EQ(stats.failed_requests_, 1U);
        EXPECT_EQ(stats.in_flight_requests_, 0U);
        auto next = unwrap_client(co_await client.executor().get("/after").send());
        EXPECT_EQ(next.protocol_version(), ruvia::http_protocol_version::http2);
        EXPECT_EQ(response_text(unwrap_client(co_await next.bytes())), "after");
    });
}

TEST(Ruvia, http2_client_http11_required_respects_each_request_and_delivered_hints) {
    alpn_selector_state alpn;
    run_negotiated(alpn,
        [](scripted_origin& origin, ruvia::test::tls_identity& identity) -> asio::awaitable<void> {
        tls_stream stream(co_await origin.acceptor().async_accept(asio::use_awaitable), identity.context_);
        co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
        http2_origin_connection<tls_stream> peer(origin, std::move(stream));
        origin.stop_accepting();
        for (const std::string_view path : {"/post", "/once", "/strict", "/hints"}) {
            auto request = co_await peer.next_request();
            EXPECT_EQ(request.request_view().path_, path);
            if (path == "/hints") {
                EXPECT_TRUE(peer.connection().submit_interim_response_head(request.stream_id(), ruvia::http_interim_response_head(ruvia::http_status::early_hints)));
                (void)co_await peer.flush();
            }
            peer.refuse(std::move(request), ruvia::http2_error_code::http11_required);
        }
        peer.respond(co_await peer.next_request(), "still h2");
        co_await peer.read_until_end();
    },
        [](ruvia::http_client& client) -> ruvia::task<void> {
        const auto executor = client.executor();
        const auto unavailable = ruvia::make_error_code(ruvia::http_client_errc::protocol_unavailable);
        EXPECT_EQ(co_await client_error_code(executor.post("/post").send()), unavailable);
        EXPECT_EQ(co_await client_error_code(executor.get("/once").configure({.allow_replay_ = false}).send()), unavailable);
        EXPECT_EQ(co_await client_error_code(executor.get("/strict").configure({.versions_ = ruvia::http_client_versions{.http1_ = false}}).send()), unavailable);
        unsigned delivered = 0;
        auto request = executor.get("/hints");
        request.configure({.informational_ = [&delivered](ruvia::http_status_code status, const ruvia::http_header_block&, ruvia::stop_token) -> ruvia::task<void> {
            EXPECT_EQ(status, ruvia::http_status::early_hints);
            ++delivered;
            co_return;
        }});
        EXPECT_EQ(co_await client_error_code(std::move(request).send()), unavailable);
        EXPECT_EQ(delivered, 1U);
        auto after = unwrap_client(co_await executor.get("/after").send());
        EXPECT_TRUE(after.connection_info().reused_ && after.protocol_version() == ruvia::http_protocol_version::http2);
        EXPECT_EQ(response_text(unwrap_client(co_await after.bytes())), "still h2");
    });
}

TEST(Ruvia, http2_client_replays_post_over_http11_when_goaway_excludes_it) {
    alpn_selector_state alpn;
    run_negotiated(alpn,
        [](scripted_origin& origin, ruvia::test::tls_identity& identity) -> asio::awaitable<void> {
        {
            tls_stream stream(co_await origin.acceptor().async_accept(asio::use_awaitable), identity.context_);
            co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
            http2_origin_connection<tls_stream> peer(origin, std::move(stream));
            const auto request = co_await peer.next_request();
            EXPECT_EQ(request.request_view().method_, "POST");
            EXPECT_EQ(request.request_view().path_, "/submit");
            // Last-Stream-ID 0, HTTP_1_1_REQUIRED.
            co_await peer.write_frame(ruvia::http2_frame_type::goaway, 0, std::string_view("\0\0\0\0\0\0\0\x0d", 8));
            co_await peer.drain_silently();
        }
        tls_stream stream(co_await origin.acceptor().async_accept(asio::use_awaitable), identity.context_);
        auto watched = origin.watch_scoped(stream.lowest_layer());
        co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
        EXPECT_TRUE((co_await read_http_head(stream)).starts_with("POST /submit HTTP/1.1\r\n"));
        co_await write_bytes(stream, http_ok("processed"));
        (void)co_await drain_until_error(stream);
    },
        [](ruvia::http_client& client) -> ruvia::task<void> {
        auto response = unwrap_client(co_await client.executor().post("/submit").send());
        EXPECT_EQ(response.protocol_version(), ruvia::http_protocol_version::http11);
        EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), "processed");
    });
}

TEST(Ruvia, http2_client_retries_idempotent_only_preserves_headers_and_handles_http11_required) {
    // 1. Idempotent retry vs non-idempotent POST failure on reused session close.
    unsigned connections = 0;
    run_h2(
        [&connections](scripted_origin& origin) -> asio::awaitable<void> {
        {
            tcp_origin_connection first(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
            ++connections;
            (void)co_await first.flush();
            first.respond(co_await first.next_request(), "prime");
            (void)co_await first.flush();
            (void)co_await first.next_request();
            first.close();
        }
        tcp_origin_connection second(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        ++connections;
        (void)co_await second.flush();
        second.respond(co_await second.next_request(), "retried");
        (void)co_await second.flush();
        (void)co_await second.next_request();
        second.close();
        std::error_code ec;
        [[maybe_unused]] auto extra = co_await origin.acceptor().async_accept(asio::redirect_error(asio::use_awaitable, ec));
        if (!ec) {
            ++connections;
        }
    },
        [](ruvia::http_client_config&) {},
        [](ruvia::http_client& client) -> ruvia::task<void> {
        auto prime = unwrap_client(co_await client.executor().get("/prime").send());
        EXPECT_EQ(response_text(unwrap_client(co_await prime.bytes())), "prime");
        auto retried = unwrap_client(co_await client.executor().get("/retry").send());
        EXPECT_EQ(response_text(unwrap_client(co_await retried.bytes())), "retried");
        EXPECT_EQ(co_await client_error_code(client.executor().request("POST", "/post").send()), ruvia::make_error_code(ruvia::http_client_errc::io_error));
        const auto stats = client.executor().stats();
        EXPECT_TRUE(stats.completed_requests_ == 2U && stats.failed_requests_ == 1U);
    });
    EXPECT_EQ(connections, 2U);

    // 2. Merged headers across initial zero stream capacity + MAX_CONCURRENT_STREAMS=1 wait bound.
    const std::string caller = "id=" + std::string(512, 'a');
    run_h2(
        [&caller](scripted_origin& origin) -> asio::awaitable<void> {
        std::size_t acks = 0;
        const auto observe = [](void* ctx, const ruvia::http2_frame_metadata& frame) noexcept {
            if (frame.type_ == ruvia::http2_frame_type::settings && (frame.flags_ & 1U) != 0) {
                ++*static_cast<std::size_t*>(ctx);
            }
        };
        tcp_origin_connection peer(origin, co_await origin.acceptor().async_accept(asio::use_awaitable), {.observers_ = {.frame_observer_ = observe, .context_ = &acks}});
        (void)co_await peer.flush(0U);
        while (acks < 2) {
            if (!co_await peer.read()) {
                throw std::runtime_error("client closed before SETTINGS ACK");
            }
        }
        (void)co_await peer.flush(1U);
        auto head = co_await peer.next_request();
        const auto received = head.build_request();
        EXPECT_TRUE(received.header("cookie") == caller + "; mode=b" && received.header("x-last") == "kept");
        peer.respond(std::move(head), "ok");
        co_await peer.read_until_end();
    },
        [](ruvia::http_client_config& cfg) {
        cfg.cookies_ = {{"mode", "b"}};
    },
        [&caller](ruvia::http_client& client) -> ruvia::task<void> {
        auto req = client.executor().get("/");
        ruvia::request_headers headers;
        headers.append("Cookie", caller);
        std::array<ruvia::http_header_view, 20> extra;
        extra.fill({"X-Extra", "value"});
        headers.append(extra);
        req.headers(std::move(headers));
        req.append_header("X-Last", "kept");
        auto resp = unwrap_client(co_await std::move(req).send());
        EXPECT_EQ(response_text(unwrap_client(co_await resp.bytes())), "ok");
    });

    run_h2(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        tcp_origin_connection only(origin, co_await origin.acceptor().async_accept(asio::use_awaitable));
        (void)co_await only.flush(1U);
        auto held = co_await only.next_request();
        origin.advance();
        co_await origin.wait_for_release();
        only.respond(std::move(held), "held");
        (void)co_await only.flush();
        only.respond(co_await only.next_request(), "after");
        (void)co_await only.flush();
        co_await only.read_until_end();
    },
        [](ruvia::http_client_config& cfg) {
        cfg.request_timeout_ = std::nullopt;
        cfg.acquire_timeout_ = 300ms;
    },
        [](ruvia::http_client& client, scripted_origin& origin, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        const auto release_slot = [&origin, &worker]() -> ruvia::task<void> {
            (void)co_await ruvia::sleep_for(worker, 50ms);
            origin.release();
        };
        const auto queue = [&]() -> ruvia::task<void> {
            co_await origin.reach(1);
            const auto started = std::chrono::steady_clock::now();
            EXPECT_EQ(co_await client_error_code(client.executor().with_options({.timeout_ = 5s}).get("/blocked").send()), std::make_error_code(std::errc::timed_out));
            EXPECT_LT(std::chrono::steady_clock::now() - started, 3s);
            co_await ruvia::when_all(worker, expect_body(client, "/after", "after"), release_slot());
        };
        co_await ruvia::when_all(worker, expect_body(client, "/held", "held"), queue());
    });

    // 3. HTTP_1_1_REQUIRED retries over HTTP/1.1 and clears stale 103 hints.
    std::vector<bool> offered_h2;
    alpn_selector_state alpn{.offered_h2_ = &offered_h2};
    run_negotiated(alpn,
        [](scripted_origin& origin, ruvia::test::tls_identity& identity) -> asio::awaitable<void> {
        {
            tls_stream stream(co_await origin.acceptor().async_accept(asio::use_awaitable), identity.context_);
            co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
            http2_origin_connection<tls_stream> refusing(origin, std::move(stream));
            (void)co_await refusing.flush();
            auto req = co_await refusing.next_request();
            const std::array hints{ruvia::http_header_view{"link", "</stale.css>; rel=preload"}};
            if (!refusing.connection().submit_interim_response_head(req.stream_id(), ruvia::http_interim_response_head(ruvia::http_status::early_hints, hints))) {
                throw std::runtime_error("103 rejected");
            }
            (void)co_await refusing.flush();
            refusing.refuse(std::move(req), ruvia::http2_error_code::http11_required);
            (void)co_await refusing.flush();
            co_await refusing.read_until_end();
        }
        tls_stream stream(co_await origin.acceptor().async_accept(asio::use_awaitable), identity.context_);
        auto watched = origin.watch_scoped(stream.lowest_layer());
        co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
        std::string buf;
        for (const std::string_view body : {std::string_view("h1-clean"), std::string_view("h1-again")}) {
            (void)co_await read_http_head(stream, buf);
            co_await write_bytes(stream, http_ok(body));
        }
        (void)co_await drain_until_error(stream);
    },
        [](ruvia::http_client& client) -> ruvia::task<void> {
        auto first = unwrap_client(co_await client.executor().get("/first").send());
        EXPECT_TRUE(first.protocol_version() == ruvia::http_protocol_version::http11 && first.informational_responses().empty());
        EXPECT_EQ(response_text(unwrap_client(co_await first.bytes())), "h1-clean");
        auto second = unwrap_client(co_await client.executor().get("/second").send());
        EXPECT_TRUE(second.protocol_version() == ruvia::http_protocol_version::http11 && response_text(unwrap_client(co_await second.bytes())) == "h1-again");
    });
    EXPECT_EQ(offered_h2, (std::vector<bool>{true, false}));
}

}  // namespace http2_client_session_tests
