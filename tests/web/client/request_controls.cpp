#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <exception>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>

#include <asio.hpp>

#include "http_server_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/context.h"
#include "ruvia/event_loop.h"
#include "ruvia/http_client.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_server.h"
#include "ruvia/router.h"
#include "ruvia/task_scope.h"
#ifdef RUVIA_ENABLE_HTTP2
#include "ruvia/http2_connection.h"
#include "ruvia/http2_hpack.h"
#endif

#include <algorithm>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <vector>

#include <asio/buffer.hpp>
#include <asio/co_spawn.hpp>
#include <asio/error.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read_until.hpp>
#include <asio/redirect_error.hpp>
#include <asio/socket_base.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>

#include "ruvia/stop_token.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"
#include "worker_task_fixture.h"

namespace http_client_request_controls_test {

class peer final {
public:
    peer(asio::io_context& io, const ruvia::worker_ref& worker, bool http2, bool silent) :
        acceptor_(io, {asio::ip::make_address("127.0.0.1"), 0}),
        socket_(io),
        gate_(io),
        done_(worker),
        http2_(http2),
        silent_(silent) {
        gate_.expires_at(std::chrono::steady_clock::time_point::max());
        encoded_ = *ruvia::encode_http_content(ruvia::http_content_coding::gzip, "streamed representation", {.max_encoded_bytes_ = 1024});
    }
    std::string url() const {
        return "http://127.0.0.1:" + std::to_string(acceptor_.local_endpoint().port());
    }
    void start() {
        asio::co_spawn(acceptor_.get_executor(), run(), [this](std::exception_ptr failure) {
            if (!stopping_) {
                failure_ = failure;
            }
            finished_ = true;
            done_.notify();
        });
    }
    void release() {
        gate_.cancel();
    }
    void stop() {
        stopping_ = true;
        std::error_code ignored;
        gate_.cancel();
        socket_.close(ignored);
        acceptor_.close(ignored);
    }
    ruvia::task<void> join() {
        while (!finished_) {
            co_await done_.wait();
        }
        if (failure_) {
            std::rethrow_exception(failure_);
        }
    }
    std::string encoded_{};
    std::string received_{};
    bool final_sent_{};
    bool tail_sent_{};

private:
    asio::awaitable<void> wait_gate() {
        std::error_code ignored;
        co_await gate_.async_wait(asio::redirect_error(asio::use_awaitable, ignored));
    }
    asio::awaitable<void> run() {
        co_await acceptor_.async_accept(socket_, asio::use_awaitable);
        if (http2_) {
#ifdef RUVIA_ENABLE_HTTP2
            co_await run_http2();
#else
            throw std::logic_error("HTTP/2 fixture unavailable");
#endif
        } else {
            co_await asio::async_read_until(socket_, asio::dynamic_buffer(received_), "\r\n\r\n", asio::use_awaitable);
            if (!silent_) {
                const std::string response =
                    "HTTP/1.1 103 Early Hints\r\nLink: </style.css>; rel=preload\r\n\r\n"
                    "HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\nContent-Length: " +
                    std::to_string(encoded_.size()) + "\r\n\r\n";
                co_await asio::async_write(socket_, asio::buffer(response), asio::use_awaitable);
                co_await asio::async_write(socket_, asio::buffer(encoded_.data(), 1), asio::use_awaitable);
                final_sent_ = true;
                co_await wait_gate();
                if (stopping_) {
                    co_return;
                }
                co_await asio::async_write(socket_, asio::buffer(encoded_.data() + 1, encoded_.size() - 1), asio::use_awaitable);
                tail_sent_ = true;
            }
        }
        std::array<char, 4096> input;
        std::error_code error;
        while (!error) {
            co_await socket_.async_read_some(asio::buffer(input), asio::redirect_error(asio::use_awaitable, error));
        }
    }
#ifdef RUVIA_ENABLE_HTTP2
    asio::awaitable<void> run_http2() {
        std::array<char, ruvia::http2_client_preface.size()> preface;
        co_await asio::async_read(socket_, asio::buffer(preface), asio::use_awaitable);
        EXPECT_EQ(std::string_view(preface.data(), preface.size()), ruvia::http2_client_preface);
        std::string wire;
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, {});
        co_await asio::async_write(socket_, asio::buffer(wire), asio::use_awaitable);
        std::uint32_t stream = 0;
        while (stream == 0) {
            std::array<char, ruvia::http2_frame_header_bytes> bytes;
            co_await asio::async_read(socket_, asio::buffer(bytes), asio::use_awaitable);
            const auto header = ruvia::parse_http2_frame_header(std::as_bytes(std::span(bytes)));
            if (!header) {
                throw std::runtime_error("invalid HTTP/2 request frame");
            }
            std::string payload(header->length_, '\0');
            if (!payload.empty()) {
                co_await asio::async_read(socket_, asio::buffer(payload), asio::use_awaitable);
            }
            if (header->type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::headers)) {
                stream = header->stream_id_;
                ruvia::hpack_decoder decoder;
                EXPECT_EQ(decoder
                              .decode(payload, [this](std::string_view name, std::string_view value) {
                    received_.append(name).append(": ").append(value).append("\n");
                    return true;
                }),
                    ruvia::hpack_decode_status::accepted);
            }
        }
        if (silent_) {
            co_return;
        }
        wire.clear();
        std::string fields;
        ruvia::hpack_encoder::encode_header(fields, ":status", "103");
        ruvia::hpack_encoder::encode_header(fields, "link", "</style.css>; rel=preload");
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 4, stream, fields);
        fields.clear();
        ruvia::hpack_encoder::encode_header(fields, ":status", "200");
        ruvia::hpack_encoder::encode_header(fields, "content-encoding", "gzip");
        ruvia::hpack_encoder::encode_header(fields, "content-length", std::to_string(encoded_.size()));
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 4, stream, fields);
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::data, 0, stream, std::string_view(encoded_).substr(0, 1));
        co_await asio::async_write(socket_, asio::buffer(wire), asio::use_awaitable);
        final_sent_ = true;
        co_await wait_gate();
        if (stopping_) {
            co_return;
        }
        wire.clear();
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::data, 1, stream, std::string_view(encoded_).substr(1));
        co_await asio::async_write(socket_, asio::buffer(wire), asio::use_awaitable);
        tail_sent_ = true;
    }
#endif
    asio::ip::tcp::acceptor acceptor_;
    asio::ip::tcp::socket socket_;
    asio::steady_timer gate_;
    ruvia::worker_signal done_;
    std::exception_ptr failure_;
    bool http2_;
    bool silent_;
    bool stopping_{};
    bool finished_{};
};

void raw_stream(bool http2, bool configured_raw) {
    auto& io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const auto loop_for_worker = attachment.loop();
    const auto worker = loop_for_worker.worker();
    peer upstream(io, worker, http2, false);
    const auto url = upstream.url();
    upstream.start();
    std::exception_ptr failure;
    auto run = [&]() -> ruvia::task<void> {
        ruvia::http_client client(attachment.loop(), {.base_url_ = url, .decode_content_ = !configured_raw, .read_timeout_ = std::nullopt, .request_timeout_ = std::chrono::seconds(3), .versions_ = http2 ? ruvia::http_client_versions{.http1_ = false} : ruvia::http_client_versions{.http2_ = false}});
        try {
            bool informed = false;
            auto request = client.ref().get("/raw");
            request.header("Content-Type", "unparsed forwarded value").configure({.decode_content_ = configured_raw ? std::optional<bool>{} : std::optional<bool>{false}, .field_source_ = ruvia::http_request_field_source::forwarded, .informational_ = [&](ruvia::http_status_code status, std::span<const ruvia::http_header> fields, ruvia::stop_token stop) -> ruvia::task<void> {
                EXPECT_EQ(status.value(), 103U);
                EXPECT_EQ(fields.front().value(), "</style.css>; rel=preload");
                EXPECT_EQ(co_await ruvia::sleep_for(worker, std::chrono::milliseconds(20), stop), ruvia::sleep_status::elapsed);
                informed = true;
            }});
            auto response = co_await std::move(request).send();
            EXPECT_TRUE(informed);
            EXPECT_EQ(response.framing(), http2 ? ruvia::http_client_response_framing::stream : ruvia::http_client_response_framing::fixed_length);
            EXPECT_EQ(response.content_length(), upstream.encoded_.size());
            EXPECT_EQ(response.header("content-encoding"), "gzip");
            EXPECT_TRUE(response.header("content-length").has_value());
            const auto first = co_await response.body().read();
            EXPECT_TRUE(first.has_value());
            EXPECT_FALSE(upstream.tail_sent_);
            std::string bytes;
            if (first) {
                bytes.append(reinterpret_cast<const char*>(first->data()), first->size());
            }
            EXPECT_EQ(bytes, std::string_view(upstream.encoded_).substr(0, 1));
            (void)co_await ruvia::sleep_for(worker, std::chrono::milliseconds(20));
            upstream.release();
            auto rest = co_await response.collect_body();
            bytes.append(rest.text());
            EXPECT_EQ(bytes, upstream.encoded_);
            EXPECT_NE(upstream.received_.find("unparsed forwarded value"), std::string::npos);
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        upstream.stop();
        co_await upstream.join();
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

void read_timeout(bool http2, bool total_only, bool try_relax = false) {
    auto& io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const auto loop_for_worker = attachment.loop();
    const auto worker = loop_for_worker.worker();
    peer upstream(io, worker, http2, true);
    const auto url = upstream.url();
    upstream.start();
    std::exception_ptr failure;
    asio::steady_timer peer_lifetime(io);
    auto run = [&]() -> ruvia::task<void> {
        ruvia::http_client client(attachment.loop(), {.base_url_ = url, .read_timeout_ = total_only ? std::nullopt : std::optional<ruvia::timeout_duration>(try_relax ? std::chrono::milliseconds(30) : std::chrono::milliseconds(2000)), .request_timeout_ = total_only ? std::chrono::milliseconds(30) : std::chrono::milliseconds(2000), .versions_ = http2 ? ruvia::http_client_versions{.http1_ = false} : ruvia::http_client_versions{.http2_ = false}});
        std::optional<ruvia::http_client_error> observed_error;
        try {
            // A relaxed limit would survive until peer closure and report an
            // I/O failure instead of the configured timeout.
            if (try_relax) {
                peer_lifetime.expires_after(std::chrono::milliseconds(300));
                peer_lifetime.async_wait([&](const std::error_code& error) {
                    if (!error) {
                        upstream.stop();
                    }
                });
            }
            auto request = client.ref().with_options({.timeout_ = std::chrono::seconds(5)}).get("/silent");
            if (try_relax) {
                EXPECT_THROW(request.configure({.timeouts_ = {.read_ = std::chrono::milliseconds(0)}}), std::invalid_argument);
            }
            request.configure({.timeouts_ = {.read_ = total_only ? std::nullopt : std::optional<ruvia::timeout_duration>(try_relax ? std::chrono::milliseconds(5000) : std::chrono::milliseconds(20))}});
            bool timed_out = false;
            try {
                (void)co_await std::move(request).send();
            } catch (const ruvia::http_client_error& error) {
                timed_out = error.code() == std::make_error_code(std::errc::timed_out);
                observed_error.emplace(error);
            }
            EXPECT_TRUE(timed_out);
            EXPECT_TRUE(observed_error.has_value());
            if (observed_error) {
                EXPECT_TRUE(observed_error->request_written());
            }
        } catch (...) {
            failure = std::current_exception();
        }
        peer_lifetime.cancel();
        co_await client.shutdown();
        EXPECT_TRUE(observed_error.has_value());
        if (observed_error) {
            const auto* connection = observed_error->connection_info();
            EXPECT_NE(connection, nullptr);
            if (connection != nullptr) {
                EXPECT_NE(connection->id_, 0u);
                EXPECT_EQ(connection->remote_.address().to_string(), "127.0.0.1");
                EXPECT_NE(connection->remote_.port(), 0u);
                EXPECT_FALSE(connection->reused_);
            }
        }
        upstream.stop();
        co_await upstream.join();
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

}  // namespace http_client_request_controls_test

TEST(Ruvia, http_client_http1_raw_stream_forwarded_fields_and_request_timeouts) {
    for (const bool configured_raw : {false, true}) {
        http_client_request_controls_test::raw_stream(false, configured_raw);
    }
    for (const bool total_only : {false, true}) {
        http_client_request_controls_test::read_timeout(false, total_only);
    }
}

TEST(Ruvia, http_client_http1_operation_and_phase_limits_cannot_relax_origin_limits) {
    http_client_request_controls_test::read_timeout(false, false, true);
    http_client_request_controls_test::read_timeout(false, true, true);
}
#ifdef RUVIA_ENABLE_HTTP2
TEST(Ruvia, http_client_http2_raw_stream_forwarded_fields_and_request_timeouts) {
    for (const bool configured_raw : {false, true}) {
        http_client_request_controls_test::raw_stream(true, configured_raw);
    }
    for (const bool total_only : {false, true}) {
        http_client_request_controls_test::read_timeout(true, total_only);
    }
}

TEST(Ruvia, http_client_http2_operation_and_phase_limits_cannot_relax_origin_limits) {
    http_client_request_controls_test::read_timeout(true, false, true);
    http_client_request_controls_test::read_timeout(true, true, true);
}

namespace http_client_request_controls_test {

struct informational_callback_error final : std::runtime_error {
    using std::runtime_error::runtime_error;
};

void informational_backpressure(bool fail_callback) {
    auto& io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const auto loop_for_worker = attachment.loop();
    const auto worker = loop_for_worker.worker();
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
    asio::ip::tcp::socket socket(io);
    ruvia::worker_signal peer_done(worker);
    bool finished = false;
    std::exception_ptr peer_failure;
    const std::string hint(512, 'h');
    const auto serve = [&]() -> asio::awaitable<void> {
        co_await acceptor.async_accept(socket, asio::use_awaitable);
        std::array<char, ruvia::http2_client_preface.size()> preface;
        co_await asio::async_read(socket, asio::buffer(preface), asio::use_awaitable);
        std::string wire;
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, {});
        co_await asio::async_write(socket, asio::buffer(wire), asio::use_awaitable);
        unsigned requests = 0;
        while (requests != 2) {
            std::array<char, ruvia::http2_frame_header_bytes> bytes;
            co_await asio::async_read(socket, asio::buffer(bytes), asio::use_awaitable);
            const auto header = ruvia::parse_http2_frame_header(std::as_bytes(std::span(bytes)));
            if (!header) {
                throw std::runtime_error("invalid multiplexed frame");
            }
            std::string payload(header->length_, '\0');
            if (!payload.empty()) {
                co_await asio::async_read(socket, asio::buffer(payload), asio::use_awaitable);
            }
            if (header->type_ != static_cast<std::uint8_t>(ruvia::http2_frame_type::headers)) {
                continue;
            }
            wire.clear();
            std::string fields;
            if (++requests == 1) {
                ruvia::hpack_encoder::encode_header(fields, ":status", "103");
                ruvia::hpack_encoder::encode_header(fields, "x-hint", hint);
                ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 4, header->stream_id_, fields);
                fields.clear();
            }
            ruvia::hpack_encoder::encode_header(fields, ":status", "200");
            ruvia::hpack_encoder::encode_header(fields, "content-length", "0");
            ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 5, header->stream_id_, fields);
            co_await asio::async_write(socket, asio::buffer(wire), asio::use_awaitable);
        }
        std::array<char, 4096> bytes;
        std::error_code error;
        while (!error) {
            co_await socket.async_read_some(asio::buffer(bytes), asio::redirect_error(asio::use_awaitable, error));
        }
    };
    asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
        peer_failure = failure;
        finished = true;
        peer_done.notify();
    });
    std::exception_ptr failure;
    const auto run = [&]() -> ruvia::task<void> {
        const auto url = "http://127.0.0.1:" + std::to_string(acceptor.local_endpoint().port());
        ruvia::http_client client(attachment.loop(), {.base_url_ = url, .request_timeout_ = std::chrono::seconds(3), .versions_ = ruvia::http_client_versions{.http1_ = false}});
        ruvia::task_scope operations(worker);
        ruvia::worker_signal entered(worker);
        ruvia::stop_source release;
        bool callback_entered = false;
        bool first_returned = false;
        bool callback_failed = false;
        const auto first = [&]() -> ruvia::task<void> {
            try {
                auto request = client.ref().get("/first");
                request.configure({.informational_ = [&](ruvia::http_status_code status, std::span<const ruvia::http_header> fields, ruvia::stop_token stop) -> ruvia::task<void> {
                    callback_entered = true;
                    entered.notify();
                    ruvia::stop_group cancellation{stop, release.token()};
                    (void)co_await ruvia::sleep_for(worker, std::chrono::hours(1), cancellation.token());
                    EXPECT_EQ(status, ruvia::http_status::early_hints);
                    EXPECT_EQ(ruvia::find_unique_http_header(fields, "x-hint").value_, hint);
                    if (fail_callback) {
                        throw informational_callback_error("informational callback failed");
                    }
                }});
                auto response = co_await std::move(request).send();
                EXPECT_TRUE(response.ok());
                first_returned = true;
            } catch (const informational_callback_error&) {
                callback_failed = true;
            } catch (...) {
                failure = std::current_exception();
                entered.notify();
            }
        };
        operations.spawn(first());
        try {
            while (!callback_entered && !failure) {
                co_await entered.wait();
            }
            if (!failure) {
                auto second = co_await client.ref().get("/second").send();
                EXPECT_TRUE(second.ok());
                EXPECT_FALSE(first_returned);
            }
        } catch (...) {
            failure = std::current_exception();
        }
        release.request_stop();
        co_await operations.join();
        EXPECT_EQ(callback_failed, fail_callback);
        EXPECT_EQ(first_returned, !fail_callback);
        co_await client.shutdown();
        std::error_code ignored;
        socket.close(ignored);
        acceptor.close(ignored);
        while (!finished) {
            co_await peer_done.wait();
        }
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    if (failure) {
        std::rethrow_exception(failure);
    }
    if (peer_failure) {
        std::rethrow_exception(peer_failure);
    }
}

}  // namespace http_client_request_controls_test

TEST(Ruvia, http_client_http2_informational_backpressure_does_not_block_other_streams) {
    http_client_request_controls_test::informational_backpressure(false);
}

TEST(Ruvia, http_client_http2_informational_failure_after_final_head_rejects_delivery) {
    http_client_request_controls_test::informational_backpressure(true);
}
#endif

TEST(Ruvia, http_client_ipv6_dial_target_preserves_logical_authority) {
    auto& io = ruvia::test::new_test_io_context();
    asio::ip::tcp::acceptor acceptor(io);
    std::error_code ipv6_error;
    acceptor.open(asio::ip::tcp::v6(), ipv6_error);
    if (!ipv6_error) {
        acceptor.bind({asio::ip::address_v6::loopback(), 0}, ipv6_error);
    }
    if (ipv6_error) {
        GTEST_SKIP() << "IPv6 loopback unavailable: " << ipv6_error.message();
    }
    acceptor.listen();
    const auto port = acceptor.local_endpoint().port();
    const auto authority = std::string("[2001:db8::1]:") + std::to_string(port);
    const auto logical_url = "http://" + authority;
    auto attachment = ruvia::event_loop_attachment(io);
    const auto loop_for_worker = attachment.loop();
    const auto worker = loop_for_worker.worker();
    ruvia::task_scope peers(worker);
    std::exception_ptr failure;
    std::string received;
    const auto peer = [&]() -> ruvia::task<void> {
        asio::ip::tcp::socket socket(io);
        const auto accepted = co_await ruvia::async_asio<void>([&](auto completion) {
            acceptor.async_accept(socket, std::move(completion));
        });
        if (accepted.code()) {
            throw std::system_error(accepted.code());
        }
        const auto read = co_await ruvia::async_asio<std::size_t>([&](auto completion) {
            asio::async_read_until(socket, asio::dynamic_buffer(received), "\r\n\r\n", std::move(completion));
        });
        if (read.code()) {
            throw std::system_error(read.code());
        }
        constexpr std::string_view reply = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n";
        const auto written = co_await ruvia::async_asio<std::size_t>([&](auto completion) {
            asio::async_write(socket, asio::buffer(reply), std::move(completion));
        });
        if (written.code()) {
            throw std::system_error(written.code());
        }
    };
    const auto run = [&]() -> ruvia::task<void> {
        peers.spawn(peer());
        ruvia::http_client client(attachment.loop(), {.base_url_ = logical_url, .dial_host_ = "::1", .versions_ = ruvia::http_client_versions{.http2_ = false}});
        try {
            auto response = co_await client.ref().get("/").send();
            EXPECT_EQ(response.status().value(), 200);
            EXPECT_NE(received.find(authority), std::string::npos);
            EXPECT_EQ(response.connection_info().remote_.address().to_string(), "::1");
            EXPECT_EQ(response.connection_info().remote_.port(), port);
            EXPECT_EQ(response.content_length(), 0u);
            const auto addresses = client.ref().dns_snapshot();
            EXPECT_EQ(addresses.size(), 1u);
            if (!addresses.empty()) {
                EXPECT_EQ(addresses.front().ip_.to_string(), "::1");
                EXPECT_EQ(addresses.front().port_.value(), port);
            }
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        std::error_code ignored;
        acceptor.close(ignored);
        co_await peers.join();
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

TEST(Ruvia, http_client_metadata_values_preserve_strong_ip_identity) {
    const auto parsed_address = ruvia::ip_address::try_parse("2001:db8:1234:5678:90ab:cdef:1234:5678");
    ASSERT_TRUE(parsed_address.has_value());
    std::optional<ruvia::http_client_error> saved_error;
    {
        ruvia::http_client_connection_info source;
        source.id_ = 17;
        source.remote_ = ruvia::ip_endpoint(*parsed_address, 443);
        auto copied = source;
        ruvia::http_client_connection_info assigned;
        assigned = source;
        assigned = std::move(copied);
        EXPECT_EQ(assigned.remote_.address(), *parsed_address);

        ruvia::http_client_endpoint_address endpoint(*parsed_address, 443);
        auto copied_endpoint = endpoint;
        ruvia::http_client_endpoint_address assigned_endpoint;
        assigned_endpoint = endpoint;
        assigned_endpoint = std::move(copied_endpoint);
        EXPECT_EQ(assigned_endpoint.ip_, *parsed_address);

        const ruvia::http_client_error error(std::make_error_code(std::errc::timed_out), "observed timeout", std::nullopt, &source);
        saved_error.emplace(error);
    }
    const auto* connection = saved_error->connection_info();
    EXPECT_NE(connection, nullptr);
    if (connection != nullptr) {
        EXPECT_EQ(connection->id_, 17u);
        EXPECT_EQ(connection->remote_.address(), *parsed_address);
    }
}

TEST(Ruvia, http_client_dial_and_dns_ports_reject_invalid_original_integer_domain) {
    for (const int invalid : {-1, 65536}) {
        EXPECT_THROW((void)ruvia::http_client_endpoint_address("127.0.0.1", invalid), std::invalid_argument);
        ruvia::http_client_endpoint_address endpoint("127.0.0.1", 443);
        EXPECT_THROW(endpoint.port_ = invalid, std::invalid_argument);
        ruvia::http_client_config config{.base_url_ = "http://127.0.0.1:8001"};
        EXPECT_THROW(config.dial_port_ = invalid, std::invalid_argument);
        EXPECT_THROW(((void)ruvia::http_client_config{.base_url_ = "http://127.0.0.1:8001", .dial_port_ = invalid}), std::invalid_argument);
    }
    auto& io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const auto reject_zero_dial = [&]() {
        ruvia::http_client client(attachment.loop(), {.base_url_ = "http://127.0.0.1:8001", .dial_port_ = 0});
    };
    EXPECT_THROW(reject_zero_dial(), std::invalid_argument);
    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_client client(attachment.loop(), {.base_url_ = "http://127.0.0.1:8001"});
        const std::array addresses{ruvia::http_client_endpoint_address("127.0.0.1", 0)};
        EXPECT_THROW(client.ref().update_dns(addresses), std::invalid_argument);
        co_await client.shutdown();
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

TEST(Ruvia, http_client_builders_enforce_consumed_state_websocket_options_and_digest_redirect_strip) {
    auto& io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
    const auto url = "http://127.0.0.1:" + std::to_string(acceptor.local_endpoint().port());

    std::string second_hop_request;
    const auto serve_redirect = [&]() -> ruvia::task<void> {
        asio::ip::tcp::socket socket(io);
        const auto accepted = co_await ruvia::async_asio([&](auto handler) {
            acceptor.async_accept(socket, std::move(handler));
        });
        if (accepted.code()) {
            co_return;
        }
        std::string first_hop;
        (void)co_await ruvia::async_asio<std::size_t>([&](auto handler) {
            asio::async_read_until(socket, asio::dynamic_buffer(first_hop), "\r\n\r\n", std::move(handler));
        });
        // Drain the 4-byte body ("body") if not yet in first_hop.
        const auto header_end = first_hop.find("\r\n\r\n");
        const std::size_t body_have = header_end == std::string::npos ? 0 : first_hop.size() - (header_end + 4);
        if (body_have < 4) {
            std::array<char, 4> rest{};
            (void)co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                asio::async_read(socket, asio::buffer(rest.data(), 4 - body_have), std::move(handler));
            });
        }
        constexpr std::string_view redirect_reply = "HTTP/1.1 303 See Other\r\nLocation: /landed\r\nContent-Length: 0\r\n\r\n";
        (void)co_await ruvia::async_asio<std::size_t>([&](auto handler) {
            asio::async_write(socket, asio::buffer(redirect_reply), std::move(handler));
        });
        (void)co_await ruvia::async_asio<std::size_t>([&](auto handler) {
            asio::async_read_until(socket, asio::dynamic_buffer(second_hop_request), "\r\n\r\n", std::move(handler));
        });
        constexpr std::string_view final_reply = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
        (void)co_await ruvia::async_asio<std::size_t>([&](auto handler) {
            asio::async_write(socket, asio::buffer(final_reply), std::move(handler));
        });
    };

    const auto run = [&]() -> ruvia::task<void> {
        const auto loop_for_worker = attachment.loop();
        const auto worker = loop_for_worker.worker();
        ruvia::task_scope peers(worker);
        peers.spawn(serve_redirect());

        ruvia::http_client client(attachment.loop(), {.base_url_ = url});
        auto builder = client.ref().post("/submit");
        builder.header("Content-Type", "text/plain").header("Digest", "SHA-256=abc=").header("Repr-Digest", "sha-256=:abc=:").header("X-Trace", "keep-me").body("body");
        auto pending = std::move(builder).send();
        auto response = co_await std::move(pending);
        EXPECT_EQ(response.status(), ruvia::http_status::ok);
        const auto body = co_await response.collect_body();
        EXPECT_EQ(body.text(), "ok");

        EXPECT_THROW(client.ref().websocket("/ws").configure({.dial_port_ = 0}), std::invalid_argument);
        EXPECT_THROW(client.ref().websocket("/ws").configure({.authority_ = "user@example.test"}), std::invalid_argument);

        co_await client.shutdown();
        co_await peers.join();
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();

    EXPECT_TRUE(second_hop_request.starts_with("GET /landed HTTP/1.1\r\n"));
    EXPECT_NE(second_hop_request.find("X-Trace: keep-me\r\n"), std::string::npos);
    EXPECT_EQ(second_hop_request.find("Digest:"), std::string::npos);
    EXPECT_EQ(second_hop_request.find("Repr-Digest:"), std::string::npos);
    EXPECT_EQ(second_hop_request.find("Content-Type:"), std::string::npos);
}

TEST(Ruvia, http_client_plain_connect_omits_origin_cookies_even_for_matching_authority) {
    auto& io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
    const auto authority = "127.0.0.1:" + std::to_string(acceptor.local_endpoint().port());
    const auto url = "http://" + authority;

    std::string get_request_head;
    std::string connect_request_head;
    const auto serve_origin_and_proxy = [&]() -> ruvia::task<void> {
        // Connection 1: two ordinary origin GET requests to seed and verify cookie jar.
        {
            asio::ip::tcp::socket socket(io);
            const auto accepted = co_await ruvia::async_asio([&](auto handler) {
                acceptor.async_accept(socket, std::move(handler));
            });
            if (accepted.code()) {
                co_return;
            }
            std::string first_get;
            (void)co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                asio::async_read_until(socket, asio::dynamic_buffer(first_get), "\r\n\r\n", std::move(handler));
            });
            constexpr std::string_view seed_reply = "HTTP/1.1 200 OK\r\nSet-Cookie: jar_secret=stored; Path=/\r\nContent-Length: 2\r\n\r\nok";
            (void)co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                asio::async_write(socket, asio::buffer(seed_reply), std::move(handler));
            });

            (void)co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                asio::async_read_until(socket, asio::dynamic_buffer(get_request_head), "\r\n\r\n", std::move(handler));
            });
            constexpr std::string_view verify_reply = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
            (void)co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                asio::async_write(socket, asio::buffer(verify_reply), std::move(handler));
            });
        }
        // Connection 2: plain CONNECT tunnel whose tunnel_authority matches the client's authority.
        {
            asio::ip::tcp::socket socket(io);
            const auto accepted = co_await ruvia::async_asio([&](auto handler) {
                acceptor.async_accept(socket, std::move(handler));
            });
            if (accepted.code()) {
                co_return;
            }
            (void)co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                asio::async_read_until(socket, asio::dynamic_buffer(connect_request_head), "\r\n\r\n", std::move(handler));
            });
            constexpr std::string_view connect_reply = "HTTP/1.1 200 Connection Established\r\n\r\n";
            (void)co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                asio::async_write(socket, asio::buffer(connect_reply), std::move(handler));
            });
        }
    };

    const auto run = [&]() -> ruvia::task<void> {
        const auto loop_for_worker = attachment.loop();
        const auto worker = loop_for_worker.worker();
        ruvia::task_scope peers(worker);
        peers.spawn(serve_origin_and_proxy());

        ruvia::http_client client(attachment.loop(),
            {
                .base_url_ = url,
                .versions_ = ruvia::http_client_versions{.http2_ = false},
                .received_cookies_ = ruvia::http_client_received_cookie_policy::retain_and_send,
                .cookies_ = {{"configured_secret", "1"}},
            });
        auto seeded = co_await client.ref().get("/seed").send();
        const auto seeded_body = co_await seeded.collect_body();
        EXPECT_EQ(seeded_body.text(), "ok");

        auto verified = co_await client.ref().get("/verify").send();
        const auto verified_body = co_await verified.collect_body();
        EXPECT_EQ(verified_body.text(), "ok");

        auto pending = [&] {
            std::string owned_authority(authority);
            std::string owned_header(256, 'v');
            auto builder = client.ref().connect(owned_authority);
            builder.header("X-Owned", owned_header).configure({.timeouts_ = {.connect_ = std::chrono::seconds(2)}, .dial_host_ = std::string("127.0.0.1"), .dial_port_ = acceptor.local_endpoint().port()});
            return std::move(builder).open();
        }();
        auto opened = co_await std::move(pending);
        EXPECT_NE(opened.tunnel(), nullptr);
        if (opened.tunnel() != nullptr) {
            co_await opened.tunnel()->stream().finish();
        }

        co_await client.shutdown();
        co_await peers.join();
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();

    EXPECT_NE(get_request_head.find("cookie: configured_secret=1; jar_secret=stored\r\n"), std::string::npos);
    EXPECT_TRUE(connect_request_head.starts_with("CONNECT " + authority + " HTTP/1.1\r\n"));
    EXPECT_NE(connect_request_head.find("X-Owned: " + std::string(256, 'v') + "\r\n"), std::string::npos);
    EXPECT_EQ(connect_request_head.find("Cookie:"), std::string::npos);
    EXPECT_EQ(connect_request_head.find("cookie:"), std::string::npos);
    EXPECT_EQ(connect_request_head.find("configured_secret"), std::string::npos);
    EXPECT_EQ(connect_request_head.find("jar_secret"), std::string::npos);
}

namespace client_upgrade_tests {

struct peer_observation final {
    std::string request_;
    std::string payload_;
};

// A real TCP peer writes one coalesced response, half-closes its sending side,
// then observes the client's bytes through EOF. No production protocol parser
// participates on the peer side.
template <typename client_fn_type>
peer_observation exchange(std::string_view wire, client_fn_type&& exercise) {
    auto& io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const auto loop_for_worker = attachment.loop();
    const auto& worker = loop_for_worker.worker();
    asio::ip::tcp::acceptor peer(io, {asio::ip::make_address("127.0.0.1"), 0});
    ruvia::worker_signal peer_finished(worker);
    peer_observation observed;
    std::exception_ptr peer_failure;
    bool peer_done = false;
    const auto serve = [&]() -> asio::awaitable<void> {
        auto socket = co_await peer.async_accept(asio::use_awaitable);
        const auto head_bytes = co_await asio::async_read_until(socket, asio::dynamic_buffer(observed.request_), "\r\n\r\n", asio::use_awaitable);
        observed.payload_ = observed.request_.substr(head_bytes);
        observed.request_.resize(head_bytes);
        co_await asio::async_write(socket, asio::buffer(wire), asio::use_awaitable);
        socket.shutdown(asio::ip::tcp::socket::shutdown_send);
        std::array<char, 4096> bytes;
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
    };
    asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
        peer_failure = failure;
        peer_done = true;
        peer_finished.notify();
    });
    std::exception_ptr failure;
    const auto run = [&]() -> ruvia::task<void> {
        const auto url = "http://127.0.0.1:" + std::to_string(peer.local_endpoint().port());
        ruvia::http_client client(attachment.loop(), {.base_url_ = url, .request_timeout_ = std::chrono::seconds(3), .versions_ = ruvia::http_client_versions{.http2_ = false}});
        try {
            co_await exercise(client, worker);
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        peer.close();
        while (!peer_done) {
            co_await peer_finished.wait();
        }
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    if (failure) {
        std::rethrow_exception(failure);
    }
    if (peer_failure) {
        std::rethrow_exception(peer_failure);
    }
    return observed;
}

}  // namespace client_upgrade_tests

TEST(Ruvia, http1_client_generic_upgrade_preserves_early_binary_bytes_and_caller_fields) {
    for (const std::string_view protocol : {"chat/7", "websocket"}) {
        SCOPED_TRACE(protocol);
        std::string wire =
            "HTTP/1.1 103 Early Hints\r\n\r\n"
            "HTTP/1.1 101 Switching Protocols\r\nConnection: keep-alive, Upgrade\r\nUpgrade: ";
        wire.append(protocol);
        wire.append("\r\n\r\n");
        constexpr std::string_view early("early\0bytes", 11);
        constexpr std::string_view outgoing("client\0bytes", 12);
        wire.append(early);
        const auto observed = client_upgrade_tests::exchange(wire, [&](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
            unsigned informational_count = 0;
            auto request = client.ref().get("/generic");
            request.header("Connection", "Upgrade").header("Upgrade", protocol).header("Sec-WebSocket-Protocol", "caller-owned").header("Sec-WebSocket-Key", "caller-owned-key");
            request.configure({.informational_ = [&](ruvia::http_status_code status, std::span<const ruvia::http_header>, ruvia::stop_token) -> ruvia::task<void> {
                EXPECT_EQ(status.value(), 103);
                ++informational_count;
                co_return;
            }});
            auto opened = co_await std::move(request).connect();
            EXPECT_EQ(opened.response(), nullptr);
            if (opened.tunnel() == nullptr) {
                throw std::runtime_error("generic Upgrade did not open a tunnel");
            }
            auto& tunnel = *opened.tunnel();
            EXPECT_EQ(tunnel.status(), ruvia::http_status::switching_protocols);
            EXPECT_EQ(tunnel.header("upgrade"), std::optional(protocol));
            EXPECT_EQ(informational_count, 1u);
            EXPECT_EQ(tunnel.informational_responses().size(), std::size_t{1});
            co_await tunnel.stream().write(outgoing);
            co_await tunnel.stream().finish();
            std::string received;
            while (auto bytes = co_await tunnel.stream().read_text()) {
                received.append(*bytes);
            }
            EXPECT_EQ(received, early);
        });
        EXPECT_TRUE(observed.request_.starts_with("GET /generic HTTP/1.1\r\n"));
        EXPECT_NE(observed.request_.find(": caller-owned\r\n"), std::string::npos);
        EXPECT_NE(observed.request_.find(": caller-owned-key\r\n"), std::string::npos);
        EXPECT_EQ(observed.payload_, outgoing);
    }
}

TEST(Ruvia, http1_client_generic_upgrade_rejection_is_an_ordinary_response) {
    client_upgrade_tests::exchange("HTTP/1.1 426 Upgrade Required\r\nContent-Length: 6\r\nX-Rejected: yes\r\n\r\ndenied", [](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        auto request = client.ref().get("/rejected");
        request.header("Connection", "Upgrade").header("Upgrade", "chat/7");
        auto result = co_await std::move(request).connect();
        EXPECT_EQ(result.tunnel(), nullptr);
        if (result.response() == nullptr) {
            throw std::runtime_error("rejected Upgrade lost its HTTP response");
        }
        auto& response = *result.response();
        EXPECT_EQ(response.status().value(), 426);
        EXPECT_EQ(response.header("x-rejected"), std::optional<std::string_view>("yes"));
        EXPECT_EQ(response.framing(), ruvia::http_client_response_framing::fixed_length);
        EXPECT_EQ(response.content_length(), std::optional<std::uint64_t>(6));
        const auto body = co_await response.collect_body();
        EXPECT_EQ(body.text(), "denied");
    });
}

TEST(Ruvia, http1_client_generic_upgrade_rejects_invalid_switch_agreement) {
    for (const std::string_view fields : {"Upgrade: chat/7\r\n", "Connection: Upgrade\r\n", "Connection: Upgrade\r\nUpgrade: other/1\r\n", "Connection: close, Upgrade\r\nUpgrade: chat/7\r\n"}) {
        SCOPED_TRACE(fields);
        std::string wire = "HTTP/1.1 101 Switching Protocols\r\n";
        wire.append(fields);
        wire.append("\r\nnot-a-tunnel");
        client_upgrade_tests::exchange(wire, [](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
            auto request = client.ref().get("/invalid-switch");
            request.header("Connection", "Upgrade").header("Upgrade", "chat/7");
            bool rejected = false;
            try {
                auto result = co_await std::move(request).connect();
                if (result.tunnel() != nullptr) {
                    result.tunnel()->stream().abort();
                }
            } catch (const ruvia::http_client_error& error) {
                rejected = error.code() == ruvia::make_error_code(ruvia::http_client_errc::protocol_error);
            }
            EXPECT_TRUE(rejected);
        });
    }
}

TEST(Ruvia, http1_client_redirect_rejects_repeated_location) {
    // RFC 9110 section 10.2.2: a repeated Location has no interoperable recovery.
    const auto observed = client_upgrade_tests::exchange("HTTP/1.1 302 Found\r\nLocation: /first\r\nLocation: /second\r\nContent-Length: 0\r\n\r\n", [](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        bool rejected = false;
        try {
            (void)co_await client.ref().get("/start").send();
        } catch (const ruvia::http_client_error& error) {
            rejected = error.code() == ruvia::make_error_code(ruvia::http_client_errc::protocol_error);
        }
        EXPECT_TRUE(rejected);
    });
    EXPECT_TRUE(observed.request_.starts_with("GET /start HTTP/1.1\r\n"));
    EXPECT_EQ(observed.payload_.find("GET /first"), std::string::npos);
    EXPECT_EQ(observed.payload_.find("GET /second"), std::string::npos);
}

TEST(Ruvia, http1_client_see_other_keeps_head_and_retrieves_get_content) {
    auto& io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const auto loop = attachment.loop();
    asio::ip::tcp::acceptor peer(io, {asio::ip::make_address("127.0.0.1"), 0});
    asio::ip::tcp::socket socket(io);
    ruvia::worker_signal peer_finished(loop.worker());
    bool peer_done = false;
    std::exception_ptr peer_failure;
    const auto url = "http://127.0.0.1:" + std::to_string(peer.local_endpoint().port());

    constexpr std::string_view note = R"(<a href="/summary">See other</a>)";
    constexpr std::string_view summary = "a summary";
    const auto redirect = "HTTP/1.1 303 See Other\r\nLocation: /summary\r\nContent-Type: text/html\r\nContent-Length: " + std::to_string(note.size()) + "\r\nConnection: close\r\n\r\n";
    const auto terminal = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nETag: \"summary-v1\"\r\nContent-Length: " + std::to_string(summary.size()) + "\r\nConnection: close\r\n\r\n";
    const auto reply = [&](std::string_view request_line, const std::string& fields, std::string_view content) -> asio::awaitable<void> {
        co_await peer.async_accept(socket, asio::use_awaitable);
        std::string request;
        co_await asio::async_read_until(socket, asio::dynamic_buffer(request), "\r\n\r\n", asio::use_awaitable);
        EXPECT_EQ(std::string_view(request).substr(0, request.find("\r\n")), request_line);
        const std::array<asio::const_buffer, 2> buffers{asio::buffer(fields), asio::buffer(content)};
        co_await asio::async_write(socket, buffers, asio::use_awaitable);
        socket.close();
    };
    const auto serve = [&]() -> asio::awaitable<void> {
        co_await reply("HEAD /start HTTP/1.1", redirect, {});
        co_await reply("HEAD /summary HTTP/1.1", terminal, {});
        co_await reply("GET /start HTTP/1.1", redirect, note);
        co_await reply("GET /summary HTTP/1.1", terminal, summary);
    };
    asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
        peer_failure = failure;
        peer_done = true;
        peer_finished.notify();
    });

    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_client client(loop, {.base_url_ = url, .request_timeout_ = std::chrono::seconds(3), .versions_ = ruvia::http_client_versions{.http2_ = false}});
        std::exception_ptr failure;
        try {
            // RFC 9110 §15.4.4 permits either retrieval method. The client
            // keeps HEAD for HEAD and uses GET for GET; §9.3.2 excludes
            // content from both HEAD responses without losing their metadata.
            for (const bool head : {true, false}) {
                SCOPED_TRACE(head ? "HEAD" : "GET");
                auto request = head ? client.ref().head("/start") : client.ref().get("/start");
                auto response = co_await std::move(request).send();
                EXPECT_EQ(response.status(), ruvia::http_status::ok);
                EXPECT_EQ(response.header("Content-Type"), "text/plain");
                EXPECT_EQ(response.header("Content-Length"), std::to_string(summary.size()));
                EXPECT_EQ(response.header("ETag"), "\"summary-v1\"");
                EXPECT_FALSE(response.header("Location").has_value());
                const auto body = co_await response.collect_body();
                EXPECT_EQ(body.text(), head ? std::string_view{} : summary);
            }
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        std::error_code ignored;
        peer.close(ignored);
        socket.close(ignored);
        while (!peer_done) {
            co_await peer_finished.wait();
        }
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    ruvia::test::run_worker_tasks(attachment, run());
    if (peer_failure) {
        std::rethrow_exception(peer_failure);
    }
}

TEST(Ruvia, http1_client_same_origin_307_and_308_replay_buffered_put) {
    auto& io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const auto loop = attachment.loop();
    asio::ip::tcp::acceptor peer(io, {asio::ip::make_address("127.0.0.1"), 0});
    asio::ip::tcp::socket socket(io);
    ruvia::worker_signal peer_finished(loop.worker());
    bool peer_done = false;
    std::exception_ptr peer_failure;
    const auto url = "http://127.0.0.1:" + std::to_string(peer.local_endpoint().port());
    constexpr char bytes[] = "binary\0representation\r\nwith more bytes";
    const std::string payload(bytes, sizeof(bytes) - 1);
    const auto length = "\r\nContent-Length: " + std::to_string(payload.size()) + "\r\n";
    const auto serve = [&]() -> asio::awaitable<void> {
        constexpr std::array<std::string_view, 3> targets{"/original", "/temporary", "/permanent"};
        constexpr std::array<std::string_view, 3> replies{
            "HTTP/1.1 307 Temporary Redirect\r\nLocation: /temporary\r\nContent-Length: 5\r\nConnection: close\r\n\r\nmoved",
            "HTTP/1.1 308 Permanent Redirect\r\nLocation: /permanent\r\nContent-Length: 5\r\nConnection: close\r\n\r\nmoved",
            "HTTP/1.1 201 Created\r\nContent-Type: text/plain\r\nETag: \"stored-v1\"\r\nContent-Length: 6\r\nConnection: close\r\n\r\nstored",
        };
        for (std::size_t hop = 0; hop < targets.size(); ++hop) {
            SCOPED_TRACE(targets[hop]);
            co_await peer.async_accept(socket, asio::use_awaitable);
            std::string request;
            const auto head_size = co_await asio::async_read_until(socket, asio::dynamic_buffer(request), "\r\n\r\n", asio::use_awaitable);
            {
                const auto head = std::string_view(request).substr(0, head_size);
                EXPECT_EQ(head.substr(0, head.find("\r\n")), "PUT " + std::string(targets[hop]) + " HTTP/1.1");
                EXPECT_NE(head.find("\r\nContent-Type: application/octet-stream\r\n"), std::string_view::npos);
                const auto length_position = head.find(length);
                EXPECT_NE(length_position, std::string_view::npos);
                if (length_position == std::string_view::npos) {
                    socket.close();
                    co_return;
                }
            }
            if (request.size() < head_size + payload.size()) {
                co_await asio::async_read(socket, asio::dynamic_buffer(request), asio::transfer_exactly(head_size + payload.size() - request.size()), asio::use_awaitable);
            }
            EXPECT_EQ(std::string_view(request).substr(head_size), payload);
            co_await asio::async_write(socket, asio::buffer(replies[hop]), asio::use_awaitable);
            socket.close();
        }
    };
    asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
        peer_failure = failure;
        peer_done = true;
        peer_finished.notify();
    });
    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_client client(loop, {.base_url_ = url, .request_timeout_ = std::chrono::seconds(3), .versions_ = ruvia::http_client_versions{.http2_ = false}});
        std::exception_ptr failure;
        try {
            auto response = co_await client.ref().put("/original").header("Content-Type", "application/octet-stream").body(payload).redirects(2).send();
            EXPECT_EQ(response.status(), ruvia::http_status::created);
            EXPECT_EQ(response.header("Content-Type"), "text/plain");
            EXPECT_EQ(response.header("ETag"), "\"stored-v1\"");
            EXPECT_FALSE(response.header("Location").has_value());
            const auto body = co_await response.collect_body();
            EXPECT_EQ(body.text(), "stored");
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        std::error_code ignored;
        peer.close(ignored);
        socket.close(ignored);
        while (!peer_done) {
            co_await peer_finished.wait();
        }
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    ruvia::test::run_worker_tasks(attachment, run());
    if (peer_failure) {
        std::rethrow_exception(peer_failure);
    }
}

TEST(Ruvia, http1_client_copies_shared_accept_fields_before_sending) {
    const auto observed = client_upgrade_tests::exchange("HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok", [](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        std::string name = "Accept";
        std::string first = "text/html, application/xhtml+xml;q=0.9";
        std::string second = "application/json;q=0.8";
        std::array fields{ruvia::http_header_view{name, first}, ruvia::http_header_view{name, second}};
        auto request = client.ref().get("/representations");
        request.header("Accept", "image/webp").header("accept", "text/plain;q=0.5").headers(fields);

        // Reuse both the shared backing text and the view array before the
        // builder is consumed. Keep them alive so a borrowing regression is
        // observable as different ordinary fields rather than dangling memory.
        name.front() = 'X';
        first.front() = 'x';
        second.front() = 'x';
        fields[0] = {"Accept", "image/png"};
        fields[1] = {"Accept", "image/jpeg"};

        auto send = std::move(request).send();
        auto response = co_await std::move(send);
        EXPECT_EQ(response.status(), ruvia::http_status::ok);
        const auto body = co_await response.collect_body();
        EXPECT_EQ(body.text(), "ok");
    });

    std::string_view head = observed.request_;
    const auto request_line_end = head.find("\r\n");
    ASSERT_EQ(head.substr(0, request_line_end), "GET /representations HTTP/1.1");
    head.remove_prefix(request_line_end + 2);
    std::vector<std::string_view> accepted;
    while (!head.starts_with("\r\n")) {
        const auto line_end = head.find("\r\n");
        const auto line = head.substr(0, line_end);
        const auto colon = line.find(':');
        ASSERT_NE(colon, std::string_view::npos);
        if (ruvia::http_ascii_equals_ignore_case(line.substr(0, colon), "Accept")) {
            // Accept is list-valued: combining field lines must not change
            // the order or content of the media ranges.
            auto values = line.substr(colon + 1);
            for (;;) {
                const auto comma = values.find(',');
                accepted.push_back(ruvia::http_trim_ows(values.substr(0, comma)));
                if (comma == std::string_view::npos) {
                    break;
                }
                values.remove_prefix(comma + 1);
            }
        }
        head.remove_prefix(line_end + 2);
    }
    EXPECT_EQ(accepted, (std::vector<std::string_view>{"text/plain;q=0.5", "text/html", "application/xhtml+xml;q=0.9", "application/json;q=0.8"}));
}

TEST(Ruvia, http1_client_empty_accept_encoding_requests_identity) {
    auto& io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);
    const std::string representation(4096, 'r');
    std::vector<std::optional<std::string>> received_encodings;
    const auto run = [&]() -> ruvia::task<void> {
        const auto loop = attachment.loop();
        ruvia::router routes(loop.worker());
        routes.add("GET", "/representation", [&](ruvia::context& context) -> ruvia::task<ruvia::http_response> {
            received_encodings.emplace_back(context.request().header("Accept-Encoding"));
            co_return context.text(representation);
        });
        routes.freeze();
        ruvia::http_server server(loop, {.request_stream_ = [&](ruvia::request_stream& stream) -> ruvia::task<void> {
            co_await routes.dispatch(stream);
        }},
            {.compression_ = ruvia::compression_config{.min_bytes_ = 16}});
        server.listen({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        const auto origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        ruvia::http_client client(loop, {.base_url_ = origin, .request_timeout_ = std::chrono::seconds(3), .versions_ = {.http2_ = false}});
        std::exception_ptr failure;
        try {
            co_await server.start();
            auto gzip = co_await client.ref().get("/representation").header("Accept-Encoding", "gzip").configure({.decode_content_ = false}).send();
            EXPECT_EQ(gzip.status(), ruvia::http_status::ok);
            EXPECT_EQ(gzip.protocol_version(), ruvia::http_protocol_version::http11);
            EXPECT_EQ(gzip.header("Content-Encoding"), "gzip");
            const auto encoded = co_await gzip.collect_body();
            const auto decoded = ruvia::decode_http_content(ruvia::http_content_coding::gzip, encoded.text(), {.max_decoded_bytes_ = representation.size()});
            if (const auto* text = std::get_if<std::string>(&decoded)) {
                EXPECT_EQ(*text, representation);
            } else {
                ADD_FAILURE() << "Expected a decodable gzip response";
            }

            // Replacing a field with an empty value must not remove it: RFC
            // 9110 §12.5.3 distinguishes identity-only from no preference.
            auto identity = co_await client.ref().get("/representation").header("Accept-Encoding", "gzip").header("accept-encoding", "").configure({.decode_content_ = false}).send();
            EXPECT_EQ(identity.status(), ruvia::http_status::ok);
            EXPECT_EQ(identity.protocol_version(), ruvia::http_protocol_version::http11);
            EXPECT_FALSE(identity.header("Content-Encoding"));
            const auto plain = co_await identity.collect_body();
            EXPECT_EQ(plain.text(), representation);
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    EXPECT_EQ(received_encodings, (std::vector<std::optional<std::string>>{"gzip", ""}));
}

TEST(Ruvia, http1_client_response_unique_header_reports_repeated_lines) {
    (void)client_upgrade_tests::exchange("HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\ncontent-type: text/html\r\nX-Empty:\r\nContent-Length: 2\r\n\r\nok", [](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        auto response = co_await client.ref().get("/types").send();
        EXPECT_TRUE(response.unique_header("Content-Type").status_ == ruvia::unique_lookup_status::repeated);
        EXPECT_TRUE(response.unique_header("Content-Type").value_.empty());
        EXPECT_TRUE(response.unique_header("x-missing").status_ == ruvia::unique_lookup_status::absent);
        const auto empty = response.unique_header("x-empty");
        EXPECT_TRUE(empty.status_ == ruvia::unique_lookup_status::found);
        EXPECT_TRUE(empty.value_.empty());
        // The singular getter keeps the first line.
        EXPECT_EQ(response.header("content-type"), std::optional<std::string_view>("text/plain"));
        const auto body = co_await response.collect_body();
        EXPECT_EQ(body.text(), "ok");
    });
}

TEST(Ruvia, http1_client_keeps_early_hints_link_fields_separate_from_the_final_response) {
    (void)client_upgrade_tests::exchange(
        "HTTP/1.1 103 Early Hints\r\n"
        "Link: </main.css>; rel=preload; as=style\r\n"
        "Link: </font.woff2>; rel=preload; as=font\r\n\r\n"
        "HTTP/1.1 103 Early Hints\r\n"
        "Link: </draft.css>; rel=preload; as=style\r\n\r\n"
        "HTTP/1.1 200 OK\r\n"
        "Link: </final.css>; rel=preload; as=style\r\n"
        "Content-Length: 2\r\n\r\nok",
        [](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        auto response = co_await client.ref().get("/early-hints").send();
        const auto body = co_await response.collect_body();
        EXPECT_EQ(body.text(), "ok");
        const auto hints = response.informational_responses();
        EXPECT_EQ(hints.size(), 2U);
        if (hints.size() == 2) {
            const auto links = [](std::span<const ruvia::http_header> fields) {
                std::vector<std::string_view> values;
                for (const auto& field : fields) {
                    if (ruvia::http_ascii_equals_ignore_case(field.name(), "Link")) {
                        values.push_back(field.value());
                    }
                }
                return values;
            };
            EXPECT_EQ(hints[0].status(), ruvia::http_status::early_hints);
            EXPECT_EQ(hints[1].status(), ruvia::http_status::early_hints);
            EXPECT_EQ(links(hints[0].headers()), (std::vector<std::string_view>{"</main.css>; rel=preload; as=style", "</font.woff2>; rel=preload; as=font"}));
            EXPECT_EQ(links(hints[1].headers()), (std::vector<std::string_view>{"</draft.css>; rel=preload; as=style"}));
        }
        const auto link = response.unique_header("Link");
        EXPECT_EQ(link.status_, ruvia::unique_lookup_status::found);
        EXPECT_EQ(link.value_, "</final.css>; rel=preload; as=style");
    });
}

TEST(Ruvia, http1_client_informational_callbacks_backpressure_coalesced_heads) {
    client_upgrade_tests::exchange(
        "HTTP/1.1 103 Early Hints\r\nX-Order: first\r\n\r\n"
        "HTTP/1.1 102 Processing\r\nX-Order: second\r\n\r\n"
        "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok",
        [](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::worker_signal entered(worker);
        ruvia::worker_signal release(worker);
        std::vector<unsigned> statuses;
        bool returned = false;
        std::exception_ptr failure;
        auto request = client.ref().get("/hints");
        request.configure({.informational_ = [&](ruvia::http_status_code status, std::span<const ruvia::http_header> headers, ruvia::stop_token stop) -> ruvia::task<void> {
            EXPECT_FALSE(stop.stop_requested());
            statuses.push_back(status.value());
            EXPECT_EQ(headers.size(), std::size_t{1});
            const auto expected = statuses.size() == 1 ? "first" : "second";
            entered.notify();
            co_await release.wait();
            if (!headers.empty()) {
                EXPECT_EQ(headers.front().value(), expected);
            }
        }});
        const auto send = [&]() -> ruvia::task<void> {
            try {
                auto response = co_await std::move(request).send();
                returned = true;
                EXPECT_EQ(response.informational_responses().size(), std::size_t{2});
                const auto body = co_await response.collect_body();
                EXPECT_EQ(body.text(), "ok");
            } catch (...) {
                failure = std::current_exception();
            }
            entered.notify();
        };
        ruvia::task_scope requests(worker);
        requests.spawn(send());
        for (std::size_t count = 1; count <= 2; ++count) {
            co_await entered.wait();
            if (failure || returned) {
                break;
            }
            EXPECT_EQ(statuses.size(), count);
            EXPECT_FALSE(returned);
            release.notify();
        }
        co_await requests.join();
        if (failure) {
            std::rethrow_exception(failure);
        }
        EXPECT_EQ(statuses, (std::vector<unsigned>{103, 102}));
        EXPECT_TRUE(returned);
    });
}

TEST(Ruvia, http1_client_informational_callback_failure_terminates_exchange) {
    client_upgrade_tests::exchange("HTTP/1.1 103 Early Hints\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n", [](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
        auto request = client.ref().get("/callback-failure");
        request.configure({.informational_ = [](ruvia::http_status_code, std::span<const ruvia::http_header>, ruvia::stop_token) -> ruvia::task<void> {
            throw std::runtime_error("informational callback failed");
            co_return;
        }});
        bool failed = false;
        try {
            auto response = co_await std::move(request).send();
            static_cast<void>(response);
        } catch (const std::runtime_error& error) {
            failed = std::string_view(error.what()) == "informational callback failed";
        }
        EXPECT_TRUE(failed);
    });
}

TEST(Ruvia, http1_client_response_framing_comes_from_parser_precedence) {
    struct framing_case final {
        std::string_view method_;
        std::string_view wire_;
        ruvia::http_client_response_framing framing_;
        std::optional<std::uint64_t> length_;
        std::string_view body_;
    };
    using framing = ruvia::http_client_response_framing;
    const framing_case cases[] = {
        {"GET", "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok", framing::fixed_length, 2, "ok"},
        {"GET", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nok\r\n0\r\n\r\n", framing::chunked, std::nullopt, "ok"},
        {"GET", "HTTP/1.1 200 OK\r\n\r\nok", framing::close_delimited, std::nullopt, "ok"},
        {"HEAD", "HTTP/1.1 200 OK\r\nContent-Length: 42\r\n\r\n", framing::none, 42, ""},
        {"GET", "HTTP/1.1 204 No Content\r\n\r\n", framing::none, std::nullopt, ""},
        {"GET", "HTTP/1.1 205 Reset Content\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nok\r\n0\r\n\r\n", framing::chunked, std::nullopt, ""},
        {"GET", "HTTP/1.0 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Length: 2\r\n\r\nok", framing::fixed_length, 2, "ok"},
    };
    for (const auto& scenario : cases) {
        SCOPED_TRACE(scenario.wire_);
        client_upgrade_tests::exchange(scenario.wire_, [&](ruvia::http_client& client, const ruvia::worker_ref&) -> ruvia::task<void> {
            auto response = co_await client.ref().request(scenario.method_, "/framing").send();
            EXPECT_EQ(response.framing(), scenario.framing_);
            EXPECT_EQ(response.content_length(), scenario.length_);
            const auto body = co_await response.collect_body();
            EXPECT_EQ(body.text(), scenario.body_);
            EXPECT_EQ(response.framing(), scenario.framing_);
            EXPECT_EQ(response.content_length(), scenario.length_);
        });
    }
}

TEST(Ruvia, http1_client_informational_callback_observes_deadline_and_explicit_stop) {
    for (const bool deadline : {false, true}) {
        SCOPED_TRACE(deadline);
        client_upgrade_tests::exchange("HTTP/1.1 103 Early Hints\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n", [&](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
            ruvia::stop_source stop;
            ruvia::worker_signal entered(worker);
            const auto handle = client.ref().with_options({.timeout_ = deadline ? std::optional<ruvia::timeout_duration>(std::chrono::milliseconds(500)) : std::nullopt, .stop_token_ = stop.token()});
            auto request = handle.get("/cancel-hints");
            bool callback_stopped = false;
            bool callback_entered = false;
            bool completed = false;
            std::exception_ptr failure;
            std::optional<std::error_code> code;
            request.configure({.informational_ = [&](ruvia::http_status_code, std::span<const ruvia::http_header>, ruvia::stop_token token) -> ruvia::task<void> {
                callback_entered = true;
                entered.notify();
                const auto result = co_await ruvia::sleep_for(worker, std::chrono::seconds(2), token);
                callback_stopped = result == ruvia::sleep_status::stop_requested && token.stop_requested();
            }});
            const auto send = [&]() -> ruvia::task<void> {
                try {
                    auto response = co_await std::move(request).send();
                    static_cast<void>(response);
                } catch (const ruvia::http_client_error& error) {
                    code = error.code();
                } catch (...) {
                    failure = std::current_exception();
                }
                completed = true;
                entered.notify();
            };
            ruvia::task_scope requests(worker);
            requests.spawn(send());
            while (!callback_entered && !completed) {
                co_await entered.wait();
            }
            if (!deadline) {
                stop.request_stop();
            }
            co_await requests.join();
            if (failure) {
                std::rethrow_exception(failure);
            }
            EXPECT_TRUE(callback_entered);
            EXPECT_TRUE(callback_stopped);
            EXPECT_EQ(code, deadline ? std::make_error_code(std::errc::timed_out) : std::make_error_code(std::errc::operation_canceled));
        });
    }
}

TEST(Ruvia, http1_client_buffered_upload_receives_hints_before_blocked_write_completes) {
    enum class outcome { complete,
        cancel,
        early_final };
    constexpr std::size_t content_bytes = 16 * 1024 * 1024;
    for (const auto expected : {outcome::complete, outcome::cancel, outcome::early_final}) {
        SCOPED_TRACE(static_cast<int>(expected));
        auto& io = ruvia::test::new_test_io_context();
        auto attachment = ruvia::event_loop_attachment(io);
        const auto loop_for_worker = attachment.loop();
        const auto& worker = loop_for_worker.worker();
        asio::ip::tcp::acceptor peer(io, {asio::ip::make_address("127.0.0.1"), 0});
        asio::ip::tcp::socket socket(io);
        asio::steady_timer drain_gate(io);
        drain_gate.expires_after(std::chrono::seconds(10));
        ruvia::worker_signal peer_finished(worker);
        ruvia::worker_signal callback_entered(worker);
        ruvia::worker_signal callback_release(worker);
        std::size_t received_body = 0;
        bool peer_done = false;
        bool stopping = false;
        std::exception_ptr peer_failure;
        const auto serve = [&]() -> asio::awaitable<void> {
            co_await peer.async_accept(socket, asio::use_awaitable);
            socket.set_option(asio::socket_base::receive_buffer_size(4096));
            std::string request;
            const auto head_bytes = co_await asio::async_read_until(socket, asio::dynamic_buffer(request), "\r\n\r\n", asio::use_awaitable);
            EXPECT_TRUE(request.starts_with("POST /buffered HTTP/1.1\r\n"));
            received_body = request.size() - head_bytes;
            constexpr std::string_view hints = "HTTP/1.1 103 Early Hints\r\nX-Phase: blocked-write\r\n\r\n";
            co_await asio::async_write(socket, asio::buffer(hints), asio::use_awaitable);
            std::error_code gate_error;
            co_await drain_gate.async_wait(asio::redirect_error(asio::use_awaitable, gate_error));
            if (stopping) {
                co_return;
            }
            EXPECT_EQ(gate_error, asio::error::operation_aborted);
            if (expected == outcome::early_final) {
                constexpr std::string_view rejected = "HTTP/1.1 413 Content Too Large\r\nContent-Length: 0\r\n\r\n";
                co_await asio::async_write(socket, asio::buffer(rejected), asio::use_awaitable);
                co_return;
            }
            socket.set_option(asio::socket_base::receive_buffer_size(1024 * 1024));
            std::array<char, 65536> bytes;
            while (received_body < content_bytes) {
                const auto count = co_await socket.async_read_some(asio::buffer(bytes.data(), std::min(bytes.size(), content_bytes - received_body)), asio::use_awaitable);
                EXPECT_TRUE(std::all_of(bytes.begin(), bytes.begin() + count, [](char value) {
                    return value == 'b';
                }));
                received_body += count;
            }
            constexpr std::string_view accepted = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
            co_await asio::async_write(socket, asio::buffer(accepted), asio::use_awaitable);
        };
        asio::co_spawn(io, serve(), [&](std::exception_ptr error) {
            if (!stopping) {
                peer_failure = error;
            }
            peer_done = true;
            peer_finished.notify();
        });
        std::exception_ptr failure;
        bool saw_callback = false;
        bool completed = false;
        std::optional<std::error_code> error_code;
        const auto run = [&]() -> ruvia::task<void> {
            const auto url = "http://127.0.0.1:" + std::to_string(peer.local_endpoint().port());
            ruvia::http_client client(attachment.loop(), {.base_url_ = url, .request_timeout_ = std::chrono::seconds(5), .versions_ = ruvia::http_client_versions{.http2_ = false}});
            ruvia::stop_source stop;
            const auto handle = client.ref().with_options({.stop_token_ = stop.token()});
            auto request = handle.post("/buffered");
            std::string content(content_bytes, 'b');
            request.body(content);
            std::string().swap(content);
            request.configure({.informational_ = [&](ruvia::http_status_code status, std::span<const ruvia::http_header>, ruvia::stop_token token) -> ruvia::task<void> {
                EXPECT_EQ(status.value(), 103);
                EXPECT_LT(received_body, content_bytes);
                EXPECT_LT(handle.stats().plaintext_bytes_sent_, content_bytes);
                saw_callback = true;
                callback_entered.notify();
                co_await callback_release.wait();
                if (expected == outcome::cancel) {
                    EXPECT_TRUE(token.stop_requested());
                } else {
                    drain_gate.cancel();
                }
            }});
            const auto send = [&]() -> ruvia::task<void> {
                try {
                    auto response = co_await std::move(request).send();
                    EXPECT_NE(expected, outcome::cancel);
                    EXPECT_EQ(response.status().value(), expected == outcome::early_final ? 413 : 200);
                    const auto body = co_await response.collect_body();
                    EXPECT_EQ(body.text(), expected == outcome::early_final ? "" : "ok");
                } catch (const ruvia::http_client_error& error) {
                    error_code = error.code();
                } catch (...) {
                    failure = std::current_exception();
                }
                completed = true;
                callback_entered.notify();
            };
            ruvia::task_scope requests(worker);
            requests.spawn(send());
            while (!saw_callback && !completed) {
                co_await callback_entered.wait();
            }
            if (expected == outcome::cancel) {
                stop.request_stop();
            }
            callback_release.notify();
            co_await requests.join();
            co_await client.shutdown();
            stopping = true;
            drain_gate.cancel();
            peer.close();
            std::error_code ignored;
            socket.close(ignored);
            while (!peer_done) {
                co_await peer_finished.wait();
            }
            attachment.request_stop();
        };
        auto root = attachment.loop().submit(run()).take_value();
        attachment.run();
        std::move(root).take_value();
        if (failure) {
            std::rethrow_exception(failure);
        }
        if (peer_failure) {
            std::rethrow_exception(peer_failure);
        }
        EXPECT_TRUE(saw_callback);
        if (expected == outcome::cancel) {
            EXPECT_EQ(error_code, std::make_error_code(std::errc::operation_canceled));
        } else {
            EXPECT_FALSE(error_code.has_value());
        }
        if (expected == outcome::complete) {
            EXPECT_EQ(received_body, content_bytes);
        } else {
            EXPECT_LT(received_body, content_bytes);
        }
    }
}

TEST(Ruvia, http1_client_borrowed_small_chunk_pauses_read_inactivity_until_next_read) {
    auto& io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const auto loop_for_worker = attachment.loop();
    const auto& worker = loop_for_worker.worker();
    asio::ip::tcp::acceptor peer(io, {asio::ip::make_address("127.0.0.1"), 0});
    asio::ip::tcp::socket socket(io);
    asio::steady_timer tail_gate(io);
    tail_gate.expires_after(std::chrono::seconds(5));
    ruvia::worker_signal peer_finished(worker);
    bool peer_done = false;
    bool stopping = false;
    std::exception_ptr peer_failure;
    const auto serve = [&]() -> asio::awaitable<void> {
        co_await peer.async_accept(socket, asio::use_awaitable);
        std::string request;
        co_await asio::async_read_until(socket, asio::dynamic_buffer(request), "\r\n\r\n", asio::use_awaitable);
        constexpr std::string_view first = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\na";
        co_await asio::async_write(socket, asio::buffer(first), asio::use_awaitable);
        std::error_code gate_error;
        co_await tail_gate.async_wait(asio::redirect_error(asio::use_awaitable, gate_error));
        if (!stopping) {
            EXPECT_EQ(gate_error, asio::error::operation_aborted);
            co_await asio::async_write(socket, asio::buffer("b", 1), asio::use_awaitable);
        }
    };
    asio::co_spawn(io, serve(), [&](std::exception_ptr error) {
        if (!stopping) {
            peer_failure = error;
        }
        peer_done = true;
        peer_finished.notify();
    });
    std::exception_ptr failure;
    const auto run = [&]() -> ruvia::task<void> {
        const auto url = "http://127.0.0.1:" + std::to_string(peer.local_endpoint().port());
        ruvia::http_client client(attachment.loop(), {.base_url_ = url, .read_timeout_ = std::chrono::milliseconds(50), .request_timeout_ = std::chrono::seconds(3), .versions_ = ruvia::http_client_versions{.http2_ = false}});
        try {
            auto response = co_await client.ref().get("/slow-consumer").send();
            const auto first = co_await response.body().read_text();
            EXPECT_EQ(first, std::optional<std::string_view>("a"));
            (void)co_await ruvia::sleep_for(worker, std::chrono::milliseconds(200));
            EXPECT_EQ(first, std::optional<std::string_view>("a"));
            tail_gate.cancel();
            const auto tail = co_await response.body().read_text();
            EXPECT_EQ(tail, std::optional<std::string_view>("b"));
            EXPECT_FALSE((co_await response.body().read_text()).has_value());
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        stopping = true;
        tail_gate.cancel();
        peer.close();
        std::error_code ignored;
        socket.close(ignored);
        while (!peer_done) {
            co_await peer_finished.wait();
        }
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    if (failure) {
        std::rethrow_exception(failure);
    }
    if (peer_failure) {
        std::rethrow_exception(peer_failure);
    }
}

// Every HTTP/1.1 request framing of the public client, sent serially over one
// reused connection: no content sends no framing field, explicit and declared
// lengths send Content-Length with exactly that many raw bytes, and unknown
// lengths send chunked content ending in its last chunk and trailer section.
// Each request must end exactly where the next one begins.
TEST(Ruvia, http1_client_request_framing_reuses_one_connection_at_exact_boundaries) {
    auto& io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const auto loop_for_worker = attachment.loop();
    const auto& worker = loop_for_worker.worker();
    asio::ip::tcp::acceptor peer(io, {asio::ip::make_address("127.0.0.1"), 0});
    asio::ip::tcp::socket socket(io);
    const auto host = "Host: 127.0.0.1:" + std::to_string(peer.local_endpoint().port()) + "\r\n";
    const std::vector<std::string> expected{
        "GET /get HTTP/1.1\r\n" + host + "\r\n",
        "HEAD /head HTTP/1.1\r\n" + host + "\r\n",
        "POST /none HTTP/1.1\r\n" + host + "\r\n",
        "POST /empty HTTP/1.1\r\n" + host + "Content-Length: 0\r\n\r\n",
        "PUT /buffered HTTP/1.1\r\n" + host + "Content-Length: 7\r\n\r\npayload",
        "POST /known HTTP/1.1\r\n" + host + "Content-Length: 6\r\n\r\nabcdef",
        "POST /zero HTTP/1.1\r\n" + host + "Content-Length: 0\r\n\r\n",
        "POST /chunked HTTP/1.1\r\n" + host + "Transfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n3\r\ndef\r\n0\r\nx-end: done\r\n\r\n",
    };
    std::vector<std::string> received;
    std::string trailing;
    ruvia::worker_signal peer_finished(worker);
    bool peer_done = false;
    bool stopping = false;
    std::exception_ptr peer_failure;
    const auto serve = [&]() -> asio::awaitable<void> {
        co_await peer.async_accept(socket, asio::use_awaitable);
        std::string input;
        for (const auto& request : expected) {
            if (input.size() < request.size()) {
                co_await asio::async_read(socket, asio::dynamic_buffer(input), asio::transfer_exactly(request.size() - input.size()), asio::use_awaitable);
            }
            received.push_back(input.substr(0, request.size()));
            input.erase(0, request.size());
            constexpr std::string_view reply = "HTTP/1.1 204 No Content\r\n\r\n";
            co_await asio::async_write(socket, asio::buffer(reply), asio::use_awaitable);
        }
        // Client shutdown ends the reused connection; nothing else was sent.
        std::error_code ended;
        co_await asio::async_read(socket, asio::dynamic_buffer(input), asio::transfer_at_least(1), asio::redirect_error(asio::use_awaitable, ended));
        trailing = std::move(input);
    };
    asio::co_spawn(io, serve(), [&](std::exception_ptr error) {
        if (!stopping) {
            peer_failure = error;
        }
        peer_done = true;
        peer_finished.notify();
    });
    std::exception_ptr failure;
    std::vector<ruvia::http_client_connection_info> connections;
    std::size_t sent_bytes = 0;
    const auto run = [&]() -> ruvia::task<void> {
        const auto url = "http://127.0.0.1:" + std::to_string(peer.local_endpoint().port());
        // One connection slot: each request waits for the previous exchange to
        // release it, so reuse depends only on that exchange's framing.
        ruvia::http_client client(attachment.loop(), {.base_url_ = url, .connection_limits_ = {.max_open_ = 1}, .request_timeout_ = std::chrono::seconds(3), .versions_ = ruvia::http_client_versions{.http2_ = false}, .user_agent_ = ""});
        const auto handle = client.ref();
        const auto observe = [&](const ruvia::http_client_response& response) {
            EXPECT_EQ(response.status().value(), 204);
            connections.push_back(response.connection_info());
        };
        try {
            observe(co_await handle.get("/get").send());
            observe(co_await handle.head("/head").send());
            observe(co_await handle.post("/none").send());
            observe(co_await handle.post("/empty").body("").send());
            observe(co_await handle.put("/buffered").body("payload").send());
            {
                auto exchange = co_await handle.post("/known").upload({.content_length_ = ruvia::http_content_length(6)});
                co_await exchange.body().write("abc");
                co_await exchange.body().write("def");
                co_await exchange.body().finish();
                observe(co_await exchange.response());
            }
            {
                auto exchange = co_await handle.post("/zero").upload({.content_length_ = ruvia::http_content_length(0)});
                co_await exchange.body().finish();
                observe(co_await exchange.response());
            }
            {
                auto exchange = co_await handle.post("/chunked").upload();
                co_await exchange.body().write("abc");
                co_await exchange.body().write("def");
                const std::array trailers{ruvia::http_header_view{"x-end", "done"}};
                co_await exchange.body().finish(trailers);
                observe(co_await exchange.response());
            }
            sent_bytes = handle.stats().plaintext_bytes_sent_;
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        if (failure) {
            stopping = true;
            peer.close();
            std::error_code ignored;
            socket.close(ignored);
        }
        while (!peer_done) {
            co_await peer_finished.wait();
        }
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    if (failure) {
        std::rethrow_exception(failure);
    }
    if (peer_failure) {
        std::rethrow_exception(peer_failure);
    }
    EXPECT_EQ(received, expected);
    EXPECT_TRUE(trailing.empty());
    std::size_t expected_bytes = 0;
    for (const auto& request : expected) {
        expected_bytes += request.size();
    }
    EXPECT_EQ(sent_bytes, expected_bytes);
    ASSERT_EQ(connections.size(), expected.size());
    for (std::size_t index = 0; index < connections.size(); ++index) {
        EXPECT_EQ(connections[index].id_, connections.front().id_);
        EXPECT_EQ(connections[index].reused_, index != 0);
    }
}

TEST(Ruvia, http1_client_streaming_continue_preserves_final_trailers_and_reuses_connection) {
    auto& io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const auto loop = attachment.loop();
    const auto& worker = loop.worker();
    asio::ip::tcp::acceptor peer(io, {asio::ip::make_address("127.0.0.1"), 0});
    asio::ip::tcp::socket socket(io);
    asio::steady_timer continue_gate(io, asio::steady_timer::time_point::max());
    ruvia::worker_signal peer_finished(worker);
    const auto authority = "127.0.0.1:" + std::to_string(peer.local_endpoint().port());
    bool peer_done = false;
    std::exception_ptr peer_failure;
    const auto serve = [&]() -> asio::awaitable<void> {
        co_await peer.async_accept(socket, asio::use_awaitable);
        std::string request;
        const auto head_bytes = co_await asio::async_read_until(socket, asio::dynamic_buffer(request), "\r\n\r\n", asio::use_awaitable);
        const auto head = std::string_view(request).substr(0, head_bytes);
        EXPECT_TRUE(head.starts_with("POST /continue HTTP/1.1\r\n"));
        EXPECT_NE(head.find("\r\nContent-Length: 6\r\n"), std::string_view::npos);
        EXPECT_NE(head.find("\r\nExpect: 100-continue\r\n"), std::string_view::npos);
        request.erase(0, head_bytes);
        constexpr std::string_view interim =
            "HTTP/1.1 103 Early Hints\r\nLink: </upload.css>; rel=preload\r\n\r\n"
            "HTTP/1.1 102 Processing\r\n\r\n";
        co_await asio::async_write(socket, asio::buffer(interim), asio::use_awaitable);
        std::error_code gate_error;
        co_await continue_gate.async_wait(asio::redirect_error(asio::use_awaitable, gate_error));
        if (!socket.is_open()) {
            co_return;
        }
        EXPECT_TRUE(request.empty());
        EXPECT_EQ(socket.available(), 0U);
        constexpr std::string_view proceed = "HTTP/1.1 100 Continue\r\n\r\n";
        co_await asio::async_write(socket, asio::buffer(proceed), asio::use_awaitable);
        if (request.size() < 6) {
            co_await asio::async_read(socket, asio::dynamic_buffer(request), asio::transfer_exactly(6 - request.size()), asio::use_awaitable);
        }
        EXPECT_EQ(request, "abcdef");
        constexpr std::string_view reply =
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nTrailer: X-Receipt\r\n\r\n"
            "2\r\nre\r\n3\r\nady\r\n0\r\nX-Receipt: accepted\r\n\r\n";
        co_await asio::async_write(socket, asio::buffer(reply), asio::use_awaitable);
        request.clear();
        co_await asio::async_read_until(socket, asio::dynamic_buffer(request), "\r\n\r\n", asio::use_awaitable);
        EXPECT_EQ(request, "GET /next HTTP/1.1\r\nHost: " + authority + "\r\n\r\n");
        constexpr std::string_view next = "HTTP/1.1 204 No Content\r\n\r\n";
        co_await asio::async_write(socket, asio::buffer(next), asio::use_awaitable);
    };
    asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
        peer_failure = failure;
        peer_done = true;
        peer_finished.notify();
    });
    const auto run = [&]() -> ruvia::task<void> {
        const auto url = "http://" + authority;
        ruvia::http_client client(loop, {.base_url_ = url, .connection_limits_ = {.max_open_ = 1}, .request_timeout_ = std::chrono::seconds(3), .versions_ = ruvia::http_client_versions{.http2_ = false}, .user_agent_ = ""});
        const auto handle = client.ref();
        std::exception_ptr failure;
        try {
            std::vector<std::uint16_t> delivered;
            auto request = handle.post("/continue");
            request.configure({.informational_ = [&](ruvia::http_status_code status, std::span<const ruvia::http_header> fields, ruvia::stop_token) -> ruvia::task<void> {
                delivered.push_back(status.value());
                if (status == ruvia::http_status::early_hints) {
                    EXPECT_EQ(fields.size(), 1U);
                    if (!fields.empty()) {
                        EXPECT_EQ(fields.front().value(), "</upload.css>; rel=preload");
                    }
                }
                if (status.value() == 102) {
                    // Release the peer only after the client consumed the non-100 heads.
                    continue_gate.expires_at(asio::steady_timer::clock_type::now());
                }
                co_return;
            }});
            // The expectation timeout cannot release the writer during this request.
            auto exchange = co_await std::move(request).upload({.content_length_ = ruvia::http_content_length(6), .expectation_ = ruvia::http_client_request_expectation::continue_, .continue_timeout_ = std::chrono::seconds(10)});
            co_await exchange.body().write("abc");
            co_await exchange.body().write("def");
            co_await exchange.body().finish();
            auto response = co_await exchange.response();
            EXPECT_EQ(response.status().value(), 200);
            EXPECT_EQ(response.framing(), ruvia::http_client_response_framing::chunked);
            const auto body = co_await response.collect_body();
            EXPECT_EQ(body.text(), "ready");
            EXPECT_FALSE(response.header("X-Receipt").has_value());
            EXPECT_EQ(response.trailer("X-Receipt"), "accepted");
            std::vector<std::uint16_t> retained;
            for (const auto& item : response.informational_responses()) {
                retained.push_back(item.status().value());
            }
            EXPECT_EQ(delivered, (std::vector<std::uint16_t>{103, 102, 100}));
            EXPECT_EQ(retained, delivered);
            const auto next = co_await handle.get("/next").send();
            EXPECT_EQ(next.status().value(), 204);
            EXPECT_TRUE(next.informational_responses().empty());
            EXPECT_TRUE(next.trailers().empty());
            EXPECT_TRUE(next.connection_info().reused_);
            EXPECT_EQ(next.connection_info().id_, response.connection_info().id_);
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        if (!peer_done && failure) {
            std::error_code ignored;
            peer.close(ignored);
            socket.close(ignored);
            continue_gate.cancel();
        }
        while (!peer_done) {
            co_await peer_finished.wait();
        }
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
        if (peer_failure) {
            std::rethrow_exception(peer_failure);
        }
    };
    auto root = loop.submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

TEST(Ruvia, http1_client_retries_head_but_not_streaming_put_after_reused_connection_closes) {
    auto& io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const auto loop = attachment.loop();
    asio::ip::tcp::acceptor peer(io, {asio::ip::make_address("127.0.0.1"), 0});
    asio::ip::tcp::socket socket(io);
    ruvia::worker_signal peer_finished(loop.worker());
    bool peer_done = false;
    bool stopping = false;
    std::exception_ptr peer_failure;
    const auto authority = "127.0.0.1:" + std::to_string(peer.local_endpoint().port());
    const auto read_head = [&](std::string& input) -> asio::awaitable<std::string> {
        const auto length = co_await asio::async_read_until(socket, asio::dynamic_buffer(input), "\r\n\r\n", asio::use_awaitable);
        auto head = input.substr(0, length);
        input.erase(0, length);
        co_return head;
    };
    const auto serve = [&]() -> asio::awaitable<void> {
        constexpr std::string_view empty = "HTTP/1.1 204 No Content\r\n\r\n";
        constexpr std::string_view head_reply = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\n";
        constexpr std::string_view get_reply = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nready";
        std::string input;
        co_await peer.async_accept(socket, asio::use_awaitable);
        const auto prime = co_await read_head(input);
        EXPECT_TRUE(prime.starts_with("GET /prime HTTP/1.1\r\n"));
        co_await asio::async_write(socket, asio::buffer(empty), asio::use_awaitable);
        // Close only after seeing the next request on the previously idle
        // socket, so a preflight idle check cannot replace it before the attempt.
        const auto original = co_await read_head(input);
        EXPECT_TRUE(original.starts_with("HEAD /item HTTP/1.1\r\n"));
        socket.close();

        co_await peer.async_accept(socket, asio::use_awaitable);
        const auto retry = co_await read_head(input);
        EXPECT_EQ(retry, original);
        co_await asio::async_write(socket, asio::buffer(head_reply), asio::use_awaitable);
        const auto get = co_await read_head(input);
        EXPECT_TRUE(get.starts_with("GET /item HTTP/1.1\r\n"));
        co_await asio::async_write(socket, asio::buffer(get_reply), asio::use_awaitable);
        const auto put = co_await read_head(input);
        EXPECT_TRUE(put.starts_with("PUT /item HTTP/1.1\r\n"));
        EXPECT_NE(put.find("\r\nContent-Length: 6\r\n"), std::string::npos);
        if (input.size() < 6) {
            co_await asio::async_read(socket, asio::dynamic_buffer(input), asio::transfer_exactly(6 - input.size()), asio::use_awaitable);
        }
        EXPECT_EQ(input, "abcdef");
        input.clear();
        socket.close();

        // Keep listening: the next connection must carry the caller's GET,
        // not an automatic replay of the idempotent but streamed PUT.
        co_await peer.async_accept(socket, asio::use_awaitable);
        const auto recovery = co_await read_head(input);
        EXPECT_TRUE(recovery.starts_with("GET /after-upload HTTP/1.1\r\n"));
        co_await asio::async_write(socket, asio::buffer(empty), asio::use_awaitable);
    };
    asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
        if (!stopping) {
            peer_failure = failure;
        }
        peer_done = true;
        peer_finished.notify();
    });
    const auto run = [&]() -> ruvia::task<void> {
        const auto url = "http://" + authority;
        ruvia::http_client client(loop, {.base_url_ = url, .connection_limits_ = {.max_open_ = 1}, .request_timeout_ = std::chrono::seconds(3), .versions_ = ruvia::http_client_versions{.http2_ = false}});
        const auto handle = client.ref();
        std::exception_ptr failure;
        try {
            const auto prime = co_await handle.get("/prime").send();
            EXPECT_EQ(prime.status().value(), 204);
            auto head = co_await handle.head("/item").send();
            EXPECT_EQ(head.status().value(), 200);
            EXPECT_EQ(head.header("Content-Length"), "5");
            EXPECT_EQ((co_await head.collect_body()).size(), 0U);
            EXPECT_FALSE(head.connection_info().reused_);
            auto get = co_await handle.get("/item").send();
            const auto body = co_await get.collect_body();
            EXPECT_EQ(body.text(), "ready");
            EXPECT_TRUE(get.connection_info().reused_);
            EXPECT_EQ(get.connection_info().id_, head.connection_info().id_);

            {
                auto upload = co_await handle.request("PUT", "/item").upload({.content_length_ = ruvia::http_content_length(6)});
                try {
                    co_await upload.body().write("abc");
                    co_await upload.body().write("def");
                    co_await upload.body().finish();
                } catch (const ruvia::http_client_error& error) {
                    // Peer EOF can close the write lane before finish() starts.
                    EXPECT_TRUE(error.code() == ruvia::http_client_errc::io_error || error.code() == std::errc::operation_canceled) << error.what();
                }
                std::optional<std::error_code> response_failure;
                try {
                    (void)co_await upload.response();
                } catch (const ruvia::http_client_error& error) {
                    response_failure = error.code();
                }
                EXPECT_EQ(response_failure, ruvia::make_error_code(ruvia::http_client_errc::io_error));
                EXPECT_FALSE(upload.body().writable());
            }
            const auto recovery = co_await handle.get("/after-upload").send();
            EXPECT_EQ(recovery.status().value(), 204);
            EXPECT_FALSE(recovery.connection_info().reused_);
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        stopping = true;
        std::error_code ignored;
        peer.close(ignored);
        socket.close(ignored);
        while (!peer_done) {
            co_await peer_finished.wait();
        }
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
        if (peer_failure) {
            std::rethrow_exception(peer_failure);
        }
    };
    auto root = loop.submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}
