#include "ruvia/client_tls.h"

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
#include <variant>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/read_until.hpp>
#include <asio/redirect_error.hpp>
#include <asio/ssl/context.hpp>
#include <asio/ssl/stream.hpp>
#include <asio/streambuf.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <tl/expected.hpp>

#include "content_decoding_fixture.h"
#include "http_client_fixture.h"
#include "http_server_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/asio_ip_endpoint.h"
#include "ruvia/byte_view.h"
#include "ruvia/dns_resolver.h"
#include "ruvia/event_loop.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_client.h"
#include "ruvia/one_shot.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_scope.h"
#include "ruvia/tcp_client.h"
#include "ruvia/tls_config.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"
#include "ruvia/worker_wait.h"
#include "worker_task_fixture.h"

namespace {

template <typename value_type>
[[nodiscard]] value_type unwrap_client(tl::expected<value_type, ruvia::http_client_failure> result) {
    if (!result) {
        const auto& error = result.error();
        throw ruvia::http_client_error(error.code(), error.message(), error.status(), error.connection_info(), error.request_written(), error.redirect_hops());
    }
    return *std::move(result);
}

}  // namespace

namespace client_tls_reconnect_tests {
using namespace ruvia::http_client_test;
void exercise_tls_response_retirement(bool join_before_reuse) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    ruvia::test::tls_identity identity("localhost");
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
    const std::string large(262163, 'b');
    const std::array<std::string_view, 2> expected{"fresh connection body", "healthy reused body"};
    unsigned connections = 0;
    unsigned requests = 0;
    bool cancelled_socket_closed = false;
    std::exception_ptr peer_failure;
    ruvia::worker_signal peer_done(worker.worker_);
    const auto serve = [&]() -> asio::awaitable<void> {
        {
            asio::ssl::stream<asio::ip::tcp::socket> stream(co_await acceptor.async_accept(asio::use_awaitable), identity.context_);
            ++connections;
            co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
            asio::streambuf request;
            co_await asio::async_read_until(stream, request, "\r\n\r\n", asio::use_awaitable);
            ++requests;
            const std::string response = std::move(std::string("HTTP/1.1 200 OK\r\nContent-Length: ").append(std::to_string(large.size()))) + "\r\n\r\n" + large;
            std::error_code error;
            co_await asio::async_write(stream, asio::buffer(response), asio::redirect_error(asio::use_awaitable, error));
            std::array<char, 1024> bytes_value{};
            while (co_await stream.async_read_some(asio::buffer(bytes_value), asio::redirect_error(asio::use_awaitable, error))) {
            }
            cancelled_socket_closed = error == asio::error::eof || error == asio::error::connection_reset || error == asio::ssl::error::stream_truncated;
        }
        asio::ssl::stream<asio::ip::tcp::socket> stream(co_await acceptor.async_accept(asio::use_awaitable), identity.context_);
        ++connections;
        co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
        for (const auto body : expected) {
            asio::streambuf request;
            co_await asio::async_read_until(stream, request, "\r\n\r\n", asio::use_awaitable);
            ++requests;
            const std::string response = std::move(std::string("HTTP/1.1 200 OK\r\nContent-Length: ").append(std::to_string(body.size()))) + "\r\n\r\n" + std::string(body);
            co_await asio::async_write(stream, asio::buffer(response), asio::use_awaitable);
        }
    };
    asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
        peer_failure = failure;
        peer_done.notify();
    });
    const std::string config_url = std::move(std::string("https://localhost:").append(std::to_string(acceptor.local_endpoint().port())));
    auto config = local_http_client_config(config_url);
    config.tls_.ca_file_ = identity.ca_file_;
    config.max_response_bytes_ = 8192;
    ruvia::http_client client(worker.attachment_.loop(), config);
    auto operation = [&]() -> ruvia::task<void> {
        ruvia::stop_source cancellation;
        {
            auto response = unwrap_client(co_await client.ref().with_options({.stop_token_ = cancellation.token()}).get("/partial").send());
            const auto first = unwrap_client(co_await response.body().read_text());
            EXPECT_TRUE(first.has_value());
            EXPECT_TRUE(!first->empty());
            EXPECT_TRUE(first->size() < large.size());
            EXPECT_TRUE(std::ranges::all_of(*first, [](char value) {
                return value == 'b';
            }));
            cancellation.request_stop();
            // Cancellation itself must not invalidate a previously returned borrow.
            EXPECT_TRUE(std::ranges::all_of(*first, [](char value) {
                return value == 'b';
            }));
        }
        if (join_before_reuse) {
            while (client.ref().stats().in_flight_requests_ != 0) {
                (void)co_await ruvia::async_asio([&io](auto handler) {
                    asio::post(io, [handler = std::move(handler)]() mutable {
                        handler(std::error_code{});
                    });
                });
            }
            EXPECT_EQ(client.ref().stats().failed_requests_, std::size_t{1});
        }
        for (const auto body : expected) {
            auto response = unwrap_client(co_await client.ref().get("/next?exact=body").send());
            EXPECT_TRUE(response.protocol_version() == ruvia::http_protocol_version::http11);
            const auto bytes_value = unwrap_client(co_await response.bytes());
            EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(bytes_value.bytes().data()), bytes_value.size()), body);
            EXPECT_TRUE(!unwrap_client(co_await response.body().read()));
        }
        co_await peer_done.wait();
        if (peer_failure) {
            std::rethrow_exception(peer_failure);
        }
        EXPECT_EQ(client.ref().stats().failed_requests_, std::size_t{1});
        co_await client.shutdown();
    };
    run_operation(worker, io, operation);
    EXPECT_TRUE(cancelled_socket_closed);
    EXPECT_EQ(connections, 2U);
    EXPECT_EQ(requests, 3U);
}

TEST(Ruvia, http1_tls_partial_response_cancellation_retires_transport_and_preserves_healthy_reuse) {
    exercise_tls_response_retirement(true);
}

TEST(Ruvia, http1_tls_queued_reconnect_joins_cancelled_producer_before_replacing_transport) {
    exercise_tls_response_retirement(false);
}

// RFC 9112 §9.8: only close_notify ends a close-delimited body over TLS; a TCP
// close without it may be an attacker truncating the response.
TEST(Ruvia, http1_tls_close_delimited_response_requires_close_notify) {
    for (const bool close_notify : {true, false}) {
        decltype(auto) io = ruvia::test::new_test_io_context();
        test_worker worker(io);
        ruvia::test::tls_identity identity("localhost");
        asio::ip::tcp::acceptor acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
        std::exception_ptr peer_failure;
        ruvia::worker_signal peer_done(worker.worker_);
        bool peer_finished = false;
        const auto serve = [&]() -> asio::awaitable<void> {
            asio::ssl::stream<asio::ip::tcp::socket> stream(co_await acceptor.async_accept(asio::use_awaitable), identity.context_);
            co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
            asio::streambuf request;
            co_await asio::async_read_until(stream, request, "\r\n\r\n", asio::use_awaitable);
            constexpr std::string_view response = "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\npartial";
            co_await asio::async_write(stream, asio::buffer(response), asio::use_awaitable);
            std::error_code ignored;
            if (close_notify) {
                co_await stream.async_shutdown(asio::redirect_error(asio::use_awaitable, ignored));
            } else {
                // A FIN rather than a close: unread client bytes would turn it into a reset.
                stream.next_layer().shutdown(asio::ip::tcp::socket::shutdown_send, ignored);
                std::array<char, 256> discarded;
                while (co_await stream.next_layer().async_read_some(asio::buffer(discarded), asio::redirect_error(asio::use_awaitable, ignored))) {
                }
            }
        };
        asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
            peer_failure = failure;
            peer_finished = true;
            peer_done.notify();
        });
        const std::string config_url = std::move(std::string("https://localhost:").append(std::to_string(acceptor.local_endpoint().port())));
        auto config = local_http_client_config(config_url);
        config.tls_.ca_file_ = identity.ca_file_;
        config.request_timeout_ = std::chrono::seconds(3);
        ruvia::http_client client(worker.attachment_.loop(), config);
        auto operation = [&]() -> ruvia::task<void> {
            const acceptor_closer closer{acceptor};
            auto response = unwrap_client(co_await client.ref().get("/close-delimited").send());
            std::optional<std::string> body;
            bool truncated = false;
            try {
                const auto bytes_value = unwrap_client(co_await response.bytes());
                body.emplace(reinterpret_cast<const char*>(bytes_value.bytes().data()), bytes_value.size());
            } catch (const ruvia::http_client_error& error) {
                truncated = error.code() == ruvia::make_error_code(ruvia::http_client_errc::io_error);
            }
            if (close_notify) {
                EXPECT_TRUE(body == std::optional<std::string>(std::string("partial")));
            } else {
                EXPECT_TRUE(!body.has_value());
                EXPECT_TRUE(truncated);
            }
            co_await client.shutdown();
            while (!peer_finished) {
                co_await peer_done.wait();
            }
            if (peer_failure) {
                std::rethrow_exception(peer_failure);
            }
        };
        run_operation(worker, io, operation);
    }
}

TEST(Ruvia, native_tls_scope_rejects_invalid_hosts) {
    constexpr std::array hosts{std::string_view{"."}, std::string_view{"bad..example"}, std::string_view{"host\0.invalid", 13}};
    for (const auto host : hosts) {
        EXPECT_THROW((ruvia::native_tls_context_scope{host, ruvia::max_outgoing_tls_records}), std::invalid_argument);
    }
}

TEST(Ruvia, native_tls_scope_rejects_unprepared_client_tls_storage) {
    const ruvia::client_tls_config default_config{};
    const ruvia::client_tls_config_storage unprepared_default(default_config);
    EXPECT_THROW((ruvia::native_tls_context_scope{"example.com", unprepared_default}), std::logic_error);

    ruvia::client_tls_config custom_ca{};
    custom_ca.ca_file_ = std::filesystem::path("nonexistent-ca.pem");
    const ruvia::client_tls_config_storage unprepared_ca(custom_ca);
    EXPECT_THROW((ruvia::native_tls_context_scope{"example.com", unprepared_ca}), std::logic_error);

    ruvia::client_tls_config disabled{};
    disabled.mode_ = ruvia::client_tls_mode::disabled;
    const ruvia::client_tls_config_storage disabled_storage(disabled);
    EXPECT_NO_THROW((ruvia::native_tls_context_scope{"example.com", disabled_storage}));
}

TEST(Ruvia, client_tls_stream_rejects_invalid_hosts) {
    const std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> context(SSL_CTX_new(TLS_client_method()), &SSL_CTX_free);
    ASSERT_TRUE(context);
    const std::unique_ptr<SSL, decltype(&SSL_free)> stream(SSL_new(context.get()), &SSL_free);
    ASSERT_TRUE(stream);

    constexpr std::array hosts{std::string_view{}, std::string_view{"."}, std::string_view{"bad..example"}, std::string_view{"host\0.invalid", 13}};
    for (const auto host : hosts) {
        EXPECT_EQ(ruvia::prepare_client_tls_stream(*stream, host, {}), ruvia::client_tls_setup_error::sni_failed);
    }
}

TEST(Ruvia, tls_trust_file_failure_preserves_the_exception_diagnostic_and_clears_openssl_errors) {
    const ruvia::test::scoped_temp_directory directory("ruvia-tls-missing-trust-file");
    const auto missing = ruvia::make_tls_file_name(directory.path() / "missing.pem");
    try {
        (void)ruvia::tls_trust_store::load_file(ruvia::tls_file_name_c_str(missing));
        ADD_FAILURE() << "loading a missing trust file must fail";
    } catch (const std::system_error& error) {
        EXPECT_TRUE(error.code());
    }
    EXPECT_EQ(ERR_peek_error(), 0UL);
    ERR_clear_error();
}

// RFC 9110 §4.3.4 and RFC 9525 §6.3: a DNS name is authenticated only by a
// DNS-ID subjectAltName. A certificate naming the host only in its subject
// Common Name, or through a wildcard that is not a whole left-most label,
// fails the handshake; a whole-label wildcard is accepted.
TEST(Ruvia, http_client_tls_matches_dns_names_only_against_dns_id_subject_alt_names) {
    struct identity_case final {
        const char* common_name_;
        std::string subject_alt_name_{};
        const char* server_name_;
        bool accepted_;
    };
    const std::array cases{
        identity_case{"localhost", std::string(), "localhost", false},
        identity_case{"www.example.com", std::string("DNS:w*.example.com"), "www.example.com", false},
        identity_case{"www.example.com", std::string("DNS:*.example.com"), "www.example.com.", true},
    };
    for (const auto& identity_value : cases) {
        decltype(auto) io = ruvia::test::new_test_io_context();
        test_worker worker(io);
        ruvia::test::tls_identity identity(identity_value.common_name_, identity_value.subject_alt_name_);
        asio::ip::tcp::acceptor acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
        bool peer_finished = false;
        bool peer_handshake_completed = false;
        ruvia::worker_signal peer_done(worker.worker_);
        const auto serve = [&]() -> asio::awaitable<void> {
            asio::ssl::stream<asio::ip::tcp::socket> stream(co_await acceptor.async_accept(asio::use_awaitable), identity.context_);
            std::error_code error;
            co_await stream.async_handshake(asio::ssl::stream_base::server, asio::redirect_error(asio::use_awaitable, error));
            if (error) {
                co_return;
            }
            peer_handshake_completed = true;
            asio::streambuf request;
            co_await asio::async_read_until(stream, request, "\r\n\r\n", asio::use_awaitable);
            constexpr std::string_view response = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
            co_await asio::async_write(stream, asio::buffer(response), asio::use_awaitable);
            co_await stream.async_shutdown(asio::redirect_error(asio::use_awaitable, error));
        };
        asio::co_spawn(io, serve(), [&](std::exception_ptr) {
            peer_finished = true;
            peer_done.notify();
        });
        const std::string config_url = std::move(std::string("https://127.0.0.1:").append(std::to_string(acceptor.local_endpoint().port())));
        auto config = local_http_client_config(config_url);
        config.tls_.ca_file_ = identity.ca_file_;
        config.tls_.server_name_ = identity_value.server_name_;
        config.request_timeout_ = std::chrono::seconds(3);
        ruvia::http_client client(worker.attachment_.loop(), config);
        auto operation = [&]() -> ruvia::task<void> {
            const acceptor_closer closer{acceptor};
            std::optional<std::error_code> failure;
            try {
                auto response = unwrap_client(co_await client.ref().get("/identity").send());
                EXPECT_EQ(response.status().value(), std::uint16_t{200});
                (void)unwrap_client(co_await response.bytes());
            } catch (const ruvia::http_client_error& error) {
                failure = error.code();
            }
            EXPECT_EQ(!failure.has_value(), identity_value.accepted_);
            co_await client.shutdown();
            while (!peer_finished) {
                co_await peer_done.wait();
            }
            EXPECT_EQ(peer_handshake_completed, identity_value.accepted_);
        };
        run_operation(worker, io, operation);
    }
}

TEST(Ruvia, dns_lookup_classifies_only_complete_literals_or_valid_hostnames) {
    EXPECT_FALSE(ruvia::client_host_needs_lookup("127.0.0.1"));
    EXPECT_FALSE(ruvia::client_host_needs_lookup("::1"));
    EXPECT_TRUE(ruvia::client_host_needs_lookup("localhost."));
    for (const auto host : std::array<std::string_view, 6>{"", "-bad.example", "server:80", "[::1]", "256.0.0.1", {"host\0name", 9}}) {
        EXPECT_THROW((void)ruvia::client_host_needs_lookup(host), std::invalid_argument);
    }
}

TEST(Ruvia, dns_cache_evicts_the_least_recently_used_key_after_a_hit) {
    ruvia::blocking_pool lookups({.thread_count_ = 1});
    asio::io_context io;
    ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = &lookups});
    const auto loop = attachment.loop();
    const auto exercise = [&loop]() -> ruvia::task<void> {
        ruvia::dns_resolver resolver(loop.worker(), {.cache_ = {.max_entries_ = 2}});
        for (const auto port : {80, 81, 82}) {
            auto pending = resolver.resolve("localhost", port, {});
            const auto result = co_await std::get<ruvia::task<ruvia::dns_resolve_result>>(std::move(pending));
            EXPECT_FALSE(result.error_);
            if (port == 81) {
                EXPECT_TRUE(std::holds_alternative<ruvia::dns_resolve_result>(resolver.resolve("LOCALHOST", 80, {})));
            }
        }
        EXPECT_TRUE(std::holds_alternative<ruvia::dns_resolve_result>(resolver.resolve("localhost", 80, {})));
        EXPECT_TRUE(std::holds_alternative<ruvia::task<ruvia::dns_resolve_result>>(resolver.resolve("localhost", 81, {})));
        EXPECT_TRUE(std::holds_alternative<ruvia::dns_resolve_result>(resolver.resolve("localhost", 82, {})));
    };
    ruvia::test::run_worker_tasks(attachment, exercise());
}

TEST(Ruvia, dns_cache_distinguishes_search_names_from_absolute_names) {
    ruvia::blocking_pool lookups({.thread_count_ = 1});
    asio::io_context io;
    ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = &lookups});
    const auto loop = attachment.loop();
    const auto exercise = [&]() -> ruvia::task<void> {
        ruvia::dns_resolver resolver(loop.worker());
        auto first = resolver.resolve("localhost", 80, {});
        const auto resolved = co_await std::get<ruvia::task<ruvia::dns_resolve_result>>(std::move(first));
        EXPECT_FALSE(resolved.error_);
        // A new query is cold: this check doesn't depend on system DNS for
        // the absolute name, or on any particular configured search domain.
        EXPECT_TRUE(std::holds_alternative<ruvia::task<ruvia::dns_resolve_result>>(resolver.resolve("localhost.", 80, {})));
        resolver.invalidate_cache("LOCALHOST.");
        EXPECT_TRUE(std::holds_alternative<ruvia::dns_resolve_result>(resolver.resolve("LOCALHOST", 80, {})));
        resolver.invalidate_cache("LOCALHOST");
        EXPECT_TRUE(std::holds_alternative<ruvia::task<ruvia::dns_resolve_result>>(resolver.resolve("localhost", 80, {})));
    };
    ruvia::test::run_worker_tasks(attachment, exercise());
}

TEST(Ruvia, dns_negative_cache_preserves_the_complete_host_and_lookup_options) {
    ruvia::blocking_pool lookups({.thread_count_ = 1});
    asio::io_context io;
    ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = &lookups});
    const auto loop = attachment.loop();
    const auto exercise = [&loop]() -> ruvia::task<void> {
        ruvia::dns_resolver resolver(loop.worker());
        // Embedded NUL gives a deterministic negative answer without a system lookup.
        std::string host(300, 'a');
        host.append("\0x", 2);
        const ruvia::dns_resolve_options ipv4{.family_ = ruvia::dns_address_family::ipv4};
        auto pending = resolver.resolve(host, 443, {}, ipv4);
        const auto result = co_await std::get<ruvia::task<ruvia::dns_resolve_result>>(std::move(pending));
        EXPECT_EQ(result.error_, asio::error::invalid_argument);

        host.front() = 'A';
        auto cached = resolver.resolve(host, 443, {}, ipv4);
        EXPECT_EQ(std::get<ruvia::dns_resolve_result>(cached).error_, result.error_);
        EXPECT_TRUE(std::holds_alternative<ruvia::task<ruvia::dns_resolve_result>>(resolver.resolve(host, 443, {})));
        EXPECT_TRUE(std::holds_alternative<ruvia::task<ruvia::dns_resolve_result>>(resolver.resolve(host, 443, {}, {.family_ = ipv4.family_, .preference_ = ruvia::dns_family_preference::ipv4_first})));
        host.back() = 'y';
        EXPECT_TRUE(std::holds_alternative<ruvia::task<ruvia::dns_resolve_result>>(resolver.resolve(host, 443, {}, ipv4)));
    };
    ruvia::test::run_worker_tasks(attachment, exercise());
}

TEST(Ruvia, dns_disabled_cache_leaves_shared_entries_intact) {
    ruvia::blocking_pool lookups({.thread_count_ = 1});
    asio::io_context io;
    ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = &lookups});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    const auto exercise = [&worker]() -> ruvia::task<void> {
        ruvia::dns_resolver cached(worker);
        auto first = cached.resolve("localhost", 80, {});
        const auto populated = co_await std::get<ruvia::task<ruvia::dns_resolve_result>>(std::move(first));
        EXPECT_FALSE(populated.error_);

        ruvia::dns_resolver disabled(worker, {.cache_ = {.enabled_ = false}});
        auto uncached = disabled.resolve("localhost", 80, {});
        const auto resolved = co_await std::get<ruvia::task<ruvia::dns_resolve_result>>(std::move(uncached));
        EXPECT_FALSE(resolved.error_);
        EXPECT_TRUE(std::holds_alternative<ruvia::dns_resolve_result>(cached.resolve("localhost", 80, {})));

        ruvia::dns_resolver no_cache(worker, {.cache_ = {.enabled_ = false, .max_entries_ = 0, .positive_ttl_ = {}, .negative_ttl_ = {}}});
        auto refresh = no_cache.resolve("localhost", 80, {}, {.mode_ = ruvia::dns_resolve_mode::refresh});
        const auto refreshed = co_await std::get<ruvia::task<ruvia::dns_resolve_result>>(std::move(refresh));
        EXPECT_FALSE(refreshed.error_);
        EXPECT_TRUE(std::holds_alternative<ruvia::dns_resolve_result>(cached.resolve("localhost", 80, {})));

        no_cache.invalidate_cache("localhost", 80);
        EXPECT_TRUE(std::holds_alternative<ruvia::task<ruvia::dns_resolve_result>>(cached.resolve("localhost", 80, {})));
        co_return;
    };
    ruvia::test::run_worker_tasks(attachment, exercise());
}

enum class dns_lookup_change : std::uint8_t { refresh,
    invalidate,
    clear };

void exercise_superseded_lookup(dns_lookup_change change) {
    ruvia::blocking_pool pool({.thread_count_ = 1, .queue_capacity_ = 1});
    asio::io_context io;
    ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = &pool});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    std::promise<void> entered, release;
    ASSERT_EQ(pool.post([&entered, gate = release.get_future()] {
        entered.set_value();
        gate.wait();
    }),
        ruvia::post_status::accepted);
    entered.get_future().wait();
    const auto exercise = [&]() -> ruvia::task<void> {
        ruvia::dns_resolver original(worker);
        ruvia::dns_resolver follower(worker);
        ruvia::dns_resolver refresh(worker, {.cache_ = {.positive_ttl_ = (std::chrono::seconds::max)()}});
        ruvia::worker_signal submitted(worker);
        unsigned started = 0;
        const auto lookup = [&](ruvia::dns_resolver& resolver, std::string_view host) -> ruvia::task<void> {
            ++started;
            submitted.notify();
            auto op = resolver.resolve(host, 80, {});
            const auto result = co_await std::get<ruvia::task<ruvia::dns_resolve_result>>(std::move(op));
            EXPECT_FALSE(result.error_);
            EXPECT_FALSE(result.addresses_.empty());
        };
        ruvia::task_scope scope(worker);
        scope.spawn(lookup(original, "localhost"));
        scope.spawn(lookup(follower, "LOCALHOST"));
        while (started < 2) {
            co_await submitted.wait();
        }
        auto mode = ruvia::dns_resolve_mode::cached;
        switch (change) {
            case dns_lookup_change::refresh:
                mode = ruvia::dns_resolve_mode::refresh;
                break;
            case dns_lookup_change::invalidate:
                refresh.invalidate_cache("LOCALHOST", 80);
                break;
            case dns_lookup_change::clear:
                refresh.clear_cache();
                break;
        }
        // A new lookup is refused by the full queue; joining the old one
        // would instead wait for the deadline because its worker is gated.
        const ruvia::operation_deadline deadline(std::chrono::steady_clock::now() + std::chrono::seconds(3));
        auto op = refresh.resolve("localhost", 80, deadline, {.mode_ = mode});
        const auto refused = co_await std::get<ruvia::task<ruvia::dns_resolve_result>>(std::move(op));
        release.set_value();
        EXPECT_EQ(refused.error_, asio::error::no_buffer_space);
        co_await scope.join();
        auto retry = refresh.resolve("localhost", 80, {});
        EXPECT_TRUE(std::holds_alternative<ruvia::task<ruvia::dns_resolve_result>>(retry));
        if (auto* query = std::get_if<ruvia::task<ruvia::dns_resolve_result>>(&retry)) {
            EXPECT_FALSE((co_await std::move(*query)).error_);
        }
        EXPECT_TRUE(std::holds_alternative<ruvia::dns_resolve_result>(refresh.resolve("localhost", 80, {})));
    };
    ruvia::test::run_worker_tasks(attachment, exercise());
}

TEST(Ruvia, dns_superseded_lookup_replies_to_caller_without_republishing) {
    exercise_superseded_lookup(dns_lookup_change::refresh);
}

TEST(Ruvia, dns_invalidation_detaches_pending_lookup) {
    exercise_superseded_lookup(dns_lookup_change::invalidate);
}

TEST(Ruvia, dns_clear_detaches_pending_lookup) {
    exercise_superseded_lookup(dns_lookup_change::clear);
}

namespace {

class scoped_blocking_gate final {
public:
    scoped_blocking_gate() = default;
    scoped_blocking_gate(const scoped_blocking_gate&) = delete;
    scoped_blocking_gate& operator=(const scoped_blocking_gate&) = delete;

    ~scoped_blocking_gate() {
        release();
    }

    [[nodiscard]] bool block(ruvia::blocking_pool& pool) {
        std::promise<void> entered;
        const auto status = pool.post([&entered, gate = release_.get_future()] {
            entered.set_value();
            gate.wait();
        });
        if (status != ruvia::post_status::accepted) {
            return false;
        }
        entered.get_future().wait();
        return true;
    }

    void release() {
        if (!released_) {
            released_ = true;
            release_.set_value();
        }
    }

private:
    std::promise<void> release_;
    bool released_{false};
};

}  // namespace

TEST(Ruvia, dns_bypass_cache_does_not_pollute_cache_or_singleflight) {
    // 1. bypass_cache never populates cache and never shares singleflight with cached lookups.
    {
        ruvia::blocking_pool pool({.thread_count_ = 1, .queue_capacity_ = 1});
        scoped_blocking_gate gate;
        ASSERT_TRUE(gate.block(pool));

        asio::io_context io;
        ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = &pool});
        const auto loop = attachment.loop();
        const auto worker = loop.worker();
        const auto exercise = [&]() -> ruvia::task<void> {
            ruvia::dns_resolver bypass_resolver(worker);
            ruvia::dns_resolver cached_resolver(worker);
            ruvia::worker_signal started_signal(worker);
            bool started = false;
            const auto run_bypass = [&]() -> ruvia::task<void> {
                started = true;
                started_signal.notify();
                auto op = bypass_resolver.resolve("localhost", 80, {}, {.mode_ = ruvia::dns_resolve_mode::bypass_cache});
                const auto result = co_await std::get<ruvia::task<ruvia::dns_resolve_result>>(std::move(op));
                EXPECT_FALSE(result.error_);
            };
            ruvia::task_scope scope(worker);
            scope.spawn(run_bypass());
            while (!started) {
                co_await started_signal.wait();
            }
            // A cached query must not join the in-flight bypass_cache query; with a full 1-slot queue it is rejected immediately.
            const ruvia::operation_deadline deadline(std::chrono::steady_clock::now() + std::chrono::seconds(3));
            auto cached_op = cached_resolver.resolve("localhost", 80, deadline);
            const auto refused = co_await std::get<ruvia::task<ruvia::dns_resolve_result>>(std::move(cached_op));
            gate.release();
            EXPECT_EQ(refused.error_, asio::error::no_buffer_space);
            co_await scope.join();
            // Completing bypass_cache must not populate the worker cache.
            EXPECT_TRUE(std::holds_alternative<ruvia::task<ruvia::dns_resolve_result>>(cached_resolver.resolve("localhost", 80, {})));
        };
        ruvia::test::run_worker_tasks(attachment, exercise());
    }

    // 2. bypass_cache does not join an active cached flight.
    {
        ruvia::blocking_pool pool({.thread_count_ = 1, .queue_capacity_ = 1});
        scoped_blocking_gate gate;
        ASSERT_TRUE(gate.block(pool));

        asio::io_context io;
        ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = &pool});
        const auto loop = attachment.loop();
        const auto worker = loop.worker();
        const auto exercise = [&]() -> ruvia::task<void> {
            ruvia::dns_resolver cached_resolver(worker);
            ruvia::dns_resolver bypass_resolver(worker);
            ruvia::worker_signal started_signal(worker);
            bool started = false;
            const auto run_cached = [&]() -> ruvia::task<void> {
                started = true;
                started_signal.notify();
                auto op = cached_resolver.resolve("localhost", 80, {});
                const auto result = co_await std::get<ruvia::task<ruvia::dns_resolve_result>>(std::move(op));
                EXPECT_FALSE(result.error_);
            };
            ruvia::task_scope scope(worker);
            scope.spawn(run_cached());
            while (!started) {
                co_await started_signal.wait();
            }
            const ruvia::operation_deadline deadline(std::chrono::steady_clock::now() + std::chrono::seconds(3));
            auto bypass_op = bypass_resolver.resolve("localhost", 80, deadline, {.mode_ = ruvia::dns_resolve_mode::bypass_cache});
            const auto refused = co_await std::get<ruvia::task<ruvia::dns_resolve_result>>(std::move(bypass_op));
            gate.release();
            EXPECT_EQ(refused.error_, asio::error::no_buffer_space);
            co_await scope.join();
            EXPECT_TRUE(std::holds_alternative<ruvia::dns_resolve_result>(cached_resolver.resolve("localhost", 80, {})));
        };
        ruvia::test::run_worker_tasks(attachment, exercise());
    }

    // 3. Concurrent refresh queries coalesce onto the active refresh flight instead of overwriting or failing with queue_full.
    {
        ruvia::blocking_pool pool({.thread_count_ = 1, .queue_capacity_ = 1});
        scoped_blocking_gate gate;
        ASSERT_TRUE(gate.block(pool));

        asio::io_context io;
        ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = &pool});
        const auto loop = attachment.loop();
        const auto worker = loop.worker();
        const auto exercise = [&]() -> ruvia::task<void> {
            ruvia::dns_resolver first_refresh(worker);
            ruvia::dns_resolver second_refresh(worker);
            ruvia::worker_signal started_signal(worker);
            unsigned started = 0;
            const auto launch_refresh = [&](ruvia::dns_resolver& resolver) -> ruvia::task<void> {
                ++started;
                started_signal.notify();
                auto op = resolver.resolve("localhost", 80, {}, {.mode_ = ruvia::dns_resolve_mode::refresh});
                const auto result = co_await std::get<ruvia::task<ruvia::dns_resolve_result>>(std::move(op));
                EXPECT_FALSE(result.error_);
            };
            ruvia::task_scope scope(worker);
            scope.spawn(launch_refresh(first_refresh));
            scope.spawn(launch_refresh(second_refresh));
            while (started < 2) {
                co_await started_signal.wait();
            }
            gate.release();
            co_await scope.join();
            EXPECT_TRUE(std::holds_alternative<ruvia::dns_resolve_result>(first_refresh.resolve("localhost", 80, {})));
        };
        ruvia::test::run_worker_tasks(attachment, exercise());
    }
}

TEST(Ruvia, dns_worker_stop_aborts_pending_leader_and_follower_cleanly) {
    ruvia::blocking_pool pool({.thread_count_ = 1, .queue_capacity_ = 1});
    scoped_blocking_gate gate;
    ASSERT_TRUE(gate.block(pool));

    asio::io_context io;
    ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = &pool});
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    std::error_code leader_error;
    std::error_code follower_error;
    const auto exercise = [&]() -> ruvia::task<void> {
        ruvia::dns_resolver leader(worker);
        ruvia::dns_resolver follower(worker);
        ruvia::worker_signal started_signal(worker);
        unsigned started = 0;
        const auto run_query = [&](ruvia::dns_resolver& resolver, std::error_code& out_error) -> ruvia::task<void> {
            ++started;
            started_signal.notify();
            auto op = resolver.resolve("localhost", 80, {});
            const auto result = co_await std::get<ruvia::task<ruvia::dns_resolve_result>>(std::move(op));
            out_error = result.error_;
        };
        ruvia::task_scope scope(worker);
        scope.spawn(run_query(leader, leader_error));
        scope.spawn(run_query(follower, follower_error));
        while (started < 2) {
            co_await started_signal.wait();
        }
        attachment.request_stop();
        co_await scope.join();
    };
    auto root = loop.submit(exercise()).take_value();
    attachment.run();
    std::move(root).take_value();
    EXPECT_EQ(leader_error, asio::error::operation_aborted);
    EXPECT_EQ(follower_error, asio::error::operation_aborted);
    gate.release();
}

TEST(Ruvia, http_client_periodic_dns_refresh_keeps_a_connection_to_a_retained_endpoint) {
    using namespace std::chrono_literals;
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    ruvia::test::tls_identity identity("pool.example", "DNS:pool.example", true);
    using tls_stream = asio::ssl::stream<asio::ip::tcp::socket>;
    std::optional<tls_stream> first_socket;
    std::optional<tls_stream> replacement_socket;
    http_client_pool_test::scripted_origin peer(io, worker.worker_);
    const auto port = peer.port();
    unsigned connections = 0;
    bool closed_after_shutdown = false;
    const auto accept = [&](std::optional<tls_stream>& socket) -> asio::awaitable<void> {
        socket.emplace(co_await peer.acceptor().async_accept(asio::use_awaitable), identity.context_);
        peer.watch(socket->lowest_layer());
        ++connections;
        co_await socket->async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
        EXPECT_STREQ(SSL_get_servername(socket->native_handle(), TLSEXT_NAMETYPE_host_name), "pool.example");
    };
    const auto serve = [&]() -> asio::awaitable<void> {
        co_await accept(first_socket);
        constexpr std::string_view reply = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
        std::string head;
        co_await asio::async_read_until(*first_socket, asio::dynamic_buffer(head), "\r\n\r\n", asio::use_awaitable);
        EXPECT_NE(head.find("\r\nHost: source.example\r\n"), std::string::npos);
        co_await asio::async_write(*first_socket, asio::buffer(reply), asio::use_awaitable);
        head.clear();
        std::error_code error;
        co_await asio::async_read_until(*first_socket, asio::dynamic_buffer(head), "\r\n\r\n", asio::redirect_error(asio::use_awaitable, error));
        auto* socket = &*first_socket;
        if (error) {
            co_await accept(replacement_socket);
            socket = &*replacement_socket;
            co_await asio::async_read_until(*socket, asio::dynamic_buffer(head), "\r\n\r\n", asio::use_awaitable);
        }
        EXPECT_TRUE(head.starts_with("GET /after-refresh HTTP/1.1\r\n"));
        co_await asio::async_write(*socket, asio::buffer(reply), asio::use_awaitable);
        char unused{};
        (void)co_await socket->async_read_some(asio::buffer(&unused, 1), asio::redirect_error(asio::use_awaitable, error));
        closed_after_shutdown = error == asio::error::eof || error == asio::error::connection_reset || error == asio::ssl::error::stream_truncated;
    };
    auto config = local_http_client_config("https://source.example");
    config.dial_host_ = "localhost";
    config.dial_port_ = port;
    config.tls_.ca_file_ = identity.ca_file_;
    config.tls_.server_name_ = "pool.example";
    config.versions_ = {.http2_ = false};
    config.connection_limits_.max_open_ = 1;
    config.dns_refresh_interval_ = 10ms;
    config.request_timeout_ = 2s;
    const auto loopback = ruvia::http_client_endpoint_address{"127.0.0.1", port};
    const auto extra = ruvia::http_client_endpoint_address{"127.0.0.2", port};
    // Permit installing and using the seeded snapshot. Do not allow a refresh
    // to replace it during the initial connection's handshake.
    unsigned loopback_validations = 0;
    bool primed = false;
    config.address_validator_ = std::make_shared<ruvia::http_client_address_validator>([&](const ruvia::ip_address& address, ruvia::port_number) {
        return primed || address != loopback.ip_ || ++loopback_validations <= 2;
    });
    // Configuring DNS refresh must not require the external event loop to be running.
    ruvia::http_client client(worker.loop_, config);
    ruvia::task_scope requests(worker.worker_);
    const auto operation = [&]() -> ruvia::task<void> {
        const auto origin_ref = client.ref();
        const std::array initial{loopback, extra};
        origin_ref.update_dns(initial);
        auto first = unwrap_client(co_await origin_ref.get("/prime").send());
        const auto original_id = first.connection_info().id_;
        EXPECT_EQ(first.connection_info().remote_.port(), port);
        const auto first_body = unwrap_client(co_await first.bytes());
        EXPECT_EQ(first_body.text(), "ok");
        primed = true;
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        const auto is_extra = [&](const auto& endpoint) {
            return endpoint.ip_ == extra.ip_;
        };
        while (std::ranges::any_of(origin_ref.dns_snapshot(), is_extra)) {
            if (std::chrono::steady_clock::now() >= deadline) {
                throw std::runtime_error("periodic DNS refresh did not publish the localhost snapshot");
            }
            (void)co_await ruvia::sleep_for(worker.worker_, 5ms);
        }
        auto next = unwrap_client(co_await origin_ref.get("/after-refresh").send());
        const auto next_body = unwrap_client(co_await next.bytes());
        EXPECT_EQ(next_body.text(), "ok");
        EXPECT_EQ(next.connection_info().id_, original_id);
        EXPECT_TRUE(next.connection_info().reused_);
    };
    const auto run = [&]() -> ruvia::task<void> {
        peer.start(serve());
        co_await http_client_pool_test::run_against(client, peer, requests, operation);
    };
    run_operation(worker, io, run);
    EXPECT_EQ(connections, 1U);
    EXPECT_TRUE(closed_after_shutdown);
}

}  // namespace client_tls_reconnect_tests

namespace tls_record_budget_tests {

using client_tls_reconnect_tests::acceptor_closer;
using client_tls_reconnect_tests::local_http_client_config;
using client_tls_reconnect_tests::test_worker;

struct tunnel_peer final {
    tunnel_peer(asio::io_context& io, const ruvia::worker_ref& worker, asio::ssl::context& tls) :
        acceptor_(io, {asio::ip::make_address("127.0.0.1"), 0}),
        done_(worker),
        tls_(tls) {}

    asio::awaitable<void> serve() {
        asio::ssl::stream<asio::ip::tcp::socket> stream(co_await acceptor_.async_accept(asio::use_awaitable), tls_);
        std::error_code error;
        co_await stream.async_handshake(asio::ssl::stream_base::server, asio::redirect_error(asio::use_awaitable, error));
        if (error) {
            co_return;
        }
        asio::streambuf request;
        co_await asio::async_read_until(stream, request, "\r\n\r\n", asio::redirect_error(asio::use_awaitable, error));
        if (error) {
            co_return;
        }
        constexpr std::string_view head = "HTTP/1.1 200 Connection Established\r\n\r\n";
        co_await asio::async_write(stream, asio::buffer(head), asio::use_awaitable);
        std::array<char, 128> bytes{};
        for (;;) {
            const auto count = co_await stream.async_read_some(asio::buffer(bytes), asio::redirect_error(asio::use_awaitable, error));
            received_.append(bytes.data(), count);
            if (error) {
                co_return;
            }
        }
    }

    ruvia::task<void> exercise(ruvia::http_client& client, std::uint64_t limit) {
        const acceptor_closer closer{acceptor_};
        unsigned completed = 0;
        bool failed = false;
        try {
            auto result = unwrap_client(co_await client.ref().connect("target.test:443").open());
            auto tunnel = std::move(*result.tunnel());
            for (; completed != 64; ++completed) {
                co_await tunnel.stream().write("x");
            }
        } catch (const ruvia::http_client_error&) {
            failed = true;
        }
        EXPECT_TRUE(failed);
        EXPECT_TRUE(completed < 64);
        EXPECT_EQ(completed != 0, limit != 1);
        co_await client.shutdown();
        while (!finished_) {
            co_await done_.wait();
        }
        EXPECT_TRUE(received_.size() <= limit);
        EXPECT_TRUE(std::ranges::all_of(received_, [](char byte) {
            return byte == 'x';
        }));
    }

    asio::ip::tcp::acceptor acceptor_;
    ruvia::worker_signal done_;
    asio::ssl::context& tls_;
    bool finished_{false};
    std::string received_{};
};

}  // namespace tls_record_budget_tests

namespace client_tls_reconnect_tests {

TEST(Ruvia, http_client_tls_record_budget_covers_handshake_and_replaced_connect_bio) {
    for (const int version : {TLS1_2_VERSION, TLS1_3_VERSION}) {
        for (const std::uint64_t limit : {std::uint64_t{1}, std::uint64_t{32}}) {
            decltype(auto) io = ruvia::test::new_test_io_context();
            test_worker worker(io);
            ruvia::test::tls_identity identity("localhost");
            EXPECT_TRUE(SSL_CTX_set_min_proto_version(identity.context_.native_handle(), version) == 1);
            EXPECT_TRUE(SSL_CTX_set_max_proto_version(identity.context_.native_handle(), version) == 1);
            tls_record_budget_tests::tunnel_peer peer(io, worker.worker_, identity.context_);
            asio::co_spawn(io, peer.serve(), [&](std::exception_ptr) {
                peer.finished_ = true;
                peer.done_.notify();
            });
            const std::string config_url = std::move(std::string("https://127.0.0.1:").append(std::to_string(peer.acceptor_.local_endpoint().port())));
            auto config = local_http_client_config(config_url);
            config.tls_.ca_file_ = identity.ca_file_;
            config.tls_.server_name_ = "localhost";
            config.tls_.max_outgoing_records_ = limit;
            config.request_timeout_ = std::chrono::seconds(3);
            ruvia::http_client client(worker.attachment_.loop(), config);
            run_operation(worker, io, [&] {
                return peer.exercise(client, limit);
            });
        }
    }
}

// RFC 6066 §8: a staple belongs to a server identity; a client never sends one.
TEST(Ruvia, http_client_tls_rejects_a_stapled_client_identity) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    ruvia::test::tls_identity identity("localhost");
    auto config = local_http_client_config("https://127.0.0.1:443");
    config.tls_.identity_ = ruvia::tls_identity_config{.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file(), .ocsp_response_ = {std::byte{0x30}}};
    EXPECT_THROW({ ruvia::http_client client(worker.attachment_.loop(), config); }, std::invalid_argument);
}

TEST(Ruvia, http_client_tls_rejects_unsafe_outgoing_record_limits) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    for (const std::uint64_t limit : {std::uint64_t{0}, (std::uint64_t{1} << 23) + 1}) {
        auto config = local_http_client_config("https://127.0.0.1:443");
        config.tls_.max_outgoing_records_ = limit;
        EXPECT_THROW({ ruvia::http_client client(worker.attachment_.loop(), config); }, std::invalid_argument);
    }
}

// An engaged CA or identity path must name a file: an empty one is a mistake,
// never a fallback to the system trust store or to no client certificate.
TEST(Ruvia, http_client_tls_rejects_empty_file_paths) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    const std::array<ruvia::client_tls_config, 3> invalid{
        ruvia::client_tls_config{.ca_file_ = std::filesystem::path{}},
        ruvia::client_tls_config{.identity_ = ruvia::tls_identity_config{.certificate_chain_file_ = "client.pem"}},
        ruvia::client_tls_config{.identity_ = ruvia::tls_identity_config{.private_key_file_ = "client.key"}},
    };
    for (const auto& tls : invalid) {
        auto config = local_http_client_config("https://127.0.0.1:443");
        config.tls_ = tls;
        EXPECT_THROW({ ruvia::http_client client(worker.attachment_.loop(), config); }, std::invalid_argument);
    }
}

TEST(Ruvia, tcp_client_tls_constructor_defers_credential_io_until_connect) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    ruvia::test::tls_identity identity("localhost");
    ruvia::tcp_client_config config{.host_ = "127.0.0.1", .port_ = 443};
    config.tls_.ca_file_ = identity.ca_file_.parent_path() / "absent-client-ca.pem";
    ruvia::tcp_client client(worker.attachment_.loop(), config);
    run_operation(worker, io, [&]() -> ruvia::task<void> {
        bool failed = false;
        try {
            co_await client.connect();
        } catch (const std::system_error&) {
            failed = true;
        }
        EXPECT_TRUE(failed);
        co_await client.shutdown();
    });
}

}  // namespace client_tls_reconnect_tests

namespace client_tls_admission_tests {
using client_tls_reconnect_tests::acceptor_closer;
using client_tls_reconnect_tests::local_http_client_config;
using client_tls_reconnect_tests::test_worker;
void exercise_concurrent_tls_preparation(std::optional<std::size_t> cancelled, bool invalid_ca = false) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::tls_identity identity("localhost");
    ruvia::blocking_pool blocking({.thread_count_ = 1, .queue_capacity_ = 1});
    std::promise<void> entered, release;
    const auto gate = release.get_future().share();
    ASSERT_EQ(blocking.post([gate, &entered] {
        entered.set_value();
        gate.wait();
    }),
        ruvia::post_status::accepted);
    entered.get_future().wait();
    auto attachment = ruvia::event_loop_attachment(io, {.blocking_pool_ = &blocking});
    const auto loop_for_worker = attachment.loop();
    const auto worker = loop_for_worker.worker();
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
    const auto base_url = std::string("https://localhost:").append(std::to_string(acceptor.local_endpoint().port()));
    auto config = local_http_client_config(base_url);
    // Reserve the blocking queue for credential preparation, not DNS.
    config.dial_host_ = "127.0.0.1";
    config.tls_.ca_file_ = invalid_ca ? identity.ca_file_.parent_path() / "absent-preparation-ca.pem" : identity.ca_file_;
    config.connection_limits_.max_open_ = 2;
    config.request_timeout_ = std::chrono::seconds(2);
    ruvia::http_client client(attachment.loop(), config);
    ruvia::worker_signal peer_done(worker);
    bool peer_finished = false;
    std::size_t served = 0;
    std::exception_ptr peer_failure;
    std::promise<void> requests_started;
    const auto expected_connections = invalid_ca ? 0U : (cancelled ? 1U : 2U);
    const auto serve = [&]() -> asio::awaitable<void> {
        for (std::size_t index = 0; index != expected_connections; ++index) {
            asio::ssl::stream<asio::ip::tcp::socket> stream(co_await acceptor.async_accept(asio::use_awaitable), identity.context_);
            co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
            asio::streambuf request;
            co_await asio::async_read_until(stream, request, "\r\n\r\n", asio::use_awaitable);
            constexpr std::string_view response = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
            co_await asio::async_write(stream, asio::buffer(response), asio::use_awaitable);
            ++served;
        }
    };
    asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
        peer_failure = failure;
        peer_finished = true;
        peer_done.notify();
    });
    const auto run = [&]() -> ruvia::task<void> {
        std::array<std::string, 2> bodies;
        std::array<std::exception_ptr, 2> failures;
        ruvia::stop_source stop;
        std::size_t started = 0;
        ruvia::worker_signal progress(worker);
        const auto request = [&](std::size_t index) -> ruvia::task<void> {
            ++started;
            progress.notify();
            try {
                auto response = unwrap_client(co_await client.ref().with_options({.stop_token_ = cancelled == index ? stop.token() : ruvia::stop_token{}}).get("/").send());
                const auto bytes = unwrap_client(co_await response.bytes());
                bodies[index].assign(bytes.text());
            } catch (...) {
                failures[index] = std::current_exception();
            }
        };
        ruvia::task_scope requests(worker);
        requests.spawn(request(0));
        requests.spawn(request(1));
        while (started != 2) {
            co_await progress.wait();
        }
        // Both requests are active while an unrelated job holds the sole thread.
        // Only one credential preparation can fit in the remaining queue slot.
        if (cancelled) {
            stop.request_stop();
        }
        requests_started.set_value();
        co_await requests.join();
        co_await client.shutdown();
        std::error_code ignored;
        acceptor.close(ignored);
        while (!peer_finished) {
            co_await peer_done.wait();
        }
        for (std::size_t index = 0; index != bodies.size(); ++index) {
            if (invalid_ca) {
                EXPECT_TRUE(failures[index] != nullptr);
                if (failures[index]) {
                    EXPECT_THROW(std::rethrow_exception(failures[index]), std::system_error);
                }
                EXPECT_TRUE(bodies[index].empty());
            } else if (cancelled == index) {
                EXPECT_TRUE(failures[index] != nullptr);
                if (failures[index]) {
                    try {
                        std::rethrow_exception(failures[index]);
                    } catch (const std::system_error& error) {
                        EXPECT_EQ(error.code(), std::make_error_code(std::errc::operation_canceled));
                    } catch (...) {
                        ADD_FAILURE() << "TLS cancellation returned a non-cancellation failure";
                    }
                }
                EXPECT_TRUE(bodies[index].empty());
            } else {
                if (failures[index]) {
                    std::rethrow_exception(failures[index]);
                }
                EXPECT_EQ(bodies[index], "ok");
            }
        }
        EXPECT_EQ(served, expected_connections);
        if (served == expected_connections && peer_failure) {
            std::rethrow_exception(peer_failure);
        }
    };
    std::exception_ptr failure;
    std::jthread runner([&] {
        try {
            ruvia::test::run_worker_tasks(attachment, run());
        } catch (...) {
            failure = std::current_exception();
        }
    });
    const bool responsive = requests_started.get_future().wait_for(std::chrono::seconds(2)) == std::future_status::ready;
    release.set_value();
    runner.join();
    blocking.join();
    EXPECT_TRUE(responsive);
    if (failure) {
        std::rethrow_exception(failure);
    }
}

TEST(Ruvia, concurrent_initial_tls_requests_share_one_blocking_admission) {
    exercise_concurrent_tls_preparation(std::nullopt);
}

TEST(Ruvia, initial_tls_cancellation_preserves_the_other_preparing_request) {
    for (const std::size_t cancelled : {0U, 1U}) {
        exercise_concurrent_tls_preparation(cancelled);
    }
}

TEST(Ruvia, concurrent_initial_tls_requests_receive_the_credential_failure) {
    exercise_concurrent_tls_preparation(std::nullopt, true);
}

TEST(Ruvia, tls_admission_rejection_leaves_credentials_available_for_preparation) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::tls_identity identity("localhost");
    ruvia::blocking_pool blocking({.thread_count_ = 1, .queue_capacity_ = 1});
    std::promise<void> entered, release;
    const auto gate = release.get_future().share();
    ASSERT_EQ(blocking.post([gate, &entered] {
        entered.set_value();
        gate.wait();
    }),
        ruvia::post_status::accepted);
    entered.get_future().wait();
    auto attachment = ruvia::event_loop_attachment(io, {.blocking_pool_ = &blocking});
    const auto loop_for_worker = attachment.loop();
    const auto worker = loop_for_worker.worker();
    auto config = local_http_client_config("https://127.0.0.1:443");
    config.tls_.ca_file_ = identity.ca_file_.parent_path() / "absent-after-rejection-ca.pem";
    ruvia::http_client client(attachment.loop(), config);
    const auto run = [&]() -> ruvia::task<void> {
        auto [completion, receiver] = ruvia::make_one_shot<bool>(worker);
        EXPECT_EQ(blocking.post([completion = std::move(completion)] {
            (void)completion.complete(true);
        }),
            ruvia::post_status::accepted);
        std::exception_ptr unexpected;
        try {
            (void)unwrap_client(co_await client.ref().get("/").send());
            ADD_FAILURE() << "TLS preparation bypassed the full blocking queue";
        } catch (const ruvia::blocking_operation_rejected& error) {
            EXPECT_EQ(error.status(), ruvia::blocking_status::queue_full);
        } catch (...) {
            unexpected = std::current_exception();
        }
        release.set_value();
        const auto drained = co_await receiver.wait({.timeout_ = std::chrono::seconds(2)});
        EXPECT_TRUE(drained.has_value());
        // A rejected attempt did not read the file. A later admitted attempt
        // must now report the missing CA, not replay the old queue rejection.
        try {
            (void)unwrap_client(co_await client.ref().get("/").send());
            ADD_FAILURE() << "TLS preparation ignored a missing CA file";
        } catch (const std::system_error&) {
        } catch (...) {
            if (!unexpected) {
                unexpected = std::current_exception();
            }
        }
        co_await client.shutdown();
        if (unexpected) {
            std::rethrow_exception(unexpected);
        }
    };
    ruvia::test::run_worker_tasks(attachment, run());
    blocking.join();
}

}  // namespace client_tls_admission_tests

namespace client_tls_preparation_tests {
using client_tls_reconnect_tests::acceptor_closer;
using client_tls_reconnect_tests::local_http_client_config;
using client_tls_reconnect_tests::test_worker;
enum class tls_startup_cancel : std::uint8_t { caller,
    timeout,
    shutdown };

void exercise_initial_tls_cancellation(bool raw_tcp, tls_startup_cancel mode) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::tls_identity identity("localhost");
    ruvia::blocking_pool blocking({.thread_count_ = 1, .queue_capacity_ = 4});
    std::promise<void> release;
    const auto gate = release.get_future().share();
    ASSERT_EQ(blocking.post([gate] {
        gate.wait();
    }),
        ruvia::post_status::accepted);
    auto attachment = ruvia::event_loop_attachment(io, {.blocking_pool_ = &blocking});
    const auto loop_for_worker = attachment.loop();
    const auto worker = loop_for_worker.worker();
    auto run = [&]() -> ruvia::task<void> {
        std::unique_ptr<ruvia::tcp_client> tcp;
        std::unique_ptr<ruvia::http_client> http;
        if (raw_tcp) {
            ruvia::tcp_client_config config{.host_ = "127.0.0.1", .port_ = 443};
            config.tls_.ca_file_ = identity.ca_file_;
            tcp = std::make_unique<ruvia::tcp_client>(attachment.loop(), config);
        } else {
            auto config = local_http_client_config("https://127.0.0.1:443");
            config.tls_.ca_file_ = identity.ca_file_;
            http = std::make_unique<ruvia::http_client>(attachment.loop(), config);
        }
        ruvia::stop_source stop;
        bool finished = false;
        bool retired = false;
        std::exception_ptr failure;
        const auto start = [&]() -> ruvia::task<void> {
            try {
                ruvia::operation_options options{.timeout_ = mode == tls_startup_cancel::timeout ? std::chrono::milliseconds(5) : std::chrono::seconds(2), .stop_token_ = stop.token()};
                if (tcp) {
                    co_await tcp->connect(options);
                } else {
                    (void)unwrap_client(co_await http->ref().with_options(options).get("/").send());
                }
                ADD_FAILURE() << "cancelled TLS startup succeeded";
            } catch (const ruvia::http_client_error& error) {
                const auto expected = mode == tls_startup_cancel::shutdown ? ruvia::make_error_code(ruvia::http_client_errc::closing) : std::make_error_code(mode == tls_startup_cancel::timeout ? std::errc::timed_out : std::errc::operation_canceled);
                EXPECT_EQ(error.code(), expected);
            } catch (const std::system_error& error) {
                EXPECT_EQ(error.code(), std::make_error_code(mode == tls_startup_cancel::timeout ? std::errc::timed_out : std::errc::operation_canceled));
            } catch (...) {
                failure = std::current_exception();
            }
            finished = true;
        };
        const auto shutdown = [&]() -> ruvia::task<void> {
            if (tcp) {
                co_await tcp->shutdown();
            } else {
                co_await http->shutdown();
            }
            retired = true;
        };
        ruvia::task_scope tasks(worker);
        tasks.spawn(start());
        if (mode == tls_startup_cancel::caller) {
            stop.request_stop();
        } else if (mode == tls_startup_cancel::shutdown) {
            tasks.spawn(shutdown());
        }
        (void)co_await ruvia::sleep_for(worker, std::chrono::milliseconds(20));
        EXPECT_FALSE(finished);
        EXPECT_FALSE(retired);
        release.set_value();
        co_await tasks.join();
        EXPECT_TRUE(finished);
        co_await shutdown();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    ruvia::test::run_worker_tasks(attachment, run());
    blocking.join();
}

TEST(Ruvia, initial_tls_preparation_cancellation_joins_work_before_client_retirement) {
    for (const bool raw_tcp : {false, true}) {
        for (const auto mode : {tls_startup_cancel::caller, tls_startup_cancel::timeout, tls_startup_cancel::shutdown}) {
            exercise_initial_tls_cancellation(raw_tcp, mode);
        }
    }
}

// RFC 9113 §9.2.1: renegotiation is disabled. A TLS 1.2 server's HelloRequest
// is answered with a no_renegotiation alert, which ends the server's attempt,
// while the response already sent is still delivered.
TEST(Ruvia, http_client_tls_refuses_server_initiated_renegotiation) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    test_worker worker(io);
    ruvia::test::tls_identity identity("localhost");
    EXPECT_EQ(SSL_CTX_set_max_proto_version(identity.context_.native_handle(), TLS1_2_VERSION), 1);
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
    bool peer_finished = false;
    bool renegotiation_refused = false;
    std::exception_ptr peer_failure;
    ruvia::worker_signal peer_done(worker.worker_);
    const auto serve = [&]() -> asio::awaitable<void> {
        asio::ssl::stream<asio::ip::tcp::socket> stream(co_await acceptor.async_accept(asio::use_awaitable), identity.context_);
        co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
        asio::streambuf request;
        co_await asio::async_read_until(stream, request, "\r\n\r\n", asio::use_awaitable);
        // Sends HelloRequest; the client's reply arrives with later reads.
        if (SSL_renegotiate(stream.native_handle()) != 1) {
            throw std::runtime_error("cannot request TLS renegotiation");
        }
        co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
        constexpr std::string_view response = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
        co_await asio::async_write(stream, asio::buffer(response), asio::use_awaitable);
        std::array<char, 256> bytes_value{};
        std::error_code error;
        while (co_await stream.async_read_some(asio::buffer(bytes_value), asio::redirect_error(asio::use_awaitable, error))) {
        }
        renegotiation_refused = error.category() == asio::error::get_ssl_category() && ERR_GET_REASON(static_cast<unsigned long>(error.value())) == SSL_R_NO_RENEGOTIATION;
    };
    asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
        peer_failure = failure;
        peer_finished = true;
        peer_done.notify();
    });
    const std::string config_url = std::move(std::string("https://localhost:").append(std::to_string(acceptor.local_endpoint().port())));
    auto config = local_http_client_config(config_url);
    config.tls_.ca_file_ = identity.ca_file_;
    config.request_timeout_ = std::chrono::seconds(3);
    ruvia::http_client client(worker.attachment_.loop(), config);
    auto operation = [&]() -> ruvia::task<void> {
        const acceptor_closer closer{acceptor};
        auto response = unwrap_client(co_await client.ref().get("/renegotiate").send());
        const auto bytes_value = unwrap_client(co_await response.bytes());
        EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(bytes_value.bytes().data()), bytes_value.size()), "ok");
        co_await client.shutdown();
        while (!peer_finished) {
            co_await peer_done.wait();
        }
        if (peer_failure) {
            std::rethrow_exception(peer_failure);
        }
    };
    run_operation(worker, io, operation);
    EXPECT_TRUE(renegotiation_refused);
}

// RFC 9112 §9.8 / RFC 9846 §6.1: the client sends close_notify before it
// closes a TLS connection: when a response ends the connection, when shutdown
// retires an idle keep-alive connection, and when shutdown ends an HTTP/2
// session whose reader is still waiting for input.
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
        decltype(auto) io = ruvia::test::new_test_io_context();
        test_worker worker(io);
        ruvia::test::tls_identity identity("localhost");
        if (mode == peer_mode::http2) {
            SSL_CTX_set_alpn_select_cb(identity.context_.native_handle(), [](SSL*, const unsigned char** out, unsigned char* outlen, const unsigned char* in, unsigned int inlen, void*) -> int {
                static constexpr unsigned char h2[] = {2, 'h', '2'};
                return SSL_select_next_proto(const_cast<unsigned char**>(out), outlen, h2, sizeof(h2), in, inlen) == OPENSSL_NPN_NEGOTIATED ? SSL_TLSEXT_ERR_OK : SSL_TLSEXT_ERR_ALERT_FATAL;
            }, nullptr);
        }
        asio::ip::tcp::acceptor acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
        std::exception_ptr peer_failure;
        ruvia::worker_signal peer_done(worker.worker_);
        bool peer_finished = false;
        // eof is the client's close_notify; stream_truncated a bare TCP close.
        std::error_code client_end;
        const auto serve = [&]() -> asio::awaitable<void> {
            asio::ssl::stream<asio::ip::tcp::socket> stream(co_await acceptor.async_accept(asio::use_awaitable), identity.context_);
            co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
            std::array<char, 16384> input{};
#if defined(RUVIA_ENABLE_HTTP2)
            if (mode == peer_mode::http2) {
                std::error_code write_error;
                auto connection = ruvia::http2_connection::server();
                std::string output;
                while (!client_end) {
                    if (connection.wants_write()) {
                        ruvia::test::drain_output(connection, output);
                        // A failed write leaves the client's end to the next read.
                        (void)co_await asio::async_write(stream, asio::buffer(output), asio::redirect_error(asio::use_awaitable, write_error));
                    }
                    const auto count = co_await stream.async_read_some(asio::buffer(input), asio::redirect_error(asio::use_awaitable, client_end));
                    (void)connection.feed(std::string_view(input.data(), count));
                    while (auto event = connection.next_event()) {
                        if (auto* request = event->request_head()) {
                            const auto stream_id = request->stream_id();
                            const auto built = request->build_request();
                            ruvia::http_response response;
                            response.body("ok");
                            (void)connection.submit_response_head(stream_id, response, ruvia::plan_buffered_http_response_write(built.known_method(), response));
                            (void)connection.submit_data(stream_id, response.body(), ruvia::http_stream_end::end_stream, 65535);
                        }
                    }
                }
                co_return;
            }
#endif
            asio::streambuf request;
            co_await asio::async_read_until(stream, request, "\r\n\r\n", asio::use_awaitable);
            const std::string_view response = mode == peer_mode::http1_close ? "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 2\r\n\r\nok" : "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
            co_await asio::async_write(stream, asio::buffer(response), asio::use_awaitable);
            while (!client_end) {
                (void)co_await stream.async_read_some(asio::buffer(input), asio::redirect_error(asio::use_awaitable, client_end));
            }
        };
        asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
            peer_failure = failure;
            peer_finished = true;
            peer_done.notify();
        });
        const std::string config_url = std::move(std::string("https://localhost:").append(std::to_string(acceptor.local_endpoint().port())));
        auto config = local_http_client_config(config_url);
        config.tls_.ca_file_ = identity.ca_file_;
        config.request_timeout_ = std::chrono::seconds(3);
        if (mode == peer_mode::http2) {
            config.versions_ = ruvia::http_client_versions{.http1_ = false};
        }
        ruvia::http_client client(worker.attachment_.loop(), config);
        auto operation = [&]() -> ruvia::task<void> {
            const acceptor_closer closer{acceptor};
            auto response = unwrap_client(co_await client.ref().get("/close-notify").send());
            const auto bytes_value = unwrap_client(co_await response.bytes());
            EXPECT_EQ(bytes_value.size(), std::size_t{2});
            co_await client.shutdown();
            while (!peer_finished) {
                co_await peer_done.wait();
            }
            if (peer_failure) {
                std::rethrow_exception(peer_failure);
            }
            EXPECT_TRUE(client_end == asio::error::eof);
        };
        run_operation(worker, io, operation);
    }
}

// The idle probe never decrypts: any record a TLS peer sends while the pooled
// connection idles, a TLS 1.3 session ticket as much as a close_notify,
// retires the connection, and the next request uses a fresh one.
TEST(Ruvia, http_client_tls_idle_probe_retires_a_connection_with_unread_peer_records) {
    for (const bool peer_closes : {false, true}) {
        decltype(auto) io = ruvia::test::new_test_io_context();
        test_worker worker(io);
        ruvia::test::tls_identity identity("localhost");
        asio::ip::tcp::acceptor acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
        unsigned connections = 0;
        bool idle_sent = false;
        ruvia::worker_signal idle_sent_signal(worker.worker_);
        std::exception_ptr peer_failure;
        ruvia::worker_signal peer_done(worker.worker_);
        bool peer_finished = false;
        const auto answer = [](asio::ssl::stream<asio::ip::tcp::socket>& stream, std::string_view body) -> asio::awaitable<void> {
            asio::streambuf request;
            co_await asio::async_read_until(stream, request, "\r\n\r\n", asio::use_awaitable);
            const std::string response = std::move(std::string("HTTP/1.1 200 OK\r\nContent-Length: ").append(std::to_string(body.size()))) + "\r\n\r\n" + std::string(body);
            co_await asio::async_write(stream, asio::buffer(response), asio::use_awaitable);
        };
        const auto serve = [&]() -> asio::awaitable<void> {
            asio::ssl::stream<asio::ip::tcp::socket> first(co_await acceptor.async_accept(asio::use_awaitable), identity.context_);
            ++connections;
            co_await first.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
            co_await answer(first, "first");
            if (peer_closes) {
                // Starting the shutdown writes close_notify at once; it then
                // waits for the client's reply, which ends when the client
                // drops the retired connection.
                idle_sent = true;
                idle_sent_signal.notify();
                std::error_code ignored;
                co_await first.async_shutdown(asio::redirect_error(asio::use_awaitable, ignored));
            } else {
                if (SSL_new_session_ticket(first.native_handle()) != 1) {
                    throw std::runtime_error("TLS 1.3 was not negotiated");
                }
                // A post-handshake handshake step sends the ticket immediately.
                co_await first.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
                idle_sent = true;
                idle_sent_signal.notify();
            }
            // No FIN precedes the client's probe: only the idle record retires
            // the first connection.
            asio::ssl::stream<asio::ip::tcp::socket> second(co_await acceptor.async_accept(asio::use_awaitable), identity.context_);
            ++connections;
            co_await second.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
            co_await answer(second, "second");
        };
        asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
            peer_failure = failure;
            peer_finished = true;
            peer_done.notify();
        });
        const std::string config_url = std::move(std::string("https://localhost:").append(std::to_string(acceptor.local_endpoint().port())));
        auto config = local_http_client_config(config_url);
        config.tls_.ca_file_ = identity.ca_file_;
        config.connection_limits_.max_open_ = 1;
        config.request_timeout_ = std::chrono::seconds(3);
        ruvia::http_client client(worker.attachment_.loop(), config);
        auto operation = [&]() -> ruvia::task<void> {
            const acceptor_closer closer{acceptor};
            for (const std::string_view expected : {std::string_view("first"), std::string_view("second")}) {
                auto response = unwrap_client(co_await client.ref().get("/idle").send());
                const auto bytes_value = unwrap_client(co_await response.bytes());
                EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(bytes_value.bytes().data()), bytes_value.size()), expected);
                while (!idle_sent) {
                    co_await idle_sent_signal.wait();
                }
                // Let the idle record reach the pooled socket.
                (void)co_await ruvia::sleep_for(worker.worker_, std::chrono::milliseconds(100));
            }
            while (!peer_finished) {
                co_await peer_done.wait();
            }
            if (peer_failure) {
                std::rethrow_exception(peer_failure);
            }
            const auto stats = client.ref().stats();
            EXPECT_EQ(stats.failed_requests_, std::size_t{0});
            EXPECT_EQ(stats.idle_connections_with_pending_input_, std::size_t{1});
            co_await client.shutdown();
        };
        run_operation(worker, io, operation);
        EXPECT_EQ(connections, 2U);
    }
}

}  // namespace client_tls_preparation_tests

namespace {

[[nodiscard]] std::string read_file_text(const std::filesystem::path& file_path) {
    std::ifstream in(file_path, std::ios::binary);
    if (!in) {
        throw std::runtime_error("failed to read test file");
    }
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

}  // namespace

TEST(Ruvia, asio_endpoint_conversions_dns_primitives_and_in_memory_mtls_tcp_client) {
    // Endpoint round-trips (IPv4 + IPv6 with scope_id).
    const auto v4 = ruvia::ip_endpoint(ruvia::ip_address("192.0.2.10"), 8443);
    const auto asio_tcp_v4 = ruvia::to_asio_tcp_endpoint(v4);
    EXPECT_EQ(ruvia::to_ip_endpoint(asio_tcp_v4), v4);

    const auto v6 = ruvia::ip_endpoint(ruvia::ip_address::ipv6({0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}, 7), 9000);
    const auto asio_udp_v6 = ruvia::to_asio_udp_endpoint(v6);
    EXPECT_EQ(ruvia::to_ip_endpoint(asio_udp_v6), v6);

    // DNS syntax validation & RFC 8305 family interleaving.
    EXPECT_TRUE(ruvia::is_valid_dns_host("api.example.com."));
    EXPECT_FALSE(ruvia::is_valid_dns_host("127.0.0.1"));
    EXPECT_FALSE(ruvia::is_valid_dns_host("-bad.example.com"));

    struct fake_entry final {
        asio::ip::tcp::endpoint ep_;
        [[nodiscard]] const asio::ip::tcp::endpoint& endpoint() const noexcept {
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
    ASSERT_TRUE(interleaver.has_next());
    EXPECT_EQ(interleaver.next()->address().to_string(), "2001:db8::1");
    EXPECT_EQ(interleaver.next()->address().to_string(), "192.0.2.1");
    EXPECT_EQ(interleaver.next()->address().to_string(), "2001:db8::2");
    EXPECT_FALSE(interleaver.has_next());

    // Real mTLS tcp_client with in-memory PEM (ca_pem_, certificate_chain_pem_, private_key_pem_),
    // scatter-gather write(span<const byte_view>), local_endpoint/peer_endpoint, and finish() half-close!
    ruvia::test::tls_identity server_id("localhost", "DNS:localhost,IP:127.0.0.1");
    ruvia::test::tls_identity client_id("mtls-client", "DNS:mtls-client");

    SSL_CTX_set_verify(server_id.context_.native_handle(), SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
    ASSERT_EQ(SSL_CTX_load_verify_locations(server_id.context_.native_handle(), client_id.ca_file_.string().c_str(), nullptr), 1);

    const std::string server_ca_pem = read_file_text(server_id.ca_file_);
    const std::string client_cert_pem = read_file_text(client_id.ca_file_);
    const std::string client_key_pem = read_file_text(client_id.private_key_file());

    ruvia::event_loop_pool loops({.loop_count_ = 1, .queue_capacity_ = 64});
    loops.start();
    const auto loop = loops.loop(0);

    auto run_mtls_and_dialer = [&]() -> ruvia::task<void> {
        auto& io = ruvia::asio_context(loop);

        // 1. Verify dns_resolver sync literal path + happy_eyeballs_dialer live connect.
        ruvia::dns_resolver resolver(loop.worker());
        auto literal_op = resolver.resolve("127.0.0.1", 8080, ruvia::operation_deadline{});
        const auto* sync_res = std::get_if<ruvia::dns_resolve_result>(&literal_op);
        EXPECT_TRUE(sync_res != nullptr && sync_res->literal_.has_value() && !sync_res->error_);
        resolver.cancel();

        asio::ip::tcp::acceptor he_acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
        asio::ip::tcp::resolver native_resolver(io);
        const auto he_results = native_resolver.resolve("127.0.0.1", std::to_string(he_acceptor.local_endpoint().port()));
        asio::ip::tcp::socket accepted_he(io);
        bool he_accepted = false;
        he_acceptor.async_accept(accepted_he, [&](std::error_code ec) {
            he_accepted = !ec;
        });
        ruvia::happy_eyeballs_dialer dialer(loop.worker(), ruvia::asio_executor(loop.worker()), he_results);
        auto dialed = co_await dialer.connect();
        EXPECT_FALSE(dialed.error_);
        EXPECT_TRUE(dialed.socket_.has_value());
        if (dialed.socket_) {
            ruvia::close_socket(*dialed.socket_);
        }
        while (!he_accepted) {
            (void)co_await ruvia::sleep_for(loop.worker(), std::chrono::milliseconds(1));
        }
        ruvia::close_socket(accepted_he);
        he_acceptor.close();

        // 2. Verify tcp_client in-memory mTLS + scatter-gather write + finish() half-close.
        asio::ip::tcp::acceptor tls_acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
        const auto server_port = tls_acceptor.local_endpoint().port();
        std::string server_received;
        std::exception_ptr server_error;
        bool server_done = false;

        asio::co_spawn(
            io,
            [&]() -> asio::awaitable<void> {
            asio::ssl::stream<asio::ip::tcp::socket> stream(co_await tls_acceptor.async_accept(asio::use_awaitable), server_id.context_);
            co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
            std::array<char, 64> buf{};
            for (;;) {
                std::error_code ec;
                const auto n = co_await stream.async_read_some(asio::buffer(buf), asio::redirect_error(asio::use_awaitable, ec));
                if (n > 0) {
                    server_received.append(buf.data(), n);
                }
                if (ec) {
                    break;
                }
            }
            co_await asio::async_write(stream, asio::buffer(std::string_view("ack:")), asio::use_awaitable);
            co_await asio::async_write(stream, asio::buffer(server_received), asio::use_awaitable);
            std::error_code shutdown_ec;
            co_await stream.async_shutdown(asio::redirect_error(asio::use_awaitable, shutdown_ec));
        },
            [&](std::exception_ptr ep) {
            server_error = ep;
            server_done = true;
        });

        ruvia::tcp_client_config cfg;
        cfg.host_ = "127.0.0.1";
        cfg.port_ = server_port;
        cfg.tls_.ca_pem_ = server_ca_pem;
        cfg.tls_.server_name_ = "localhost";
        cfg.tls_.identity_ = ruvia::tls_identity_config{
            .certificate_chain_pem_ = client_cert_pem,
            .private_key_pem_ = client_key_pem,
        };

        auto owner = std::make_unique<ruvia::tcp_client>(loop, cfg);
        auto& client = *owner;
        co_await client.connect();
        EXPECT_EQ(client.peer_endpoint().port().value(), server_port);
        EXPECT_NE(client.local_endpoint().port().value(), std::uint16_t{0});

        const std::array<ruvia::byte_view, 2> chunks{
            ruvia::as_bytes(std::string_view("hello-")),
            ruvia::as_bytes(std::string_view("mtls")),
        };
        co_await client.write(chunks);
        co_await client.finish();

        std::string reply;
        while (const auto part = co_await client.read_text()) {
            reply.append(*part);
        }
        EXPECT_EQ(reply, "ack:hello-mtls");
        auto cold_text = client.read_text();
        co_await client.shutdown();
        owner.reset();
        EXPECT_THROW((void)co_await std::move(cold_text), std::logic_error);

        while (!server_done) {
            (void)co_await ruvia::sleep_for(loop.worker(), std::chrono::milliseconds(1));
        }
        if (server_error) {
            std::rethrow_exception(server_error);
        }
    };

    loop.submit(run_mtls_and_dialer()).take_value().take_value();
    loops.join();
}

TEST(Ruvia, dns_resolver_overlong_hostname_always_reports_nonzero_error) {
    ruvia::event_loop_pool loops({.loop_count_ = 1});
    auto loop = loops.loop(0);
    loops.start();
    const std::string overlong_host(1100, 'a');
    auto check = [&]() -> ruvia::task<void> {
        ruvia::dns_resolver resolver(loop.worker());
        auto operation = resolver.resolve(overlong_host, 443, {});
        const auto resolved = std::holds_alternative<ruvia::dns_resolve_result>(operation) ? std::move(std::get<ruvia::dns_resolve_result>(operation)) : co_await std::move(std::get<ruvia::task<ruvia::dns_resolve_result>>(operation));
        EXPECT_TRUE(static_cast<bool>(resolved.error_));
        EXPECT_TRUE(resolved.addresses_.empty());
    };
    loop.submit(check()).take_value().take_value();
    loops.join();
}
