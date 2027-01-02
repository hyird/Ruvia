#include "transport/tls/client_tls.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <asio/ip/tcp.hpp>
#include <asio/read_until.hpp>
#include <asio/redirect_error.hpp>
#include <asio/ssl/context.hpp>
#include <asio/ssl/stream.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>
#include <openssl/err.h>
#include <openssl/ssl.h>

#include "content_decoding_fixture.h"
#include "http_client_fixture.h"
#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/byte_view.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_client.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/tcp_client.h"
#include "ruvia/tls_config.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"
#include "transport/asio_ip_endpoint.h"
#include "transport/dns/dns_resolver.h"
#include "worker_task_fixture.h"

namespace client_tls_tests {
using namespace ruvia::http_client_test;
using namespace ruvia::http_client_test::http_client_pool_test;
using namespace std::chrono_literals;
using tls_stream = asio::ssl::stream<asio::ip::tcp::socket>;

[[nodiscard]] std::string read_file_text(const std::filesystem::path& file_path) {
    std::ifstream in(file_path, std::ios::binary);
    if (!in) {
        throw std::runtime_error("failed to read test file");
    }
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

template <typename fn_type>
void run_dns_loop(fn_type&& fn, std::size_t queue_capacity = 8) {
    ruvia::blocking_pool lookups({.thread_count_ = 1, .queue_capacity_ = queue_capacity});
    ruvia::test::run_on_loop([&](const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        if constexpr (std::is_invocable_v<fn_type&, const ruvia::worker_ref&, const ruvia::worker_ref&, ruvia::blocking_pool&>) {
            return fn(loop, worker, lookups);
        } else {
            (void)loop;
            return fn(worker, lookups);
        }
    }, {.blocking_pool_ = &lookups});
    lookups.join();
}

ruvia::task<void> run_dns_query(ruvia::dns_resolver& r, std::string_view host, ruvia::dns_resolve_mode mode, unsigned& count, ruvia::worker_signal& sig, std::error_code* error_out = nullptr) {
    ++count;
    sig.notify();
    auto op = r.resolve(host, 80, {}, {.mode_ = mode});
    EXPECT_FALSE(op.ready());
    const auto result = co_await op;
    if (error_out != nullptr) {
        *error_out = result.error_;
    } else {
        EXPECT_TRUE(!result.error_ && !result.addresses_.empty());
    }
}

void exercise_tls_response_retirement(bool join_before_reuse) {
    ruvia::test::tls_identity identity("localhost");
    const std::string large(262163, 'b');
    const std::array<std::string_view, 2> expected{"fresh connection body", "healthy reused body"};
    unsigned connections = 0;
    unsigned requests = 0;
    bool cancelled_socket_closed = false;
    run_scripted(
        [&](scripted_origin& origin) -> asio::awaitable<void> {
        {
            tls_stream stream(co_await origin.acceptor().async_accept(asio::use_awaitable), identity.context_);
            auto watched = origin.watch_scoped(stream.lowest_layer());
            ++connections;
            co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
            (void)co_await read_http_head(stream);
            ++requests;
            const auto response = http_ok(large);
            std::error_code error;
            co_await asio::async_write(stream, asio::buffer(response), asio::redirect_error(asio::use_awaitable, error));
            error = co_await drain_until_error(stream);
            cancelled_socket_closed = error == asio::error::eof || error == asio::error::connection_reset || error == asio::ssl::error::stream_truncated;
        }
        tls_stream stream(co_await origin.acceptor().async_accept(asio::use_awaitable), identity.context_);
        auto watched = origin.watch_scoped(stream.lowest_layer());
        ++connections;
        co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
        std::string buf;
        for (const auto body : expected) {
            (void)co_await read_http_head(stream, buf);
            ++requests;
            co_await write_bytes(stream, http_ok(body));
        }
    },
        [&](ruvia::http_client_config& cfg, const scripted_origin& origin, std::string& url) {
        url = origin.url(true, "localhost");
        cfg.base_url_ = url;
        cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_};
        cfg.max_response_bytes_ = 8192;
    },
        [&, join_before_reuse](ruvia::http_client& client, scripted_origin&, asio::io_context& io, const ruvia::worker_ref&) -> ruvia::task<void> {
        ruvia::stop_source cancellation;
        {
            auto response = unwrap_client(co_await client.executor().with_options({.stop_token_ = cancellation.token()}).get("/partial").send());
            const auto first = unwrap_client(co_await response.body().read_text());
            EXPECT_TRUE(first && !first->empty() && first->size() < large.size() && std::ranges::all_of(*first, [](char v) {
                return v == 'b';
            }));
            cancellation.request_stop();
            // Cancellation must not invalidate a previously returned borrow.
            EXPECT_TRUE(std::ranges::all_of(*first, [](char v) {
                return v == 'b';
            }));
        }
        if (join_before_reuse) {
            while (client.executor().stats().in_flight_requests_ != 0) {
                co_await yield_turns(io, 1);
            }
            EXPECT_EQ(client.executor().stats().failed_requests_, 1U);
        }
        for (const auto body : expected) {
            auto response = unwrap_client(co_await client.executor().get("/next?exact=body").send());
            EXPECT_EQ(response.protocol_version(), ruvia::http_protocol_version::http11);
            EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), body);
            EXPECT_FALSE(unwrap_client(co_await response.body().read()).has_value());
        }
        EXPECT_EQ(client.executor().stats().failed_requests_, 1U);
    });
    EXPECT_TRUE(cancelled_socket_closed && connections == 2U && requests == 3U);
}

TEST(Ruvia, http1_tls_partial_response_cancellation_retires_transport_and_preserves_healthy_reuse) {
    exercise_tls_response_retirement(true);
    exercise_tls_response_retirement(false);
}

// RFC 9112 §9.8: only close_notify ends a close-delimited body over TLS.
TEST(Ruvia, http1_tls_close_delimited_response_requires_close_notify) {
    for (const bool close_notify : {true, false}) {
        ruvia::test::tls_identity identity("localhost");
        run_scripted(
            [&, close_notify](scripted_origin& origin) -> asio::awaitable<void> {
            tls_stream stream(co_await origin.acceptor().async_accept(asio::use_awaitable), identity.context_);
            auto watched = origin.watch_scoped(stream.lowest_layer());
            co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
            (void)co_await read_http_head(stream);
            co_await write_bytes(stream, "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\npartial");
            std::error_code ignored;
            if (close_notify) {
                co_await stream.async_shutdown(asio::redirect_error(asio::use_awaitable, ignored));
            } else {
                stream.next_layer().shutdown(asio::ip::tcp::socket::shutdown_send, ignored);
                (void)co_await drain_until_error(stream.next_layer());
            }
        },
            [&](ruvia::http_client_config& cfg, const scripted_origin& origin, std::string& url) {
            url = origin.url(true, "localhost");
            cfg.base_url_ = url;
            cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_};
        },
            [close_notify](ruvia::http_client& client) -> ruvia::task<void> {
            auto response = unwrap_client(co_await client.executor().get("/close-delimited").send());
            if (close_notify) {
                EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), "partial");
            } else {
                EXPECT_EQ(co_await client_error_code(response.bytes()), ruvia::make_error_code(ruvia::http_client_errc::io_error));
            }
        });
    }
}

TEST(Ruvia, client_tls_validation_and_trust_file_errors) {
    for (const auto host : std::array{std::string_view{"."}, std::string_view{"bad..example"}, std::string_view{"host\0.invalid", 13}}) {
        EXPECT_THROW((ruvia::native_tls_context_scope{host, ruvia::max_outgoing_tls_records}), std::invalid_argument);
    }
    const ruvia::client_tls_config_storage unprepared_default(ruvia::client_tls_config{});
    EXPECT_THROW((ruvia::native_tls_context_scope{"example.com", unprepared_default}), std::logic_error);
    const ruvia::client_tls_config_storage custom_ca_storage(ruvia::client_tls_config{.options_ = {.trust_ = ruvia::tls_ca_file{.path_ = std::filesystem::path("nonexistent-ca.pem")}}});
    EXPECT_THROW((ruvia::native_tls_context_scope{"example.com", custom_ca_storage}), std::logic_error);
    const ruvia::client_tls_config_storage disabled_storage(ruvia::client_tls_config{.mode_ = ruvia::client_tls_mode::disabled});
    EXPECT_NO_THROW((ruvia::native_tls_context_scope{"example.com", disabled_storage}));

    const std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> ctx(SSL_CTX_new(TLS_client_method()), &SSL_CTX_free);
    ASSERT_TRUE(ctx);
    const std::unique_ptr<SSL, decltype(&SSL_free)> stream(SSL_new(ctx.get()), &SSL_free);
    ASSERT_TRUE(stream);
    for (const auto host : std::array{std::string_view{}, std::string_view{"."}, std::string_view{"bad..example"}, std::string_view{"host\0.invalid", 13}}) {
        EXPECT_EQ(ruvia::prepare_client_tls_stream(*stream, host, {}), ruvia::client_tls_setup_error::sni_failed);
    }

    const ruvia::test::scoped_temp_directory dir("ruvia-tls-missing-trust-file");
    const auto missing = ruvia::make_tls_file_name(dir.path() / "missing.pem");
    EXPECT_THROW((void)ruvia::tls_trust_store::load_file(ruvia::tls_file_name_c_str(missing)), std::system_error);
    EXPECT_EQ(ERR_peek_error(), 0UL);
    ERR_clear_error();
}

// RFC 9110 §4.3.4 / RFC 9525 §6.3: DNS names match only DNS-ID SANs and whole-label wildcards.
TEST(Ruvia, http_client_tls_matches_dns_names_only_against_dns_id_subject_alt_names) {
    struct identity_case final {
        const char* cn_;
        std::string san_;
        const char* sni_;
        bool accepted_;
    };
    for (const auto& tc : std::array{
             identity_case{"localhost", {}, "localhost", false},
             identity_case{"www.example.com", "DNS:w*.example.com", "www.example.com", false},
             identity_case{"www.example.com", "DNS:*.example.com", "www.example.com.", true},
         }) {
        ruvia::test::tls_identity identity(tc.cn_, tc.san_);
        bool peer_handshake_completed = false;
        run_scripted(
            [&](scripted_origin& origin) -> asio::awaitable<void> {
            tls_stream stream(co_await origin.acceptor().async_accept(asio::use_awaitable), identity.context_);
            auto watched = origin.watch_scoped(stream.lowest_layer());
            std::error_code error;
            co_await stream.async_handshake(asio::ssl::stream_base::server, asio::redirect_error(asio::use_awaitable, error));
            if (!error) {
                peer_handshake_completed = true;
                (void)co_await read_http_head(stream);
                co_await write_bytes(stream, http_ok("ok", true));
                co_await stream.async_shutdown(asio::redirect_error(asio::use_awaitable, error));
            }
        },
            [&](ruvia::http_client_config& cfg, const scripted_origin& origin, std::string& url) {
            url = origin.url(true);
            cfg.base_url_ = url;
            cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_};
            cfg.tls_.options_.server_name_ = tc.sni_;
        },
            [&](ruvia::http_client& client) -> ruvia::task<void> {
            auto res = co_await client.executor().get("/identity").send();
            EXPECT_EQ(res.has_value(), tc.accepted_);
            if (res) {
                (void)unwrap_client(co_await res->bytes());
            }
        });
        EXPECT_EQ(peer_handshake_completed, tc.accepted_);
    }
}

TEST(Ruvia, dns_lookup_classifies_only_complete_literals_or_valid_hostnames) {
    EXPECT_FALSE(ruvia::client_host_needs_lookup("127.0.0.1"));
    EXPECT_FALSE(ruvia::client_host_needs_lookup("::1"));
    EXPECT_TRUE(ruvia::client_host_needs_lookup("localhost."));
    for (const auto host : std::array<std::string_view, 6>{"", "-bad.example", "server:80", "[::1]", "256.0.0.1", {"host\0name", 9}}) {
        EXPECT_THROW((void)ruvia::client_host_needs_lookup(host), std::invalid_argument);
    }
    const std::string overlong_host(1100, 'a');
    run_dns_loop([&](const ruvia::worker_ref& worker, ruvia::blocking_pool&) -> ruvia::task<void> {
        ruvia::dns_resolver resolver(worker);
        const auto resolved = co_await resolver.resolve(overlong_host, 443, {});
        EXPECT_TRUE(static_cast<bool>(resolved.error_) && resolved.addresses_.empty());
    });
}

TEST(Ruvia, dns_cache_lru_search_names_and_negative_keys) {
    run_dns_loop([](const ruvia::worker_ref& worker, ruvia::blocking_pool&) -> ruvia::task<void> {
        // LRU eviction after hit.
        ruvia::dns_resolver lru(worker, {.cache_ = {.max_entries_ = 2}});
        for (const auto port : {80, 81, 82}) {
            auto pending = lru.resolve("localhost", port, {});
            EXPECT_FALSE(pending.ready());
            EXPECT_FALSE((co_await pending).error_);
            if (port == 81) {
                EXPECT_TRUE(lru.resolve("LOCALHOST", 80, {}).ready());
            }
        }
        EXPECT_TRUE(lru.resolve("localhost", 80, {}).ready());
        EXPECT_FALSE(lru.resolve("localhost", 81, {}).ready());
        EXPECT_TRUE(lru.resolve("localhost", 82, {}).ready());

        // Search names vs absolute names & invalidation.
        ruvia::dns_resolver resolver(worker);
        EXPECT_FALSE(resolver.resolve("localhost.", 80, {}).ready());
        resolver.invalidate_cache("LOCALHOST.");
        EXPECT_TRUE(resolver.resolve("LOCALHOST", 80, {}).ready());
        resolver.invalidate_cache("LOCALHOST");
        EXPECT_FALSE(resolver.resolve("localhost", 80, {}).ready());

        // Negative cache preserves complete host + lookup options.
        std::string host(300, 'a');
        host.append("\0x", 2);
        const ruvia::dns_resolve_options ipv4{.family_ = ruvia::dns_address_family::ipv4};
        auto neg = resolver.resolve(host, 443, {}, ipv4);
        EXPECT_FALSE(neg.ready());
        const auto res = co_await neg;
        EXPECT_EQ(res.error_, asio::error::invalid_argument);
        host.front() = 'A';
        auto hit = resolver.resolve(host, 443, {}, ipv4);
        EXPECT_TRUE(hit.ready());
        EXPECT_EQ((co_await hit).error_, res.error_);
        EXPECT_FALSE(resolver.resolve(host, 443, {}).ready());
        EXPECT_FALSE(resolver.resolve(host, 443, {}, {.family_ = ipv4.family_, .preference_ = ruvia::dns_family_preference::ipv4_first}).ready());
        host.back() = 'y';
        EXPECT_FALSE(resolver.resolve(host, 443, {}, ipv4).ready());
    });
}

TEST(Ruvia, dns_disabled_cache_leaves_shared_entries_intact) {
    run_dns_loop([](const ruvia::worker_ref& worker, ruvia::blocking_pool&) -> ruvia::task<void> {
        ruvia::dns_resolver cached(worker);
        auto first = cached.resolve("localhost", 80, {});
        EXPECT_FALSE(first.ready());
        EXPECT_FALSE((co_await first).error_);

        ruvia::dns_resolver disabled(worker, {.cache_ = {.enabled_ = false}});
        auto uncached = disabled.resolve("localhost", 80, {});
        EXPECT_FALSE(uncached.ready());
        EXPECT_FALSE((co_await uncached).error_);
        EXPECT_TRUE(cached.resolve("localhost", 80, {}).ready());

        ruvia::dns_resolver no_cache(worker, {.cache_ = {.enabled_ = false, .max_entries_ = 0}});
        auto refresh = no_cache.resolve("localhost", 80, {}, {.mode_ = ruvia::dns_resolve_mode::refresh});
        EXPECT_FALSE(refresh.ready());
        EXPECT_FALSE((co_await refresh).error_);
        EXPECT_TRUE(cached.resolve("localhost", 80, {}).ready());

        no_cache.invalidate_cache("localhost", 80);
        EXPECT_FALSE(cached.resolve("localhost", 80, {}).ready());
    });
}

TEST(Ruvia, http_dns_refresh_distinguishes_queue_pressure_and_retired_origins) {
    run_dns_loop([](const ruvia::worker_ref& worker, ruvia::blocking_pool& pool) -> ruvia::task<void> {
        ruvia::http_client client(worker, {.base_url_ = "http://localhost:80"});
        auto original = client.executor();
        scoped_blocking_gate gate;
        EXPECT_TRUE(gate.block(pool));
        // The active lookup fills the only queued slot. A refresh bypasses
        // its cached flight and needs independent blocking-pool admission.
        ruvia::task_group lookups(worker);
        lookups.spawn([](const ruvia::http_executor& ref) -> ruvia::task<void> {
            EXPECT_EQ(co_await client_error_code(ref.resolve_dns({.timeout_ = 2s})), ruvia::make_error_code(ruvia::http_client_errc::closing));
        }(original));
        EXPECT_EQ(co_await client_error_code(original.refresh_dns()), ruvia::make_error_code(ruvia::http_client_errc::queue_full));

        auto cold = original.resolve_dns("127.0.0.1");
        co_await client.upsert({.base_url_ = "http://127.0.0.1:81"});
        co_await lookups.join();
        gate.release();
        EXPECT_EQ(co_await client_error_code(std::move(cold)), ruvia::make_error_code(ruvia::http_client_errc::closing));
        EXPECT_EQ(unwrap_client(co_await client.executor().resolve_dns()).size(), 1U);
        co_await client.shutdown();
    }, 1);
}

TEST(Ruvia, dns_singleflight_followers_keep_independent_cancellation_and_deadlines) {
    run_dns_loop([](const ruvia::worker_ref& worker, ruvia::blocking_pool& pool) -> ruvia::task<void> {
        scoped_blocking_gate gate;
        EXPECT_TRUE(gate.block(pool));
        ruvia::dns_resolver leader(worker);
        ruvia::dns_resolver follower(worker);
        ruvia::dns_resolver bounded(worker);
        ruvia::worker_signal signal(worker);
        unsigned started = 0;
        std::error_code cancelled;
        ruvia::task_group scope(worker);
        scope.spawn(run_dns_query(leader, "localhost", ruvia::dns_resolve_mode::cached, started, signal));
        while (started == 0) {
            co_await signal.wait();
        }
        scope.spawn(run_dns_query(follower, "localhost", ruvia::dns_resolve_mode::cached, started, signal, &cancelled));
        while (started < 2) {
            co_await signal.wait();
        }
        follower.cancel();
        const auto expired = co_await bounded.resolve("localhost", 80, ruvia::operation_deadline(std::chrono::steady_clock::now() + 10ms));
        gate.release();
        co_await scope.join();
        EXPECT_EQ(cancelled, asio::error::operation_aborted);
        EXPECT_EQ(expired.error_, asio::error::timed_out);
        EXPECT_TRUE(follower.resolve("localhost", 80, {}).ready());
    }, 1);
}

TEST(Ruvia, dns_singleflight_detachment_bypass_refresh_and_worker_stop) {
    // 1. Refresh/invalidate/clear detaches in-flight singleflight without poisoning cache.
    enum class change_mode : std::uint8_t { refresh,
        invalidate,
        clear };
    for (const auto mode : {change_mode::refresh, change_mode::invalidate, change_mode::clear}) {
        run_dns_loop([mode](const ruvia::worker_ref& worker, ruvia::blocking_pool& pool) -> ruvia::task<void> {
            scoped_blocking_gate gate;
            EXPECT_TRUE(gate.block(pool));
            ruvia::dns_resolver original(worker);
            ruvia::dns_resolver follower(worker);
            ruvia::dns_resolver refresh(worker, {.cache_ = {.positive_ttl_ = std::chrono::hours(24 * 365)}});
            ruvia::worker_signal sig(worker);
            unsigned started = 0;
            ruvia::task_group scope(worker);
            scope.spawn(run_dns_query(original, "localhost", ruvia::dns_resolve_mode::cached, started, sig));
            scope.spawn(run_dns_query(follower, "LOCALHOST", ruvia::dns_resolve_mode::cached, started, sig));
            while (started < 2) {
                co_await sig.wait();
            }
            auto resolve_mode = ruvia::dns_resolve_mode::cached;
            if (mode == change_mode::refresh) {
                resolve_mode = ruvia::dns_resolve_mode::refresh;
            } else if (mode == change_mode::invalidate) {
                refresh.invalidate_cache("LOCALHOST", 80);
            } else {
                refresh.clear_cache();
            }
            auto op = refresh.resolve("localhost", 80, ruvia::operation_deadline(std::chrono::steady_clock::now() + 3s), {.mode_ = resolve_mode});
            EXPECT_FALSE(op.ready());
            const auto refused = co_await op;
            gate.release();
            EXPECT_EQ(refused.error_, asio::error::no_buffer_space);
            co_await scope.join();
            auto retry = refresh.resolve("localhost", 80, {});
            EXPECT_FALSE(retry.ready());
            EXPECT_FALSE((co_await retry).error_);
            EXPECT_TRUE(refresh.resolve("localhost", 80, {}).ready());
        }, 1);
    }

    // 2. bypass_cache stays isolated from singleflight & cache; concurrent refreshes coalesce.
    for (const bool bypass_first : {true, false}) {
        run_dns_loop([bypass_first](const ruvia::worker_ref& worker, ruvia::blocking_pool& pool) -> ruvia::task<void> {
            scoped_blocking_gate gate;
            EXPECT_TRUE(gate.block(pool));
            ruvia::dns_resolver first_r(worker);
            ruvia::dns_resolver second_r(worker);
            ruvia::worker_signal sig(worker);
            unsigned started = 0;
            ruvia::task_group scope(worker);
            scope.spawn(run_dns_query(first_r, "localhost", bypass_first ? ruvia::dns_resolve_mode::bypass_cache : ruvia::dns_resolve_mode::cached, started, sig));
            while (started == 0) {
                co_await sig.wait();
            }
            auto op = second_r.resolve("localhost", 80, ruvia::operation_deadline(std::chrono::steady_clock::now() + 3s), {.mode_ = bypass_first ? ruvia::dns_resolve_mode::cached : ruvia::dns_resolve_mode::bypass_cache});
            EXPECT_FALSE(op.ready());
            const auto refused = co_await op;
            gate.release();
            EXPECT_EQ(refused.error_, asio::error::no_buffer_space);
            co_await scope.join();
            EXPECT_EQ(second_r.resolve("localhost", 80, {}).ready(), !bypass_first);
        }, 1);
    }
    run_dns_loop([](const ruvia::worker_ref& worker, ruvia::blocking_pool& pool) -> ruvia::task<void> {
        scoped_blocking_gate gate;
        EXPECT_TRUE(gate.block(pool));
        ruvia::dns_resolver a(worker);
        ruvia::dns_resolver b(worker);
        ruvia::worker_signal sig(worker);
        unsigned started = 0;
        ruvia::task_group scope(worker);
        scope.spawn(run_dns_query(a, "localhost", ruvia::dns_resolve_mode::refresh, started, sig));
        scope.spawn(run_dns_query(b, "localhost", ruvia::dns_resolve_mode::refresh, started, sig));
        while (started < 2) {
            co_await sig.wait();
        }
        gate.release();
        co_await scope.join();
        EXPECT_TRUE(a.resolve("localhost", 80, {}).ready());
    }, 1);

    // 3. Worker stop aborts both leader and follower cleanly.
    ruvia::blocking_pool pool({.thread_count_ = 1, .queue_capacity_ = 1});
    scoped_blocking_gate gate;
    ASSERT_TRUE(gate.block(pool));
    asio::io_context io;
    ruvia::worker_attachment attachment(io, {.blocking_pool_ = &pool});
    std::error_code leader_error;
    std::error_code follower_error;
    const auto run = [](ruvia::worker_attachment& att, std::error_code& e1, std::error_code& e2) -> ruvia::task<void> {
        const auto loop = att.worker();
        const auto worker = loop;
        ruvia::dns_resolver leader(worker);
        ruvia::dns_resolver follower(worker);
        ruvia::worker_signal sig(worker);
        unsigned started = 0;
        ruvia::task_group scope(worker);
        scope.spawn(run_dns_query(leader, "localhost", ruvia::dns_resolve_mode::cached, started, sig, &e1));
        scope.spawn(run_dns_query(follower, "localhost", ruvia::dns_resolve_mode::cached, started, sig, &e2));
        while (started < 2) {
            co_await sig.wait();
        }
        att.request_stop();
        co_await scope.join();
    };
    auto root = attachment.worker().submit(run(attachment, leader_error, follower_error)).take_value();
    attachment.run();
    std::move(root).take_value();
    EXPECT_TRUE(leader_error == asio::error::operation_aborted && follower_error == asio::error::operation_aborted);
    gate.release();
    pool.join();
}

TEST(Ruvia, http_client_periodic_dns_refresh_keeps_a_connection_to_a_retained_endpoint) {
    ruvia::test::tls_identity identity("pool.example", "DNS:pool.example", true);
    unsigned connections = 0;
    bool closed_after_shutdown = false;
    unsigned loopback_validations = 0;
    bool primed = false;
    std::uint16_t bound_port = 0;
    run_scripted(
        [&](scripted_origin& origin) -> asio::awaitable<void> {
        tls_stream stream(co_await origin.acceptor().async_accept(asio::use_awaitable), identity.context_);
        auto watched = origin.watch_scoped(stream.lowest_layer());
        ++connections;
        co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
        EXPECT_STREQ(SSL_get_servername(stream.native_handle(), TLSEXT_NAMETYPE_host_name), "pool.example");
        std::string buf;
        EXPECT_NE((co_await read_http_head(stream, buf)).find("\r\nHost: source.example\r\n"), std::string::npos);
        co_await write_bytes(stream, http_ok("ok"));
        EXPECT_TRUE((co_await read_http_head(stream, buf)).starts_with("GET /after-refresh HTTP/1.1\r\n"));
        co_await write_bytes(stream, http_ok("ok"));
        const auto error = co_await drain_until_error(stream);
        closed_after_shutdown = error == asio::error::eof || error == asio::error::connection_reset || error == asio::ssl::error::stream_truncated;
    },
        [&](ruvia::http_client_config& cfg, const scripted_origin& origin) {
        bound_port = origin.port();
        cfg.base_url_ = "https://source.example";
        cfg.dial_host_ = "localhost";
        cfg.dial_port_ = bound_port;
        cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_};
        cfg.tls_.options_.server_name_ = "pool.example";
        cfg.versions_ = {.http2_ = false};
        cfg.connection_limits_.max_open_ = 1;
        cfg.dns_refresh_interval_ = 10ms;
        cfg.request_timeout_ = 2s;
        const auto loopback_ip = ruvia::ip_address("127.0.0.1");
        cfg.address_validator_ = std::make_shared<ruvia::http_client_address_validator>([&, loopback_ip](const ruvia::ip_address& addr, ruvia::port_number) {
            return primed || addr != loopback_ip || ++loopback_validations <= 2;
        });
    },
        [&](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        const auto origin = client.executor();
        const ruvia::ip_endpoint extra(ruvia::ip_address("127.0.0.2"), bound_port);
        origin.update_dns(std::array{ruvia::ip_endpoint(ruvia::ip_address("127.0.0.1"), bound_port), extra});
        auto first = unwrap_client(co_await origin.get("/prime").send());
        const auto original_id = first.connection_info().id_;
        EXPECT_EQ(response_text(unwrap_client(co_await first.bytes())), "ok");
        primed = true;
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (std::ranges::any_of(origin.dns_snapshot(), [&](const auto& ep) {
            return ep.address() == extra.address();
        })) {
            if (std::chrono::steady_clock::now() >= deadline) {
                throw std::runtime_error("periodic DNS refresh did not publish localhost snapshot");
            }
            (void)co_await ruvia::sleep_for(worker, 5ms);
        }
        auto next = unwrap_client(co_await origin.get("/after-refresh").send());
        EXPECT_EQ(response_text(unwrap_client(co_await next.bytes())), "ok");
        EXPECT_TRUE(next.connection_info().id_ == original_id && next.connection_info().reused_);
    });
    EXPECT_TRUE(connections == 1U && closed_after_shutdown);
}

TEST(Ruvia, http_client_tls_record_budget_covers_handshake_and_replaced_connect_bio) {
    for (const int version : {TLS1_2_VERSION, TLS1_3_VERSION}) {
        for (const std::uint64_t limit : {std::uint64_t{1}, std::uint64_t{32}}) {
            ruvia::test::tls_identity identity("localhost");
            ASSERT_EQ(SSL_CTX_set_min_proto_version(identity.context_.native_handle(), version), 1);
            ASSERT_EQ(SSL_CTX_set_max_proto_version(identity.context_.native_handle(), version), 1);
            std::string received;
            run_scripted(
                [&](scripted_origin& origin) -> asio::awaitable<void> {
                tls_stream stream(co_await origin.acceptor().async_accept(asio::use_awaitable), identity.context_);
                auto watched = origin.watch_scoped(stream.lowest_layer());
                std::error_code error;
                co_await stream.async_handshake(asio::ssl::stream_base::server, asio::redirect_error(asio::use_awaitable, error));
                std::string buf;
                if (!error) {
                    co_await asio::async_read_until(stream, asio::dynamic_buffer(buf), "\r\n\r\n", asio::redirect_error(asio::use_awaitable, error));
                }
                if (error) {
                    co_return;
                }
                co_await write_bytes(stream, "HTTP/1.1 200 Connection Established\r\n\r\n");
                std::array<char, 128> bytes{};
                while (!error) {
                    const auto n = co_await stream.async_read_some(asio::buffer(bytes), asio::redirect_error(asio::use_awaitable, error));
                    received.append(bytes.data(), n);
                }
            },
                [&](ruvia::http_client_config& cfg, const scripted_origin& origin, std::string& url) {
                url = origin.url(true);
                cfg.base_url_ = url;
                cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_};
                cfg.tls_.options_.server_name_ = "localhost";
                cfg.tls_.options_.max_outgoing_records_ = limit;
            },
                [limit](ruvia::http_client& client) -> ruvia::task<void> {
                unsigned completed = 0;
                bool failed = false;
                auto opened = co_await client.executor().connect("target.test:443").open();
                if (!opened) {
                    failed = true;
                } else {
                    auto tunnel = std::move(*opened->tunnel());
                    for (; completed != 64; ++completed) {
                        if (!(co_await tunnel.stream().write("x")).has_value()) {
                            failed = true;
                            break;
                        }
                    }
                }
                EXPECT_TRUE(failed && completed < 64U && (completed != 0) == (limit != 1));
            });
            EXPECT_TRUE(received.size() <= limit && std::ranges::all_of(received, [](char b) {
                return b == 'x';
            }));
        }
    }
}

TEST(Ruvia, http_client_tls_rejects_invalid_config_and_tcp_client_defers_credential_io) {
    ruvia::test::tls_identity identity("localhost");
    ruvia::test::run_on_loop([&](const ruvia::worker_ref& loop) -> ruvia::task<void> {
        for (const std::uint64_t limit : {std::uint64_t{0}, (std::uint64_t{1} << 23) + 1}) {
            ruvia::http_client_config cfg{.base_url_ = "https://127.0.0.1:443"};
            cfg.tls_.options_.max_outgoing_records_ = limit;
            EXPECT_THROW((void)ruvia::http_client(loop, cfg), std::invalid_argument);
        }
        for (const auto& tls : std::array{
                 ruvia::http_client_tls_config{.options_ = {.trust_ = ruvia::tls_ca_file{.path_ = std::filesystem::path{}}}},
                 ruvia::http_client_tls_config{.options_ = {.trust_ = ruvia::tls_ca_pem{.pem_ = ""}}},
                 ruvia::http_client_tls_config{.options_ = {.identity_ = ruvia::tls_identity_config{.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = "client.pem"}}}},
                 ruvia::http_client_tls_config{.options_ = {.identity_ = ruvia::tls_identity_config{.source_ = ruvia::tls_identity_files{.private_key_file_ = "client.key"}}}},
             }) {
            EXPECT_THROW((void)ruvia::http_client(loop, {.base_url_ = "https://127.0.0.1:443", .tls_ = tls}), std::invalid_argument);
        }
        ruvia::tcp_client_config tcp_cfg{.host_ = "127.0.0.1", .port_ = 443};
        tcp_cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_.parent_path() / "absent-client-ca.pem"};
        ruvia::tcp_client tcp(loop, tcp_cfg);
        EXPECT_TRUE((co_await system_error_code(tcp.connect())).has_value());
        co_await tcp.shutdown();
    });
}

void exercise_concurrent_tls_preparation(std::optional<std::size_t> cancelled, bool invalid_ca = false) {
    ruvia::test::tls_identity identity("localhost");
    ruvia::blocking_pool blocking({.thread_count_ = 1, .queue_capacity_ = 1});
    scoped_blocking_gate gate;
    ASSERT_TRUE(gate.block(blocking));
    std::promise<void> requests_started;
    const auto expected_connections = invalid_ca ? 0U : (cancelled ? 1U : 2U);
    std::size_t served = 0;
    std::exception_ptr runner_failure;
    std::jthread runner([&] {
        try {
            run_scripted(
                [&](scripted_origin& origin) -> asio::awaitable<void> {
                for (std::size_t i = 0; i != expected_connections; ++i) {
                    tls_stream stream(co_await origin.acceptor().async_accept(asio::use_awaitable), identity.context_);
                    auto watched = origin.watch_scoped(stream.lowest_layer());
                    co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
                    (void)co_await read_http_head(stream);
                    co_await write_bytes(stream, http_ok("ok", true));
                    ++served;
                }
            },
                [&](ruvia::http_client_config& cfg, const scripted_origin& origin, std::string& url) {
                url = origin.url(true, "localhost");
                cfg.base_url_ = url;
                cfg.dial_host_ = "127.0.0.1";
                cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = invalid_ca ? identity.ca_file_.parent_path() / "absent-preparation-ca.pem" : identity.ca_file_};
                cfg.connection_limits_.max_open_ = 2;
                cfg.request_timeout_ = 2s;
            },
                [&](ruvia::http_client& client, scripted_origin&, const ruvia::worker_ref& worker) -> ruvia::task<void> {
                std::array<std::string, 2> bodies;
                std::array<std::optional<std::error_code>, 2> errors;
                ruvia::stop_source stop;
                std::size_t started = 0;
                ruvia::worker_signal progress(worker);
                ruvia::task_group requests(worker);
                const auto send_one = [](ruvia::http_client& c, ruvia::stop_token tok, std::string& body_out, std::optional<std::error_code>& err_out, std::size_t& count, ruvia::worker_signal& sig) -> ruvia::task<void> {
                    ++count;
                    sig.notify();
                    try {
                        auto r = co_await c.executor().with_options({.stop_token_ = std::move(tok)}).get("/").send();
                        if (!r) {
                            err_out = r.error().code();
                        } else {
                            const auto received = unwrap_client(co_await r->bytes());
                            body_out.assign(received.text());
                        }
                    } catch (const std::system_error& e) {
                        err_out = e.code();
                    }
                };
                for (std::size_t i = 0; i != 2; ++i) {
                    requests.spawn(send_one(client, cancelled == i ? stop.token() : ruvia::stop_token{}, bodies[i], errors[i], started, progress));
                }
                while (started != 2) {
                    co_await progress.wait();
                }
                if (cancelled) {
                    stop.request_stop();
                }
                requests_started.set_value();
                co_await requests.join();
                for (std::size_t i = 0; i != 2; ++i) {
                    if (invalid_ca) {
                        EXPECT_TRUE(errors[i].has_value());
                    } else if (cancelled == i) {
                        EXPECT_EQ(errors[i], std::make_error_code(std::errc::operation_canceled));
                    } else {
                        EXPECT_TRUE(!errors[i].has_value() && bodies[i] == "ok");
                    }
                }
                EXPECT_EQ(served, expected_connections);
            },
                {}, {.blocking_pool_ = &blocking});
        } catch (...) {
            runner_failure = std::current_exception();
        }
    });
    const bool responsive = requests_started.get_future().wait_for(2s) == std::future_status::ready;
    gate.release();
    runner.join();
    blocking.join();
    EXPECT_TRUE(responsive);
    if (runner_failure) {
        std::rethrow_exception(runner_failure);
    }
}

TEST(Ruvia, concurrent_initial_tls_preparation_singleflight_cancel_and_failure) {
    exercise_concurrent_tls_preparation(std::nullopt);
    exercise_concurrent_tls_preparation(0U);
    exercise_concurrent_tls_preparation(1U);
    exercise_concurrent_tls_preparation(std::nullopt, true);
}

TEST(Ruvia, http_client_interrupted_upload_releases_tls_follower_before_leader_finishes) {
    ruvia::test::tls_identity identity("localhost");
    run_dns_loop([&](const ruvia::worker_ref& worker, ruvia::blocking_pool& blocking) -> ruvia::task<void> {
        ruvia::http_client_config cfg{.base_url_ = "https://127.0.0.1:443"};
        cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_};
        cfg.max_buffered_requests_ = 2;
        co_await with_http_client(worker, cfg, [&](ruvia::http_client& client) -> ruvia::task<void> {
            scoped_blocking_gate gate;
            EXPECT_TRUE(gate.block(blocking));
            auto leader = unwrap_client(co_await client.executor().post("/leader").upload({}));
            auto follower = unwrap_client(co_await client.executor().post("/follower").upload({}));
            EXPECT_EQ(client.executor().stats().buffered_requests_, 2U);
            EXPECT_EQ(co_await client_error_code(follower.body().write("x", {.timeout_ = 5ms})), std::make_error_code(std::errc::timed_out));
            EXPECT_EQ(co_await client_error_code(follower.response({.timeout_ = 1s})), std::make_error_code(std::errc::operation_canceled));
            EXPECT_EQ(client.executor().stats().buffered_requests_, 1U);
            EXPECT_TRUE(leader.body().writable());
        });
    });
}

TEST(Ruvia, tls_admission_rejection_leaves_credentials_available_for_preparation) {
    ruvia::test::tls_identity identity("localhost");
    run_dns_loop([&](const ruvia::worker_ref& loop, const ruvia::worker_ref& worker, ruvia::blocking_pool& blocking) -> ruvia::task<void> {
        scoped_blocking_gate gate;
        EXPECT_TRUE(gate.block(blocking));
        ruvia::http_client_config cfg{.base_url_ = "https://127.0.0.1:443"};
        cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_.parent_path() / "absent-after-rejection-ca.pem"};
        auto drained = std::make_shared<ruvia::worker_signal>(worker);
        std::weak_ptr<ruvia::worker_signal> weak = drained;
        EXPECT_EQ(blocking.post([worker, weak = std::move(weak)] {
            (void)worker.post([weak] {
                if (auto s = weak.lock()) {
                    s->notify();
                }
            });
        }),
            ruvia::post_status::accepted);
        ruvia::tcp_client_config tcp_cfg{.host_ = "127.0.0.1", .port_ = 443};
        tcp_cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_};
        ruvia::tcp_client tcp(loop, tcp_cfg);
        try {
            check_client(co_await tcp.connect());
            ADD_FAILURE() << "TCP TLS preparation bypassed full blocking queue";
        } catch (const ruvia::blocking_operation_rejected& error) {
            EXPECT_EQ(error.status(), ruvia::blocking_status::queue_full);
        }
        co_await tcp.shutdown();
        co_await with_http_client(loop, cfg, [&](ruvia::http_client& client) -> ruvia::task<void> {
            try {
                (void)unwrap_client(co_await client.executor().get("/").send());
                ADD_FAILURE() << "TLS preparation bypassed full blocking queue";
            } catch (const ruvia::blocking_operation_rejected& error) {
                EXPECT_EQ(error.status(), ruvia::blocking_status::queue_full);
            }
            gate.release();
            co_await drained->wait();
            EXPECT_TRUE(co_await throws_on_await<std::system_error>(client.executor().get("/").send()));
        });
    }, 1);
}

TEST(Ruvia, initial_tls_preparation_cancellation_joins_work_before_client_retirement) {
    enum class mode_t : std::uint8_t { caller,
        timeout,
        shutdown };
    ruvia::test::tls_identity identity("localhost");
    for (const bool raw_tcp : {false, true}) {
        for (const auto mode : {mode_t::caller, mode_t::timeout, mode_t::shutdown}) {
            run_dns_loop([&](const ruvia::worker_ref& loop, const ruvia::worker_ref& worker, ruvia::blocking_pool& blocking) -> ruvia::task<void> {
                scoped_blocking_gate gate;
                EXPECT_TRUE(gate.block(blocking));
                std::unique_ptr<ruvia::tcp_client> tcp;
                std::unique_ptr<ruvia::http_client> http;
                if (raw_tcp) {
                    ruvia::tcp_client_config cfg{.host_ = "127.0.0.1", .port_ = 443};
                    cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_};
                    tcp = std::make_unique<ruvia::tcp_client>(loop, cfg);
                } else {
                    ruvia::http_client_config cfg{.base_url_ = "https://127.0.0.1:443"};
                    cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_};
                    http = std::make_unique<ruvia::http_client>(loop, cfg);
                }
                ruvia::stop_source stop;
                bool finished = false;
                bool retired = false;
                const auto retire = [](std::unique_ptr<ruvia::tcp_client>& t, std::unique_ptr<ruvia::http_client>& h, bool& ret) -> ruvia::task<void> {
                    if (t) {
                        co_await t->shutdown();
                    } else {
                        co_await h->shutdown();
                    }
                    ret = true;
                };
                ruvia::task_group tasks(worker);
                tasks.spawn([](std::unique_ptr<ruvia::tcp_client>& t, std::unique_ptr<ruvia::http_client>& h, mode_t m, ruvia::stop_token tok, bool& fin) -> ruvia::task<void> {
                    ruvia::operation_options opts{.timeout_ = m == mode_t::timeout ? 5ms : 2000ms, .stop_token_ = std::move(tok)};
                    const auto err = t
                        ? co_await system_error_code(t->connect(opts))
                        : co_await client_error_code(h->executor().with_options(opts).get("/").send());
                    const auto expected = (!t && m == mode_t::shutdown)
                        ? ruvia::make_error_code(ruvia::http_client_errc::closing)
                        : std::make_error_code(m == mode_t::timeout ? std::errc::timed_out : std::errc::operation_canceled);
                    EXPECT_EQ(err, expected);
                    fin = true;
                }(tcp, http, mode, stop.token(), finished));
                if (mode == mode_t::caller) {
                    stop.request_stop();
                } else if (mode == mode_t::shutdown) {
                    tasks.spawn(retire(tcp, http, retired));
                }
                (void)co_await ruvia::sleep_for(worker, 20ms);
                EXPECT_TRUE(!finished && !retired);
                gate.release();
                co_await tasks.join();
                EXPECT_TRUE(finished);
                co_await retire(tcp, http, retired);
            }, 4);
        }
    }
}

// RFC 9113 §9.2.1: server-initiated TLS 1.2 renegotiation is refused while the response still delivers.
TEST(Ruvia, http_client_tls_refuses_server_initiated_renegotiation) {
    ruvia::test::tls_identity identity("localhost");
    ASSERT_EQ(SSL_CTX_set_max_proto_version(identity.context_.native_handle(), TLS1_2_VERSION), 1);
    bool renegotiation_refused = false;
    run_scripted(
        [&](scripted_origin& origin) -> asio::awaitable<void> {
        tls_stream stream(co_await origin.acceptor().async_accept(asio::use_awaitable), identity.context_);
        auto watched = origin.watch_scoped(stream.lowest_layer());
        co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
        (void)co_await read_http_head(stream);
        if (SSL_renegotiate(stream.native_handle()) != 1) {
            throw std::runtime_error("cannot request TLS renegotiation");
        }
        co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
        co_await write_bytes(stream, http_ok("ok"));
        const auto error = co_await drain_until_error(stream);
        renegotiation_refused = error.category() == asio::error::get_ssl_category() && ERR_GET_REASON(static_cast<unsigned long>(error.value())) == SSL_R_NO_RENEGOTIATION;
    },
        [&](ruvia::http_client_config& cfg, const scripted_origin& origin, std::string& url) {
        url = origin.url(true, "localhost");
        cfg.base_url_ = url;
        cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_};
    },
        [](ruvia::http_client& client) -> ruvia::task<void> {
        auto response = unwrap_client(co_await client.executor().get("/renegotiate").send());
        EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), "ok");
    });
    EXPECT_TRUE(renegotiation_refused);
}

// RFC 9112 §9.8 / RFC 9846 §6.1: client sends close_notify before closing across H1 close, H1 idle, and H2.
TEST(Ruvia, tls_client_sends_close_notify_before_closing) {
    enum class peer_mode : std::uint8_t { http1_close,
        http1_keep_alive,
        http2 };
    for (const auto mode : {
             peer_mode::http1_close,
             peer_mode::http1_keep_alive,
#if defined(RUVIA_ENABLE_HTTP2)
             peer_mode::http2,
#endif
         }) {
        ruvia::test::tls_identity identity("localhost");
        if (mode == peer_mode::http2) {
            SSL_CTX_set_alpn_select_cb(identity.context_.native_handle(), [](SSL*, const unsigned char** out, unsigned char* outlen, const unsigned char* in, unsigned int inlen, void*) -> int {
                static constexpr unsigned char h2[] = {2, 'h', '2'};
                return SSL_select_next_proto(const_cast<unsigned char**>(out), outlen, h2, sizeof(h2), in, inlen) == OPENSSL_NPN_NEGOTIATED ? SSL_TLSEXT_ERR_OK : SSL_TLSEXT_ERR_ALERT_FATAL;
            }, nullptr);
        }
        std::error_code client_end;
        run_scripted(
            [&, mode](scripted_origin& origin) -> asio::awaitable<void> {
            tls_stream stream(co_await origin.acceptor().async_accept(asio::use_awaitable), identity.context_);
            auto watched = origin.watch_scoped(stream.lowest_layer());
            co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
#if defined(RUVIA_ENABLE_HTTP2)
            if (mode == peer_mode::http2) {
                std::array<char, 16384> input{};
                std::error_code write_error;
                auto connection = ruvia::http2_connection::server();
                std::string output;
                while (!client_end) {
                    if (connection.wants_write()) {
                        ruvia::test::drain_output(connection, output);
                        (void)co_await asio::async_write(stream, asio::buffer(output), asio::redirect_error(asio::use_awaitable, write_error));
                    }
                    const auto count = co_await stream.async_read_some(asio::buffer(input), asio::redirect_error(asio::use_awaitable, client_end));
                    (void)connection.feed(std::string_view(input.data(), count));
                    while (auto event = connection.next_event()) {
                        if (auto* request = event->request_head()) {
                            ruvia::http_response resp;
                            resp.body("ok");
                            (void)connection.submit_response_head(request->stream_id(), resp);
                            (void)connection.submit_data(request->stream_id(), resp.body(), ruvia::http_stream_end::end_stream, 65535);
                        }
                    }
                }
                co_return;
            }
#endif
            (void)co_await read_http_head(stream);
            co_await write_bytes(stream, http_ok("ok", mode == peer_mode::http1_close));
            client_end = co_await drain_until_error(stream);
        },
            [&, mode](ruvia::http_client_config& cfg, const scripted_origin& origin, std::string& url) {
            url = origin.url(true, "localhost");
            cfg.base_url_ = url;
            cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_};
            if (mode == peer_mode::http2) {
                cfg.versions_ = {.http1_ = false};
            }
        },
            [](ruvia::http_client& client) -> ruvia::task<void> {
            auto response = unwrap_client(co_await client.executor().get("/close-notify").send());
            EXPECT_EQ(unwrap_client(co_await response.bytes()).size(), 2U);
        });
        EXPECT_EQ(client_end, asio::error::eof);
    }
}

// Any unread peer TLS record (session ticket or close_notify) on an idle socket retires it.
TEST(Ruvia, http_client_tls_idle_probe_retires_a_connection_with_unread_peer_records) {
    for (const bool peer_closes : {false, true}) {
        ruvia::test::tls_identity identity("localhost");
        unsigned connections = 0;
        run_scripted(
            [&, peer_closes](scripted_origin& origin) -> asio::awaitable<void> {
            for (const std::string_view body : {"first", "second"}) {
                tls_stream stream(co_await origin.acceptor().async_accept(asio::use_awaitable), identity.context_);
                auto watched = origin.watch_scoped(stream.lowest_layer());
                ++connections;
                co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
                (void)co_await read_http_head(stream);
                co_await write_bytes(stream, http_ok(body));
                if (body == "first") {
                    if (peer_closes) {
                        origin.advance();
                        std::error_code ignored;
                        co_await stream.async_shutdown(asio::redirect_error(asio::use_awaitable, ignored));
                    } else {
                        if (SSL_new_session_ticket(stream.native_handle()) != 1) {
                            throw std::runtime_error("TLS 1.3 was not negotiated");
                        }
                        co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
                        origin.advance();
                    }
                    // Keep first socket open until second connection completes.
                    tls_stream second(co_await origin.acceptor().async_accept(asio::use_awaitable), identity.context_);
                    auto watched2 = origin.watch_scoped(second.lowest_layer());
                    ++connections;
                    co_await second.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
                    (void)co_await read_http_head(second);
                    co_await write_bytes(second, http_ok("second"));
                    break;
                }
            }
        },
            [&](ruvia::http_client_config& cfg, const scripted_origin& origin, std::string& url) {
            url = origin.url(true, "localhost");
            cfg.base_url_ = url;
            cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_};
            cfg.connection_limits_.max_open_ = 1;
        },
            [](ruvia::http_client& client, scripted_origin& origin, const ruvia::worker_ref& worker) -> ruvia::task<void> {
            for (const std::string_view expected : {"first", "second"}) {
                auto r = unwrap_client(co_await client.executor().get("/idle").send());
                EXPECT_EQ(response_text(unwrap_client(co_await r.bytes())), expected);
                if (expected == "first") {
                    co_await origin.reach(1);
                    (void)co_await ruvia::sleep_for(worker, 100ms);
                }
            }
            const auto stats = client.executor().stats();
            EXPECT_TRUE(stats.failed_requests_ == 0U && stats.idle_connections_with_pending_input_ == 1U);
        });
        EXPECT_EQ(connections, 2U);
    }
}

TEST(Ruvia, asio_endpoint_conversions_dns_primitives_and_in_memory_mtls_tcp_client) {
    // Endpoint round-trips + DNS syntax + RFC 8305 family interleaving.
    const auto v4 = ruvia::ip_endpoint(ruvia::ip_address("192.0.2.10"), 8443);
    EXPECT_EQ(ruvia::to_ip_endpoint(ruvia::to_asio_tcp_endpoint(v4)), v4);
    const auto v6 = ruvia::ip_endpoint(ruvia::ip_address::ipv6({0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}, 7), 9000);
    EXPECT_EQ(ruvia::to_ip_endpoint(ruvia::to_asio_udp_endpoint(v6)), v6);
    EXPECT_TRUE(ruvia::is_valid_dns_host("api.example.com.") && !ruvia::is_valid_dns_host("127.0.0.1") && !ruvia::is_valid_dns_host("-bad.example.com"));

    struct fake_entry final {
        asio::ip::tcp::endpoint ep_;
        const asio::ip::tcp::endpoint& endpoint() const noexcept {
            return ep_;
        }
    };
    const std::vector<fake_entry> resolved{
        {asio::ip::tcp::endpoint(asio::ip::make_address("2001:db8::1"), 443)},
        {asio::ip::tcp::endpoint(asio::ip::make_address("2001:db8::2"), 443)},
        {asio::ip::tcp::endpoint(asio::ip::make_address("192.0.2.1"), 443)},
        {asio::ip::tcp::endpoint(asio::ip::make_address("2001:db8::1"), 443)},
    };
    ruvia::address_family_interleaver interleaver(resolved);
    EXPECT_EQ(interleaver.next()->address().to_string(), "2001:db8::1");
    EXPECT_EQ(interleaver.next()->address().to_string(), "192.0.2.1");
    EXPECT_EQ(interleaver.next()->address().to_string(), "2001:db8::2");
    EXPECT_FALSE(interleaver.has_next());

    // In-memory PEM mTLS tcp_client + scatter-gather write + finish() half-close + cold op after destroy.
    ruvia::test::tls_identity server_id("localhost", "DNS:localhost,IP:127.0.0.1");
    ruvia::test::tls_identity client_id("mtls-client", "DNS:mtls-client");
    SSL_CTX_set_verify(server_id.context_.native_handle(), SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
    ASSERT_EQ(SSL_CTX_load_verify_locations(server_id.context_.native_handle(), client_id.ca_file_.string().c_str(), nullptr), 1);
    const std::string server_ca_pem = read_file_text(server_id.ca_file_);
    const std::string client_cert_pem = read_file_text(client_id.ca_file_);
    const std::string client_key_pem = read_file_text(client_id.private_key_file());

    ruvia::test::run_on_loop([&](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        return [](asio::io_context& io_ref, ruvia::worker_ref loop_ref, ruvia::worker_ref worker_val,
                   ruvia::test::tls_identity& srv_id, const std::string& ca_pem, const std::string& cert_pem, const std::string& key_pem) -> ruvia::task<void> {
            scripted_origin tls_peer(io_ref, worker_val);
            tls_peer.start([](scripted_origin& origin, asio::ssl::context& ctx) -> asio::awaitable<void> {
                tls_stream stream(co_await origin.acceptor().async_accept(asio::use_awaitable), ctx);
                auto watched = origin.watch_scoped(stream.lowest_layer());
                co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
                co_await write_bytes(stream, "ready:");
                origin.advance();
                std::string received;
                std::array<char, 64> buf{};
                std::error_code ec;
                while (!ec) {
                    const auto n = co_await stream.async_read_some(asio::buffer(buf), asio::redirect_error(asio::use_awaitable, ec));
                    received.append(buf.data(), n);
                }
                if (ec != asio::error::eof) {
                    throw std::system_error(ec, "expected client TLS close_notify");
                }
                co_await write_bytes(stream, "ack:" + received);
                co_await stream.async_shutdown(asio::use_awaitable);
            }(tls_peer, srv_id.context_));

            ruvia::tcp_client_config cfg{.host_ = "127.0.0.1", .port_ = tls_peer.port()};
            cfg.tls_.options_.trust_ = ruvia::tls_ca_pem{.pem_ = ca_pem};
            cfg.tls_.options_.server_name_ = "localhost";
            cfg.tls_.options_.identity_ = ruvia::tls_identity_config{.source_ = ruvia::tls_identity_pem{.certificate_chain_pem_ = cert_pem, .private_key_pem_ = key_pem}};
            auto owner = std::make_unique<ruvia::tcp_client>(loop_ref, cfg);
            check_client(co_await owner->connect());
            EXPECT_TRUE(owner->peer_endpoint().port().value() == tls_peer.port() && owner->local_endpoint().port().value() != 0U);
            const std::array<ruvia::byte_view, 2> chunks{ruvia::as_bytes(std::string_view("hello-")), ruvia::as_bytes(std::string_view("mtls"))};
            check_client(co_await owner->write(chunks));
            // The send half-close must leave both queued and future input intact.
            co_await tls_peer.reach(1);
            check_client(co_await owner->finish());
            std::string reply;
            while (const auto part = unwrap_client(co_await owner->read_text())) {
                reply.append(*part);
            }
            EXPECT_EQ(reply, "ready:ack:hello-mtls");
            auto cold_text = owner->read_text();
            co_await owner->shutdown();
            owner.reset();
            EXPECT_TRUE(co_await throws_on_await<std::logic_error>(std::move(cold_text)));
            co_await tls_peer.join();
        }(io, loop, worker, server_id, server_ca_pem, client_cert_pem, client_key_pem);
    });
}

}  // namespace client_tls_tests
