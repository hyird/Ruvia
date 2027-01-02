#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <exception>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <asio.hpp>
#include <asio/ssl/stream.hpp>
#include <gtest/gtest.h>

#include "http_client_fixture.h"
#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/context.h"
#include "ruvia/http_client.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_server.h"
#include "ruvia/router.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "worker_task_fixture.h"
#ifdef RUVIA_ENABLE_HTTP2
#include "ruvia/http2_connection.h"
#include "support/http2_hpack_fixture.h"
#endif

namespace http_client_request_controls_test {
using namespace ruvia::http_client_test;
using namespace ruvia::http_client_test::http_client_pool_test;
using namespace std::chrono_literals;

struct peer_observation final {
    std::string request_;
    std::string payload_;
};

// Writes one coalesced HTTP/1 response, half-closes send, and records client payload until EOF.
template <typename client_fn_type>
peer_observation run_exchange(std::string_view wire, client_fn_type&& exercise) {
    peer_observation observed;
    run_scripted(
        [&observed, wire](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        observed.request_ = co_await read_http_head(socket, observed.payload_);
        co_await write_bytes(socket, wire);
        socket.shutdown(asio::ip::tcp::socket::shutdown_send);
        std::array<char, 4096> bytes{};
        for (;;) {
            std::error_code error;
            const auto count = co_await socket.async_read_some(asio::buffer(bytes), asio::redirect_error(asio::use_awaitable, error));
            observed.payload_.append(bytes.data(), count);
            if (error == asio::error::eof || error == asio::error::connection_reset) {
                co_return;
            }
            if (error) {
                throw std::system_error(error);
            }
        }
    },
        [](ruvia::http_client_config& cfg) {
        cfg.versions_ = {.http2_ = false};
    },
        [&exercise](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        co_await exercise(client, worker);
    });
    return observed;
}

#ifdef RUVIA_ENABLE_HTTP2
asio::awaitable<std::uint32_t> read_h2_request_stream(asio::ip::tcp::socket& socket, std::string* received_headers = nullptr) {
    for (;;) {
        std::array<char, ruvia::http2_frame_header_bytes> bytes{};
        co_await asio::async_read(socket, asio::buffer(bytes), asio::use_awaitable);
        const auto header = ruvia::parse_http2_frame_header(std::as_bytes(std::span(bytes)));
        if (!header) {
            throw std::runtime_error("invalid HTTP/2 frame");
        }
        std::string payload(header->length_, '\0');
        if (!payload.empty()) {
            co_await asio::async_read(socket, asio::buffer(payload), asio::use_awaitable);
        }
        if (header->type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::headers)) {
            if (received_headers != nullptr) {
                ruvia::test::hpack_decoder decoder;
                EXPECT_EQ(decoder.decode(payload, [received_headers](std::string_view name, std::string_view value) {
                    received_headers->append(name).append(": ").append(value).append("\n");
                    return true;
                }),
                    ruvia::test::hpack_decode_status::accepted);
            }
            co_return header->stream_id_;
        }
    }
}

asio::awaitable<std::uint32_t> accept_h2_preface_and_first_request(asio::ip::tcp::socket& socket, std::string* received_headers = nullptr) {
    std::array<char, ruvia::http2_client_preface.size()> preface{};
    co_await asio::async_read(socket, asio::buffer(preface), asio::use_awaitable);
    std::string wire;
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, {});
    co_await write_bytes(socket, wire);
    co_return co_await read_h2_request_stream(socket, received_headers);
}
#endif

void raw_stream(bool http2, bool configured_raw) {
    const auto encoded = *ruvia::encode_http_content(ruvia::http_content_coding::gzip, "streamed representation", {.max_encoded_bytes_ = 1024});
    std::string received;
    bool tail_sent = false;
    run_scripted(
        [&, http2](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        if (http2) {
#ifdef RUVIA_ENABLE_HTTP2
            const auto stream = co_await accept_h2_preface_and_first_request(socket, &received);
            std::string wire;
            std::string fields;
            ruvia::test::hpack_encoder::encode_header(fields, ":status", "103");
            ruvia::test::hpack_encoder::encode_header(fields, "link", "</style.css>; rel=preload");
            ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 4, stream, fields);
            fields.clear();
            ruvia::test::hpack_encoder::encode_header(fields, ":status", "200");
            ruvia::test::hpack_encoder::encode_header(fields, "content-encoding", "gzip");
            ruvia::test::hpack_encoder::encode_header(fields, "content-length", std::to_string(encoded.size()));
            ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 4, stream, fields);
            ruvia::test::append_frame(wire, ruvia::http2_frame_type::data, 0, stream, std::string_view(encoded).substr(0, 1));
            co_await write_bytes(socket, wire);
            co_await origin.wait_for_release();
            wire.clear();
            ruvia::test::append_frame(wire, ruvia::http2_frame_type::data, 1, stream, std::string_view(encoded).substr(1));
            co_await write_bytes(socket, wire);
            tail_sent = true;
#endif
        } else {
            received = co_await read_http_head(socket);
            const auto head = "HTTP/1.1 103 Early Hints\r\nLink: </style.css>; rel=preload\r\n\r\nHTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\nContent-Length: " + std::to_string(encoded.size()) + "\r\n\r\n";
            co_await write_bytes(socket, head);
            co_await write_bytes(socket, std::string_view(encoded).substr(0, 1));
            co_await origin.wait_for_release();
            co_await write_bytes(socket, std::string_view(encoded).substr(1));
            tail_sent = true;
        }
        (void)co_await drain_until_error(socket);
    },
        [http2, configured_raw](ruvia::http_client_config& cfg) {
        cfg.decode_content_ = !configured_raw;
        cfg.read_timeout_ = std::nullopt;
        cfg.versions_ = http2 ? ruvia::http_client_versions{.http1_ = false} : ruvia::http_client_versions{.http2_ = false};
    },
        [&, http2, configured_raw](ruvia::http_client& client, scripted_origin& origin, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        release_on_exit unblock{origin};
        bool informed = false;
        auto request = client.executor().get("/raw");
        request.set_header("Content-Type", "unparsed forwarded value").configure({.decode_content_ = configured_raw ? std::optional<bool>{} : std::optional<bool>{false}, .field_source_ = ruvia::http_request_field_source::forwarded, .informational_ = [&](ruvia::http_status_code status, const ruvia::http_header_block& fields, ruvia::stop_token stop) -> ruvia::task<void> {
            EXPECT_EQ(status.value(), 103U);
            EXPECT_EQ(fields.front().value(), "</style.css>; rel=preload");
            EXPECT_EQ(co_await ruvia::sleep_for(worker, 20ms, stop), ruvia::sleep_status::elapsed);
            informed = true;
        }});
        auto response = unwrap_client(co_await std::move(request).send());
        EXPECT_TRUE(informed);
        EXPECT_EQ(response.framing(), http2 ? ruvia::http_client_response_framing::stream : ruvia::http_client_response_framing::fixed_length);
        EXPECT_EQ(response.content_length(), encoded.size());
        EXPECT_EQ(response.header("content-encoding"), "gzip");
        const auto first = unwrap_client(co_await response.body().read());
        EXPECT_TRUE(first.has_value());
        EXPECT_FALSE(tail_sent);
        std::string bytes;
        if (first) {
            bytes.append(reinterpret_cast<const char*>(first->data()), first->size());
        }
        EXPECT_EQ(bytes, std::string_view(encoded).substr(0, 1));
        origin.release();
        const auto rest = unwrap_client(co_await response.bytes());
        bytes.append(rest.text());
        EXPECT_EQ(bytes, encoded);
        EXPECT_NE(received.find("unparsed forwarded value"), std::string::npos);
    });
}

void read_timeout(bool http2, bool total_only, bool try_relax = false) {
    run_scripted(
        [http2, try_relax](asio::io_context& io, scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        if (http2) {
#ifdef RUVIA_ENABLE_HTTP2
            (void)co_await accept_h2_preface_and_first_request(socket);
#endif
        } else {
            (void)co_await read_http_head(socket);
        }
        if (try_relax) {
            asio::steady_timer close_timer(io, 300ms);
            std::error_code ignored;
            co_await close_timer.async_wait(asio::redirect_error(asio::use_awaitable, ignored));
            co_return;
        }
        (void)co_await drain_until_error(socket);
    },
        [http2, total_only, try_relax](ruvia::http_client_config& cfg) {
        cfg.read_timeout_ = total_only ? std::nullopt : std::optional<ruvia::timeout_duration>(try_relax ? 30ms : 2000ms);
        cfg.request_timeout_ = total_only ? 30ms : 2000ms;
        cfg.versions_ = http2 ? ruvia::http_client_versions{.http1_ = false} : ruvia::http_client_versions{.http2_ = false};
    },
        [total_only, try_relax](ruvia::http_client& client) -> ruvia::task<void> {
        auto request = client.executor().with_options({.timeout_ = 5s}).get("/silent");
        if (try_relax) {
            EXPECT_THROW(request.configure({.timeouts_ = {.read_ = 0ms}}), std::invalid_argument);
        }
        request.configure({.timeouts_ = {.read_ = total_only ? std::nullopt : std::optional<ruvia::timeout_duration>(try_relax ? 5000ms : 20ms)}});
        const auto res = co_await std::move(request).send();
        EXPECT_FALSE(res.has_value());
        if (!res) {
            EXPECT_EQ(res.error().code(), std::make_error_code(std::errc::timed_out));
            EXPECT_TRUE(res.error().request_written());
            const auto* conn = res.error().connection_info();
            EXPECT_NE(conn, nullptr);
            if (conn != nullptr) {
                EXPECT_TRUE(conn->id_ != 0U && !conn->reused_ && conn->remote_.address().to_string() == "127.0.0.1");
            }
        }
    });
}

#ifdef RUVIA_ENABLE_HTTP2
struct informational_callback_error final : std::runtime_error {
    using std::runtime_error::runtime_error;
};

void informational_backpressure(bool fail_callback) {
    const std::string hint(512, 'h');
    run_scripted(
        [&hint](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        auto stream = co_await accept_h2_preface_and_first_request(socket);
        for (unsigned n = 1; n <= 2; ++n) {
            if (n == 2) {
                stream = co_await read_h2_request_stream(socket);
            }
            std::string wire;
            std::string fields;
            if (n == 1) {
                ruvia::test::hpack_encoder::encode_header(fields, ":status", "103");
                ruvia::test::hpack_encoder::encode_header(fields, "x-hint", hint);
                ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 4, stream, fields);
                fields.clear();
            }
            ruvia::test::hpack_encoder::encode_header(fields, ":status", "200");
            ruvia::test::hpack_encoder::encode_header(fields, "content-length", "0");
            ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 5, stream, fields);
            co_await write_bytes(socket, wire);
        }
        (void)co_await drain_until_error(socket);
    },
        [](ruvia::http_client_config& cfg) {
        cfg.versions_ = {.http1_ = false};
    },
        [&hint, fail_callback](ruvia::http_client& client, scripted_origin&, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::worker_signal entered(worker);
        ruvia::stop_source release;
        bool callback_entered = false;
        bool first_returned = false;
        bool callback_failed = false;
        std::exception_ptr failure;
        ruvia::task_group ops(worker);
        ops.spawn([](ruvia::http_client& c, const ruvia::worker_ref& w, const std::string& h, bool fail_cb,
                      ruvia::worker_signal& ent, ruvia::stop_source& rel, bool& cb_ent, bool& ret, bool& cb_fail, std::exception_ptr& err) -> ruvia::task<void> {
            try {
                auto req = c.executor().get("/first");
                req.configure({.informational_ = [&](ruvia::http_status_code status, const ruvia::http_header_block& fields, ruvia::stop_token stop) -> ruvia::task<void> {
                    cb_ent = true;
                    ent.notify();
                    ruvia::stop_group cancel{stop, rel.token()};
                    (void)co_await ruvia::sleep_for(w, 1h, cancel.token());
                    EXPECT_EQ(status, ruvia::http_status::early_hints);
                    EXPECT_EQ(ruvia::find_unique_http_header(fields, "x-hint").value_, h);
                    if (fail_cb) {
                        throw informational_callback_error("informational callback failed");
                    }
                }});
                EXPECT_TRUE(unwrap_client(co_await std::move(req).send()).ok());
                ret = true;
            } catch (const informational_callback_error&) {
                cb_fail = true;
            } catch (...) {
                err = std::current_exception();
                ent.notify();
            }
        }(client, worker, hint, fail_callback, entered, release, callback_entered, first_returned, callback_failed, failure));
        while (!callback_entered && !failure) {
            co_await entered.wait();
        }
        if (!failure) {
            EXPECT_TRUE(unwrap_client(co_await client.executor().get("/second").send()).ok());
            EXPECT_FALSE(first_returned);
        }
        release.request_stop();
        co_await ops.join();
        if (failure) {
            std::rethrow_exception(failure);
        }
        EXPECT_EQ(callback_failed, fail_callback);
        EXPECT_EQ(first_returned, !fail_callback);
    });
}
#endif

// Every HTTP/1.1 request framing sent serially over one reused connection.
void exercise_request_framing(ruvia::test::tls_identity* tls) {
    const std::string small(512, 's');
    const std::string large(4096, 'l');
    std::vector<std::string> expected;
    std::vector<std::string> received;
    std::string trailing;
    std::vector<ruvia::http_client_connection_info> connections;
    std::size_t sent_bytes = 0;

    run_scripted(
        [&](scripted_origin& origin) -> asio::awaitable<void> {
        const auto host = "Host: 127.0.0.1:" + std::to_string(origin.port()) + "\r\n";
        expected = {
            "HEAD /head HTTP/1.1\r\n" + host + "\r\n",
            "POST /none HTTP/1.1\r\n" + host + "Content-Length: 0\r\n\r\n",
            "POST /empty HTTP/1.1\r\n" + host + "Content-Length: 0\r\n\r\n",
            "PUT /buffered HTTP/1.1\r\n" + host + "Content-Length: 512\r\n\r\n" + small,
            "PUT /large HTTP/1.1\r\n" + host + "Content-Length: 4096\r\n\r\n" + large,
            "POST /known HTTP/1.1\r\n" + host + "Content-Length: 6\r\n\r\nabcdef",
            "POST /zero HTTP/1.1\r\n" + host + "Content-Length: 0\r\n\r\n",
            "POST /chunked HTTP/1.1\r\n" + host + "Transfer-Encoding: chunked\r\n\r\n200\r\n" + small + "\r\n1000\r\n" + large + "\r\n3\r\ndef\r\n0\r\nx-end: " + large + "\r\n\r\n",
            "GET /get HTTP/1.1\r\n" + host + "\r\n",
        };
        const auto read_all = [&](auto& stream) -> asio::awaitable<void> {
            std::string input;
            for (const auto& req : expected) {
                if (input.size() < req.size()) {
                    co_await asio::async_read(stream, asio::dynamic_buffer(input), asio::transfer_exactly(req.size() - input.size()), asio::use_awaitable);
                }
                received.push_back(input.substr(0, req.size()));
                input.erase(0, req.size());
                co_await write_bytes(stream, "HTTP/1.1 204 No Content\r\n\r\n");
            }
            std::error_code ended;
            co_await asio::async_read(stream, asio::dynamic_buffer(input), asio::transfer_at_least(1), asio::redirect_error(asio::use_awaitable, ended));
            trailing = std::move(input);
        };
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        if (tls != nullptr) {
            asio::ssl::stream<asio::ip::tcp::socket&> stream(socket, tls->context_);
            co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
            co_await read_all(stream);
        } else {
            co_await read_all(socket);
        }
    },
        [tls](ruvia::http_client_config& cfg, const scripted_origin& origin, std::string& url) {
        url = origin.url(tls != nullptr);
        cfg.base_url_ = url;
        cfg.connection_limits_.max_open_ = 1;
        cfg.versions_ = {.http2_ = false};
        cfg.user_agent_ = "";
        if (tls != nullptr) {
            cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = tls->ca_file_};
        }
    },
        [&](ruvia::http_client& client) -> ruvia::task<void> {
        const auto origin = client.executor();
        const auto observe = [&](const ruvia::http_client_response& r) {
            EXPECT_EQ(r.status().value(), 204U);
            connections.push_back(r.connection_info());
        };
        observe(unwrap_client(co_await origin.head("/head").send()));
        observe(unwrap_client(co_await origin.post("/none").send()));
        observe(unwrap_client(co_await origin.post("/empty").body("").send()));
        observe(unwrap_client(co_await origin.put("/buffered").body(small).send()));
        observe(unwrap_client(co_await origin.put("/large").body(large).send()));
        {
            auto ex = unwrap_client(co_await origin.post("/known").upload({.content_length_ = ruvia::http_content_length(6)}));
            check_client(co_await ex.body().write("abc"));
            check_client(co_await ex.body().write("def"));
            check_client(co_await ex.body().finish());
            observe(unwrap_client(co_await ex.response()));
        }
        {
            auto ex = unwrap_client(co_await origin.post("/zero").upload({.content_length_ = ruvia::http_content_length(0)}));
            check_client(co_await ex.body().finish());
            observe(unwrap_client(co_await ex.response()));
        }
        {
            auto ex = unwrap_client(co_await origin.post("/chunked").upload());
            check_client(co_await ex.body().write(small));
            check_client(co_await ex.body().write(large));
            check_client(co_await ex.body().write("def"));
            const std::array trailers{ruvia::http_header_view{"x-end", large}};
            check_client(co_await ex.body().finish(trailers));
            observe(unwrap_client(co_await ex.response()));
        }
        observe(unwrap_client(co_await origin.get("/get").send()));
        sent_bytes = origin.stats().plaintext_bytes_sent_;
    });
    EXPECT_EQ(received, expected);
    EXPECT_TRUE(trailing.empty());
    std::size_t expected_bytes = 0;
    for (const auto& req : expected) {
        expected_bytes += req.size();
    }
    EXPECT_EQ(sent_bytes, expected_bytes);
    ASSERT_EQ(connections.size(), expected.size());
    for (std::size_t i = 0; i < connections.size(); ++i) {
        EXPECT_EQ(connections[i].id_, connections.front().id_);
        EXPECT_EQ(connections[i].reused_, i != 0);
    }
}

TEST(Ruvia, http_client_raw_stream_forwarded_fields_and_request_timeouts) {
    for (const bool http2 : {
             false,
#ifdef RUVIA_ENABLE_HTTP2
             true,
#endif
         }) {
        for (const bool configured_raw : {false, true}) {
            raw_stream(http2, configured_raw);
        }
        for (const bool total_only : {false, true}) {
            read_timeout(http2, total_only);
            read_timeout(http2, total_only, true);
        }
    }
}

#ifdef RUVIA_ENABLE_HTTP2
TEST(Ruvia, http_client_http2_informational_backpressure_and_callback_failure) {
    informational_backpressure(false);
    informational_backpressure(true);
}

TEST(Ruvia, http2_client_cancellation_awaits_informational_callback_before_returning) {
    bool callback_finished = false;
    run_scripted(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        const auto stream = co_await accept_h2_preface_and_first_request(socket);
        std::string fields;
        std::string wire;
        ruvia::test::hpack_encoder::encode_header(fields, ":status", "103");
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 4, stream, fields);
        co_await write_bytes(socket, wire);
        (void)co_await drain_until_error(socket);
    },
        [](ruvia::http_client_config& cfg) {
        cfg.versions_ = {.http1_ = false};
    },
        [&callback_finished](ruvia::http_client& client, scripted_origin&, asio::io_context& io, const ruvia::worker_ref&) -> ruvia::task<void> {
        ruvia::stop_source cancel;
        auto request = client.executor().with_options({.stop_token_ = cancel.token()}).get("/hints");
        request.configure({.informational_ = [&cancel, &io, &callback_finished](ruvia::http_status_code, const ruvia::http_header_block&, ruvia::stop_token stop) -> ruvia::task<void> {
            cancel.request_stop();
            co_await yield_turns(io);
            callback_finished = stop.stop_requested();
        }});
        EXPECT_EQ(co_await client_error_code(std::move(request).send()), std::make_error_code(std::errc::operation_canceled));
        EXPECT_TRUE(callback_finished);
    });
}
#endif

TEST(Ruvia, http_client_ipv6_dial_target_preserves_logical_authority) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    asio::ip::tcp::acceptor acceptor(io);
    std::error_code ec;
    acceptor.open(asio::ip::tcp::v6(), ec);
    if (!ec) {
        acceptor.bind({asio::ip::address_v6::loopback(), 0}, ec);
    }
    if (ec) {
        GTEST_SKIP() << "IPv6 loopback unavailable: " << ec.message();
    }
    acceptor.listen();
    const auto port = acceptor.local_endpoint().port();
    const auto authority = "[2001:db8::1]:" + std::to_string(port);
    const auto logical_url = "http://" + authority;
    std::string received;
    ruvia::worker_attachment attachment(io);
    const auto loop = attachment.worker();
    ruvia::test::run_worker_tasks(attachment, [](asio::ip::tcp::acceptor& acc, ruvia::worker_ref loop_ref, const std::string& url, const std::string& auth, std::uint16_t p, std::string& recv) -> ruvia::task<void> {
        ruvia::worker_signal done(loop_ref);
        bool finished = false;
        std::exception_ptr peer_err;
        asio::co_spawn(acc.get_executor(), [](asio::ip::tcp::acceptor& a, std::string& r) -> asio::awaitable<void> {
            auto socket = co_await a.async_accept(asio::use_awaitable);
            r = co_await read_http_head(socket);
            co_await write_bytes(socket, http_ok(""));
        }(acc, recv), [&](std::exception_ptr e) {
            peer_err = e;
            finished = true;
            done.notify();
        });
        co_await with_http_client(loop_ref, {.base_url_ = url, .dial_host_ = "::1", .versions_ = {.http2_ = false}}, [&](ruvia::http_client& client) -> ruvia::task<void> {
            auto response = unwrap_client(co_await client.executor().get("/").send());
            EXPECT_EQ(response.status().value(), 200U);
            EXPECT_NE(recv.find(auth), std::string::npos);
            EXPECT_EQ(response.connection_info().remote_.address().to_string(), "::1");
            EXPECT_EQ(response.connection_info().remote_.port(), p);
            const auto snapshot = client.executor().dns_snapshot();
            EXPECT_TRUE(snapshot.size() == 1U && snapshot.front().address().to_string() == "::1" && snapshot.front().port().value() == p);
        });
        std::error_code ignored;
        acc.close(ignored);
        while (!finished) {
            co_await done.wait();
        }
        if (peer_err) {
            std::rethrow_exception(peer_err);
        }
    }(acceptor, loop, logical_url, authority, port, received));
}

TEST(Ruvia, http_client_rejects_malformed_configured_user_agent_at_construction) {
    ruvia::test::run_on_loop([](const ruvia::worker_ref& loop) -> ruvia::task<void> {
        EXPECT_THROW((void)ruvia::http_client(loop, {.base_url_ = "http://127.0.0.1:8001", .user_agent_ = "app/"}), std::invalid_argument);
        co_return;
    });
}

TEST(Ruvia, http_client_dial_and_dns_ports_reject_invalid_original_integer_domain) {
    for (const int invalid : {-1, 65536}) {
        EXPECT_THROW((void)ruvia::ip_endpoint(ruvia::ip_address("127.0.0.1"), invalid), std::invalid_argument);
        ruvia::http_client_config cfg{.base_url_ = "http://127.0.0.1:8001"};
        EXPECT_THROW(cfg.dial_port_ = invalid, std::invalid_argument);
        EXPECT_THROW(((void)ruvia::http_client_config{.base_url_ = "http://127.0.0.1:8001", .dial_port_ = invalid}), std::invalid_argument);
    }
    ruvia::test::run_on_loop([](const ruvia::worker_ref& loop) -> ruvia::task<void> {
        EXPECT_THROW((void)ruvia::http_client(loop, {.base_url_ = "http://127.0.0.1:8001", .dial_port_ = 0}), std::invalid_argument);
        co_await with_http_client(loop, {.base_url_ = "http://127.0.0.1:8001"}, [](ruvia::http_client& client) -> ruvia::task<void> {
            const auto origin = client.executor();
            const std::array zero{ruvia::ip_endpoint(ruvia::ip_address("127.0.0.1"), 0)};
            EXPECT_THROW(origin.update_dns(zero), std::invalid_argument);
            const ruvia::ip_endpoint preferred(ruvia::ip_address("127.0.0.2"), 8002);
            const ruvia::ip_endpoint fallback(ruvia::ip_address("127.0.0.1"), 8001);
            origin.update_dns({preferred, preferred, fallback, preferred, fallback});
            EXPECT_THROW(origin.update_dns({fallback, preferred, zero.front()}), std::invalid_argument);
            const auto ordered = origin.dns_snapshot();
            EXPECT_TRUE(ordered.size() == 2U && ordered[0].address() == preferred.address() && ordered[1].address() == fallback.address());
            co_return;
        });
    });
}

TEST(Ruvia, http_client_builders_enforce_consumed_state_websocket_options_and_digest_redirect_strip) {
    std::string second_hop;
    run_scripted(
        [&second_hop](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        std::string buf;
        (void)co_await read_http_head(socket, buf);
        if (buf.size() < 4) {
            co_await asio::async_read(socket, asio::dynamic_buffer(buf), asio::transfer_exactly(4 - buf.size()), asio::use_awaitable);
        }
        buf.erase(0, 4);
        co_await write_bytes(socket, "HTTP/1.1 303 See Other\r\nLocation: /landed\r\nContent-Length: 0\r\n\r\n");
        second_hop = co_await read_http_head(socket, buf);
        co_await write_bytes(socket, http_ok("ok"));
    },
        [](ruvia::http_client_config&) {},
        [](ruvia::http_client& client) -> ruvia::task<void> {
        auto builder = client.executor().post("/submit");
        builder.set_header("Content-Type", "text/plain").set_header("Digest", "SHA-256=abc=").set_header("Repr-Digest", "custom=:abc=:").set_header("X-Trace", "keep-me").body("body");
        auto response = unwrap_client(co_await std::move(builder).send());
        EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), "ok");
        EXPECT_THROW(client.executor().websocket("/ws").configure({.dial_port_ = 0}), std::invalid_argument);
        EXPECT_THROW(client.executor().websocket("/ws").configure({.authority_ = "user@example.test"}), std::invalid_argument);
    });
    EXPECT_TRUE(second_hop.starts_with("GET /landed HTTP/1.1\r\n"));
    EXPECT_NE(second_hop.find("X-Trace: keep-me\r\n"), std::string::npos);
    EXPECT_EQ(second_hop.find("Digest:"), std::string::npos);
    EXPECT_EQ(second_hop.find("Repr-Digest:"), std::string::npos);
    EXPECT_EQ(second_hop.find("Content-Type:"), std::string::npos);
}

TEST(Ruvia, http_client_plain_connect_omits_origin_cookies_even_for_matching_authority) {
    std::string get_head;
    std::string connect_head;
    std::string authority;
    run_scripted(
        [&](scripted_origin& origin) -> asio::awaitable<void> {
        {
            auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watched = origin.watch_scoped(socket.lowest_layer());
            std::string buf;
            (void)co_await read_http_head(socket, buf);
            co_await write_bytes(socket, http_ok("ok", false, "Set-Cookie: jar_secret=stored; Path=/\r\n"));
            get_head = co_await read_http_head(socket, buf);
            co_await write_bytes(socket, http_ok("ok"));
        }
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        connect_head = co_await read_http_head(socket);
        co_await write_bytes(socket, "HTTP/1.1 200 Connection Established\r\n\r\n");
    },
        [&authority](ruvia::http_client_config& cfg, const scripted_origin& origin) {
        authority = "127.0.0.1:" + std::to_string(origin.port());
        cfg.versions_ = {.http2_ = false};
        cfg.received_cookies_ = ruvia::http_client_received_cookie_policy::retain_and_send;
        cfg.cookies_ = {{"configured_secret", "1"}};
    },
        [&authority](ruvia::http_client& client, scripted_origin& origin) -> ruvia::task<void> {
        for (const auto* path : {"/seed", "/verify"}) {
            auto r = unwrap_client(co_await client.executor().get(path).send());
            EXPECT_EQ(response_text(unwrap_client(co_await r.bytes())), "ok");
        }
        auto pending = [&] {
            std::string owned_auth(authority);
            std::string owned_header(256, 'v');
            auto b = client.executor().connect(owned_auth);
            b.set_header("X-Owned", owned_header).configure({.timeouts_ = {.connect_ = 2s}, .dial_host_ = std::string("127.0.0.1"), .dial_port_ = origin.port()});
            return std::move(b).open();
        }();
        auto opened = unwrap_client(co_await std::move(pending));
        EXPECT_NE(opened.tunnel(), nullptr);
        if (opened.tunnel() != nullptr) {
            check_client(co_await opened.tunnel()->stream().finish());
        }
    });
    EXPECT_NE(get_head.find("cookie: configured_secret=1; jar_secret=stored\r\n"), std::string::npos);
    EXPECT_TRUE(connect_head.starts_with("CONNECT " + authority + " HTTP/1.1\r\n"));
    EXPECT_NE(connect_head.find("X-Owned: " + std::string(256, 'v') + "\r\n"), std::string::npos);
    EXPECT_EQ(connect_head.find("configured_secret"), std::string::npos);
    EXPECT_EQ(connect_head.find("jar_secret"), std::string::npos);
}

TEST(Ruvia, http1_client_generic_upgrade_tunnel_rejection_and_invalid_switch) {
    for (const std::string_view protocol : {"chat/7", "websocket"}) {
        constexpr std::string_view early("early\0bytes", 11);
        constexpr std::string_view outgoing("client\0bytes", 12);
        std::string wire = "HTTP/1.1 103 Early Hints\r\n\r\nHTTP/1.1 101 Switching Protocols\r\nConnection: keep-alive, Upgrade\r\nUpgrade: " + std::string(protocol) + "\r\n\r\n" + std::string(early);
        const auto observed = run_exchange(wire, [&](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
            unsigned informational_count = 0;
            auto req = client.executor().get("/generic");
            req.set_header("Connection", "Upgrade").set_header("Upgrade", protocol).set_header("Sec-WebSocket-Protocol", "caller-owned").set_header("Sec-WebSocket-Key", "caller-owned-key");
            req.configure({.informational_ = [&](ruvia::http_status_code status, const ruvia::http_header_block&, ruvia::stop_token) -> ruvia::task<void> {
                EXPECT_EQ(status.value(), 103U);
                ++informational_count;
                co_return;
            }});
            auto opened = unwrap_client(co_await std::move(req).upgrade());
            EXPECT_TRUE(opened.response() == nullptr && opened.tunnel() != nullptr);
            if (auto* tunnel = opened.tunnel()) {
                EXPECT_EQ(tunnel->status(), ruvia::http_status::switching_protocols);
                EXPECT_EQ(tunnel->header("upgrade"), std::optional(protocol));
                EXPECT_TRUE(informational_count == 1U && tunnel->informational_responses().size() == 1U);
                check_client(co_await tunnel->stream().write(outgoing));
                check_client(co_await tunnel->stream().finish());
                std::string received;
                while (auto bytes = unwrap_client(co_await tunnel->stream().read_text())) {
                    received.append(*bytes);
                }
                EXPECT_EQ(received, early);
            }
        });
        EXPECT_TRUE(observed.request_.starts_with("GET /generic HTTP/1.1\r\n"));
        EXPECT_NE(observed.request_.find(": caller-owned\r\n"), std::string::npos);
        EXPECT_NE(observed.request_.find(": caller-owned-key\r\n"), std::string::npos);
        EXPECT_EQ(observed.payload_, outgoing);
    }
    run_exchange("HTTP/1.1 426 Upgrade Required\r\nContent-Length: 6\r\nX-Rejected: yes\r\n\r\ndenied", [](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        auto result = unwrap_client(co_await client.executor().get("/rejected").set_header("Connection", "Upgrade").set_header("Upgrade", "chat/7").upgrade());
        EXPECT_TRUE(result.tunnel() == nullptr && result.response() != nullptr);
        if (auto* resp = result.response()) {
            EXPECT_EQ(resp->status().value(), 426U);
            EXPECT_EQ(resp->header("x-rejected"), std::optional<std::string_view>("yes"));
            EXPECT_EQ(response_text(unwrap_client(co_await resp->bytes())), "denied");
        }
    });
    for (const std::string_view fields : {"Upgrade: chat/7\r\n", "Connection: Upgrade\r\n", "Connection: Upgrade\r\nUpgrade: other/1\r\n", "Connection: close, Upgrade\r\nUpgrade: chat/7\r\n"}) {
        run_exchange("HTTP/1.1 101 Switching Protocols\r\n" + std::string(fields) + "\r\nnot-a-tunnel", [](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
            EXPECT_EQ(co_await client_error_code(client.executor().get("/invalid-switch").set_header("Connection", "Upgrade").set_header("Upgrade", "chat/7").upgrade()), ruvia::make_error_code(ruvia::http_client_errc::protocol_error));
        });
    }
}

TEST(Ruvia, http1_client_empty_accept_encoding_requests_identity) {
    const std::string representation(4096, 'r');
    std::vector<std::optional<std::string>> received_encodings;
    ruvia::test::run_on_loop([&](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        return [](asio::io_context& io_ref, ruvia::worker_ref loop_ref, ruvia::worker_ref worker_val, const std::string& rep, std::vector<std::optional<std::string>>& encs) -> ruvia::task<void> {
            ruvia::test::tcp_port_reservation port(io_ref);
            struct representation_state final {
                const std::string& body;
                std::vector<std::optional<std::string>>& encodings;
            } state{rep, encs};
            struct representation_controller final {
                static void routes(ruvia::routes& r) {
                    r.add("GET", "/representation", &representation_controller::inspect);
                }

            private:
                ruvia::task<ruvia::http_response> inspect(ruvia::buffered_context& c) {
                    auto& request = c.worker_state<representation_state>();
                    request.encodings.emplace_back(c.request().header("Accept-Encoding"));
                    co_return ruvia::response::text(request.body);
                }
            };
            ruvia::router routes(worker_val);
            routes.bind_worker_state(state).controller<representation_controller>();
            routes.freeze();
            ruvia::http_server server(loop_ref, {.request_stream_ = [&](ruvia::request_stream& s) {
                return routes.dispatch(s);
            }},
                {.compression_ = ruvia::compression_config{.min_bytes_ = 16}});
            server.append_listener({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = port.endpoint().port(), .dispatch_ = ruvia::http_dispatch::request_stream}});
            co_await server.start();
            std::exception_ptr failure;
            try {
                const auto origin = make_url(port.endpoint().port());
                co_await with_http_client(loop_ref, {.base_url_ = origin, .request_timeout_ = 3s, .versions_ = {.http2_ = false}}, [&](ruvia::http_client& client) -> ruvia::task<void> {
                    auto gz = unwrap_client(co_await client.executor().get("/representation").set_header("Accept-Encoding", "gzip").configure({.decode_content_ = false}).send());
                    EXPECT_EQ(gz.header("Content-Encoding"), "gzip");
                    const auto gz_body = unwrap_client(co_await gz.bytes());
                    const auto decoded = ruvia::decode_http_content(ruvia::http_content_coding::gzip, gz_body.text(), {.max_decoded_bytes_ = rep.size()});
                    EXPECT_TRUE(decoded && *decoded == rep);
                    auto id = unwrap_client(co_await client.executor().get("/representation").set_header("Accept-Encoding", "gzip").set_header("accept-encoding", "").configure({.decode_content_ = false}).send());
                    EXPECT_FALSE(id.header("Content-Encoding"));
                    EXPECT_EQ(response_text(unwrap_client(co_await id.bytes())), rep);
                });
            } catch (...) {
                failure = std::current_exception();
            }
            co_await server.shutdown();
            if (failure) {
                std::rethrow_exception(failure);
            }
        }(io, loop, worker, representation, received_encodings);
    });
    EXPECT_EQ(received_encodings, (std::vector<std::optional<std::string>>{"gzip", ""}));
}

TEST(Ruvia, http1_client_informational_callbacks_backpressure_failure_and_cancellation) {
    // 1. Backpressure on coalesced 103 + 102 + 200.
    run_exchange("HTTP/1.1 103 Early Hints\r\nX-Order: first\r\n\r\nHTTP/1.1 102 Processing\r\nX-Order: second\r\n\r\n" + http_ok("ok"), [](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::worker_signal entered(worker);
        ruvia::worker_signal release(worker);
        std::vector<unsigned> statuses;
        bool returned = false;
        std::exception_ptr failure;
        auto req = client.executor().get("/hints");
        req.configure({.informational_ = [&](ruvia::http_status_code status, const ruvia::http_header_block& headers, ruvia::stop_token stop) -> ruvia::task<void> {
            EXPECT_FALSE(stop.stop_requested());
            statuses.push_back(status.value());
            const auto expected = statuses.size() == 1 ? "first" : "second";
            entered.notify();
            co_await release.wait();
            if (!headers.empty()) {
                EXPECT_EQ(headers.front().value(), expected);
            }
        }});
        ruvia::task_group requests(worker);
        requests.spawn([](ruvia::http_client_request r, bool& ret, std::exception_ptr& err, ruvia::worker_signal& ent) -> ruvia::task<void> {
            try {
                auto resp = unwrap_client(co_await std::move(r).send());
                ret = true;
                EXPECT_EQ(resp.informational_responses().size(), 2U);
                EXPECT_EQ(response_text(unwrap_client(co_await resp.bytes())), "ok");
            } catch (...) {
                err = std::current_exception();
            }
            ent.notify();
        }(std::move(req), returned, failure, entered));
        for (std::size_t count = 1; count <= 2; ++count) {
            co_await entered.wait();
            if (failure || returned) {
                break;
            }
            EXPECT_TRUE(statuses.size() == count && !returned);
            release.notify();
        }
        co_await requests.join();
        if (failure) {
            std::rethrow_exception(failure);
        }
        EXPECT_EQ(statuses, (std::vector<unsigned>{103, 102}));
        EXPECT_TRUE(returned);
    });
    // 2. Throwing callback terminates exchange.
    run_exchange("HTTP/1.1 103 Early Hints\r\n\r\n" + http_ok(""), [](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        auto req = client.executor().get("/callback-failure");
        req.configure({.informational_ = [](ruvia::http_status_code, const ruvia::http_header_block&, ruvia::stop_token) -> ruvia::task<void> {
            throw std::runtime_error("informational callback failed");
            co_return;
        }});
        EXPECT_TRUE(co_await throws_on_await<std::runtime_error>(std::move(req).send()));
    });
    // 3. Deadline & explicit stop propagate to informational callback.
    for (const bool deadline : {false, true}) {
        run_exchange("HTTP/1.1 103 Early Hints\r\n\r\n" + http_ok(""), [deadline](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
            ruvia::stop_source stop;
            ruvia::worker_signal entered(worker);
            bool cb_entered = false;
            bool cb_stopped = false;
            bool completed = false;
            std::optional<std::error_code> code;
            auto req = client.executor().with_options({.timeout_ = deadline ? std::optional<ruvia::timeout_duration>(200ms) : std::nullopt, .stop_token_ = stop.token()}).get("/cancel-hints");
            req.configure({.informational_ = [&](ruvia::http_status_code, const ruvia::http_header_block&, ruvia::stop_token tok) -> ruvia::task<void> {
                cb_entered = true;
                entered.notify();
                cb_stopped = (co_await ruvia::sleep_for(worker, 2s, tok)) == ruvia::sleep_status::cancelled && tok.stop_requested();
            }});
            ruvia::task_group requests(worker);
            requests.spawn([](ruvia::http_client_request r, std::optional<std::error_code>& err_out, bool& done, ruvia::worker_signal& ent) -> ruvia::task<void> {
                err_out = co_await client_error_code(std::move(r).send());
                done = true;
                ent.notify();
            }(std::move(req), code, completed, entered));
            while (!cb_entered && !completed) {
                co_await entered.wait();
            }
            if (!deadline) {
                stop.request_stop();
            }
            co_await requests.join();
            EXPECT_TRUE(cb_entered && cb_stopped);
            EXPECT_EQ(code, deadline ? std::make_error_code(std::errc::timed_out) : std::make_error_code(std::errc::operation_canceled));
        });
    }
}

TEST(Ruvia, http1_client_response_failure_reaches_upload_waiting_for_continue) {
    const auto observed = run_exchange("HTTP/1.1 200 OK\r\nContent-Length: invalid\r\n\r\n", [](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        auto exchange = unwrap_client(co_await client.executor().post("/continue").upload({.content_length_ = 3, .expectation_ = ruvia::http_client_request_expectation::continue_, .continue_timeout_ = 10s}));
        const auto protocol_error = ruvia::make_error_code(ruvia::http_client_errc::protocol_error);
        auto finish = exchange.body().finish();
        EXPECT_EQ(co_await client_error_code(exchange.body().write("abc")), protocol_error);
        EXPECT_EQ(co_await client_error_code(exchange.response()), protocol_error);
        EXPECT_EQ(co_await client_error_code(std::move(finish)), protocol_error);
        EXPECT_EQ(co_await client_error_code(exchange.body().write("abc")), protocol_error);
    });
    EXPECT_TRUE(observed.payload_.empty());
}

TEST(Ruvia, http1_client_response_failure_survives_blocked_upload_retirement) {
    run_scripted(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        socket.set_option(asio::socket_base::receive_buffer_size(64 * 1024));
        std::string payload;
        (void)co_await read_http_head(socket, payload);
        if (payload.empty()) {
            co_await asio::async_read(socket, asio::dynamic_buffer(payload), asio::transfer_exactly(1), asio::use_awaitable);
        }
        // Leave the write blocked until the client closes its own socket.
        co_await write_bytes(socket, "HTTP/1.1 200 OK\r\nContent-Length: invalid\r\n\r\n");
        co_await origin.wait_for_release();
    },
        [](ruvia::http_client_config& cfg) {
        cfg.request_timeout_ = 5s;
        cfg.versions_ = {.http2_ = false};
    },
        [](ruvia::http_client& client, scripted_origin& origin) -> ruvia::task<void> {
        release_on_exit unblock{origin};
        constexpr std::size_t bytes = 16 * 1024 * 1024;
        auto exchange = unwrap_client(co_await client.executor().post("/blocked").upload({.content_length_ = bytes, .max_chunk_bytes_ = bytes}));
        const auto protocol_error = ruvia::make_error_code(ruvia::http_client_errc::protocol_error);
        auto finish = exchange.body().finish();
        EXPECT_EQ(co_await client_error_code(exchange.body().write(std::string(bytes, 'b'))), protocol_error);
        EXPECT_EQ(co_await client_error_code(exchange.response()), protocol_error);
        EXPECT_EQ(co_await client_error_code(std::move(finish)), protocol_error);
        EXPECT_EQ(co_await client_error_code(exchange.body().write("late")), protocol_error);
    });
}

TEST(Ruvia, http1_client_closing_informational_head_stops_upload_before_callback_returns) {
    for (const auto interim : {"HTTP/1.1 103 Early Hints\r\nConnection: close\r\n\r\n", "HTTP/1.0 103 Early Hints\r\nTransfer-Encoding: chunked\r\n\r\n"}) {
        run_exchange(interim + http_ok("unexpected"), [](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
            EXPECT_EQ(co_await client_error_code(client.executor().get("/hints").send()), ruvia::make_error_code(ruvia::http_client_errc::io_error));
        });
    }

    const auto observed = run_exchange("HTTP/1.1 100 Continue\r\nConnection: close\r\n\r\n", [](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::worker_signal write_stopped(worker);
        bool delivered = false;
        auto request = client.executor().post("/continue");
        request.configure({.informational_ = [&write_stopped, &delivered](ruvia::http_status_code status, const ruvia::http_header_block& fields, ruvia::stop_token stop) -> ruvia::task<void> {
            EXPECT_EQ(status.value(), 100U);
            co_await write_stopped.wait();
            EXPECT_FALSE(stop.stop_requested());
            EXPECT_EQ(fields.find("Connection"), "close");
            delivered = true;
        }});
        auto exchange = unwrap_client(co_await std::move(request).upload({.content_length_ = 3, .expectation_ = ruvia::http_client_request_expectation::continue_, .continue_timeout_ = 10s}));
        EXPECT_EQ(co_await client_error_code(exchange.body().write("abc")), std::make_error_code(std::errc::operation_canceled));
        write_stopped.notify();
        EXPECT_EQ(co_await client_error_code(exchange.response()), ruvia::make_error_code(ruvia::http_client_errc::io_error));
        EXPECT_TRUE(delivered);
    });
    EXPECT_NE(observed.request_.find("\r\nExpect: 100-continue\r\n"), std::string::npos);
    EXPECT_TRUE(observed.payload_.empty());
}

TEST(Ruvia, http1_client_buffered_upload_receives_hints_before_blocked_write_completes) {
    enum class outcome : std::uint8_t { complete,
        cancel,
        early_final };
    constexpr std::size_t content_bytes = 16 * 1024 * 1024;
    for (const auto expected : {outcome::complete, outcome::cancel, outcome::early_final}) {
        std::size_t received_body = 0;
        bool saw_callback = false;
        std::optional<std::error_code> error_code;
        run_scripted(
            [&, expected](scripted_origin& origin) -> asio::awaitable<void> {
            auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watched = origin.watch_scoped(socket.lowest_layer());
            // Keep >= 1 loopback MSS (64 KiB) so Linux does not clamp rcv_wnd into zero-window dribble when later raised.
            socket.set_option(asio::socket_base::receive_buffer_size(64 * 1024));
            std::string buf;
            EXPECT_TRUE((co_await read_http_head(socket, buf)).starts_with("POST /buffered HTTP/1.1\r\n"));
            received_body = buf.size();
            co_await write_bytes(socket, "HTTP/1.1 103 Early Hints\r\nX-Phase: blocked-write\r\n\r\n");
            co_await origin.wait_for_release();
            if (expected == outcome::cancel) {
                co_return;
            }
            if (expected == outcome::early_final) {
                co_await write_bytes(socket, "HTTP/1.1 413 Content Too Large\r\nContent-Length: 0\r\n\r\n");
                co_return;
            }
            socket.set_option(asio::socket_base::receive_buffer_size(1024 * 1024));
            std::array<char, 65536> bytes{};
            while (received_body < content_bytes) {
                const auto n = co_await socket.async_read_some(asio::buffer(bytes.data(), (std::min)(bytes.size(), content_bytes - received_body)), asio::use_awaitable);
                EXPECT_TRUE(std::all_of(bytes.begin(), bytes.begin() + n, [](char v) {
                    return v == 'b';
                }));
                received_body += n;
            }
            co_await write_bytes(socket, http_ok("ok"));
        },
            [](ruvia::http_client_config& cfg) {
            cfg.request_timeout_ = 5s;
            cfg.versions_ = {.http2_ = false};
        },
            [&, expected](ruvia::http_client& client, scripted_origin& origin, const ruvia::worker_ref& worker) -> ruvia::task<void> {
            release_on_exit unblock{origin};
            ruvia::stop_source stop;
            ruvia::worker_signal cb_entered(worker);
            ruvia::worker_signal cb_release(worker);
            bool completed = false;
            ruvia::task_group requests(worker);
            const auto origin_ref = client.executor().with_options({.stop_token_ = stop.token()});
            auto req = origin_ref.post("/buffered");
            {
                std::string content(content_bytes, 'b');
                req.body(content);
            }
            req.configure({.informational_ = [&](ruvia::http_status_code status, const ruvia::http_header_block&, ruvia::stop_token tok) -> ruvia::task<void> {
                EXPECT_TRUE(status.value() == 103U && received_body < content_bytes && origin_ref.stats().plaintext_bytes_sent_ < content_bytes);
                saw_callback = true;
                cb_entered.notify();
                co_await cb_release.wait();
                if (expected == outcome::cancel) {
                    EXPECT_TRUE(tok.stop_requested());
                }
                origin.release();
            }});
            requests.spawn([](ruvia::http_client_request r, outcome exp, std::optional<std::error_code>& err_out, bool& done, ruvia::worker_signal& ent) -> ruvia::task<void> {
                auto res = co_await std::move(r).send();
                if (!res) {
                    err_out = res.error().code();
                } else {
                    EXPECT_TRUE(exp != outcome::cancel && res->status().value() == (exp == outcome::early_final ? 413U : 200U));
                    EXPECT_EQ(response_text(unwrap_client(co_await res->bytes())), exp == outcome::early_final ? "" : "ok");
                }
                done = true;
                ent.notify();
            }(std::move(req), expected, error_code, completed, cb_entered));
            while (!saw_callback && !completed) {
                co_await cb_entered.wait();
            }
            if (expected == outcome::cancel) {
                stop.request_stop();
            }
            cb_release.notify();
            co_await requests.join();
        });
        EXPECT_TRUE(saw_callback);
        EXPECT_EQ(error_code, expected == outcome::cancel ? std::optional(std::make_error_code(std::errc::operation_canceled)) : std::nullopt);
        EXPECT_EQ(received_body == content_bytes, expected == outcome::complete);
    }
}

TEST(Ruvia, http1_client_borrowed_small_chunk_pauses_read_inactivity_until_next_read) {
    run_scripted(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        (void)co_await read_http_head(socket);
        co_await write_bytes(socket, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\na");
        co_await origin.wait_for_release();
        co_await write_bytes(socket, "b");
    },
        [](ruvia::http_client_config& cfg) {
        cfg.read_timeout_ = 50ms;
        cfg.versions_ = {.http2_ = false};
    },
        [](ruvia::http_client& client, scripted_origin& origin, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        release_on_exit unblock{origin};
        auto response = unwrap_client(co_await client.executor().get("/slow-consumer").send());
        const auto first = unwrap_client(co_await response.body().read_text());
        EXPECT_EQ(first, std::optional<std::string_view>("a"));
        (void)co_await ruvia::sleep_for(worker, 200ms);
        EXPECT_EQ(first, std::optional<std::string_view>("a"));
        origin.release();
        EXPECT_EQ(unwrap_client(co_await response.body().read_text()), std::optional<std::string_view>("b"));
        EXPECT_FALSE(unwrap_client(co_await response.body().read_text()).has_value());
    });
}

TEST(Ruvia, http1_client_request_framing_reuses_one_connection_at_exact_boundaries) {
    exercise_request_framing(nullptr);
    ruvia::test::tls_identity identity("localhost", "IP:127.0.0.1", true);
    exercise_request_framing(&identity);
}

TEST(Ruvia, http1_client_streaming_continue_preserves_final_trailers_and_reuses_connection) {
    run_scripted(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        const auto authority = "127.0.0.1:" + std::to_string(origin.port());
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        std::string buf;
        const auto head = co_await read_http_head(socket, buf);
        EXPECT_TRUE(head.starts_with("POST /continue HTTP/1.1\r\n"));
        EXPECT_NE(head.find("\r\nContent-Length: 6\r\n"), std::string::npos);
        EXPECT_NE(head.find("\r\nExpect: 100-continue\r\n"), std::string::npos);
        co_await write_bytes(socket, "HTTP/1.1 103 Early Hints\r\nLink: </upload.css>; rel=preload\r\n\r\nHTTP/1.1 102 Processing\r\n\r\n");
        co_await origin.wait_for_release();
        EXPECT_TRUE(buf.empty() && socket.available() == 0U);
        co_await write_bytes(socket, "HTTP/1.1 100 Continue\r\n\r\n");
        if (buf.size() < 6) {
            co_await asio::async_read(socket, asio::dynamic_buffer(buf), asio::transfer_exactly(6 - buf.size()), asio::use_awaitable);
        }
        EXPECT_EQ(buf, "abcdef");
        co_await write_bytes(socket, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nTrailer: X-Receipt\r\n\r\n2\r\nre\r\n3\r\nady\r\n0\r\nX-Receipt: accepted\r\n\r\n");
        buf.clear();
        EXPECT_EQ(co_await read_http_head(socket, buf), "GET /next HTTP/1.1\r\nHost: " + authority + "\r\n\r\n");
        co_await write_bytes(socket, "HTTP/1.1 204 No Content\r\n\r\n");
    },
        [](ruvia::http_client_config& cfg) {
        cfg.connection_limits_.max_open_ = 1;
        cfg.versions_ = {.http2_ = false};
        cfg.user_agent_ = "";
    },
        [](ruvia::http_client& client, scripted_origin& origin) -> ruvia::task<void> {
        release_on_exit unblock{origin};
        const auto origin_ref = client.executor();
        std::vector<std::uint16_t> delivered;
        auto req = origin_ref.post("/continue");
        req.configure({.informational_ = [&](ruvia::http_status_code status, const ruvia::http_header_block& fields, ruvia::stop_token) -> ruvia::task<void> {
            delivered.push_back(status.value());
            if (status == ruvia::http_status::early_hints && !fields.empty()) {
                EXPECT_EQ(fields.front().value(), "</upload.css>; rel=preload");
            }
            if (status.value() == 102) {
                origin.release();
            }
            co_return;
        }});
        auto ex = unwrap_client(co_await std::move(req).upload({.content_length_ = ruvia::http_content_length(6), .expectation_ = ruvia::http_client_request_expectation::continue_, .continue_timeout_ = 10s}));
        check_client(co_await ex.body().write("abc"));
        check_client(co_await ex.body().write("def"));
        check_client(co_await ex.body().finish());
        auto response = unwrap_client(co_await ex.response());
        EXPECT_EQ(response.framing(), ruvia::http_client_response_framing::chunked);
        EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), "ready");
        EXPECT_FALSE(response.header("X-Receipt").has_value());
        EXPECT_EQ(response.trailer("X-Receipt"), "accepted");
        std::vector<std::uint16_t> retained;
        for (const auto& item : response.informational_responses()) {
            retained.push_back(item.status().value());
        }
        EXPECT_EQ(delivered, (std::vector<std::uint16_t>{103, 102, 100}));
        EXPECT_EQ(retained, delivered);
        const auto next = unwrap_client(co_await origin_ref.get("/next").send());
        EXPECT_TRUE(next.status().value() == 204U && next.informational_responses().empty() && next.trailers().empty());
        EXPECT_TRUE(next.connection_info().reused_ && next.connection_info().id_ == response.connection_info().id_);
    });
}

}  // namespace http_client_request_controls_test
