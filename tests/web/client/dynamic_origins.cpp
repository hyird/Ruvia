#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/ip/address_v4.hpp>
#include <asio/ip/address_v6.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ip/v6_only.hpp>
#include <asio/post.hpp>
#include <asio/read.hpp>
#include <asio/redirect_error.hpp>
#include <asio/ssl/context.hpp>
#include <asio/ssl/stream.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/use_future.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <tl/expected.hpp>

#include "http_client_fixture.h"
#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/byte_view.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_types.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_combinators.h"
#include "ruvia/task_group.h"
#include "ruvia/tcp_client.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"
#include "transport/asio_ip_endpoint.h"
#include "transport/dns/dns_resolver.h"
#include "transport/tcp/client_tcp_transport.h"
#include "worker_task_fixture.h"

namespace ruvia::test::dynamic_origin_tests {
using namespace ruvia::http_client_test;
using namespace ruvia::http_client_test::http_client_pool_test;
using namespace std::chrono_literals;

struct observed_configuration final {
    worker_signal& retired_;
    bool& destroyed_;
    ~observed_configuration() {
        destroyed_ = true;
        retired_.notify();
    }
};

enum class cancellation_case : std::uint8_t { timeout,
    caller_stop,
    owner_close,
    origin_removed };

asio::awaitable<std::string> read_to_eof(asio::ip::tcp::socket& socket, std::string initial = {}) {
    std::array<char, 4096> buf{};
    for (;;) {
        std::error_code ec;
        const auto n = co_await socket.async_read_some(asio::buffer(buf), asio::redirect_error(asio::use_awaitable, ec));
        initial.append(buf.data(), n);
        if (ec == asio::error::eof || ec == asio::error::connection_reset) {
            co_return initial;
        }
        if (ec) {
            throw std::system_error(ec);
        }
    }
}

void exercise_origin_preparation_cancellation(cancellation_case mode) {
    tls_identity identity("localhost");
    blocking_pool blocking({.thread_count_ = 1, .queue_capacity_ = 4});
    scoped_blocking_gate gate;
    ASSERT_TRUE(gate.block(blocking));
    run_on_loop([&](const worker_ref& loop, const worker_ref& worker) -> task<void> {
        return [](worker_ref loop_ref, worker_ref worker_val, cancellation_case m, const std::filesystem::path& ca, scoped_blocking_gate& g) -> task<void> {
            http_client client(loop_ref, {.base_url_ = "http://127.0.0.1:8001"});
            http_client_config config{.base_url_ = "https://localhost:8443"};
            config.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = ca};
            stop_source stop;
            bool update_done = false;
            bool shutdown_done = false;
            task_group tasks(worker_val);
            tasks.spawn([](http_client& c, http_client_config cfg, cancellation_case cm, stop_token tok, bool& done) -> task<void> {
                const auto expected = cm == cancellation_case::owner_close ? make_error_code(http_client_errc::closing) : (cm == cancellation_case::timeout ? std::make_error_code(std::errc::timed_out) : std::make_error_code(std::errc::operation_canceled));
                EXPECT_EQ(co_await system_error_code(c.upsert(cfg, {.timeout_ = cm == cancellation_case::timeout ? 5ms : 2s, .stop_token_ = std::move(tok)})), expected);
                done = true;
            }(client, config, m, stop.token(), update_done));
            if (m == cancellation_case::caller_stop) {
                stop.request_stop();
            } else if (m == cancellation_case::owner_close) {
                tasks.spawn([](http_client& c, bool& done) -> task<void> {
                    co_await c.shutdown();
                    done = true;
                }(client, shutdown_done));
            }
            (void)co_await sleep_for(worker_val, 20ms);
            EXPECT_FALSE(update_done);
            EXPECT_FALSE(shutdown_done);
            g.release();
            co_await tasks.join();
            EXPECT_TRUE(update_done);
            if (m != cancellation_case::owner_close) {
                EXPECT_EQ(client.executor().port(), 8001);
            } else {
                EXPECT_TRUE(shutdown_done);
            }
            co_await client.shutdown();
        }(loop, worker, mode, identity.ca_file_, gate);
    }, {.blocking_pool_ = &blocking});
    blocking.join();
}

void exercise_redirect_policy_cancellation(cancellation_case mode) {
    run_scripted(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        auto sock = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(sock.lowest_layer());
        (void)co_await read_http_head(sock);
        co_await write_bytes(sock, "HTTP/1.1 302 Found\r\nContent-Length: 0\r\nLocation: http://127.0.0.1:8123/next\r\n\r\n");
        (void)co_await drain_until_error(sock);
    },
        [](http_client_config& cfg) {
        cfg.versions_ = {.http2_ = false};
    },
        [mode](http_client& client, scripted_origin&, const worker_ref& worker) -> task<void> {
        stop_source stop;
        worker_signal changed(worker);
        bool entered = false;
        bool exited = false;
        bool finished = false;
        task_group requests(worker);
        auto req = client.executor().with_options({.timeout_ = mode == cancellation_case::timeout ? 200ms : 2s, .stop_token_ = stop.token()}).get("/redirect");
        req.on_redirect([&](const http_client_redirect_hop& hop, stop_token token) -> task<bool> {
            entered = true;
            changed.notify();
            EXPECT_EQ(hop.target_origin().port(), 8123);
            EXPECT_EQ(co_await sleep_for(worker, 10s, token), sleep_status::cancelled);
            exited = true;
            co_return true;
        });
        requests.spawn([](http_client_request r, cancellation_case m, bool& ex, bool& fin, worker_signal& sig) -> task<void> {
            const auto res = co_await std::move(r).send();
            EXPECT_FALSE(res.has_value());
            if (!res) {
                EXPECT_EQ(res.error().code(), m == cancellation_case::timeout ? std::make_error_code(std::errc::timed_out) : std::make_error_code(std::errc::operation_canceled));
                EXPECT_NE(res.error().connection_info(), nullptr);
                EXPECT_TRUE(ex);
            }
            fin = true;
            sig.notify();
        }(std::move(req), mode, exited, finished, changed));
        while (!entered && !finished) {
            co_await changed.wait();
        }
        if (entered && mode == cancellation_case::caller_stop) {
            stop.request_stop();
        } else if (entered && mode == cancellation_case::owner_close) {
            client.request_stop();
        } else if (entered && mode == cancellation_case::origin_removed) {
            EXPECT_TRUE(client.remove("default"));
        }
        co_await requests.join();
        EXPECT_TRUE(entered && exited);
    });
}

}  // namespace ruvia::test::dynamic_origin_tests

TEST(Ruvia, http_client_dynamic_origins_atomically_replace_and_retire_cold_operations) {
    using namespace ruvia::test::dynamic_origin_tests;
    {
        decltype(auto) io = ruvia::test::new_test_io_context();
        auto attachment = ruvia::worker_attachment(io);
        ruvia::http_client non_worker(attachment.worker(), {.base_url_ = "http://127.0.0.1:8001"});
        EXPECT_THROW((void)non_worker.upsert({.base_url_ = "http://127.0.0.1:8002"}), std::logic_error);
        EXPECT_THROW((void)non_worker.remove("default"), std::logic_error);
        ruvia::test::run_worker_tasks(attachment, [](ruvia::http_client& c) -> ruvia::task<void> {
            co_await c.shutdown();
        }(non_worker));
    }

    ruvia::test::run_on_loop([](const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        return [](ruvia::worker_ref loop_ref, ruvia::worker_ref worker_val) -> ruvia::task<void> {
            std::optional<ruvia::http_executor> expired_ref;
            std::optional<ruvia::task<tl::expected<ruvia::http_client_response, ruvia::http_client_failure>>> expired_send;
            std::optional<ruvia::task<tl::expected<ruvia::http_client_exchange, ruvia::http_client_failure>>> expired_upload;
            std::optional<ruvia::task<tl::expected<ruvia::http_client_tunnel_result, ruvia::http_client_failure>>> expired_tunnel;
            {
                ruvia::http_client client(loop_ref, std::span<const ruvia::http_client_config>{});
                std::string alias = "default", url = "http://127.0.0.1:8001";
                auto update = client.upsert({.alias_ = alias, .base_url_ = url});
                alias = "changed";
                url = "http://127.0.0.1:8999";
                co_await std::move(update);
                auto original = client.executor();
                EXPECT_EQ(original.port(), 8001);
                auto cold_send = original.get("/cold").send();
                auto cold_upload = original.post("/cold-upload").upload();
                auto cold_tunnel = client.executor().connect("127.0.0.1:8001").open();

                EXPECT_THROW((void)client.upsert({.base_url_ = "http://127.0.0.1:8002/path"}), std::invalid_argument);
                EXPECT_THROW((void)client.upsert({.alias_ = "", .base_url_ = "http://127.0.0.1:8002"}), std::invalid_argument);
                EXPECT_THROW((void)client.remove(""), std::invalid_argument);
                EXPECT_FALSE(client.remove("missing"));

                co_await client.upsert({.alias_ = "unchanged", .base_url_ = "http://127.0.0.1:8003"});
                co_await client.upsert({.base_url_ = "http://127.0.0.1:8002"});
                EXPECT_EQ(client.executor().port(), 8002);
                EXPECT_EQ(original.port(), 8001);
                EXPECT_EQ(co_await client_error_code(std::move(cold_send)), ruvia::make_error_code(ruvia::http_client_errc::closing));
                EXPECT_EQ(co_await client_error_code(std::move(cold_upload)), ruvia::make_error_code(ruvia::http_client_errc::closing));
                EXPECT_EQ(co_await client_error_code(std::move(cold_tunnel)), ruvia::make_error_code(ruvia::http_client_errc::closing));

                auto removed_send = client.executor().get("/removed").send();
                EXPECT_TRUE(client.remove("default"));
                EXPECT_FALSE(client.remove("default"));
                EXPECT_THROW((void)client.executor("default"), std::system_error);
                EXPECT_EQ(client.executor().port(), 8003);
                EXPECT_EQ(co_await client_error_code(std::move(removed_send)), ruvia::make_error_code(ruvia::http_client_errc::closing));

                // Retired origin resources release only after last handle & cold borrow drop.
                ruvia::worker_signal retired(worker_val);
                bool destroyed = false;
                std::weak_ptr<observed_configuration> observed;
                {
                    auto marker = std::make_shared<observed_configuration>(retired, destroyed);
                    observed = marker;
                    co_await client.upsert({.base_url_ = "http://127.0.0.1:8004", .address_validator_ = std::make_shared<const ruvia::http_client_address_validator>([marker](const ruvia::ip_address&, ruvia::port_number) {
                        return marker != nullptr;
                    })});
                }
                std::optional<ruvia::http_executor> old(client.executor());
                std::optional<ruvia::task<tl::expected<ruvia::http_client_exchange, ruvia::http_client_failure>>> cold_pin(old->post("/cold").upload());
                EXPECT_TRUE(client.remove("default"));
                EXPECT_FALSE(observed.expired());
                old.reset();
                EXPECT_FALSE(observed.expired());
                cold_pin.reset();
                while (!destroyed) {
                    co_await retired.wait();
                }
                EXPECT_TRUE(observed.expired());

                expired_ref.emplace(client.executor("unchanged"));
                expired_send.emplace(expired_ref->get("/cold").send());
                expired_upload.emplace(expired_ref->post("/cold-upload").upload());
                expired_tunnel.emplace(expired_ref->connect("127.0.0.1:8003").open());
                co_await client.shutdown();
                EXPECT_THROW((void)client.upsert({.base_url_ = "http://127.0.0.1:8005"}), std::system_error);
                EXPECT_THROW((void)client.remove("unchanged"), std::system_error);
            }
            EXPECT_THROW((void)expired_ref->port(), std::logic_error);
            EXPECT_TRUE(co_await throws_on_await<std::logic_error>(std::move(*expired_send)));
            EXPECT_TRUE(co_await throws_on_await<std::logic_error>(std::move(*expired_upload)));
            EXPECT_TRUE(co_await throws_on_await<std::logic_error>(std::move(*expired_tunnel)));
        }(loop, worker);
    });
}

TEST(Ruvia, http_client_dynamic_origins_preserve_cookies_refresh_idle_limit_and_cancel_live_requests) {
    using namespace ruvia::test::dynamic_origin_tests;
    // 1. Preserve fallback pool & cookies while refreshing selected alias idle limit.
    ruvia::test::run_on_loop([](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        return [](asio::io_context& io_ref, ruvia::worker_ref loop_ref, ruvia::worker_ref worker_val) -> ruvia::task<void> {
            scripted_origin fallback(io_ref, worker_val);
            scripted_origin selected(io_ref, worker_val);
            std::vector<std::string> fallback_reqs;
            fallback.start([](scripted_origin& fb, std::vector<std::string>& reqs) -> asio::awaitable<void> {
                auto sock = co_await fb.acceptor().async_accept(asio::use_awaitable);
                auto watched = fb.watch_scoped(sock.lowest_layer());
                std::string buf;
                for (int i = 0; i < 2; ++i) {
                    reqs.push_back(co_await read_http_head(sock, buf));
                    co_await write_bytes(sock, "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nX-Origin: fallback\r\nSet-Cookie: stable=1; Path=/\r\n\r\n");
                }
                (void)co_await drain_until_error(sock);
            }(fallback, fallback_reqs));
            selected.start([](scripted_origin& sel) -> asio::awaitable<void> {
                for (int i = 0; i < 3; ++i) {
                    auto sock = co_await sel.acceptor().async_accept(asio::use_awaitable);
                    auto watched = sel.watch_scoped(sock.lowest_layer());
                    (void)co_await read_http_head(sock);
                    co_await write_bytes(sock, "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nX-Origin: selected\r\n\r\n");
                    (void)co_await drain_until_error(sock);
                }
            }(selected));
            const auto fb_url = fallback.url();
            const auto sel_url = selected.url();
            const auto get_origin = [](ruvia::http_executor ref, std::string_view path, std::string_view expected, bool reused) -> ruvia::task<std::uint64_t> {
                auto r = unwrap_client(co_await ref.get(path).send());
                EXPECT_EQ(r.header("X-Origin"), expected);
                EXPECT_EQ(r.connection_info().reused_, reused);
                co_return r.connection_info().id_;
            };
            ruvia::http_client_config cfg{.alias_ = "fallback", .base_url_ = fb_url, .connection_limits_ = {.max_idle_http1_ = 1}, .request_timeout_ = 2s, .versions_ = {.http2_ = false}, .received_cookies_ = ruvia::http_client_received_cookie_policy::retain_and_send};
            co_await with_http_client(loop_ref, cfg, [&](ruvia::http_client& client) -> ruvia::task<void> {
                const auto fb_id = co_await get_origin(client.executor(), "/initial", "fallback", false);
                cfg.alias_ = "default";
                cfg.base_url_ = sel_url;
                co_await client.upsert(cfg);
                const auto sel_id = co_await get_origin(client.executor(), "/selected", "selected", false);
                const auto retired = client.executor();
                EXPECT_EQ(retired.stats().idle_connections_, 1U);
                cfg.connection_limits_.max_idle_http1_ = 0;
                co_await client.upsert(cfg);
                const auto ref_id = co_await get_origin(client.executor(), "/refreshed", "selected", false);
                EXPECT_NE(ref_id, sel_id);
                EXPECT_EQ(client.executor().stats().idle_connections_, 0U);
                EXPECT_NE(co_await get_origin(client.executor(), "/no-reuse", "selected", false), ref_id);
                EXPECT_TRUE(client.remove("default"));
                EXPECT_EQ(co_await get_origin(client.executor(), "/revisited", "fallback", true), fb_id);
                EXPECT_EQ(retired.stats().open_connections_, 0U);
            });
            fallback.stop_accepting();
            selected.stop_accepting();
            co_await fallback.join();
            co_await selected.join();
            EXPECT_EQ(fallback_reqs.size(), 2U);
            if (fallback_reqs.size() == 2U) {
                EXPECT_NE(fallback_reqs[1].find("stable=1"), std::string::npos);
            }
        }(io, loop, worker);
    });

    // 2. Live request cancelled & joined on alias replacement.
    bool closed = false;
    run_scripted(
        [&closed](scripted_origin& origin) -> asio::awaitable<void> {
        auto sock = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(sock.lowest_layer());
        (void)co_await read_http_head(sock);
        origin.advance();
        const auto ec = co_await drain_until_error(sock);
        closed = ec == asio::error::eof || ec == asio::error::connection_reset;
    },
        [](ruvia::http_client_config&) {},
        [](ruvia::http_client& client, scripted_origin& origin, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::task_group requests(worker);
        requests.spawn([](ruvia::http_client& c) -> ruvia::task<void> {
            EXPECT_EQ(co_await client_error_code(c.executor().get("/pending").send()), ruvia::make_error_code(ruvia::http_client_errc::closing));
        }(client));
        co_await origin.reach(1);
        co_await client.upsert({.base_url_ = "http://127.0.0.1:8002"});
        co_await requests.join();
        EXPECT_EQ(client.executor().port(), 8002);
    });
    EXPECT_TRUE(closed);
}

TEST(Ruvia, http_client_redirect_policy_can_register_an_origin_and_remains_fail_closed) {
    using namespace ruvia::test::dynamic_origin_tests;
    ruvia::test::run_on_loop([](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        return [](asio::io_context& io_ref, ruvia::worker_ref loop_ref, ruvia::worker_ref worker_val) -> ruvia::task<void> {
            scripted_origin target(io_ref, worker_val);
            scripted_origin source(io_ref, worker_val);
            std::vector<std::string> target_reqs;
            target.start([](scripted_origin& tgt, std::vector<std::string>& reqs) -> asio::awaitable<void> {
                auto sock = co_await tgt.acceptor().async_accept(asio::use_awaitable);
                auto watched = tgt.watch_scoped(sock.lowest_layer());
                reqs.push_back(co_await read_http_head(sock));
                co_await write_bytes(sock, http_ok(""));
                (void)co_await drain_until_error(sock);
            }(target, target_reqs));
            const auto target_url = target.url();
            const auto redirect = "HTTP/1.1 302 Found\r\nContent-Length: 0\r\nLocation: " + target_url + "/destination\r\n\r\n";
            source.start([](scripted_origin& src, std::string redir) -> asio::awaitable<void> {
                auto sock = co_await src.acceptor().async_accept(asio::use_awaitable);
                auto watched = src.watch_scoped(sock.lowest_layer());
                std::string buf;
                for (int i = 0; i < 4; ++i) {
                    (void)co_await read_http_head(sock, buf);
                    co_await write_bytes(sock, redir);
                }
                (void)co_await drain_until_error(sock);
            }(source, redirect));
            const auto source_url = source.url();
            co_await with_http_client(loop_ref, {.base_url_ = source_url, .request_timeout_ = 2s, .versions_ = {.http2_ = false}}, [&](ruvia::http_client& client) -> ruvia::task<void> {
                EXPECT_EQ(unwrap_client(co_await client.executor().get("/a").send()).status().value(), 302U);
                EXPECT_EQ(unwrap_client(co_await client.executor().get("/b").on_redirect([](const ruvia::http_client_redirect_hop&, ruvia::stop_token) -> ruvia::task<bool> {
                    co_return true;
                }).send())
                              .status()
                              .value(),
                    302U);
                EXPECT_TRUE(target_reqs.empty());

                auto req = client.executor().get("/c");
                req.set_header("Authorization", "Bearer private").set_header("Proxy-Authorization", "Basic private").set_header("Cookie", "source=private");
                req.on_redirect([&](const ruvia::http_client_redirect_hop& hop, ruvia::stop_token stop) -> ruvia::task<bool> {
                    EXPECT_EQ(hop.target_origin().host(), "127.0.0.1");
                    co_await client.upsert({.alias_ = "discovered", .base_url_ = target_url, .versions_ = {.http2_ = false}}, {.stop_token_ = std::move(stop)});
                    co_return true;
                });
                EXPECT_EQ(unwrap_client(co_await std::move(req).send()).status().value(), 200U);
                EXPECT_EQ(unwrap_client(co_await client.executor().get("/d").on_redirect([](const ruvia::http_client_redirect_hop&, ruvia::stop_token) -> ruvia::task<bool> {
                    co_return false;
                }).send())
                              .status()
                              .value(),
                    302U);
            });
            source.stop_accepting();
            target.stop_accepting();
            co_await source.join();
            co_await target.join();
            EXPECT_EQ(target_reqs.size(), 1U);
            if (!target_reqs.empty()) {
                EXPECT_TRUE(target_reqs.front().starts_with("GET /destination HTTP/1.1\r\n"));
                EXPECT_EQ(target_reqs.front().find("private"), std::string::npos);
            }
        }(io, loop, worker);
    });
}

TEST(Ruvia, http_client_removing_origin_cancels_pending_redirect_policy) {
    using namespace ruvia::test::dynamic_origin_tests;
    exercise_redirect_policy_cancellation(cancellation_case::origin_removed);
}

TEST(Ruvia, http_client_tls_upsert_preparation_and_cancellation) {
    using namespace ruvia::test::dynamic_origin_tests;
    ruvia::test::tls_identity identity("localhost");
    const auto encrypted_key = identity.private_key_file().parent_path() / "encrypted.pem";
    const std::string password("secret\0part", 11);
    {
        std::unique_ptr<BIO, decltype(&BIO_free)> output(BIO_new_file(encrypted_key.string().c_str(), "w"), BIO_free);
        ASSERT_NE(output, nullptr);
        ASSERT_EQ(PEM_write_bio_PrivateKey(output.get(), SSL_CTX_get0_privatekey(identity.context_.native_handle()), EVP_aes_256_cbc(), reinterpret_cast<const unsigned char*>(password.data()), static_cast<int>(password.size()), nullptr, nullptr), 1);
    }
    ruvia::blocking_pool blocking({.thread_count_ = 1});
    ruvia::test::run_on_loop([&](const ruvia::worker_ref& loop) -> ruvia::task<void> {
        return [](ruvia::worker_ref loop_ref, const std::filesystem::path& ca, const std::filesystem::path& key_path, const std::string& pwd) -> ruvia::task<void> {
            co_await with_http_client(loop_ref, {.base_url_ = "http://127.0.0.1:8001"}, [&](ruvia::http_client& client) -> ruvia::task<void> {
                std::string alias = "secure", url = "https://localhost:8443";
                ruvia::http_client_config cfg{.alias_ = alias, .base_url_ = url};
                cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = ca};
                cfg.tls_.options_.identity_ = ruvia::tls_identity_config{
                    .source_ = ruvia::tls_identity_files{.certificate_chain_file_ = ca, .private_key_file_ = key_path},
                    .private_key_password_ = pwd,
                };
                auto update = client.upsert(cfg);
                alias = "overwritten";
                url = "http://127.0.0.1:8999";
                cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = key_path.parent_path() / "missing.pem"};
                cfg.tls_.options_.identity_->private_key_password_ = "wrong";
                co_await std::move(update);
                EXPECT_EQ(client.executor("secure").port(), 8443);
                cfg.alias_ = "secure";
                cfg.base_url_ = "https://localhost:9443";
                EXPECT_TRUE(co_await throws_on_await<std::exception>(client.upsert(cfg)));
                EXPECT_EQ(client.executor("secure").port(), 8443);
            });
        }(loop, identity.ca_file_, encrypted_key, password);
    }, {.blocking_pool_ = &blocking});
    blocking.join();

    ruvia::test::run_on_loop([](const ruvia::worker_ref& loop) -> ruvia::task<void> {
        return [](ruvia::worker_ref loop_ref) -> ruvia::task<void> {
            ruvia::http_client client(loop_ref, {.base_url_ = "http://127.0.0.1:8001"});
            EXPECT_TRUE(co_await throws_on_await<ruvia::blocking_operation_rejected>(client.upsert({.base_url_ = "https://localhost:8443"})));
            auto cold = client.upsert({.base_url_ = "https://localhost:9443"});
            co_await client.shutdown();
            EXPECT_TRUE(co_await throws_on_await<std::logic_error>(std::move(cold)));
        }(loop);
    }, {.blocking_pool_ = nullptr});

    for (const auto mode : {cancellation_case::timeout, cancellation_case::caller_stop, cancellation_case::owner_close}) {
        exercise_origin_preparation_cancellation(mode);
        exercise_redirect_policy_cancellation(mode);
    }
}

namespace ruvia::test::raw_tcp {
using namespace ruvia::http_client_test;
using namespace std::chrono_literals;

class byte_peer final {
public:
    explicit byte_peer(std::size_t bytes = 0, asio::ssl::context* tls = nullptr, bool stall_handshake = false) :
        acceptor_(io_, {asio::ip::tcp::v4(), 0}),
        socket_(io_),
        timer_(io_),
        work_(asio::make_work_guard(io_)),
        bytes_(bytes),
        tls_(tls),
        stall_handshake_(stall_handshake),
        done_(asio::co_spawn(io_, serve(), asio::use_future)),
        thread_([this] {
            io_.run();
        }) {}

    ~byte_peer() {
        asio::post(io_, [this] {
            std::error_code ignored;
            acceptor_.close(ignored);
            socket_.close(ignored);
            timer_.cancel();
            work_.reset();
        });
        thread_.join();
        if (done_.valid()) {
            try {
                done_.get();
            } catch (const std::system_error&) {
            }
        }
    }

    [[nodiscard]] tcp_client_config config() const {
        return {.host_ = "127.0.0.1", .port_ = acceptor_.local_endpoint().port(), .tls_ = {.mode_ = client_tls_mode::disabled}, .connect_timeout_ = 2s, .read_timeout_ = 2s, .write_timeout_ = 2s};
    }
    [[nodiscard]] std::size_t received_bytes() const noexcept {
        return received_bytes_.load();
    }
    [[nodiscard]] int tls_version() const noexcept {
        return tls_version_.load();
    }

private:
    template <typename stream_type>
    asio::awaitable<void> exchange(stream_type& stream) {
        if (bytes_ == 0) {
            timer_.expires_after(5s);
            co_await timer_.async_wait(asio::use_awaitable);
            co_return;
        }
        std::string bytes(bytes_, '\0');
        received_bytes_ = co_await asio::async_read(stream, asio::buffer(bytes), asio::use_awaitable);
        co_await asio::async_write(stream, asio::buffer(bytes), asio::use_awaitable);
    }

    asio::awaitable<void> serve() {
        co_await acceptor_.async_accept(socket_, asio::use_awaitable);
        socket_.set_option(asio::socket_base::receive_buffer_size(4096));
        if (stall_handshake_) {
            co_await exchange(socket_);
        } else if (tls_) {
            asio::ssl::stream<asio::ip::tcp::socket&> stream(socket_, *tls_);
            co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
            tls_version_ = SSL_version(stream.native_handle());
            co_await exchange(stream);
            co_await stream.async_shutdown(asio::use_awaitable);
        } else {
            co_await exchange(socket_);
            socket_.shutdown(asio::ip::tcp::socket::shutdown_send);
        }
    }

    asio::io_context io_;
    asio::ip::tcp::acceptor acceptor_;
    asio::ip::tcp::socket socket_;
    asio::steady_timer timer_;
    asio::executor_work_guard<asio::io_context::executor_type> work_;
    std::size_t bytes_;
    asio::ssl::context* tls_;
    bool stall_handshake_;
    std::atomic<std::size_t> received_bytes_{};
    std::atomic<int> tls_version_{};
    std::future<void> done_;
    std::thread thread_;
};

template <typename fn_type>
void run_on_pool(fn_type&& fn) {
    worker_pool pool({.worker_count_ = 1});
    pool.start();
    pool.worker(0).submit(fn(pool.worker(0))).take_value().take_value();
    pool.join();
}

void expect_connect_fails(const tcp_client_config& cfg) {
    worker_pool pool({.worker_count_ = 1});
    tcp_client client(pool.worker(0), cfg);
    pool.start();
    EXPECT_FALSE(pool.worker(0).submit(client.connect()).take_value().take_value().has_value());
    pool.worker(0).submit(client.shutdown()).take_value().take_value();
    pool.join();
}

[[nodiscard]] task<void> read_all(tcp_client& client, std::string& received) {
    while (const auto bytes = unwrap_client(co_await client.read())) {
        received.append(as_chars(*bytes));
    }
}

[[nodiscard]] task<void> byte_exchange(worker_ref loop, tcp_client_config config) {
    tcp_client client(loop, config);
    check_client(co_await client.connect());
    task_group tasks(client.worker());
    std::string received;
    tasks.spawn(read_all(client, received));
    auto copied = [&] {
        const std::string tmp(5000, 'a');
        return client.write(std::string_view(tmp));
    }();
    auto moved = client.write(std::string(5000, 'b'));
    check_client(co_await std::move(copied));
    check_client(co_await std::move(moved));
    co_await tasks.join();
    EXPECT_EQ(received, std::string(5000, 'a') + std::string(5000, 'b'));
    EXPECT_FALSE(unwrap_client(co_await client.read()).has_value());
    const operation_options expired{.timeout_ = ruvia::operation_timeout(ruvia::operation_timeout::clock_type::time_point{})};
    EXPECT_EQ(co_await system_error_code(client.read(expired)), std::make_error_code(std::errc::timed_out));
    EXPECT_THROW((void)client.write("after timeout"), std::logic_error);
    co_await client.shutdown();
}

[[nodiscard]] task<void> expect_io_failure(tcp_client& client, bool writing, operation_options options, std::errc expected, std::promise<void>* started = nullptr) {
    if (started && !client.worker().post([started] {
        started->set_value();
    }).accepted()) {
        throw std::runtime_error("TCP readiness rejected");
    }
    auto operation = writing ? system_error_code(client.write(std::string(16 * 1024 * 1024, 'x'), options)) : system_error_code(client.read(options));
    EXPECT_EQ(co_await std::move(operation), std::make_error_code(expected));
}

template <typename fn_type>
void run_pool_tcp(const tcp_client_config& cfg, bool connect_first, bool shutdown_after, fn_type&& fn) {
    worker_pool pool({.worker_count_ = 1});
    tcp_client client(pool.worker(0), cfg);
    pool.start();
    if (connect_first) {
        check_client(pool.worker(0).submit(client.connect()).take_value().take_value());
    }
    fn(pool, client);
    if (shutdown_after) {
        pool.worker(0).submit(client.shutdown()).take_value().take_value();
    }
    pool.join();
}

TEST(Ruvia, tcp_client_exchanges_bytes_dns_tls_alpn_and_validation) {
    // 1. Plain + DNS localhost.
    for (const std::string_view host : {"127.0.0.1", "localhost"}) {
        byte_peer peer(10000);
        auto cfg = peer.config();
        cfg.host_ = host;
        run_on_pool([&](worker_ref loop) {
            return byte_exchange(loop, cfg);
        });
    }
    // 2. Config validation + TLS minimum_version floor + opaque ALPN.
    EXPECT_THROW(static_cast<void>(tcp_client_config{.host_ = "127.0.0.1", .port_ = 70000}), std::invalid_argument);
    EXPECT_THROW(static_cast<void>(tcp_client_config{.host_ = "127.0.0.1", .port_ = -1}), std::invalid_argument);
    {
        worker_pool pool({.worker_count_ = 1});
        EXPECT_THROW((tcp_client(pool.worker(0), {.host_ = "127.0.0.1", .tls_ = {.mode_ = client_tls_mode::disabled}})), std::invalid_argument);
        EXPECT_THROW((tcp_client(pool.worker(0), {.host_ = "127.0.0.1", .port_ = 443, .tls_ = {.options_ = {.minimum_version_ = static_cast<tls_version>(0x0301)}}})), std::invalid_argument);
        EXPECT_THROW((tcp_client(pool.worker(0), {.host_ = "127.0.0.1", .port_ = 443, .alpn_ = {""}})), std::invalid_argument);
        EXPECT_THROW((tcp_client(pool.worker(0), {.host_ = "127.0.0.1", .port_ = 443, .alpn_ = {std::string(256, 'x')}})), std::invalid_argument);
        EXPECT_THROW((tcp_client(pool.worker(0), {.host_ = "127.0.0.1", .port_ = 443, .tls_ = {.mode_ = client_tls_mode::disabled}, .alpn_ = {"embed.v1"}})), std::invalid_argument);
        pool.join();
    }
    for (const auto minimum : {tls_version::tls_1_2, tls_version::tls_1_3}) {
        for (const int version : {TLS1_2_VERSION, TLS1_3_VERSION}) {
            tls_identity server("server.example");
            ASSERT_EQ(SSL_CTX_set_min_proto_version(server.context_.native_handle(), version), 1);
            ASSERT_EQ(SSL_CTX_set_max_proto_version(server.context_.native_handle(), version), 1);
            byte_peer peer(10000, &server.context_);
            auto cfg = peer.config();
            cfg.tls_ = {.mode_ = client_tls_mode::verify_identity, .options_ = {.minimum_version_ = minimum, .trust_ = ruvia::tls_ca_file{.path_ = server.ca_file_}, .server_name_ = "server.example"}};
            if (version >= static_cast<int>(minimum)) {
                run_on_pool([&](worker_ref loop) {
                    return byte_exchange(loop, cfg);
                });
                EXPECT_EQ(peer.tls_version(), version);
            } else {
                expect_connect_fails(cfg);
                EXPECT_EQ(peer.received_bytes(), 0U);
            }
        }
    }
    for (const auto& protocol : {std::string("embed.v1"), std::string(255, 'x'), std::string("bi\0n", 4)}) {
        std::vector<unsigned char> offer{static_cast<unsigned char>(protocol.size())};
        offer.insert(offer.end(), protocol.begin(), protocol.end());
        tls_identity server("server.example");
        SSL_CTX_set_alpn_select_cb(server.context_.native_handle(), [](SSL*, const unsigned char** out, unsigned char* out_sz, const unsigned char* in, unsigned int in_sz, void* arg) -> int {
            const auto& sup = *static_cast<const std::vector<unsigned char>*>(arg);
            unsigned char* sel = nullptr;
            if (SSL_select_next_proto(&sel, out_sz, sup.data(), static_cast<unsigned int>(sup.size()), in, in_sz) != OPENSSL_NPN_NEGOTIATED) {
                return SSL_TLSEXT_ERR_ALERT_FATAL;
            }
            *out = sel;
            return SSL_TLSEXT_ERR_OK;
        }, &offer);
        byte_peer peer(4, &server.context_);
        auto cfg = peer.config();
        cfg.tls_ = {.mode_ = client_tls_mode::verify_identity, .options_ = {.trust_ = ruvia::tls_ca_file{.path_ = server.ca_file_}, .server_name_ = "server.example"}};
        cfg.alpn_ = {"h2", protocol};
        run_on_pool([&](worker_ref loop) -> task<void> {
            return [](worker_ref l, tcp_client_config c, std::string exp) -> task<void> {
                tcp_client client(l, c);
                c.alpn_ = {"not-offered"};
                check_client(co_await client.connect());
                EXPECT_EQ(client.alpn(), exp);
                check_client(co_await client.write("ALPN"));
                std::string got;
                co_await read_all(client, got);
                EXPECT_EQ(got, "ALPN");
                co_await client.shutdown();
            }(loop, cfg, protocol);
        });
    }
}

TEST(Ruvia, tcp_client_continuous_plain_reads_allow_worker_progress) {
    constexpr std::size_t payload_bytes = 1024 * 1024;
    run_with_head_peer({std::string(payload_bytes, 'x')}, [](http_client&, scripted_head_peer& peer, const worker_ref& worker) -> task<void> {
        tcp_client client(worker, {.host_ = "127.0.0.1", .port_ = peer.port(), .tls_ = {.mode_ = client_tls_mode::disabled}, .read_timeout_ = 2s});
        check_client(co_await client.connect());
        check_client(co_await client.write("GET / HTTP/1.1\r\nHost: localhost\r\n\r\n"));
        // Queue control work only after input is flowing, not while the
        // client is still waiting for the peer to begin its write.
        const auto first = unwrap_client(co_await client.read());
        if (!first) {
            throw std::runtime_error("TCP peer ended before sending data");
        }
        auto received = first->size();
        auto control_ran = std::make_shared<bool>(false);
        if (!worker.defer_completion([control_ran] {
            *control_ran = true;
        })) {
            throw std::runtime_error("cannot defer TCP control completion");
        }
        while (received < payload_bytes) {
            const auto chunk = unwrap_client(co_await client.read());
            if (!chunk) {
                throw std::runtime_error("TCP peer ended during transfer");
            }
            received += chunk->size();
        }
        EXPECT_TRUE(*control_ran);
        co_await client.shutdown();
    });
}

TEST(Ruvia, tcp_client_writev_owns_segments_and_respects_half_close) {
    const std::string expected = std::string("header:ab\0cd", 12) + "abcdefghijklmnopqrstuvwxyz0123456789:tail";
    tls_identity server("server.example");
    for (const bool tls : {false, true}) {
        byte_peer peer(expected.size(), tls ? &server.context_ : nullptr);
        auto config = peer.config();
        if (tls) {
            config.tls_ = {.mode_ = client_tls_mode::verify_identity, .options_ = {.trust_ = ruvia::tls_ca_file{.path_ = server.ca_file_}, .server_name_ = "server.example"}};
        }
        run_on_pool([&config, &expected](worker_ref loop) -> task<void> {
            tcp_client client(loop, config);
            check_client(co_await client.connect());
            auto header = [&client] {
                std::string text = "header";
                const std::array<byte_view, 3> parts{as_bytes(text), {}, as_bytes(":")};
                auto snapshot = client.write(parts);
                text.assign("mutate");
                return snapshot;
            }();
            auto batch = [&client] {
                auto owner = std::make_shared<const std::string>("[ab\0cd]", 7);
                std::vector<outbound_bytes> segments;
                segments.emplace_back(shared_bytes(owner, 1, 5));
                for (const auto c : std::string_view("abcdefghijklmnopqrstuvwxyz0123456789")) {
                    segments.emplace_back();
                    segments.emplace_back(std::string(1, c));
                }
                segments.emplace_back(":tail");
                return client.writev(std::move(segments));
            }();
            check_client(co_await client.writev({}));
            check_client(co_await std::move(header));
            check_client(co_await client.writev(std::vector<outbound_bytes>(2)));
            check_client(co_await std::move(batch));
            check_client(co_await client.finish());
            EXPECT_TRUE(co_await throws_on_await<std::logic_error>(client.writev({})));
            std::string received;
            co_await read_all(client, received);
            EXPECT_EQ(received, expected);
            co_await client.shutdown();
        });
    }
}

TEST(Ruvia, tcp_client_repeated_finish_observes_cancellation_and_deadline) {
    for (const bool cancel : {false, true}) {
        byte_peer peer;
        run_on_pool([cancel, config = peer.config()](worker_ref loop) -> task<void> {
            tcp_client client(loop, config);
            check_client(co_await client.connect());
            check_client(co_await client.finish());
            check_client(co_await client.finish());
            stop_source stop;
            auto pending = client.finish(cancel ? operation_options{.stop_token_ = stop.token()} : operation_options{.timeout_ = operation_timeout(operation_timeout::clock_type::time_point{})});
            stop.request_stop();
            EXPECT_EQ(co_await system_error_code(std::move(pending)), std::make_error_code(cancel ? std::errc::operation_canceled : std::errc::timed_out));
            EXPECT_THROW((void)client.read(), std::logic_error);
            co_await client.shutdown();
        });
    }
}

TEST(Ruvia, tcp_client_writev_honors_cancellation_and_backpressure_timeout) {
    for (const bool cancel : {false, true}) {
        byte_peer peer;
        auto config = peer.config();
        config.write_timeout_ = 30ms;
        run_on_pool([&config, cancel](worker_ref loop) -> task<void> {
            tcp_client client(loop, config);
            check_client(co_await client.connect());
            stop_source stop;
            if (cancel) {
                stop.request_stop();
            }
            auto block = std::make_shared<const std::string>(1024 * 1024, 'x');
            std::vector<outbound_bytes> segments;
            segments.reserve(32);
            for (int i = 0; i < 32; ++i) {
                segments.emplace_back(block);
            }
            const auto code = co_await system_error_code(client.writev(std::move(segments), {.timeout_ = 5s, .stop_token_ = stop.token()}));
            EXPECT_EQ(code, std::make_error_code(cancel ? std::errc::operation_canceled : std::errc::timed_out));
            co_await client.shutdown();
        });
    }
}

TEST(Ruvia, tcp_client_timeouts_overlap_cancellation_and_retired_owner) {
    for (const bool writing : {false, true}) {
        {
            byte_peer peer;
            auto cfg = peer.config();
            (writing ? cfg.write_timeout_ : cfg.read_timeout_) = 30ms;
            run_on_pool([&](worker_ref loop) -> task<void> {
                return [](worker_ref l, tcp_client_config c, bool w) -> task<void> {
                    tcp_client client(l, c);
                    check_client(co_await client.connect());
                    co_await expect_io_failure(client, w, {.timeout_ = 5s}, std::errc::timed_out);
                    co_await client.shutdown();
                }(loop, cfg, writing);
            });
        }
        {
            byte_peer peer;
            run_on_pool([&](worker_ref loop) -> task<void> {
                return [](worker_ref l, tcp_client_config c, bool w) -> task<void> {
                    tcp_client client(l, c);
                    check_client(co_await client.connect());
                    co_await run_task_group(client.worker(), [&client, w](task_group& scope) -> task<void> {
                        scope.spawn(expect_io_failure(client, w, {.stop_token_ = scope.token()}, std::errc::operation_canceled));
                        if (w) {
                            EXPECT_TRUE(co_await throws_on_await<std::logic_error>(client.write("overlap")));
                            EXPECT_TRUE(co_await throws_on_await<std::logic_error>(client.writev({})));
                        } else {
                            EXPECT_TRUE(co_await throws_on_await<std::logic_error>(client.read()));
                        }
                        client.request_stop();
                    });
                    co_await client.shutdown();
                }(loop, peer.config(), writing);
            });
        }
        {
            byte_peer peer;
            run_pool_tcp(peer.config(), true, true, [writing](worker_pool& pool, tcp_client& client) {
                stop_source stop;
                std::promise<void> s1, s2;
                auto op1 = pool.worker(0).submit(expect_io_failure(client, writing, {.stop_token_ = stop.token()}, std::errc::operation_canceled, &s1)).take_value();
                auto op2 = pool.worker(0).submit(expect_io_failure(client, !writing, {}, std::errc::operation_canceled, &s2)).take_value();
                s1.get_future().get();
                s2.get_future().get();
                stop.request_stop();
                std::move(op1).take_value();
                std::move(op2).take_value();
            });
        }
        {
            byte_peer peer;
            run_pool_tcp(peer.config(), true, false, [writing](worker_pool& pool, tcp_client& client) {
                std::promise<void> started;
                auto op = pool.worker(0).submit(expect_io_failure(client, writing, {}, std::errc::operation_canceled, &started)).take_value();
                started.get_future().get();
                pool.request_stop();
                std::move(op).take_value();
            });
        }
    }
    // Pre-cancelled connect/read/write + TLS handshake deadline/cancel + retired owner.
    for (const int dir : {0, 1, 2}) {
        byte_peer peer;
        stop_source stop;
        stop.request_stop();
        run_on_pool([&](worker_ref loop) -> task<void> {
            return [](worker_ref l, tcp_client_config c, stop_token tok, int d) -> task<void> {
                tcp_client client(l, c);
                if (d == 0) {
                    EXPECT_EQ(co_await system_error_code(client.connect({.stop_token_ = tok})), std::make_error_code(std::errc::operation_canceled));
                } else {
                    check_client(co_await client.connect());
                    co_await expect_io_failure(client, d == 2, {.stop_token_ = tok}, std::errc::operation_canceled);
                }
                co_await client.shutdown();
            }(loop, peer.config(), stop.token(), dir);
        });
    }
    for (const bool cancelling : {false, true}) {
        tls_identity server("server.example");
        byte_peer peer(0, nullptr, true);
        auto cfg = peer.config();
        cfg.tls_ = {.mode_ = client_tls_mode::verify_identity, .options_ = {.trust_ = ruvia::tls_ca_file{.path_ = server.ca_file_}, .server_name_ = "server.example"}};
        cfg.connect_timeout_ = cancelling ? 2s : 30ms;
        run_pool_tcp(cfg, false, true, [cancelling](worker_pool& pool, tcp_client& client) {
            stop_source stop;
            auto op = pool.worker(0).submit(client.connect({.stop_token_ = stop.token()})).take_value();
            if (cancelling) {
                pool.worker(0).submit([](worker_ref w) -> task<void> {
                    (void)co_await sleep_for(w, 10ms);
                }(client.worker()))
                    .take_value()
                    .take_value();
                stop.request_stop();
            }
            const auto res = std::move(op).take_value();
            EXPECT_FALSE(res);
            if (!res) {
                EXPECT_EQ(res.error(), std::make_error_code(cancelling ? std::errc::operation_canceled : std::errc::timed_out));
            }
        });
    }
    {
        byte_peer peer;
        run_on_pool([&](worker_ref loop) -> task<void> {
            return [](worker_ref l, tcp_client_config c) -> task<void> {
                auto client = std::make_unique<tcp_client>(l, c);
                check_client(co_await client->connect());
                auto cold_w = client->write(std::string(5000, 'x'));
                auto cold_batch = client->writev(std::vector<outbound_bytes>(1));
                auto cold_r = client->read();
                auto shut = client->shutdown();
                client.reset();
                co_await std::move(shut);
                EXPECT_TRUE(co_await throws_on_await<std::logic_error>(std::move(cold_batch)));
            }(loop, peer.config());
        });
        worker_pool pool({.worker_count_ = 1});
        auto client = std::make_unique<tcp_client>(pool.worker(0), peer.config());
        auto cold = client->connect();
        client.reset();
        pool.start();
        const auto res = pool.worker(0).submit(std::move(cold)).take_value().take_value();
        EXPECT_TRUE(!res && res.error() == std::make_error_code(std::errc::operation_canceled));
        pool.join();
    }
}

TEST(Ruvia, ip_address_parsing_valid_and_rejected_inputs) {
    EXPECT_TRUE(try_parse_asio_ip_address("192.0.2.1")->is_v4());
    EXPECT_TRUE(try_parse_asio_ip_address("2001:0db8::1")->is_v6());
    const auto scoped = try_parse_asio_ip_address("fe80::1%12");
    EXPECT_TRUE(scoped && scoped->to_v6().scope_id() == 12);
    EXPECT_TRUE(try_parse_asio_ip_address("::ffff:192.0.2.1")->is_v6());
    constexpr std::string_view s = "192.0.2.1suffix";
    EXPECT_TRUE(try_parse_asio_ip_address(s.substr(0, 9)).has_value());
    EXPECT_FALSE(try_parse_asio_ip_address(s).has_value());
    for (const std::string_view bad : {std::string_view{}, std::string_view("192.0.2.1\0x", 11), std::string_view("192.0.2.1:80"), std::string_view("[::1]"), std::string_view("01.2.3.4"), std::string_view("192.0.2.256"), std::string_view("fe80::1%0"), std::string_view("fe80::1%01"), std::string_view("fe80::1%12abc"), std::string_view("fe80::1%nonexistent_ruvia_zone_id")}) {
        EXPECT_FALSE(try_parse_asio_ip_address(bad).has_value()) << bad;
    }
}

}  // namespace ruvia::test::raw_tcp

namespace happy_eyeballs_tests {
using namespace ruvia::http_client_test;
using namespace std::chrono_literals;
using tcp = asio::ip::tcp;

[[nodiscard]] std::optional<bool> localhost_first_is_v6() {
    asio::io_context io;
    tcp::resolver resolver(io);
    std::error_code ec;
    const auto addrs = resolver.resolve("localhost", "80", ec);
    if (ec || addrs.empty()) {
        return std::nullopt;
    }
    bool v4 = false, v6 = false;
    for (const auto& e : addrs) {
        v4 = v4 || e.endpoint().address().is_v4();
        v6 = v6 || e.endpoint().address().is_v6();
    }
    return (v4 && v6) ? std::optional(addrs.begin()->endpoint().address().is_v6()) : std::nullopt;
}

[[nodiscard]] tcp::endpoint loopback_ep(bool v6, std::uint16_t port) {
    return v6 ? tcp::endpoint(asio::ip::address_v6::loopback(), port) : tcp::endpoint(asio::ip::address_v4::loopback(), port);
}

void open_acceptor(tcp::acceptor& a, bool v6) {
    a.open(v6 ? tcp::v6() : tcp::v4());
    if (v6) {
        a.set_option(asio::ip::v6_only(true));
    }
}

[[nodiscard]] std::error_code bind_ipv6_loopback(tcp::acceptor& a) {
    std::error_code ec;
    a.open(tcp::v6(), ec);
    if (!ec) {
        a.set_option(asio::ip::v6_only(true), ec);
    }
    if (!ec) {
        a.bind(loopback_ep(true, 0), ec);
    }
    return ec;
}

#if defined(_WIN32)
TEST(Ruvia, http_client_tries_next_address_family_when_first_is_unavailable) {
#else
TEST(Ruvia, http_client_fast_address_failure_advances_before_regular_stagger) {
#endif
    const auto first_is_v6 = localhost_first_is_v6();
    if (!first_is_v6) {
        return;
    }
    ruvia::blocking_pool lookups({.thread_count_ = 1});
#if defined(_WIN32)
    constexpr auto connect_timeout = 2s;
#else
    constexpr auto connect_timeout = 150ms;
#endif
    ruvia::test::run_on_loop([first = *first_is_v6, connect_timeout](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        return [](asio::io_context& io_ref, ruvia::worker_ref loop_ref, ruvia::worker_ref worker_val, bool f, std::chrono::milliseconds timeout) -> ruvia::task<void> {
            tcp::acceptor listening(io_ref), unavailable(io_ref);
            std::vector<tcp::acceptor> skipped;
            for (std::size_t attempt = 0;; ++attempt) {
                open_acceptor(listening, !f);
                listening.bind(loopback_ep(!f, 0));
                listening.listen();
                open_acceptor(unavailable, f);
                std::error_code ec;
                unavailable.bind(loopback_ep(f, listening.local_endpoint().port()), ec);
                if (!ec) {
#if defined(__APPLE__)
                    // Darwin drops SYNs for a bound, non-listening socket.
                    unavailable.close();
#endif
                    break;
                }
                std::error_code ignored;
                unavailable.close(ignored);
                if (ec != asio::error::address_in_use || attempt == 64) {
                    throw std::system_error(ec, "bind");
                }
                skipped.push_back(std::move(listening));
                listening = tcp::acceptor(io_ref);
            }
            ruvia::worker_signal done(worker_val);
            bool complete = false;
            std::exception_ptr peer_fail;
            asio::co_spawn(io_ref, [](tcp::acceptor& acc) -> asio::awaitable<void> {
                auto sock = co_await acc.async_accept(asio::use_awaitable);
                (void)co_await read_http_head(sock);
                co_await write_bytes(sock, http_ok("ok", true));
            }(listening), [&](std::exception_ptr err) {
                peer_fail = std::move(err);
                complete = true;
                done.notify();
            });
            const auto url = make_url(listening.local_endpoint().port(), false, "localhost");
            co_await with_http_client(loop_ref, {.base_url_ = url, .connect_timeout_ = timeout, .request_timeout_ = 3s, .versions_ = {.http2_ = false}}, [](ruvia::http_client& client) -> ruvia::task<void> {
                auto resp = unwrap_client(co_await client.executor().get("/happy-eyeballs").send());
                EXPECT_EQ(response_text(unwrap_client(co_await resp.bytes())), "ok");
            });
            while (!complete) {
                co_await done.wait();
            }
            if (peer_fail) {
                std::rethrow_exception(peer_fail);
            }
        }(io, loop, worker, first, connect_timeout);
    }, {.blocking_pool_ = &lookups});
    lookups.join();
}

TEST(Ruvia, happy_eyeballs_fast_failure_respects_minimum_delay_and_interleaves_families) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    tcp::acceptor probe(io);
    if (const auto ec = bind_ipv6_loopback(probe)) {
        GTEST_SKIP() << "IPv6 loopback unavailable: " << ec.message();
    }
    probe.close();
    auto attachment = ruvia::worker_attachment(io);
    const auto loop = attachment.worker();
    ruvia::test::run_worker_tasks(attachment, [](asio::io_context& io_ref, ruvia::worker_ref worker) -> ruvia::task<void> {
        for (const bool first_is_v6 : {false, true}) {
            tcp::acceptor refused(io_ref), same_family(io_ref), other_family(io_ref);
            open_acceptor(refused, first_is_v6);
            open_acceptor(same_family, first_is_v6);
            open_acceptor(other_family, !first_is_v6);
            refused.bind(loopback_ep(first_is_v6, 0));
            same_family.bind(loopback_ep(first_is_v6, 0));
            other_family.bind(loopback_ep(!first_is_v6, 0));
            same_family.listen();
            other_family.listen();
            const std::array eps{refused.local_endpoint(), same_family.local_endpoint(), other_family.local_endpoint()};
            ruvia::happy_eyeballs_dialer dialer(worker, ruvia::asio_executor(worker), tcp::resolver::results_type::create(eps.begin(), eps.end(), "localhost", ""));
            const auto started = std::chrono::steady_clock::now();
            const auto res = co_await dialer.connect();
            EXPECT_GE(std::chrono::steady_clock::now() - started, 10ms);
            EXPECT_TRUE(!res.error_ && res.socket_ && res.socket_->remote_endpoint() == eps[2]);
            EXPECT_TRUE(co_await throws_on_await<std::logic_error>(dialer.connect()));
            same_family.non_blocking(true);
            tcp::socket peer(io_ref);
            std::error_code ec;
            same_family.accept(peer, ec);
            EXPECT_TRUE(ec == asio::error::would_block || ec == asio::error::try_again);
        }
    }(io, loop));
}

#if defined(__linux__)
TEST(Ruvia, happy_eyeballs_closes_the_other_in_flight_socket_before_returning) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    tcp::acceptor ipv6(io);
    if (const auto ec = bind_ipv6_loopback(ipv6)) {
        GTEST_SKIP() << "IPv6 loopback unavailable: " << ec.message();
    }
    ipv6.listen();
    tcp::acceptor ipv4(io, loopback_ep(false, 0));
    const std::array eps{ipv6.local_endpoint(), ipv4.local_endpoint()};
    auto attachment = ruvia::worker_attachment(io);
    const auto loop = attachment.worker();
    const auto worker = loop;
    asio::io_context completions;
    ruvia::happy_eyeballs_dialer dialer(worker, completions.get_executor(), tcp::resolver::results_type::create(eps.begin(), eps.end(), "localhost", ""));
    std::array peers{tcp::socket(io), tcp::socket(io)};
    auto accept_both = [](ruvia::worker_ref w, tcp::acceptor& a6, tcp::acceptor& a4, std::array<tcp::socket, 2>& ps, ruvia::happy_eyeballs_dialer& d, asio::io_context& comp) -> ruvia::task<void> {
        const std::array listeners{&a6, &a4};
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        for (std::size_t i = 0; i != 2; ++i) {
            listeners[i]->non_blocking(true);
            std::error_code ec;
            for (;;) {
                listeners[i]->accept(ps[i], ec);
                if (!ec || (ec != asio::error::would_block && ec != asio::error::try_again) || std::chrono::steady_clock::now() >= deadline) {
                    break;
                }
                (void)co_await ruvia::sleep_for(w, 1ms);
            }
            if (ec) {
                ADD_FAILURE() << ec.message();
                d.cancel();
                break;
            }
        }
        comp.poll();
    };
    auto check_winner = [](ruvia::worker_ref w, ruvia::happy_eyeballs_dialer& d, std::array<tcp::endpoint, 2> e, std::array<tcp::socket, 2>& ps) -> ruvia::task<void> {
        const auto res = co_await d.connect();
        EXPECT_TRUE(!res.error_ && res.socket_);
        if (!res.socket_) {
            co_return;
        }
        auto& loser = ps[res.socket_->remote_endpoint() == e[0] ? 1 : 0];
        loser.non_blocking(true);
        std::array<char, 1> buf{};
        std::error_code ec;
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        for (;;) {
            const auto sz = loser.read_some(asio::buffer(buf), ec);
            if ((ec != asio::error::would_block && ec != asio::error::try_again) || std::chrono::steady_clock::now() >= deadline) {
                EXPECT_EQ(sz, 0U);
                break;
            }
            (void)co_await ruvia::sleep_for(w, 1ms);
        }
        EXPECT_EQ(ec, asio::error::eof);
    };
    ruvia::test::run_worker_tasks(attachment, check_winner(worker, dialer, eps, peers), accept_both(worker, ipv6, ipv4, peers, dialer, completions));
}
#endif

}  // namespace happy_eyeballs_tests

TEST(Ruvia, host_lookup_blocking_pool_requirement_and_early_retirement) {
    using namespace ruvia::http_client_test;
    using namespace std::chrono_literals;
    {
        ruvia::worker_pool loops({.worker_count_ = 1, .blocking_pool_ = nullptr});
        EXPECT_THROW(ruvia::http_client(loops.worker(0), {.base_url_ = "http://localhost:1"}), std::invalid_argument);
        loops.join();
    }
    enum class stop_kind : std::uint8_t { timeout,
        cancellation,
        client_close,
        worker_stop };
    for (const auto kind : {stop_kind::timeout, stop_kind::cancellation, stop_kind::client_close, stop_kind::worker_stop}) {
        ruvia::blocking_pool lookups({.thread_count_ = 1});
        scoped_blocking_gate gate;
        ASSERT_TRUE(gate.block(lookups));
        std::optional<std::error_code> code;
        bool retired_before_release = false;
        std::promise<void> ready, retired;
        auto ready_f = ready.get_future(), retired_f = retired.get_future();
        ruvia::worker_pool pool({.worker_count_ = 1, .queue_capacity_ = 64, .blocking_pool_ = &lookups});
        auto root = pool.worker(0).submit([](ruvia::worker_ref loop, const ruvia::blocking_pool& lp, stop_kind k, std::optional<std::error_code>& out, bool& before_rel, std::promise<void>& rdy, std::promise<void>& ret) -> ruvia::task<void> {
            auto w = loop;
            ruvia::http_client client(loop, {.base_url_ = "http://localhost:1", .connect_timeout_ = k == stop_kind::timeout ? 30ms : 3s, .request_timeout_ = 3s, .versions_ = {.http2_ = false}});
            ruvia::stop_source stop;
            ruvia::task_group ops(w);
            ops.spawn([](ruvia::http_client& c, ruvia::stop_token tok, std::optional<std::error_code>& o) -> ruvia::task<void> {
                o = co_await client_error_code(c.executor().with_options({.stop_token_ = std::move(tok)}).get("/resolve").send());
            }(client, stop.token(), out));
            if (k != stop_kind::timeout) {
                (void)co_await ruvia::sleep_for(w, 10ms);
                if (k == stop_kind::cancellation) {
                    stop.request_stop();
                } else if (k == stop_kind::client_close) {
                    client.request_stop();
                } else {
                    rdy.set_value();
                }
            }
            co_await ops.join();
            co_await client.shutdown();
            before_rel = lp.stats().running_ == 1;
            ret.set_value();
        }(pool.worker(0), lookups, kind, code, retired_before_release, ready, retired))
                        .take_value();
        pool.start();
        if (kind == stop_kind::worker_stop) {
            EXPECT_EQ(ready_f.wait_for(2s), std::future_status::ready);
            pool.request_stop();
        }
        EXPECT_EQ(retired_f.wait_for(2s), std::future_status::ready);
        if (kind != stop_kind::worker_stop) {
            root.wait();
        }
        pool.join();
        gate.release();
        lookups.join();
        std::move(root).take_value();
        EXPECT_TRUE(retired_before_release);
        const auto expected = kind == stop_kind::timeout ? std::make_error_code(std::errc::timed_out) : (kind == stop_kind::cancellation ? std::make_error_code(std::errc::operation_canceled) : ruvia::make_error_code(ruvia::http_client_errc::closing));
        EXPECT_EQ(code, expected);
    }
}

TEST(Ruvia, http1_client_dns_retirement_aborts_half_closed_tunnel_and_releases_slot) {
    using namespace ruvia::test::dynamic_origin_tests;
    run_scripted(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        auto sock = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(sock.lowest_layer());
        (void)co_await read_http_head(sock);
        co_await write_bytes(sock, "HTTP/1.1 200 Connection Established\r\n\r\n");
        sock.shutdown(asio::ip::tcp::socket::shutdown_send);
        EXPECT_TRUE((co_await read_to_eof(sock)).empty());
        auto next = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto next_watch = origin.watch_scoped(next.lowest_layer());
        (void)co_await read_http_head(next);
        co_await write_bytes(next, http_ok("next", true));
    },
        [](ruvia::http_client_config& cfg) {
        cfg.versions_.http2_ = false;
        cfg.connection_limits_.max_open_ = 1;
        cfg.request_timeout_ = 2s;
    },
        [](ruvia::http_client& client) -> ruvia::task<void> {
        auto executor = client.executor();
        auto result = unwrap_client(co_await executor.connect("target.test:443").open());
        if (!result.tunnel()) {
            ADD_FAILURE() << "CONNECT did not establish a tunnel";
            co_return;
        }
        auto& stream = result.tunnel()->stream();
        EXPECT_FALSE(unwrap_client(co_await stream.read()));
        EXPECT_TRUE(stream.connected());
        auto pending = stream.write("not sent");
        const auto original = executor.dns_snapshot();
        executor.update_dns({ruvia::ip_endpoint(ruvia::ip_address("127.0.0.2"), executor.port())});
        EXPECT_TRUE(stream.aborted());
        const auto closing = ruvia::make_error_code(ruvia::http_client_errc::closing);
        EXPECT_EQ(co_await system_error_code(std::move(pending)), closing);
        executor.update_dns(original);
        auto next = unwrap_client(co_await executor.get("/next").send());
        EXPECT_EQ(response_text(unwrap_client(co_await next.bytes())), "next");
        EXPECT_EQ(executor.stats().failed_requests_, 1U);
        EXPECT_EQ(co_await system_error_code(stream.finish()), closing);
    });
}

TEST(Ruvia, http1_client_tunnel_half_close_and_rejected_keep_alive_connect_retirement) {
    using namespace ruvia::test::dynamic_origin_tests;
    for (unsigned mode = 0; mode != 3; ++mode) {
        std::string received;
        run_scripted(
            [mode, &received](scripted_origin& origin) -> asio::awaitable<void> {
            auto sock = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watched = origin.watch_scoped(sock.lowest_layer());
            if (mode == 2) {
                received = co_await read_to_eof(sock);
                co_return;
            }
            std::string leftover;
            const auto head = co_await read_http_head(sock, leftover);
            ruvia::http1_server_request_parser parsed;
            if (!parsed.parse(head).holds<ruvia::decode_complete>() || parsed.request().method() != "CONNECT" || parsed.request().target() != "target.test:443" || parsed.request().header("content-length") || parsed.request().header("transfer-encoding")) {
                throw std::runtime_error("invalid CONNECT head");
            }
            co_await write_bytes(sock, "HTTP/1.1 200 Connection Established\r\nX-Tunnel: owned-metadata\r\n\r\n");
            if (mode == 1) {
                co_await write_bytes(sock, std::string(100003, 's'));
                sock.shutdown(asio::ip::tcp::socket::shutdown_send);
            }
            received = co_await read_to_eof(sock, std::move(leftover));
            if (mode == 0) {
                co_await write_bytes(sock, std::string(100003, 's'));
                sock.shutdown(asio::ip::tcp::socket::shutdown_send);
            }
        },
            [](ruvia::http_client_config& cfg) {
            cfg.max_response_bytes_ = 16384;
            cfg.versions_ = {.http2_ = false};
        },
            [mode](ruvia::http_client& client) -> ruvia::task<void> {
            if (mode == 2) {
                EXPECT_EQ(co_await client_error_code(client.executor().connect("target.test:443").protocol("test-datagram").target("/datagrams").open()), ruvia::make_error_code(ruvia::http_client_errc::protocol_unavailable));
                co_return;
            }
            auto res = unwrap_client(co_await client.executor().connect("target.test:443").open());
            if (!res.tunnel()) {
                ADD_FAILURE();
                co_return;
            }
            auto tunnel = std::move(*res.tunnel());
            EXPECT_EQ(tunnel.header("x-tunnel"), "owned-metadata");
            const auto read_greeting = [](ruvia::http_client_tunnel& t) -> ruvia::task<void> {
                std::string got;
                while (auto b = unwrap_client(co_await t.stream().read())) {
                    got.append(reinterpret_cast<const char*>(b->data()), b->size());
                }
                EXPECT_EQ(got, std::string(100003, 's'));
            };
            if (mode == 1) {
                co_await read_greeting(tunnel);
            }
            const auto sent_before = client.executor().stats().plaintext_bytes_sent_;
            for (unsigned p = 0; p != 8; ++p) {
                std::string payload(16384, 't');
                auto w = tunnel.stream().write(std::string_view(payload));
                payload = "mutated";
                check_client(co_await std::move(w));
            }
            check_client(co_await tunnel.stream().finish());
            check_client(co_await tunnel.stream().finish());
            EXPECT_EQ(client.executor().stats().plaintext_bytes_sent_ - sent_before, 8U * 16384U);
            if (mode == 0) {
                co_await read_greeting(tunnel);
            }
        });
        EXPECT_EQ(received, mode == 2 ? std::string{} : std::string(8 * 16384, 't'));
    }

    unsigned accepted = 0;
    std::string after_rejection;
    run_scripted(
        [&](scripted_origin& origin) -> asio::awaitable<void> {
        for (;;) {
            std::error_code ec;
            auto sock = co_await origin.acceptor().async_accept(asio::redirect_error(asio::use_awaitable, ec));
            if (ec) {
                co_return;
            }
            auto watched = origin.watch_scoped(sock.lowest_layer());
            ++accepted;
            std::string leftover;
            const auto head = co_await read_http_head(sock, leftover);
            if (accepted == 1) {
                EXPECT_TRUE(head.starts_with("CONNECT target.test:443 HTTP/1.1\r\n"));
                co_await write_bytes(sock, "HTTP/1.1 407 Proxy Authentication Required\r\nContent-Length: 6\r\n\r\ndenied");
                after_rejection = co_await read_to_eof(sock, std::move(leftover));
            } else {
                EXPECT_TRUE(head.starts_with("GET /after HTTP/1.1\r\n"));
                co_await write_bytes(sock, http_ok("ok"));
            }
        }
    },
        [](ruvia::http_client_config& cfg) {
        cfg.connection_limits_.max_open_ = 1;
    },
        [](ruvia::http_client& client) -> ruvia::task<void> {
        {
            auto res = unwrap_client(co_await client.executor().connect("target.test:443").open());
            EXPECT_TRUE(!res.tunnel() && res.response() && res.response()->status().value() == 407U);
            if (auto* resp = res.response()) {
                EXPECT_EQ(response_text(unwrap_client(co_await resp->bytes())), "denied");
            }
        }
        auto resp = unwrap_client(co_await client.executor().get("/after").send());
        EXPECT_EQ(response_text(unwrap_client(co_await resp.bytes())), "ok");
    });
    EXPECT_EQ(accepted, 2U);
    EXPECT_TRUE(after_rejection.empty());
}

TEST(Ruvia, retired_dialing_and_scatter_gather_client_tcp_transport) {
    using namespace ruvia::test::dynamic_origin_tests;
    ruvia::test::run_on_loop([](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        return [](asio::io_context& io_ref, ruvia::worker_ref loop_ref, ruvia::worker_ref w) -> ruvia::task<void> {
            // 1. Retired resolver, dialer, and transport reject before touching hosts.
            std::optional<ruvia::dns_resolver> dead_res(std::in_place, w);
            auto q = dead_res->resolve("localhost", ruvia::port_number(80), {});
            dead_res.reset();
            EXPECT_TRUE(co_await throws_on_await<std::logic_error>(std::move(q)));
            ruvia::stop_source stop;
            std::optional<ruvia::dns_resolver> res(std::in_place, w);
            auto pend = res->resolve("localhost", ruvia::port_number(80), {}, stop.token());
            ruvia::dns_resolver moved(std::move(*res));
            res.reset();
            stop.request_stop();
            EXPECT_EQ((co_await pend).error_, asio::error::operation_aborted);
            auto expired = moved.resolve("127.0.0.1", ruvia::port_number(80), ruvia::operation_deadline((std::chrono::steady_clock::time_point::min)()));
            EXPECT_TRUE(expired.ready());
            EXPECT_EQ((co_await expired).error_, asio::error::timed_out);
            asio::ip::tcp::resolver::results_type empty;
            std::optional<ruvia::happy_eyeballs_dialer> dialer(std::in_place, w, io_ref.get_executor(), empty);
            auto dial = dialer->connect();
            dialer.reset();
            EXPECT_TRUE(co_await throws_on_await<std::logic_error>(std::move(dial)));
            asio::ssl::context tls(asio::ssl::context::tls_client);
            ruvia::client_wire_counters counters{};
            std::optional<ruvia::client_tcp_transport> dead_t(std::in_place, io_ref, tls, w, ruvia::client_tcp_endpoint{.host_ = "127.0.0.1", .port_ = ruvia::port_number(80), .tls_ = nullptr, .tcp_ = {}}, counters);
            auto r_wait = dead_t->wait_readable();
            auto conn_op = dead_t->connect({});
            dead_t.reset();
            EXPECT_THROW((void)co_await r_wait, std::logic_error);
            EXPECT_TRUE(co_await throws_on_await<std::logic_error>(std::move(conn_op)));

            // 2. Scatter-gather write >8 buffers, empty read, cancel_wait, expired finish_send.
            asio::ip::tcp::acceptor acc(io_ref, {asio::ip::address_v4::loopback(), 0});
            std::string received;
            bool peer_complete = false;
            ruvia::worker_signal peer_done(w);
            asio::co_spawn(ruvia::asio_executor(loop_ref), [](asio::ip::tcp::acceptor& a, std::string& out) -> asio::awaitable<void> {
                auto sock = co_await a.async_accept(asio::use_awaitable);
                out = co_await read_to_eof(sock);
            }(acc, received), [&](std::exception_ptr) {
                peer_complete = true;
                peer_done.notify();
            });
            ruvia::client_tcp_transport tr(io_ref, tls, w, ruvia::client_tcp_endpoint{.host_ = "127.0.0.1", .port_ = acc.local_endpoint().port(), .tls_ = nullptr, .tcp_ = {}}, counters);
            EXPECT_EQ((co_await tr.wait_readable()).code(), std::errc::not_connected);
            const auto dl = ruvia::operation_deadline(std::chrono::steady_clock::now() + 5s);
            EXPECT_TRUE((co_await tr.connect(dl)).ok());
            EXPECT_TRUE((co_await tr.read_some({}, dl)).ok());
            EXPECT_EQ((co_await tr.finish_send(ruvia::operation_deadline((std::chrono::steady_clock::time_point::min)()))).abort_, ruvia::client_abort_reason::timeout);
            asio::post(io_ref, [&tr] {
                tr.cancel_wait();
            });
            EXPECT_EQ((co_await tr.wait_readable()).code(), asio::error::operation_aborted);
            constexpr std::array<std::string_view, 10> segs{"s0-", "s1-", "s2-", "s3-", "s4-", "s5-", "s6-", "s7-", "s8-", "s9-"};
            std::array<asio::const_buffer, 10> bufs{};
            std::string expected;
            for (std::size_t i = 0; i < segs.size(); ++i) {
                bufs[i] = asio::buffer(segs[i]);
                expected.append(segs[i]);
            }
            const auto wr = co_await tr.write(std::span<const asio::const_buffer>(bufs), dl);
            EXPECT_TRUE(wr.ok() && wr.bytes_ == expected.size() && counters.sent_ == expected.size());
            tr.close();
            while (!peer_complete) {
                co_await peer_done.wait();
            }
            EXPECT_EQ(received, expected);
        }(io, loop, worker);
    });
}
