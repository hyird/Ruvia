#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <memory>
#include <optional>
#include <semaphore>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/ip/address_v4.hpp>
#include <asio/ip/address_v6.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ip/v6_only.hpp>
#include <asio/post.hpp>
#include <asio/read.hpp>
#include <asio/read_until.hpp>
#include <asio/redirect_error.hpp>
#include <asio/ssl/context.hpp>
#include <asio/ssl/stream.hpp>
#include <asio/steady_timer.hpp>
#include <asio/streambuf.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/use_future.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>
#include <openssl/ssl.h>
#include <tl/expected.hpp>

#include "http_server_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/asio_ip_endpoint.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/byte_view.h"
#include "ruvia/client_tcp_transport.h"
#include "ruvia/dns_resolver.h"
#include "ruvia/event_loop.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_header.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_scope.h"
#include "ruvia/tcp_client.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"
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

namespace ruvia::test::dynamic_origin_tests {

struct observed_configuration final {
    worker_signal& retired_;
    bool& destroyed_;
    ~observed_configuration() {
        destroyed_ = true;
        retired_.notify();
    }
};
// Scripted persistent connections. Each receives the same sequence of replies;
// an empty reply leaves its request pending until the client closes the transport.
class peer final {
public:
    peer(asio::io_context& io, const worker_ref& worker, std::span<const std::string_view> replies, std::size_t connection_count = 1) :
        acceptor_(io, {asio::ip::make_address("127.0.0.1"), 0}),
        socket_(io),
        replies_(replies),
        connection_count_(connection_count),
        received_(worker),
        finished_(worker) {
        asio::co_spawn(io, serve(), [this](std::exception_ptr failure) {
            failure_ = std::move(failure);
            complete_ = true;
            received_.notify();
            finished_.notify();
        });
    }

    [[nodiscard]] std::string url() const {
        return "http://127.0.0.1:" + std::to_string(acceptor_.local_endpoint().port());
    }

    task<void> received() {
        while (requests_.empty() && !complete_) {
            co_await received_.wait();
        }
        if (requests_.empty()) {
            throw std::runtime_error("HTTP peer ended before receiving a request");
        }
    }

    task<void> join() {
        while (!complete_) {
            co_await finished_.wait();
        }
        if (failure_ && !aborted_) {
            std::rethrow_exception(failure_);
        }
    }

    void abort() noexcept {
        aborted_ = true;
        std::error_code ignored;
        acceptor_.close(ignored);
        socket_.close(ignored);
    }

    std::vector<std::string> requests_{};
    bool client_closed_{};

private:
    asio::awaitable<void> serve() {
        for (std::size_t connection = 0; connection < connection_count_; ++connection) {
            co_await serve_connection();
        }
    }

    asio::awaitable<void> serve_connection() {
        socket_ = co_await acceptor_.async_accept(asio::use_awaitable);
        std::string input;
        for (const auto reply : replies_) {
            const auto count = co_await asio::async_read_until(socket_, asio::dynamic_buffer(input), "\r\n\r\n", asio::use_awaitable);
            requests_.emplace_back(input.substr(0, count));
            input.erase(0, count);
            received_.notify();
            if (!reply.empty()) {
                co_await asio::async_write(socket_, asio::buffer(reply), asio::use_awaitable);
            }
        }
        std::array<char, 1> trailing;
        std::error_code error;
        (void)co_await socket_.async_read_some(asio::buffer(trailing), asio::redirect_error(asio::use_awaitable, error));
        client_closed_ = error == asio::error::eof || error == asio::error::connection_reset;
        if (!client_closed_) {
            throw std::runtime_error("HTTP peer expected client transport retirement");
        }
    }

    asio::ip::tcp::acceptor acceptor_;
    asio::ip::tcp::socket socket_;
    std::span<const std::string_view> replies_;
    std::size_t connection_count_;
    worker_signal received_;
    worker_signal finished_;
    std::exception_ptr failure_;
    bool complete_{};
    bool aborted_{};
};

[[nodiscard]] task<void> expect_closed(task<tl::expected<http_client_response, http_client_failure>> operation) {
    const auto result = co_await std::move(operation);
    EXPECT_FALSE(result.has_value());
    if (!result) {
        EXPECT_EQ(result.error().code(), make_error_code(http_client_errc::closing));
    }
}

}  // namespace ruvia::test::dynamic_origin_tests

TEST(Ruvia, http_client_dynamic_origins_own_inputs_and_atomically_replace_one_alias) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_client client(attachment.loop(), std::span<const ruvia::http_client_config>{});
        std::exception_ptr failure;
        try {
            std::string alias = "default";
            std::string url = "http://127.0.0.1:8001";
            auto update = client.upsert({.alias_ = alias, .base_url_ = url});
            alias.assign("changed");
            url.assign("http://127.0.0.1:8999");
            co_await std::move(update);
            auto original = client.ref();
            EXPECT_EQ(original.port(), 8001);
            auto cold_send = original.get("/cold").send();
            auto cold_upload = original.post("/cold-upload").upload();

            EXPECT_THROW((void)client.upsert({.base_url_ = "http://127.0.0.1:8002/path"}), std::invalid_argument);
            EXPECT_EQ(client.ref().port(), 8001);
            EXPECT_THROW((void)client.upsert({.alias_ = "", .base_url_ = "http://127.0.0.1:8002"}), std::invalid_argument);
            EXPECT_THROW((void)client.remove(""), std::invalid_argument);
            EXPECT_FALSE(client.remove("missing"));

            co_await client.upsert({.alias_ = "unchanged", .base_url_ = "http://127.0.0.1:8003"});
            auto unchanged = client.ref("unchanged");
            co_await client.upsert({.base_url_ = "http://127.0.0.1:8002"});
            EXPECT_EQ(client.ref().port(), 8002);
            EXPECT_EQ(original.port(), 8001);
            EXPECT_EQ(unchanged.port(), 8003);
            co_await ruvia::test::dynamic_origin_tests::expect_closed(std::move(cold_send));
            try {
                (void)unwrap_client(co_await std::move(cold_upload));
                ADD_FAILURE() << "retired origin admitted a cold upload";
            } catch (const ruvia::http_client_error& error) {
                EXPECT_EQ(error.code(), ruvia::make_error_code(ruvia::http_client_errc::closing));
            }

            auto removed = client.ref();
            auto removed_send = removed.get("/removed").send();
            EXPECT_TRUE(client.remove("default"));
            EXPECT_FALSE(client.remove("default"));
            try {
                (void)client.ref("default");
                ADD_FAILURE() << "removed alias remained visible";
            } catch (const ruvia::http_client_error& error) {
                EXPECT_EQ(error.code(), ruvia::make_error_code(ruvia::http_client_errc::not_configured));
            }
            EXPECT_EQ(removed.port(), 8002);
            EXPECT_EQ(client.ref().port(), 8003);
            co_await ruvia::test::dynamic_origin_tests::expect_closed(std::move(removed_send));
            co_await client.upsert({.base_url_ = "http://127.0.0.1:8004"});
            EXPECT_EQ(client.ref().port(), 8004);
            EXPECT_EQ(client.ref("unchanged").port(), 8003);
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        EXPECT_THROW((void)client.upsert({.base_url_ = "http://127.0.0.1:8005"}), ruvia::http_client_error);
        EXPECT_THROW((void)client.remove("default"), ruvia::http_client_error);
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    ruvia::test::run_worker_tasks(attachment, run());
}

TEST(Ruvia, http_client_dynamic_origins_preserve_other_pool_connections_and_cookies) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const auto loop = attachment.loop();
    constexpr std::string_view reply = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nSet-Cookie: stable=1; Path=/\r\n\r\n";
    const std::array replies{reply, reply};
    ruvia::test::dynamic_origin_tests::peer peer(io, loop.worker(), replies);
    const auto url = peer.url();
    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_client client(loop, {.alias_ = "stable", .base_url_ = url, .request_timeout_ = std::chrono::seconds(2), .versions_ = ruvia::http_client_versions{.http2_ = false}, .received_cookies_ = ruvia::http_client_received_cookie_policy::retain_and_send});
        std::exception_ptr failure;
        try {
            auto stable = client.ref("stable");
            auto first = unwrap_client(co_await stable.get("/first").send());
            EXPECT_TRUE(unwrap_client(first.body().verify_complete()));
            const auto before = stable.stats().completed_requests_;
            co_await client.upsert({.alias_ = "other", .base_url_ = "http://127.0.0.1:8001"});
            co_await client.upsert({.alias_ = "other", .base_url_ = "http://127.0.0.1:8002"});
            EXPECT_TRUE(client.remove("other"));
            auto second = unwrap_client(co_await client.ref("stable").get("/second").send());
            EXPECT_TRUE(unwrap_client(second.body().verify_complete()));
            EXPECT_EQ(stable.stats().completed_requests_, before + 1);
            EXPECT_EQ(peer.requests_.size(), 2U);
            if (peer.requests_.size() == 2) {
                EXPECT_NE(peer.requests_[1].find("stable=1"), std::string_view::npos);
            }
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        if (failure) {
            peer.abort();
        }
        co_await peer.join();
        EXPECT_TRUE(peer.client_closed_);
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    ruvia::test::run_worker_tasks(attachment, run());
}

TEST(Ruvia, http_client_refreshes_selected_origin_idle_limit_and_reuses_the_fallback) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const auto loop = attachment.loop();
    constexpr std::string_view fallback_reply = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nX-Origin: fallback\r\n\r\n";
    constexpr std::array fallback_replies{fallback_reply, fallback_reply};
    constexpr std::array selected_replies{std::string_view{"HTTP/1.1 200 OK\r\nContent-Length: 0\r\nX-Origin: selected\r\n\r\n"}};
    ruvia::test::dynamic_origin_tests::peer fallback(io, loop.worker(), fallback_replies);
    // One connection before the refresh, and one per request with idle reuse disabled.
    ruvia::test::dynamic_origin_tests::peer selected(io, loop.worker(), selected_replies, 3);
    const auto fallback_url = fallback.url();
    const auto selected_url = selected.url();

    const auto get = [](ruvia::http_client_ref origin, std::string_view path, std::string_view expected_origin, bool reused) -> ruvia::task<std::uint64_t> {
        SCOPED_TRACE(path);
        auto response = unwrap_client(co_await origin.get(path).send());
        EXPECT_TRUE(response.ok());
        EXPECT_EQ(response.header("X-Origin"), expected_origin);
        EXPECT_EQ(response.connection_info().reused_, reused);
        co_return response.connection_info().id_;
    };
    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_client_config config{
            .alias_ = "fallback",
            .base_url_ = fallback_url,
            .connection_limits_ = {.max_idle_http1_ = 1},
            .request_timeout_ = std::chrono::seconds(2),
            .versions_ = {.http2_ = false},
        };
        ruvia::http_client client(loop, config);
        std::exception_ptr failure;
        try {
            const auto fallback_id = co_await get(client.ref(), "/initial", "fallback", false);

            config.alias_ = "default";
            config.base_url_ = selected_url;
            co_await client.upsert(config);
            const auto selected_id = co_await get(client.ref(), "/selected", "selected", false);
            EXPECT_EQ(client.ref().stats().idle_connections_, 1U);

            config.connection_limits_.max_idle_http1_ = 0;
            co_await client.upsert(config);
            const auto refreshed_id = co_await get(client.ref(), "/refreshed", "selected", false);
            EXPECT_NE(refreshed_id, selected_id);
            EXPECT_EQ(client.ref().stats().idle_connections_, 0U);
            const auto next_id = co_await get(client.ref(), "/no-idle-reuse", "selected", false);
            EXPECT_NE(next_id, refreshed_id);

            EXPECT_TRUE(client.remove("default"));
            const auto revisited_id = co_await get(client.ref(), "/revisited", "fallback", true);
            EXPECT_EQ(revisited_id, fallback_id);
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        fallback.abort();
        selected.abort();
        co_await fallback.join();
        co_await selected.join();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    ruvia::test::run_worker_tasks(attachment, run());
}

TEST(Ruvia, http_client_dynamic_origin_replacement_cancels_and_joins_live_requests) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const auto loop = attachment.loop();
    constexpr std::array replies{std::string_view{}};
    ruvia::test::dynamic_origin_tests::peer peer(io, loop.worker(), replies);
    const auto url = peer.url();
    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_client client(loop, {.base_url_ = url, .request_timeout_ = std::chrono::seconds(2)});
        ruvia::task_scope requests(loop.worker());
        requests.spawn(ruvia::test::dynamic_origin_tests::expect_closed(client.ref().get("/pending").send()));
        co_await peer.received();
        co_await client.upsert({.base_url_ = "http://127.0.0.1:8002"});
        co_await requests.join();
        co_await peer.join();
        EXPECT_TRUE(peer.client_closed_);
        EXPECT_EQ(client.ref().port(), 8002);
        co_await client.shutdown();
    };
    ruvia::test::run_worker_tasks(attachment, run());
}

TEST(Ruvia, http_client_redirect_policy_can_register_an_origin_and_remains_fail_closed) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const auto loop = attachment.loop();
    constexpr std::array target_replies{std::string_view("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n")};
    ruvia::test::dynamic_origin_tests::peer target(io, loop.worker(), target_replies);
    const auto target_url = target.url();
    const auto redirect = "HTTP/1.1 302 Found\r\nContent-Length: 0\r\nLocation: " + target_url + "/destination\r\n\r\n";
    const std::array source_replies{std::string_view(redirect), std::string_view(redirect), std::string_view(redirect), std::string_view(redirect)};
    ruvia::test::dynamic_origin_tests::peer source(io, loop.worker(), source_replies);
    const auto source_url = source.url();
    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_client client(loop, {.base_url_ = source_url, .request_timeout_ = std::chrono::seconds(2), .versions_ = ruvia::http_client_versions{.http2_ = false}});
        std::exception_ptr failure;
        try {
            auto denied = unwrap_client(co_await client.ref().get("/without-policy").send());
            EXPECT_EQ(denied.status().value(), 302);
            EXPECT_TRUE(target.requests_.empty());

            auto unconfigured = client.ref().get("/policy-without-origin");
            unconfigured.on_redirect([](const ruvia::http_client_redirect_hop&, ruvia::stop_token) -> ruvia::task<bool> {
                co_return true;
            });
            auto still_denied = unwrap_client(co_await std::move(unconfigured).send());
            EXPECT_EQ(still_denied.status().value(), 302);
            EXPECT_TRUE(target.requests_.empty());

            std::size_t decisions = 0;
            auto request = client.ref().get("/with-policy");
            request.set_header("Authorization", "Bearer private");
            request.set_header("Proxy-Authorization", "Basic private");
            request.set_header("Cookie", "source=private");
            request.on_redirect([&](const ruvia::http_client_redirect_hop& hop, ruvia::stop_token stop) -> ruvia::task<bool> {
                ++decisions;
                EXPECT_EQ(hop.target_origin().host(), "127.0.0.1");
                co_await client.upsert({.alias_ = "discovered", .base_url_ = target_url, .versions_ = ruvia::http_client_versions{.http2_ = false}}, {.stop_token_ = std::move(stop)});
                co_return true;
            });
            auto accepted = unwrap_client(co_await std::move(request).send());
            EXPECT_EQ(accepted.status().value(), 200);
            EXPECT_EQ(decisions, 1U);
            EXPECT_EQ(target.requests_.size(), 1U);
            if (!target.requests_.empty()) {
                const auto& wire = target.requests_.front();
                EXPECT_TRUE(wire.starts_with("GET /destination HTTP/1.1\r\n"));
                EXPECT_EQ(wire.find("private"), std::string_view::npos);
            }

            auto rejected = client.ref().get("/policy-denies-registered");
            rejected.on_redirect([&](const ruvia::http_client_redirect_hop&, ruvia::stop_token) -> ruvia::task<bool> {
                ++decisions;
                co_return false;
            });
            auto result = unwrap_client(co_await std::move(rejected).send());
            EXPECT_EQ(result.status().value(), 302);
            EXPECT_EQ(decisions, 2U);
            EXPECT_EQ(target.requests_.size(), 1U);
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        if (failure) {
            source.abort();
            target.abort();
        }
        co_await source.join();
        co_await target.join();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    ruvia::test::run_worker_tasks(attachment, run());
}

TEST(Ruvia, http_client_retired_origin_handles_and_cold_operations_expire_with_owner) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const auto run = [&]() -> ruvia::task<void> {
        std::optional<ruvia::http_client_ref> retired;
        std::optional<ruvia::task<tl::expected<ruvia::http_client_response, ruvia::http_client_failure>>> cold;
        std::optional<ruvia::task<tl::expected<ruvia::http_client_exchange, ruvia::http_client_failure>>> upload;
        std::optional<ruvia::task<tl::expected<ruvia::http_client_tunnel_result, ruvia::http_client_failure>>> tunnel;
        {
            ruvia::http_client client(attachment.loop(), {.base_url_ = "http://127.0.0.1:8001"});
            retired.emplace(client.ref());
            cold.emplace(retired->get("/cold").send());
            upload.emplace(client.ref().post("/cold-upload").upload());
            tunnel.emplace(client.ref().connect("127.0.0.1:8001").open());
            co_await client.upsert({.base_url_ = "http://127.0.0.1:8002"});
            co_await client.shutdown();
        }
        EXPECT_THROW((void)retired->port(), std::logic_error);
        try {
            (void)unwrap_client(co_await std::move(*cold));
            ADD_FAILURE() << "cold request survived its origin owner";
        } catch (const std::logic_error&) {
        }
        try {
            (void)unwrap_client(co_await std::move(*upload));
            ADD_FAILURE() << "cold upload survived its origin owner";
        } catch (const std::logic_error&) {
        }
        try {
            (void)unwrap_client(co_await std::move(*tunnel));
            ADD_FAILURE() << "cold tunnel survived its origin owner";
        } catch (const std::logic_error&) {
        }
    };
    ruvia::test::run_worker_tasks(attachment, run());
}

TEST(Ruvia, http_client_dynamic_origins_reject_non_worker_mutation) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::http_client client(attachment.loop(), {.base_url_ = "http://127.0.0.1:8001"});
    EXPECT_THROW((void)client.upsert({.base_url_ = "http://127.0.0.1:8002"}), std::logic_error);
    EXPECT_THROW((void)client.remove("default"), std::logic_error);
    const auto run = [&]() -> ruvia::task<void> {
        EXPECT_EQ(client.ref().port(), 8001);
        co_await client.shutdown();
    };
    ruvia::test::run_worker_tasks(attachment, run());
}

TEST(Ruvia, http_client_cold_upload_and_tunnel_pin_replaced_origins_without_handles) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_client client(attachment.loop(), {.base_url_ = "http://127.0.0.1:8001"});
        std::exception_ptr failure;
        try {
            auto upload = client.ref().post("/cold-upload").upload();
            co_await client.upsert({.base_url_ = "http://127.0.0.1:8002"});
            try {
                (void)unwrap_client(co_await std::move(upload));
                ADD_FAILURE() << "cold upload entered a replaced origin";
            } catch (const ruvia::http_client_error& error) {
                EXPECT_EQ(error.code(), ruvia::make_error_code(ruvia::http_client_errc::closing));
            }
            auto tunnel = client.ref().connect("127.0.0.1:8002").open();
            co_await client.upsert({.base_url_ = "http://127.0.0.1:8003"});
            try {
                (void)unwrap_client(co_await std::move(tunnel));
                ADD_FAILURE() << "cold tunnel entered a replaced origin";
            } catch (const ruvia::http_client_error& error) {
                EXPECT_EQ(error.code(), ruvia::make_error_code(ruvia::http_client_errc::closing));
            }
            auto send = client.ref().get("/cold-send").send();
            EXPECT_TRUE(client.remove("default"));
            co_await ruvia::test::dynamic_origin_tests::expect_closed(std::move(send));
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    ruvia::test::run_worker_tasks(attachment, run());
}

TEST(Ruvia, http_client_retired_origin_resources_release_after_last_cold_borrow) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const auto loop_for_worker = attachment.loop();
    const auto worker = loop_for_worker.worker();
    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_client client(attachment.loop(), std::span<const ruvia::http_client_config>{});
        ruvia::worker_signal retired(worker);
        bool destroyed = false;
        bool expired = false;
        std::weak_ptr<ruvia::test::dynamic_origin_tests::observed_configuration> observed;
        {
            auto marker = std::make_shared<ruvia::test::dynamic_origin_tests::observed_configuration>(retired, destroyed);
            observed = marker;
            co_await client.upsert({.base_url_ = "http://127.0.0.1:8001", .address_validator_ = std::make_shared<const ruvia::http_client_address_validator>([marker](const ruvia::ip_address&, ruvia::port_number) {
                return marker != nullptr;
            })});
        }
        std::optional<ruvia::http_client_ref> old(client.ref());
        std::optional<ruvia::task<tl::expected<ruvia::http_client_exchange, ruvia::http_client_failure>>> cold(old->post("/cold").upload());
        EXPECT_TRUE(client.remove("default"));
        EXPECT_FALSE(observed.expired());
        old.reset();
        EXPECT_FALSE(observed.expired());
        cold.reset();
        ruvia::worker_timer_registration deadline;
        (void)deadline.schedule(worker, ruvia::deadline_after(std::chrono::seconds(2)), [&](ruvia::worker_timer_status outcome) noexcept {
            if (outcome == ruvia::worker_timer_status::expired) {
                expired = true;
                retired.notify();
            }
        });
        while (!destroyed && !expired) {
            co_await retired.wait();
        }
        deadline.cancel();
        EXPECT_TRUE(destroyed);
        EXPECT_TRUE(observed.expired());
        co_await client.shutdown();
    };
    ruvia::test::run_worker_tasks(attachment, run());
}

TEST(Ruvia, http_client_tls_upsert_prepares_owned_paths_and_password_off_worker) {
    ruvia::test::tls_identity identity("localhost");
    const auto encrypted_key = identity.private_key_file().parent_path() / "encrypted.pem";
    const std::string password("secret\0part", 11);
    {
        std::unique_ptr<BIO, decltype(&BIO_free)> output(BIO_new_file(encrypted_key.string().c_str(), "w"), BIO_free);
        ASSERT_NE(output, nullptr);
        ASSERT_EQ(PEM_write_bio_PrivateKey(output.get(), SSL_CTX_get0_privatekey(identity.context_.native_handle()), EVP_aes_256_cbc(), reinterpret_cast<const unsigned char*>(password.data()), static_cast<int>(password.size()), nullptr, nullptr), 1);
    }
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::blocking_pool blocking({.thread_count_ = 1});
    auto attachment = ruvia::event_loop_attachment(io, {.blocking_pool_ = &blocking});
    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_client client(attachment.loop(), {.base_url_ = "http://127.0.0.1:8001"});
        std::exception_ptr failure;
        try {
            std::string alias = "secure";
            std::string url = "https://localhost:8443";
            ruvia::http_client_config config{.alias_ = alias, .base_url_ = url};
            config.tls_.ca_file_ = identity.ca_file_;
            config.tls_.identity_.emplace();
            config.tls_.identity_->certificate_chain_file_ = identity.ca_file_;
            config.tls_.identity_->private_key_file_ = encrypted_key;
            config.tls_.identity_->private_key_password_.assign(password);
            auto update = client.upsert(config);
            alias.assign("overwritten");
            url.assign("http://127.0.0.1:8999");
            config.tls_.ca_file_ = encrypted_key.parent_path() / "missing-ca.pem";
            config.tls_.identity_->private_key_file_ = encrypted_key.parent_path() / "missing-key.pem";
            config.tls_.identity_->private_key_password_.assign("incorrect");
            co_await std::move(update);
            auto secure = client.ref("secure");
            EXPECT_EQ(secure.scheme(), ruvia::http_scheme::https);
            EXPECT_EQ(secure.port(), 8443);
            EXPECT_EQ(client.ref().port(), 8001);

            config.alias_ = "secure";
            config.base_url_ = "https://localhost:9443";
            auto failed_update = client.upsert(config);
            bool failed = false;
            try {
                co_await std::move(failed_update);
            } catch (const std::exception&) {
                failed = true;
            }
            EXPECT_TRUE(failed);
            EXPECT_EQ(client.ref("secure").port(), 8443);
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    ruvia::test::run_worker_tasks(attachment, run());
    blocking.join();
}

TEST(Ruvia, http_client_tls_upsert_without_blocking_pool_fails_without_publication) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io, {.blocking_pool_ = nullptr});
    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_client client(attachment.loop(), {.base_url_ = "http://127.0.0.1:8001"});
        try {
            co_await client.upsert({.base_url_ = "https://localhost:8443"});
            ADD_FAILURE() << "TLS update used a worker without a blocking pool";
        } catch (const ruvia::blocking_operation_rejected& error) {
            EXPECT_EQ(error.status(), ruvia::blocking_status::unavailable);
        }
        EXPECT_EQ(client.ref().port(), 8001);
        auto cold = client.upsert({.base_url_ = "https://localhost:9443"});
        co_await client.shutdown();
        try {
            co_await std::move(cold);
            ADD_FAILURE() << "cold origin update survived shutdown";
        } catch (const std::logic_error&) {
        }
    };
    ruvia::test::run_worker_tasks(attachment, run());
}

namespace ruvia::test::dynamic_origin_tests {

enum class cancellation_case : std::uint8_t { timeout,
    caller_stop,
    owner_close };

void exercise_origin_preparation_cancellation(cancellation_case mode) {
    tls_identity identity("localhost");
    decltype(auto) io = new_test_io_context();
    blocking_pool blocking({.thread_count_ = 1, .queue_capacity_ = 4});
    std::promise<void> release;
    auto gate = release.get_future().share();
    ASSERT_EQ(blocking.post([gate] {
        gate.wait();
    }),
        post_status::accepted);
    auto attachment = event_loop_attachment(io, {.blocking_pool_ = &blocking});
    const auto loop_for_worker = attachment.loop();
    const auto worker = loop_for_worker.worker();
    const auto run = [&]() -> task<void> {
        http_client client(attachment.loop(), {.base_url_ = "http://127.0.0.1:8001"});
        http_client_config config{.base_url_ = "https://localhost:8443"};
        config.tls_.ca_file_ = identity.ca_file_;
        stop_source stop;
        bool update_finished = false;
        bool shutdown_finished = false;
        std::exception_ptr failure;
        const auto update = [&]() -> task<void> {
            try {
                co_await client.upsert(config, {.timeout_ = mode == cancellation_case::timeout ? std::chrono::milliseconds(5) : std::chrono::milliseconds(2000), .stop_token_ = stop.token()});
                ADD_FAILURE() << "cancelled TLS preparation published an origin";
            } catch (const http_client_error& error) {
                const auto expected = mode == cancellation_case::owner_close ? make_error_code(http_client_errc::closing) : (mode == cancellation_case::timeout ? std::make_error_code(std::errc::timed_out) : std::make_error_code(std::errc::operation_canceled));
                EXPECT_EQ(error.code(), expected);
            } catch (...) {
                failure = std::current_exception();
            }
            update_finished = true;
        };
        const auto shutdown = [&]() -> task<void> {
            co_await client.shutdown();
            shutdown_finished = true;
        };
        task_scope tasks(worker);
        tasks.spawn(update());
        if (mode == cancellation_case::caller_stop) {
            stop.request_stop();
        } else if (mode == cancellation_case::owner_close) {
            tasks.spawn(shutdown());
        }
        (void)co_await sleep_for(worker, std::chrono::milliseconds(20));
        EXPECT_FALSE(update_finished);
        EXPECT_FALSE(shutdown_finished);
        release.set_value();
        co_await tasks.join();
        EXPECT_TRUE(update_finished);
        if (mode != cancellation_case::owner_close) {
            EXPECT_EQ(client.ref().port(), 8001);
        } else {
            EXPECT_TRUE(shutdown_finished);
        }
        co_await client.shutdown();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    run_worker_tasks(attachment, run());
    blocking.join();
}

void exercise_redirect_policy_cancellation(cancellation_case mode) {
    decltype(auto) io = new_test_io_context();
    auto attachment = event_loop_attachment(io);
    const auto loop_for_worker = attachment.loop();
    const auto worker = loop_for_worker.worker();
    constexpr std::array replies{std::string_view("HTTP/1.1 302 Found\r\nContent-Length: 0\r\nLocation: http://127.0.0.1:8123/next\r\n\r\n")};
    peer source(io, worker, replies);
    const auto url = source.url();
    const auto run = [&]() -> task<void> {
        http_client client(attachment.loop(), {.base_url_ = url, .versions_ = ruvia::http_client_versions{.http2_ = false}});
        stop_source stop;
        worker_signal changed(worker);
        bool entered = false;
        bool exited = false;
        bool send_finished = false;
        std::exception_ptr failure;
        auto request = client.ref().with_options({.timeout_ = mode == cancellation_case::timeout ? std::chrono::milliseconds(200) : std::chrono::milliseconds(2000), .stop_token_ = stop.token()}).get("/redirect");
        request.on_redirect([&](const http_client_redirect_hop& hop, stop_token token) -> task<bool> {
            entered = true;
            changed.notify();
            EXPECT_EQ(hop.target_origin().host(), "127.0.0.1");
            EXPECT_EQ(co_await sleep_for(worker, std::chrono::seconds(10), token), sleep_status::cancelled);
            EXPECT_EQ(hop.target_origin().host(), "127.0.0.1");
            EXPECT_EQ(hop.target_origin().port(), 8123);
            exited = true;
            co_return true;
        });
        const auto send = [&]() -> task<void> {
            try {
                (void)unwrap_client(co_await std::move(request).send());
                ADD_FAILURE() << "cancelled redirect policy sent a follow-up request";
            } catch (const http_client_error& error) {
                EXPECT_EQ(error.code(), mode == cancellation_case::timeout ? std::make_error_code(std::errc::timed_out) : std::make_error_code(std::errc::operation_canceled));
                EXPECT_NE(error.connection_info(), nullptr);
                EXPECT_TRUE(exited);
            } catch (...) {
                failure = std::current_exception();
            }
            send_finished = true;
            changed.notify();
        };
        task_scope requests(worker);
        requests.spawn(send());
        while (!entered && !send_finished) {
            co_await changed.wait();
        }
        if (entered && mode == cancellation_case::caller_stop) {
            stop.request_stop();
        } else if (entered && mode == cancellation_case::owner_close) {
            client.request_stop();
        }
        co_await requests.join();
        co_await client.shutdown();
        EXPECT_TRUE(entered);
        EXPECT_TRUE(exited);
        if (failure || !entered) {
            source.abort();
        }
        co_await source.join();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    run_worker_tasks(attachment, run());
}

}  // namespace ruvia::test::dynamic_origin_tests

TEST(Ruvia, http_client_tls_preparation_cancellation_and_shutdown_join_without_publication) {
    using namespace ruvia::test::dynamic_origin_tests;
    for (const auto mode : {cancellation_case::timeout, cancellation_case::caller_stop, cancellation_case::owner_close}) {
        exercise_origin_preparation_cancellation(mode);
    }
}

TEST(Ruvia, http_client_async_redirect_policy_joins_on_deadline_stop_and_owner_shutdown) {
    using namespace ruvia::test::dynamic_origin_tests;
    for (const auto mode : {cancellation_case::timeout, cancellation_case::caller_stop, cancellation_case::owner_close}) {
        exercise_redirect_policy_cancellation(mode);
    }
}

namespace ruvia::test::raw_tcp {

// A real independent TCP/TLS peer. A stalled peer consumes no bytes, making
// write deadlines exercise kernel backpressure rather than a fake completion.
class byte_peer final {
public:
    explicit byte_peer(std::size_t bytes = 0, asio::ssl::context* tls = nullptr, bool stall_handshake = false) :
        acceptor_(io_, {asio::ip::tcp::v4(), 0}),
        socket_(io_),
        timer_(io_),
        deadline_(io_),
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
            deadline_.cancel();
            work_.reset();
        });
        thread_.join();
        finish();
    }

    [[nodiscard]] tcp_client_config config() const {
        return {.host_ = "127.0.0.1", .port_ = acceptor_.local_endpoint().port(), .tls_ = {.mode_ = client_tls_mode::disabled}, .connect_timeout_ = std::chrono::seconds(2), .read_timeout_ = std::chrono::seconds(2), .write_timeout_ = std::chrono::seconds(2)};
    }

    [[nodiscard]] std::size_t received_bytes() const noexcept {
        return received_bytes_.load();
    }

    [[nodiscard]] int tls_version() const noexcept {
        return tls_version_.load();
    }

    void finish() {
        if (done_.valid()) {
            try {
                done_.get();
            } catch (const std::system_error&) {
                // Peer failure is expected for cancellation and rejected TLS.
            }
        }
    }

private:
    template <typename stream_type>
    asio::awaitable<void> exchange(stream_type& stream) {
        if (bytes_ == 0) {
            timer_.expires_at((asio::steady_timer::time_point::max)());
            co_await timer_.async_wait(asio::use_awaitable);
            co_return;
        }
        std::string bytes(bytes_, '\0');
        std::error_code error;
        received_bytes_ = co_await asio::async_read(stream, asio::buffer(bytes), asio::redirect_error(asio::use_awaitable, error));
        if (error) {
            throw std::system_error(error);
        }
        co_await asio::async_write(stream, asio::buffer(bytes), asio::use_awaitable);
    }

    asio::awaitable<void> serve() {
        deadline_.expires_after(std::chrono::seconds(5));
        deadline_.async_wait([this](const std::error_code& error) {
            if (!error) {
                std::error_code ignored;
                acceptor_.close(ignored);
                socket_.close(ignored);
                timer_.cancel();
            }
        });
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
    asio::steady_timer deadline_;
    asio::executor_work_guard<asio::io_context::executor_type> work_;
    std::size_t bytes_;
    asio::ssl::context* tls_;
    bool stall_handshake_;
    std::atomic<std::size_t> received_bytes_{};
    std::atomic<int> tls_version_{};
    std::future<void> done_;
    std::thread thread_;
};

[[nodiscard]] task<void> read_all(tcp_client& client, std::string& received) {
    while (const auto bytes = co_await client.read()) {
        received.append(as_chars(*bytes));
    }
}

[[nodiscard]] task<void> byte_exchange(event_loop loop, tcp_client_config config) {
    tcp_client client(loop, config);
    co_await client.connect();
    // Read and write are intentionally concurrent; the peer waits for both
    // owned payloads before replying, so a serialized transport would deadlock.
    task_scope tasks(client.worker());
    std::string received;
    tasks.spawn(read_all(client, received));
    auto copied = [&] {
        const std::string temporary(5000, 'a');
        return client.write(std::string_view(temporary));
    }();
    auto moved = [&] {
        std::string owned(5000, 'b');
        return client.write(std::move(owned));
    }();
    // Both temporary sources have died before
    // either cold write starts; their payloads must now belong to the client.
    co_await std::move(copied);
    co_await std::move(moved);
    co_await tasks.join();
    EXPECT_EQ(received, std::string(5000, 'a') + std::string(5000, 'b'));
    EXPECT_FALSE((co_await client.read()).has_value());
    co_await client.shutdown();
}

[[nodiscard]] task<void> alpn_exchange(event_loop loop, tcp_client_config config, std::string expected) {
    tcp_client client(loop, config);
    config.alpn_.clear();
    config.alpn_.emplace_back("not-offered");
    co_await client.connect();
    EXPECT_EQ(client.alpn(), expected);
    co_await client.write("ALPN");
    std::string received;
    co_await read_all(client, received);
    EXPECT_EQ(received, "ALPN");
    co_await client.shutdown();
}

[[nodiscard]] task<void> expect_io_failure(tcp_client& client, bool writing, operation_options options, std::errc expected, std::promise<void>* started = nullptr) {
    if (started) {
        // Nested tasks enter the transport without yielding. Publish readiness
        // on the next worker turn, after cancellation is armed and socket I/O
        // has started, rather than announcing a still-cold operation.
        if (!client.worker()
                .post([started] {
            started->set_value();
        }).accepted()) {
            throw std::runtime_error("TCP operation readiness was rejected");
        }
    }
    bool failed = false;
    try {
        if (writing) {
            co_await client.write(std::string(16 * 1024 * 1024, 'x'), options);
        } else {
            (void)co_await client.read(options);
        }
    } catch (const std::system_error& error) {
        EXPECT_EQ(error.code(), std::make_error_code(expected));
        failed = true;
    }
    EXPECT_TRUE(failed);
}

[[nodiscard]] task<void> deadline_case(event_loop loop, tcp_client_config config, bool writing) {
    if (writing) {
        config.write_timeout_ = std::chrono::milliseconds(30);
    } else {
        config.read_timeout_ = std::chrono::milliseconds(30);
    }
    tcp_client client(loop, config);
    co_await client.connect();
    co_await expect_io_failure(client, writing, {.timeout_ = std::chrono::seconds(5)}, std::errc::timed_out);
    co_await client.shutdown();
}

[[nodiscard]] task<void> cancellation_case(tcp_client& client, stop_token token, bool writing, bool connecting) {
    if (connecting) {
        bool cancelled = false;
        try {
            co_await client.connect({.stop_token_ = token});
        } catch (const std::system_error& error) {
            EXPECT_EQ(error.code(), std::make_error_code(std::errc::operation_canceled));
            cancelled = true;
        }
        EXPECT_TRUE(cancelled);
    } else {
        co_await client.connect();
        co_await expect_io_failure(client, writing, {.stop_token_ = token}, std::errc::operation_canceled);
    }
    co_await client.shutdown();
}

[[nodiscard]] task<void> overlap_case(event_loop loop, tcp_client_config config, bool writing) {
    tcp_client client(loop, config);
    co_await client.connect();
    task_scope scope(client.worker());
    scope.spawn(expect_io_failure(client, writing, {}, std::errc::operation_canceled));
    // Yield after spawn so the first operation owns its direction.
    (void)co_await sleep_for(client.worker(), std::chrono::milliseconds(10));
    bool rejected = false;
    try {
        if (writing) {
            co_await client.write("overlap");
        } else {
            (void)co_await client.read();
        }
    } catch (const std::logic_error&) {
        rejected = true;
    }
    EXPECT_TRUE(rejected);
    client.request_stop();
    co_await scope.join();
    co_await client.shutdown();
}

[[nodiscard]] task<void> retired_cold_case(event_loop loop, tcp_client_config config) {
    auto client = std::make_unique<tcp_client>(loop, config);
    co_await client->connect();
    {
        auto cold_write = client->write(std::string(5000, 'x'));
        auto cold_read = client->read();
        auto shutdown = client->shutdown();
        client.reset();
        co_await std::move(shutdown);
        // Expired tasks are destroyed cold, with no borrowed backend remaining.
    }
}

}  // namespace ruvia::test::raw_tcp

namespace dynamic_origins_raw_tcp_tests {

using namespace ruvia::test::raw_tcp;

TEST(Ruvia, tcp_client_exchanges_owned_bytes_with_concurrent_read_and_eof) {
    byte_peer peer(10000);
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    pool.start();
    pool.loop(0).submit(byte_exchange(pool.loop(0), peer.config())).take_value().take_value();
    pool.join();
}

TEST(Ruvia, tcp_client_tls_and_mutual_tls_authenticate_san_and_exchange_bytes) {
    for (const bool mutual : {false, true}) {
        ruvia::test::tls_identity server("server.example");
        ruvia::test::tls_identity identity("client.example");
        if (mutual) {
            server.context_.load_verify_file(identity.ca_file_.string());
            server.context_.set_verify_mode(asio::ssl::verify_peer | asio::ssl::verify_fail_if_no_peer_cert);
        }
        byte_peer peer(10000, &server.context_);
        auto config = peer.config();
        config.tls_.mode_ = ruvia::client_tls_mode::verify_identity;
        config.tls_.ca_file_ = server.ca_file_;
        config.tls_.server_name_.emplace("server.example");
        if (mutual) {
            config.tls_.identity_.emplace();
            config.tls_.identity_->certificate_chain_file_ = identity.ca_file_;
            config.tls_.identity_->private_key_file_ = identity.private_key_file();
        }
        ruvia::event_loop_pool pool({.loop_count_ = 1});
        pool.start();
        pool.loop(0).submit(byte_exchange(pool.loop(0), config)).take_value().take_value();
        pool.join();
    }
}

TEST(Ruvia, tcp_client_minimum_tls_version_rejects_downgrade_before_application_bytes) {
    for (const auto minimum : {ruvia::tls_version::tls_1_2, ruvia::tls_version::tls_1_3}) {
        for (const int version : {TLS1_2_VERSION, TLS1_3_VERSION}) {
            SCOPED_TRACE(static_cast<int>(minimum));
            SCOPED_TRACE(version);
            ruvia::test::tls_identity server("server.example");
            auto* context = server.context_.native_handle();
            ASSERT_EQ(SSL_CTX_set_min_proto_version(context, version), 1);
            ASSERT_EQ(SSL_CTX_set_max_proto_version(context, version), 1);
            byte_peer peer(10000, &server.context_);
            auto config = peer.config();
            config.tls_.mode_ = ruvia::client_tls_mode::verify_identity;
            config.tls_.minimum_version_ = minimum;
            config.tls_.ca_file_ = server.ca_file_;
            config.tls_.server_name_.emplace("server.example");
            ruvia::event_loop_pool pool({.loop_count_ = 1});
            pool.start();
            if (version >= static_cast<int>(minimum)) {
                pool.loop(0).submit(byte_exchange(pool.loop(0), config)).take_value().take_value();
                EXPECT_EQ(peer.tls_version(), version);
                EXPECT_EQ(peer.received_bytes(), 10000U);
            } else {
                ruvia::tcp_client client(pool.loop(0), config);
                EXPECT_THROW(pool.loop(0).submit(client.connect()).take_value().take_value(), std::system_error);
                pool.loop(0).submit(client.shutdown()).take_value().take_value();
                EXPECT_EQ(peer.received_bytes(), 0U);
            }
            pool.join();
        }
    }
}

TEST(Ruvia, tcp_client_rejects_invalid_tls_minimum_configuration) {
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    for (const int version : {0x0301, 0x0302}) {
        ruvia::tcp_client_config config{.host_ = "127.0.0.1", .port_ = 443};
        config.tls_.mode_ = ruvia::client_tls_mode::verify_identity;
        config.tls_.minimum_version_ = static_cast<ruvia::tls_version>(version);
        EXPECT_THROW(ruvia::tcp_client(pool.loop(0), config), std::invalid_argument);
    }
}

// RFC 8996 §2-3: neither TLS 1.0 nor TLS 1.1 is negotiated, so no byte reaches
// a peer that offers only those versions.
TEST(Ruvia, tcp_client_rejects_tls10_and_tls11_before_application_bytes) {
    for (const int version : {TLS1_VERSION, TLS1_1_VERSION}) {
        ruvia::test::tls_identity server("server.example");
        auto* context = server.context_.native_handle();
        ASSERT_EQ(SSL_CTX_set_min_proto_version(context, version), 1);
        ASSERT_EQ(SSL_CTX_set_max_proto_version(context, version), 1);
        ASSERT_EQ(SSL_CTX_set_cipher_list(context, "ECDHE-RSA-AES128-SHA"), 1);
        SSL_CTX_set_security_level(context, 0);
        byte_peer peer(4, &server.context_);
        auto config = peer.config();
        config.tls_.mode_ = ruvia::client_tls_mode::verify_identity;
        config.tls_.ca_file_ = server.ca_file_;
        config.tls_.server_name_.emplace("server.example");
        ruvia::event_loop_pool pool({.loop_count_ = 1});
        ruvia::tcp_client client(pool.loop(0), config);
        pool.start();
        EXPECT_THROW(pool.loop(0).submit(client.connect()).take_value().take_value(), std::system_error);
        pool.loop(0).submit(client.shutdown()).take_value().take_value();
        pool.join();
        peer.finish();
        EXPECT_EQ(peer.received_bytes(), 0U);
    }
}

TEST(Ruvia, tcp_client_tls_rejects_wrong_san_even_when_common_name_matches) {
    ruvia::test::tls_identity server("wanted.example", "DNS:other.example");
    byte_peer peer(0, &server.context_);
    auto config = peer.config();
    config.tls_.mode_ = ruvia::client_tls_mode::verify_identity;
    config.tls_.ca_file_ = server.ca_file_;
    config.tls_.server_name_.emplace("wanted.example");
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    ruvia::tcp_client client(pool.loop(0), config);
    pool.start();
    EXPECT_THROW(pool.loop(0).submit(client.connect()).take_value().take_value(), std::system_error);
    pool.loop(0).submit(client.shutdown()).take_value().take_value();
    pool.join();
}

TEST(Ruvia, tcp_client_owns_opaque_alpn_offers_and_reports_server_selection) {
    for (const auto& protocol : {std::string("embed.v1"), std::string(255, 'x'), std::string("bi\0n", 4)}) {
        std::vector<unsigned char> server_offer{static_cast<unsigned char>(protocol.size())};
        server_offer.insert(server_offer.end(), protocol.begin(), protocol.end());
        ruvia::test::tls_identity server("server.example");
        SSL_CTX_set_alpn_select_cb(server.context_.native_handle(), [](SSL*, const unsigned char** output, unsigned char* output_size, const unsigned char* offered, unsigned int offered_size, void* argument) -> int {
            const auto& supported = *static_cast<const std::vector<unsigned char>*>(argument);
            unsigned char* selected = nullptr;
            if (SSL_select_next_proto(&selected, output_size, supported.data(), static_cast<unsigned int>(supported.size()), offered, offered_size) != OPENSSL_NPN_NEGOTIATED) {
                return SSL_TLSEXT_ERR_ALERT_FATAL;
            }
            *output = selected;
            return SSL_TLSEXT_ERR_OK;
        }, &server_offer);
        byte_peer peer(4, &server.context_);
        auto config = peer.config();
        config.tls_.mode_ = ruvia::client_tls_mode::verify_identity;
        config.tls_.ca_file_ = server.ca_file_;
        config.tls_.server_name_.emplace("server.example");
        config.alpn_.emplace_back("h2");
        config.alpn_.emplace_back(protocol);
        ruvia::event_loop_pool pool({.loop_count_ = 1});
        pool.start();
        pool.loop(0).submit(alpn_exchange(pool.loop(0), config, protocol)).take_value().take_value();
        pool.join();
    }
}

TEST(Ruvia, tcp_client_rejects_invalid_alpn_names_size_and_plaintext_offers) {
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    ruvia::tcp_client_config config{.host_ = "127.0.0.1", .port_ = 443};
    config.alpn_.emplace_back();
    EXPECT_THROW((ruvia::tcp_client(pool.loop(0), config)), std::invalid_argument);
    config.alpn_.front().assign(256, 'x');
    EXPECT_THROW((ruvia::tcp_client(pool.loop(0), config)), std::invalid_argument);
    config.alpn_.clear();
    for (int index = 0; index < 256; ++index) {
        config.alpn_.emplace_back(255, 'x');
    }
    EXPECT_THROW((ruvia::tcp_client(pool.loop(0), config)), std::invalid_argument);
    config.alpn_.clear();
    config.alpn_.emplace_back("embed.v1");
    config.tls_.mode_ = ruvia::client_tls_mode::disabled;
    EXPECT_THROW((ruvia::tcp_client(pool.loop(0), config)), std::invalid_argument);
}

TEST(Ruvia, tcp_client_bounds_read_and_backpressured_write_independently) {
    for (const bool writing : {false, true}) {
        byte_peer peer;
        ruvia::event_loop_pool pool({.loop_count_ = 1});
        pool.start();
        pool.loop(0).submit(deadline_case(pool.loop(0), peer.config(), writing)).take_value().take_value();
        pool.join();
    }
}

TEST(Ruvia, tcp_client_rejects_overlapping_reads_and_writes_without_aborting_first_operation) {
    for (const bool writing : {false, true}) {
        byte_peer peer;
        ruvia::event_loop_pool pool({.loop_count_ = 1});
        pool.start();
        pool.loop(0).submit(overlap_case(pool.loop(0), peer.config(), writing)).take_value().take_value();
        pool.join();
    }
}

TEST(Ruvia, tcp_client_honors_precancellation_for_connect_read_and_write) {
    for (const int direction : {0, 1, 2}) {
        byte_peer peer;
        ruvia::event_loop_pool pool({.loop_count_ = 1});
        ruvia::tcp_client client(pool.loop(0), peer.config());
        ruvia::stop_source stop;
        stop.request_stop();
        pool.start();
        pool.loop(0).submit(cancellation_case(client, stop.token(), direction == 2, direction == 0)).take_value().take_value();
        pool.join();
    }
}

TEST(Ruvia, tcp_client_cancels_inflight_reads_and_writes_from_another_thread) {
    for (const bool writing : {false, true}) {
        byte_peer peer;
        ruvia::event_loop_pool pool({.loop_count_ = 1});
        ruvia::tcp_client client(pool.loop(0), peer.config());
        ruvia::stop_source stop;
        pool.start();
        pool.loop(0).submit(client.connect()).take_value().take_value();
        std::promise<void> started;
        std::promise<void> other_started;
        auto operation = pool.loop(0).submit(expect_io_failure(client, writing, {.stop_token_ = stop.token()}, std::errc::operation_canceled, &started)).take_value();
        auto other = pool.loop(0).submit(expect_io_failure(client, !writing, {}, std::errc::operation_canceled, &other_started)).take_value();
        started.get_future().get();
        other_started.get_future().get();
        // Only one direction owns this token. Its cancellation must also end
        // the opposite in-flight operation when the connection is retired.
        stop.request_stop();
        std::move(operation).take_value();
        std::move(other).take_value();
        pool.loop(0).submit(client.shutdown()).take_value().take_value();
        pool.join();
    }
}

TEST(Ruvia, tcp_client_shutdown_retires_cold_buffers_after_owner_destruction) {
    byte_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    pool.start();
    pool.loop(0).submit(retired_cold_case(pool.loop(0), peer.config())).take_value().take_value();
    pool.join();
}

TEST(Ruvia, tcp_client_loop_stop_joins_pending_reads_and_writes) {
    for (const bool writing : {false, true}) {
        byte_peer peer;
        ruvia::event_loop_pool pool({.loop_count_ = 1});
        ruvia::tcp_client client(pool.loop(0), peer.config());
        pool.start();
        pool.loop(0).submit(client.connect()).take_value().take_value();
        std::promise<void> started;
        auto operation = pool.loop(0).submit(expect_io_failure(client, writing, {}, std::errc::operation_canceled, &started)).take_value();
        started.get_future().get();
        pool.request_stop();
        std::move(operation).take_value();
        pool.join();
    }
}

TEST(Ruvia, tcp_client_tls_handshake_has_deadline_and_inflight_cancellation) {
    for (const bool cancelling : {false, true}) {
        ruvia::test::tls_identity server("server.example");
        byte_peer peer(0, nullptr, true);
        auto config = peer.config();
        config.tls_.mode_ = ruvia::client_tls_mode::verify_identity;
        config.tls_.ca_file_ = server.ca_file_;
        config.tls_.server_name_.emplace("server.example");
        config.connect_timeout_ = std::chrono::milliseconds(cancelling ? 2000 : 30);
        ruvia::event_loop_pool pool({.loop_count_ = 1});
        ruvia::tcp_client client(pool.loop(0), config);
        ruvia::stop_source stop;
        pool.start();
        auto operation = pool.loop(0).submit(client.connect({.stop_token_ = stop.token()})).take_value();
        if (cancelling) {
            const auto barrier = [&]() -> ruvia::task<void> {
                (void)co_await ruvia::sleep_for(client.worker(), std::chrono::milliseconds(10));
            };
            pool.loop(0).submit(barrier()).take_value().take_value();
            stop.request_stop();
        }
        bool failed = false;
        try {
            std::move(operation).take_value();
        } catch (const std::system_error& error) {
            EXPECT_EQ(error.code(), std::make_error_code(cancelling ? std::errc::operation_canceled : std::errc::timed_out));
            failed = true;
        }
        EXPECT_TRUE(failed);
        pool.loop(0).submit(client.shutdown()).take_value().take_value();
        pool.join();
    }
}

TEST(Ruvia, tcp_client_resolves_dns_through_its_event_loop_blocking_pool) {
    byte_peer peer(10000);
    auto config = peer.config();
    config.host_ = "localhost";
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    pool.start();
    pool.loop(0).submit(byte_exchange(pool.loop(0), config)).take_value().take_value();
    pool.join();
}

TEST(Ruvia, tcp_client_checks_ports_before_narrowing_and_rejects_zero) {
    EXPECT_THROW(static_cast<void>(ruvia::tcp_client_config{.host_ = "127.0.0.1", .port_ = 70000}), std::invalid_argument);
    EXPECT_THROW(static_cast<void>(ruvia::tcp_client_config{.host_ = "127.0.0.1", .port_ = -1}), std::invalid_argument);
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    const ruvia::tcp_client_config config{.host_ = "127.0.0.1", .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}};
    EXPECT_THROW((ruvia::tcp_client(pool.loop(0), config)), std::invalid_argument);
    pool.join();
}

TEST(Ruvia, tcp_client_cold_connect_remains_safe_after_public_owner_destruction) {
    byte_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    auto client = std::make_unique<ruvia::tcp_client>(pool.loop(0), peer.config());
    auto cold = client->connect();
    client.reset();
    pool.start();
    EXPECT_THROW(pool.loop(0).submit(std::move(cold)).take_value().take_value(), std::runtime_error);
    pool.join();
}

TEST(Ruvia, ip_address_parsing_handles_ipv4_ipv6_and_view_bounds) {
    const auto v4 = ruvia::try_parse_asio_ip_address("192.0.2.1");
    EXPECT_TRUE(v4.has_value() && v4->is_v4());
    const auto v6 = ruvia::try_parse_asio_ip_address("2001:0db8:1234:5678:90ab:cdef:1234:5678");
    EXPECT_TRUE(v6.has_value() && v6->is_v6());
    const auto scoped = ruvia::try_parse_asio_ip_address("fe80::1%12");
    EXPECT_TRUE(scoped.has_value() && scoped->is_v6() && scoped->to_v6().scope_id() == 12);
    constexpr std::string_view storage = "192.0.2.1suffix";
    EXPECT_TRUE(ruvia::try_parse_asio_ip_address(storage.substr(0, 9)).has_value());
    EXPECT_TRUE(!ruvia::try_parse_asio_ip_address(storage).has_value());
}

TEST(Ruvia, ip_address_parsing_rejects_malformed_and_embedded_nul_input) {
    EXPECT_TRUE(!ruvia::try_parse_asio_ip_address(std::string_view{}).has_value());
    EXPECT_TRUE(!ruvia::try_parse_asio_ip_address("not an address").has_value());
    EXPECT_TRUE(!ruvia::try_parse_asio_ip_address(std::string_view("192.0.2.1\0suffix", 16)).has_value());
}

TEST(Ruvia, ip_address_parsing_rejects_ports_brackets_and_partial_or_padded_ipv4) {
    for (const std::string_view text : {"192.0.2.1:80", "[::1]:80", "[::1]", "192.0.2", "01.2.3.4", "192.0.2.256", "192.0.2.1.", ".192.0.2.1", "192.0.2.1%1", "fe80::1%", "fe80::1%1%2", "::1 ", "1", "::ffff:01.2.3.4", "::ffff:192.0.2", "fe80::1%12:80", "fe80::1%12 ", "fe80::1%1]:80"}) {
        EXPECT_TRUE(!ruvia::try_parse_asio_ip_address(text).has_value());
    }
    EXPECT_TRUE(ruvia::try_parse_asio_ip_address("0.0.0.0").has_value());
    EXPECT_TRUE(ruvia::try_parse_asio_ip_address("255.255.255.255").has_value());
    const auto mapped = ruvia::try_parse_asio_ip_address("::ffff:192.0.2.1");
    EXPECT_TRUE(mapped.has_value() && mapped->is_v6());
}

TEST(Ruvia, ip_address_parsing_rejects_invalid_ipv6_zone_identifiers) {
    for (const std::string_view text : {
             "fe80::1%0",
             "fe80::1%01",
             "fe80::1%-1",
             "fe80::1%+1",
             "fe80::1%12abc",
             "fe80::1%4294967296",
             "fe80::1%99999999999999999999",
             "fe80::1%nonexistent_ruvia_zone_id",
         }) {
        EXPECT_TRUE(!ruvia::try_parse_asio_ip_address(text).has_value());
    }
}

}  // namespace dynamic_origins_raw_tcp_tests

namespace happy_eyeballs_tests {

using namespace std::chrono_literals;
using tcp = asio::ip::tcp;

[[nodiscard]] std::optional<bool> localhost_first_is_v6() {
    asio::io_context io;
    tcp::resolver resolver(io);
    std::error_code error;
    const auto addresses = resolver.resolve("localhost", "80", error);
    if (error || addresses.empty()) {
        return std::nullopt;
    }
    bool has_v4 = false;
    bool has_v6 = false;
    for (const auto& entry : addresses) {
        has_v4 = has_v4 || entry.endpoint().address().is_v4();
        has_v6 = has_v6 || entry.endpoint().address().is_v6();
    }
    if (!has_v4 || !has_v6) {
        return std::nullopt;
    }
    return addresses.begin()->endpoint().address().is_v6();
}

[[nodiscard]] tcp::endpoint loopback_endpoint(bool v6, std::uint16_t port) {
    return v6 ? tcp::endpoint(asio::ip::address_v6::loopback(), port) : tcp::endpoint(asio::ip::address_v4::loopback(), port);
}

void open_acceptor(tcp::acceptor& acceptor, bool v6) {
    acceptor.open(v6 ? tcp::v6() : tcp::v4());
    if (v6) {
        acceptor.set_option(asio::ip::v6_only(true));
    }
}

[[nodiscard]] std::error_code bind_ipv6_loopback(tcp::acceptor& acceptor) {
    std::error_code error;
    acceptor.open(tcp::v6(), error);
    if (!error) {
        acceptor.set_option(asio::ip::v6_only(true), error);
    }
    if (!error) {
        acceptor.bind(loopback_endpoint(true, 0), error);
    }
    return error;
}

// The first localhost family is bound but does not listen. The other family
// answers HTTP, so success requires the client to launch the later family
// while the first attempt remains unresolved or refused.
class opposite_family_peer final {
public:
    opposite_family_peer(asio::io_context& io, const ruvia::worker_ref& worker, bool first_is_v6) :
        io_(io),
        listening_(io),
        unavailable_(io),
        socket_(io),
        done_(worker) {
        const bool listening_is_v6 = !first_is_v6;
        std::vector<tcp::acceptor> skipped{};
        for (std::size_t attempt = 0;; ++attempt) {
            open_acceptor(listening_, listening_is_v6);
            listening_.bind(loopback_endpoint(listening_is_v6, 0));
            listening_.listen();

            open_acceptor(unavailable_, first_is_v6);
            std::error_code ec;
            unavailable_.bind(loopback_endpoint(first_is_v6, port()), ec);
            if (!ec) {
                break;
            }
            std::error_code ignored;
            unavailable_.close(ignored);
            if (ec != asio::error::address_in_use || attempt == 64) {
                throw std::system_error(ec, "bind");
            }
            skipped.push_back(std::move(listening_));
            listening_ = tcp::acceptor(io);
        }
    }

    [[nodiscard]] std::uint16_t port() const {
        return listening_.local_endpoint().port();
    }

    void start() {
        asio::co_spawn(io_, serve(), [this](std::exception_ptr failure) {
            if (!stopping_) {
                failure_ = std::move(failure);
            }
            complete_ = true;
            done_.notify();
        });
    }

    void stop() noexcept {
        stopping_ = true;
        std::error_code ignored;
        listening_.close(ignored);
        unavailable_.close(ignored);
        socket_.close(ignored);
    }

    [[nodiscard]] ruvia::task<void> wait() {
        while (!complete_) {
            co_await done_.wait();
        }
        if (failure_) {
            std::rethrow_exception(failure_);
        }
    }

private:
    [[nodiscard]] asio::awaitable<void> serve() {
        co_await listening_.async_accept(socket_, asio::use_awaitable);
        asio::streambuf request;
        co_await asio::async_read_until(socket_, request, "\r\n\r\n", asio::use_awaitable);
        constexpr std::string_view response = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
        co_await asio::async_write(socket_, asio::buffer(response), asio::use_awaitable);
    }

    asio::io_context& io_;
    tcp::acceptor listening_;
    tcp::acceptor unavailable_;
    tcp::socket socket_;
    ruvia::worker_signal done_;
    std::exception_ptr failure_;
    bool stopping_{false};
    bool complete_{false};
};

[[nodiscard]] ruvia::task<void> exercise(ruvia::event_loop_attachment& attachment, opposite_family_peer& peer, std::string_view host, std::chrono::milliseconds connect_timeout) {
    const std::string authority = host.find(':') == std::string_view::npos ? std::string(host) : "[" + std::string(host) + "]";
    const std::string base_url = std::string("http://") + authority + std::move(std::string(":").append(std::to_string(peer.port())));
    ruvia::http_client client(attachment.loop(), {.base_url_ = base_url, .connect_timeout_ = connect_timeout, .request_timeout_ = 3s, .versions_ = ruvia::http_client_versions{.http2_ = false}});
    std::exception_ptr failure;
    try {
        auto response = unwrap_client(co_await client.ref().get("/happy-eyeballs").send());
        const auto body = unwrap_client(co_await response.bytes());
        const std::string_view body_text(reinterpret_cast<const char*>(body.bytes().data()), body.size());
        EXPECT_TRUE(body_text == "ok");
    } catch (...) {
        failure = std::current_exception();
        peer.stop();
    }
    try {
        co_await client.shutdown();
        co_await peer.wait();
    } catch (...) {
        if (!failure) {
            failure = std::current_exception();
        }
    }
    attachment.request_stop();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

}  // namespace happy_eyeballs_tests

#if defined(_WIN32)
TEST(Ruvia, http_client_tries_next_address_family_when_first_is_unavailable) {
#else
TEST(Ruvia, http_client_fast_address_failure_advances_before_regular_stagger) {
#endif
    using namespace happy_eyeballs_tests;
    const auto first_is_v6 = localhost_first_is_v6();
    if (!first_is_v6) {
        // A single-family host has no cross-family race to exercise.
        return;
    }
    decltype(auto) io = ruvia::test::new_test_io_context();
    // Looks "localhost" up on the pool the loop borrows; declared first, it
    // outlives the attachment.
    ruvia::blocking_pool lookups({.thread_count_ = 1});
    auto attachment = ruvia::event_loop_attachment(io, {.blocking_pool_ = &lookups});
    auto loop = attachment.loop();
    auto worker = loop.worker();
    opposite_family_peer peer(io, worker, *first_is_v6);
    peer.start();
    // Windows can leave a connect to a bound, non-listening socket pending
    // instead of refusing it immediately. Allow the 250 ms stagger there;
    // the shorter deadline elsewhere checks that a refusal bypasses the stagger.
#if defined(_WIN32)
    constexpr auto connect_timeout = 2s;
#else
    constexpr auto connect_timeout = 150ms;
#endif
    auto root = loop.submit(exercise(attachment, peer, "localhost", connect_timeout)).take_value();
    attachment.run();
    std::move(root).take_value();
    lookups.join();
}

TEST(Ruvia, http_client_connects_to_an_ipv6_literal) {
    using namespace happy_eyeballs_tests;
    if (!localhost_first_is_v6()) {
        return;
    }
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    auto loop = attachment.loop();
    auto worker = loop.worker();
    opposite_family_peer peer(io, worker, false);
    peer.start();
    auto root = loop.submit(exercise(attachment, peer, "::1", 3s)).take_value();
    attachment.run();
    std::move(root).take_value();
}

TEST(Ruvia, happy_eyeballs_fast_failure_respects_minimum_delay_and_interleaves_families) {
    using namespace happy_eyeballs_tests;
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const auto loop = attachment.loop();
    const auto worker = loop.worker();

    auto exercise = [&]() -> ruvia::task<void> {
        for (const bool first_is_v6 : {false, true}) {
            SCOPED_TRACE(first_is_v6);
            tcp::acceptor refused(io);
            tcp::acceptor same_family(io);
            tcp::acceptor other_family(io);
            open_acceptor(refused, first_is_v6);
            open_acceptor(same_family, first_is_v6);
            open_acceptor(other_family, !first_is_v6);
            refused.bind(loopback_endpoint(first_is_v6, 0));  // Reserve the port, but do not listen.
            same_family.bind(loopback_endpoint(first_is_v6, 0));
            other_family.bind(loopback_endpoint(!first_is_v6, 0));
            same_family.listen();
            other_family.listen();

            const std::array endpoints{refused.local_endpoint(), same_family.local_endpoint(), other_family.local_endpoint()};
            const auto addresses = tcp::resolver::results_type::create(endpoints.begin(), endpoints.end(), "localhost", "");
            ruvia::happy_eyeballs_dialer dialer(worker, ruvia::asio_executor(worker), addresses);
            const auto started_at = std::chrono::steady_clock::now();
            const auto result = co_await dialer.connect();
            EXPECT_GE(std::chrono::steady_clock::now() - started_at, 10ms);
            EXPECT_FALSE(result.error_);
            EXPECT_TRUE(result.socket_);
            if (result.socket_) {
                EXPECT_EQ(result.socket_->remote_endpoint(), endpoints[2]);
            }
            EXPECT_THROW((void)co_await dialer.connect(), std::logic_error);

            same_family.non_blocking(true);
            tcp::socket unexpected_peer(io);
            std::error_code ec;
            same_family.accept(unexpected_peer, ec);
            EXPECT_TRUE(ec == asio::error::would_block || ec == asio::error::try_again) << ec.message();
        }
    };

    tcp::acceptor ipv6_probe(io);
    if (const auto ec = bind_ipv6_loopback(ipv6_probe)) {
        GTEST_SKIP() << "IPv6 loopback unavailable: " << ec.message();
    }
    ipv6_probe.close();
    ruvia::test::run_worker_tasks(attachment, exercise());
}

#if defined(__linux__)
TEST(Ruvia, happy_eyeballs_closes_the_other_in_flight_socket_before_returning) {
    using namespace happy_eyeballs_tests;
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const auto loop = attachment.loop();
    const auto worker = loop.worker();
    tcp::acceptor ipv6(io);
    if (const auto ec = bind_ipv6_loopback(ipv6)) {
        GTEST_SKIP() << "IPv6 loopback unavailable: " << ec.message();
    }
    ipv6.listen();
    tcp::acceptor ipv4(io, loopback_endpoint(false, 0));
    const std::array endpoints{ipv6.local_endpoint(), ipv4.local_endpoint()};
    const auto addresses = tcp::resolver::results_type::create(endpoints.begin(), endpoints.end(), "localhost", "");
    // Keep both real TCP connections in flight from the dialer's perspective:
    // dispatch client completions on the same worker only after both peers accept.
    asio::io_context completions;
    ruvia::happy_eyeballs_dialer dialer(worker, completions.get_executor(), addresses);
    std::array peers{tcp::socket(io), tcp::socket(io)};

    auto accept_both = [&]() -> ruvia::task<void> {
        const std::array listeners{&ipv6, &ipv4};
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        for (std::size_t index = 0; index != listeners.size(); ++index) {
            auto& listener = *listeners[index];
            listener.non_blocking(true);
            std::error_code error;
            for (;;) {
                listener.accept(peers[index], error);
                if (!error || (error != asio::error::would_block && error != asio::error::try_again) || std::chrono::steady_clock::now() >= deadline) {
                    break;
                }
                (void)co_await ruvia::sleep_for(worker, 1ms);
            }
            if (error) {
                ADD_FAILURE() << "could not accept both raced connections: " << error.message();
                dialer.cancel();
                break;
            }
        }
        completions.poll();
    };
    auto exercise = [&]() -> ruvia::task<void> {
        const auto result = co_await dialer.connect();
        EXPECT_FALSE(result.error_);
        EXPECT_TRUE(result.socket_);
        if (!result.socket_) {
            co_return;
        }
        const auto winner = result.socket_->remote_endpoint();
        EXPECT_TRUE(winner == endpoints[0] || winner == endpoints[1]);
        auto& loser = peers[winner == endpoints[0] ? 1 : 0];
        loser.non_blocking(true);
        std::array<char, 1> buffer{};
        std::error_code error;
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        for (;;) {
            const auto size = loser.read_some(asio::buffer(buffer), error);
            if ((error != asio::error::would_block && error != asio::error::try_again) || std::chrono::steady_clock::now() >= deadline) {
                EXPECT_EQ(size, 0u);
                break;
            }
            (void)co_await ruvia::sleep_for(worker, 1ms);
        }
        EXPECT_EQ(error, asio::error::eof);
    };
    ruvia::test::run_worker_tasks(attachment, exercise(), accept_both());
}
#endif

namespace resolve_cancellation_tests {

using namespace std::chrono_literals;

enum class stop_kind : std::uint8_t { timeout,
    cancellation,
    client_close,
    worker_stop };

struct held_queries final {
    std::binary_semaphore release_{0};
    std::atomic<unsigned> finished_{0};
    std::atomic<bool> released_{false};
    void release() {
        if (!released_.exchange(true)) {
            release_.release();
        }
    }
};

ruvia::task<void> hold_executor(ruvia::worker_ref worker, std::shared_ptr<held_queries> held) {
    auto result = co_await ruvia::run_blocking(std::move(worker), [held] {
        held->release_.acquire();
        ++held->finished_;
    });
    if (result.status() != ruvia::blocking_status::worker_stopping) {
        std::move(result).take_value();
    }
}

ruvia::task<void> send_query(ruvia::http_client& client, ruvia::stop_token stop, std::optional<std::error_code>& code) {
    try {
        auto response = unwrap_client(co_await client.ref().with_options({.stop_token_ = std::move(stop)}).get("/resolve").send());
        (void)unwrap_client(co_await response.bytes());
    } catch (const ruvia::http_client_error& error) {
        code = error.code();
    }
}

struct observation final {
    std::optional<std::error_code> code_;
    bool retired_before_release_{false};
};

ruvia::task<void> exercise(ruvia::event_loop loop, const ruvia::blocking_pool& lookups, stop_kind kind, std::shared_ptr<held_queries> held, observation& observed, std::promise<void>& ready, std::promise<void>& retired) {
    auto worker = loop.worker();
    ruvia::task_scope occupied(worker);
    // 事件循环借用的单线程池被一个未释放的任务占住，名称查询确定性地排队等待，
    // 不依赖外部 DNS 服务器、网络超时或对系统解析器的进程级修改。
    occupied.spawn(hold_executor(worker, held));
    while (lookups.stats().running_ != 1) {
        (void)co_await ruvia::sleep_for(worker, 1ms);
    }
    ruvia::http_client client(loop, {.base_url_ = "http://localhost:1", .connect_timeout_ = kind == stop_kind::timeout ? 30ms : 3s, .request_timeout_ = 3s, .versions_ = ruvia::http_client_versions{.http2_ = false}});
    ruvia::stop_source stop;
    ruvia::task_scope operations(worker);
    std::exception_ptr failure;
    try {
        operations.spawn(send_query(client, stop.token(), observed.code_));
        if (kind != stop_kind::timeout) {
            (void)co_await ruvia::sleep_for(worker, 10ms);
            if (kind == stop_kind::cancellation) {
                stop.request_stop();
            } else if (kind == stop_kind::client_close) {
                client.request_stop();
            } else {
                ready.set_value();
            }
        }
        co_await operations.join();
    } catch (...) {
        failure = std::current_exception();
    }
    co_await client.shutdown();
    observed.retired_before_release_ = held->finished_ == 0;
    retired.set_value();
    if (kind != stop_kind::worker_stop) {
        held->release();
    }
    co_await occupied.join();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

[[nodiscard]] ruvia::http_client_config dns_http_config() {
    return {.base_url_ = "http://localhost:1"};
}

}  // namespace resolve_cancellation_tests

TEST(Ruvia, clients_need_a_loop_with_a_blocking_pool_to_look_up_a_dns_host) {
    using namespace resolve_cancellation_tests;
    bool http_rejected = false;
    {
        ruvia::event_loop_pool loops({.loop_count_ = 1, .blocking_pool_ = nullptr});
        try {
            ruvia::http_client client(loops.loop(0), dns_http_config());
        } catch (const std::invalid_argument&) {
            http_rejected = true;
        }
        loops.join();
    }
    EXPECT_TRUE(http_rejected);

    // The unified HTTP/WebSocket origin is accepted on a loop with its default pool.
    ruvia::event_loop_pool loops({.loop_count_ = 1});
    {
        ruvia::http_client http(loops.loop(0), dns_http_config());
    }
    loops.join();
}

TEST(Ruvia, host_lookup_timeout_cancel_and_shutdown_retire_before_system_work_finishes) {
    using namespace resolve_cancellation_tests;
    for (const auto kind : {stop_kind::timeout, stop_kind::cancellation, stop_kind::client_close, stop_kind::worker_stop}) {
        auto held = std::make_shared<held_queries>();
        observation observed;
        std::promise<void> ready;
        auto ready_result = ready.get_future();
        std::promise<void> retired;
        auto retired_result = retired.get_future();
        // 循环借用查询池，池须声明在循环之前并比它活得久。
        ruvia::blocking_pool lookups({.thread_count_ = 1});
        ruvia::event_loop_pool pool({.loop_count_ = 1, .queue_capacity_ = 64, .blocking_pool_ = &lookups});
        auto root = pool.loop(0).submit(exercise(pool.loop(0), lookups, kind, held, observed, ready, retired)).take_value();
        pool.start();
        if (kind == stop_kind::worker_stop) {
            const bool started = ready_result.wait_for(2s) == std::future_status::ready;
            EXPECT_TRUE(started);
            pool.request_stop();
            const bool ended = retired_result.wait_for(2s) == std::future_status::ready;
            EXPECT_TRUE(ended);
            if (!started || !ended) {
                held->release();
            }
            pool.join();
            held->release();
        } else {
            const bool ended = retired_result.wait_for(2s) == std::future_status::ready;
            EXPECT_TRUE(ended);
            if (!ended) {
                held->release();
            }
            root.wait();
            pool.join();
        }
        lookups.join();
        std::move(root).take_value();
        EXPECT_TRUE(observed.retired_before_release_);
        const auto expected = kind == stop_kind::timeout ? std::make_error_code(std::errc::timed_out) : (kind == stop_kind::cancellation ? std::make_error_code(std::errc::operation_canceled) : ruvia::make_error_code(ruvia::http_client_errc::closing));
        EXPECT_TRUE(observed.code_ == expected);
    }
}

namespace client_tunnel_half_close_tests {

ruvia::task<std::string> read_to_end(asio::ip::tcp::socket& stream) {
    std::array<char, 4096> bytes_value{};
    std::string received{};
    for (;;) {
        const auto read = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
            stream.async_read_some(asio::buffer(bytes_value), std::move(handler));
        });
        if (read.code() == asio::error::eof) {
            co_return received;
        }
        if (read.code()) {
            throw std::system_error(read.code());
        }
        received.append(bytes_value.data(), read.value());
    }
}

ruvia::task<void> serve_client_connect(asio::ip::tcp::socket& stream, unsigned mode, std::string& received_value) {
    if (mode == 3) {
        received_value = co_await read_to_end(stream);
        co_return;
    }
    std::string head{};
    char byte{};
    while (!head.ends_with("\r\n\r\n")) {
        const auto read = co_await ruvia::async_asio<std::size_t>([&](auto h) {
            stream.async_read_some(asio::buffer(&byte, 1), std::move(h));
        });
        if (read.code()) {
            throw std::system_error(read.code());
        }
        head.push_back(byte);
    }
    ruvia::http1_server_request_parser parsed;
    if (!parsed.parse(head).holds<ruvia::decode_complete>() || parsed.request().method() != "CONNECT" || parsed.request().target() != "target.test:443") {
        throw std::runtime_error("invalid CONNECT authority-form");
    }
    if (parsed.request().header("content-length") || parsed.request().header("transfer-encoding")) {
        throw std::runtime_error("CONNECT head has HTTP content framing");
    }
    const auto send = [&](std::string_view bytes_value, bool end = false) -> ruvia::task<void> {
        const auto written = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
            asio::async_write(stream, asio::buffer(bytes_value), std::move(handler));
        });
        if (written.code()) {
            throw std::system_error(written.code());
        }
        if (end) {
            std::error_code error;
            stream.shutdown(asio::ip::tcp::socket::shutdown_send, error);
            if (error) {
                throw std::system_error(error);
            }
        }
    };
    if (mode == 2) {
        co_await send("HTTP/1.1 407 Proxy Authentication Required\r\nContent-Length: 6\r\nConnection: close\r\nProxy-Authenticate: Basic realm=proxy\r\n\r\ndenied", true);
        co_return;
    }
    co_await send("HTTP/1.1 200 Connection Established\r\nX-Tunnel: owned-metadata\r\n\r\n");
    if (mode == 1) {
        co_await send(std::string(100003, 's'), true);
    }
    received_value = co_await read_to_end(stream);
    if (mode == 0) {
        co_await send(std::string(100003, 's'), true);
    }
}

void exercise_client_connect(unsigned mode) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    std::string received{};
    std::exception_ptr failure;
    auto run = [&]() -> ruvia::task<void> {
        const auto loop_for_worker_value = attachment.loop();
        const auto& worker_value = loop_for_worker_value.worker();
        asio::ip::tcp::acceptor acceptor(io, {asio::ip::address_v4::loopback(), 0});
        ruvia::task_scope tasks(worker_value);
        const auto serve = [&]() -> ruvia::task<void> {
            auto accepted = co_await ruvia::async_asio<asio::ip::tcp::socket>([&](auto h) {
                acceptor.async_accept(std::move(h));
            });
            if (accepted.code()) {
                throw std::system_error(accepted.code());
            }
            auto socket = std::move(accepted).take_value();
            co_await serve_client_connect(socket, mode, received);
        };
        tasks.spawn(serve());
        const std::string client_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(acceptor.local_endpoint().port())));
        ruvia::http_client client(attachment.loop(), {.base_url_ = client_url, .request_timeout_ = std::chrono::seconds(5), .max_response_bytes_ = 16384, .versions_ = ruvia::http_client_versions{.http2_ = false}});
        try {
            if (mode == 3) {
                bool unavailable = false;
                try {
                    auto result_value = unwrap_client(co_await client.ref().connect("target.test:443").protocol("test-datagram").target("/datagrams").open());
                } catch (const ruvia::http_client_error& error) {
                    unavailable = error.code() == ruvia::make_error_code(ruvia::http_client_errc::protocol_unavailable);
                }
                EXPECT_TRUE(unavailable);
            } else {
                auto result_value = unwrap_client(co_await client.ref().connect("target.test:443").open());
                if (mode == 2) {
                    EXPECT_TRUE(!result_value.tunnel() && result_value.response());
                    if (!result_value.response()) {
                        throw std::runtime_error("missing CONNECT rejection");
                    }
                    EXPECT_TRUE(result_value.response()->status().value() == 407);
                    std::string text{};
                    while (auto bytes = unwrap_client(co_await result_value.response()->body().read_text())) {
                        text.append(*bytes);
                    }
                    EXPECT_TRUE(text == "denied");
                } else {
                    EXPECT_TRUE(result_value.tunnel() && !result_value.response());
                    if (!result_value.tunnel()) {
                        throw std::runtime_error("CONNECT rejected");
                    }
                    auto tunnel = std::move(*result_value.tunnel());
                    EXPECT_TRUE(tunnel.header("x-tunnel") == "owned-metadata");
                    const auto read_greeting = [&]() -> ruvia::task<void> {
                        std::string greeting{};
                        while (auto bytes = co_await tunnel.stream().read()) {
                            greeting.append(reinterpret_cast<const char*>(bytes->data()), bytes->size());
                        }
                        EXPECT_TRUE(greeting == std::string(100003, 's'));
                    };
                    if (mode == 1) {
                        co_await read_greeting();
                    }
                    for (unsigned part = 0; part != 8; ++part) {
                        std::string payload_value(16384, 't');
                        auto write = tunnel.stream().write(std::string_view(payload_value));
                        payload_value.assign("mutated");
                        co_await std::move(write);
                    }
                    co_await tunnel.stream().finish();
                    co_await tunnel.stream().finish();
                    if (mode == 0) {
                        co_await read_greeting();
                    }
                }
            }
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        std::error_code ignored;
        acceptor.close(ignored);
        try {
            co_await tasks.join();
        } catch (...) {
            if (!failure) {
                failure = std::current_exception();
            }
        }
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    if (failure) {
        std::rethrow_exception(failure);
    }
    if (mode == 3) {
        EXPECT_TRUE(received.empty());
    } else if (mode != 2) {
        EXPECT_TRUE(received == std::string(8 * 16384, 't'));
    }
}

TEST(Ruvia, http1_client_tunnel_and_rejections_preserve_ownership_and_tcp_half_close) {
    for (unsigned mode = 0; mode != 4; ++mode) {
        exercise_client_connect(mode);
    }
}

}  // namespace client_tunnel_half_close_tests

namespace rejected_connect_tests {

using client_tunnel_half_close_tests::read_to_end;

ruvia::task<std::string> read_head(asio::ip::tcp::socket& stream) {
    std::string head{};
    char byte{};
    while (!head.ends_with("\r\n\r\n")) {
        const auto read = co_await ruvia::async_asio<std::size_t>([&](auto h) {
            stream.async_read_some(asio::buffer(&byte, 1), std::move(h));
        });
        if (read.code()) {
            throw std::system_error(read.code());
        }
        head.push_back(byte);
    }
    co_return head;
}

ruvia::task<void> write_all(asio::ip::tcp::socket& stream, std::string_view bytes_value) {
    const auto written = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
        asio::async_write(stream, asio::buffer(bytes_value), std::move(handler));
    });
    if (written.code()) {
        throw std::system_error(written.code());
    }
}

// A proxy that rejects CONNECT without Connection: close may follow the
// rejection with bytes of unknown ownership. The client delivers the rejection
// but never reuses that connection: the next request opens a new one.
TEST(Ruvia, http1_client_rejected_keep_alive_connect_retires_the_proxy_connection) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    unsigned accepted = 0;
    std::string after_rejection{};
    std::exception_ptr failure;
    auto run = [&]() -> ruvia::task<void> {
        const auto loop_for_worker_value = attachment.loop();
        const auto& worker_value = loop_for_worker_value.worker();
        asio::ip::tcp::acceptor acceptor(io, {asio::ip::address_v4::loopback(), 0});
        ruvia::task_scope tasks(worker_value);
        const auto serve = [&]() -> ruvia::task<void> {
            for (;;) {
                auto accepted_socket = co_await ruvia::async_asio<asio::ip::tcp::socket>([&](auto h) {
                    acceptor.async_accept(std::move(h));
                });
                if (accepted_socket.code() == asio::error::operation_aborted) {
                    co_return;
                }
                if (accepted_socket.code()) {
                    throw std::system_error(accepted_socket.code());
                }
                auto socket = std::move(accepted_socket).take_value();
                ++accepted;
                const std::string head = co_await read_head(socket);
                ruvia::http1_server_request_parser parsed;
                const bool head_ready = parsed.parse(head).template holds<ruvia::decode_complete>();
                if (accepted == 1) {
                    if (!head_ready || parsed.request().method() != "CONNECT" || parsed.request().target() != "target.test:443") {
                        throw std::runtime_error("expected CONNECT on the first connection");
                    }
                    co_await write_all(socket, "HTTP/1.1 407 Proxy Authentication Required\r\nContent-Length: 6\r\nProxy-Authenticate: Basic realm=proxy\r\n\r\ndenied");
                    // Keep-alive: the client, not the proxy, must end this connection.
                    after_rejection = co_await read_to_end(socket);
                    continue;
                }
                if (!head_ready || parsed.request().method() != "GET" || parsed.request().target() != "/after") {
                    throw std::runtime_error("expected the next request on a new connection");
                }
                co_await write_all(socket, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
            }
        };
        tasks.spawn(serve());
        const std::string client_url = std::move(std::string("http://127.0.0.1:").append(std::to_string(acceptor.local_endpoint().port())));
        ruvia::http_client client(attachment.loop(), {.base_url_ = client_url, .connection_limits_ = {.max_open_ = 1}, .request_timeout_ = std::chrono::seconds(5)});
        try {
            {
                auto result_value = unwrap_client(co_await client.ref().connect("target.test:443").open());
                EXPECT_TRUE(!result_value.tunnel() && result_value.response());
                if (!result_value.response()) {
                    throw std::runtime_error("missing CONNECT rejection");
                }
                EXPECT_TRUE(result_value.response()->status().value() == 407);
                std::string text{};
                while (auto bytes = unwrap_client(co_await result_value.response()->body().read_text())) {
                    text.append(*bytes);
                }
                EXPECT_TRUE(text == "denied");
            }
            auto response = unwrap_client(co_await client.ref().get("/after").send());
            EXPECT_TRUE(response.status().value() == 200);
            std::string text{};
            while (auto bytes = unwrap_client(co_await response.body().read_text())) {
                text.append(*bytes);
            }
            EXPECT_TRUE(text == "ok");
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        std::error_code ignored;
        acceptor.close(ignored);
        try {
            co_await tasks.join();
        } catch (...) {
            if (!failure) {
                failure = std::current_exception();
            }
        }
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    if (failure) {
        std::rethrow_exception(failure);
    }
    EXPECT_EQ(accepted, 2U);
    EXPECT_TRUE(after_rejection.empty());
}

}  // namespace rejected_connect_tests

namespace ruvia::test::dynamic_origin_tests {

ruvia::task<void> run_scatter_gather_write_test(ruvia::event_loop_attachment& attachment) {
    const auto loop = attachment.loop();
    auto& io = ruvia::asio_context(loop);
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::address_v4::loopback(), 0});
    const auto port = acceptor.local_endpoint().port();

    std::string received;
    std::exception_ptr accept_failure;
    bool peer_complete = false;
    ruvia::worker_signal peer_done(loop.worker());
    asio::co_spawn(ruvia::asio_executor(loop), [&]() -> asio::awaitable<void> {
        auto peer_socket = co_await acceptor.async_accept(asio::use_awaitable);
        std::array<char, 256> buffer{};
        for (;;) {
            std::error_code read_error;
            const std::size_t n = co_await peer_socket.async_read_some(asio::buffer(buffer), asio::redirect_error(asio::use_awaitable, read_error));
            if (n > 0) {
                received.append(buffer.data(), n);
            }
            if (read_error == asio::error::eof) {
                break;
            }
            if (read_error) {
                throw std::system_error(read_error);
            }
        }
    }, [&](std::exception_ptr failure) {
        accept_failure = std::move(failure);
        peer_complete = true;
        peer_done.notify();
    });

    asio::ssl::context tls_context(asio::ssl::context::tls_client);
    ruvia::client_wire_counters counters{};
    const ruvia::client_tcp_endpoint endpoint{
        .host_ = "127.0.0.1",
        .port_ = port,
        .tls_ = nullptr,
        .tcp_ = {},
    };
    ruvia::client_tcp_transport transport(io, tls_context, loop.worker(), endpoint, counters);
    const auto unconnected = co_await transport.wait_readable();
    EXPECT_EQ(unconnected.code(), std::errc::not_connected);
    const auto deadline = ruvia::operation_deadline(std::chrono::steady_clock::now() + std::chrono::seconds(5));
    const auto connect_result = co_await transport.connect(deadline);
    EXPECT_TRUE(connect_result.ok());

    const auto empty_read = co_await transport.read_some({}, deadline);
    EXPECT_TRUE(empty_read.ok());
    EXPECT_EQ(empty_read.bytes_, 0u);
    const auto expired_finish = co_await transport.finish_send(ruvia::operation_deadline((std::chrono::steady_clock::time_point::min)()));
    EXPECT_EQ(expired_finish.status_, ruvia::client_transport_status::aborted);
    EXPECT_EQ(expired_finish.abort_, ruvia::client_abort_reason::timeout);
    asio::post(io, [&transport] {
        transport.cancel_wait();
    });
    const auto cancelled = co_await transport.wait_readable();
    EXPECT_EQ(cancelled.code(), asio::error::operation_aborted);
    constexpr std::array<std::string_view, 10> segments{
        "seg0-",
        "seg1-",
        "seg2-",
        "seg3-",
        "seg4-",
        "seg5-",
        "seg6-",
        "seg7-",
        "seg8-",
        "seg9-",
    };
    std::array<asio::const_buffer, 10> buffers{};
    std::string expected;
    for (std::size_t idx = 0; idx < segments.size(); ++idx) {
        buffers[idx] = asio::buffer(segments[idx]);
        expected.append(segments[idx]);
    }
    const auto write_result = co_await transport.write(std::span<const asio::const_buffer>(buffers), deadline);
    EXPECT_TRUE(write_result.ok());
    EXPECT_EQ(write_result.bytes_, expected.size());
    EXPECT_EQ(counters.sent_, expected.size());
    transport.close();

    while (!peer_complete) {
        (void)co_await peer_done.wait();
    }
    if (accept_failure) {
        std::rethrow_exception(accept_failure);
    }
    EXPECT_EQ(received, expected);
    attachment.request_stop();
}

TEST(Ruvia, retired_dialing_and_transport_operations_reject_before_touching_their_hosts) {
    asio::io_context io;
    ruvia::event_loop_attachment attachment(io);
    const auto loop = attachment.loop();
    auto exercise = [&]() -> ruvia::task<void> {
        std::optional<ruvia::dns_resolver> dead_resolver(std::in_place, loop.worker());
        auto query = dead_resolver->resolve("localhost", ruvia::port_number(80), {});
        dead_resolver.reset();
        EXPECT_THROW((void)co_await std::get<ruvia::task<ruvia::dns_resolve_result>>(std::move(query)), std::logic_error);

        ruvia::stop_source stop;
        std::optional<ruvia::dns_resolver> resolver(std::in_place, loop.worker());
        auto pending = resolver->resolve("localhost", ruvia::port_number(80), {}, stop.token());
        ruvia::dns_resolver moved(std::move(*resolver));
        resolver.reset();
        stop.request_stop();
        const auto cancelled = co_await std::get<ruvia::task<ruvia::dns_resolve_result>>(std::move(pending));
        EXPECT_EQ(cancelled.error_, asio::error::operation_aborted);
        const auto expired = moved.resolve("127.0.0.1", ruvia::port_number(80), ruvia::operation_deadline((std::chrono::steady_clock::time_point::min)()));
        EXPECT_EQ(std::get<ruvia::dns_resolve_result>(expired).error_, asio::error::timed_out);

        asio::ip::tcp::resolver::results_type empty_addresses;
        std::optional<ruvia::happy_eyeballs_dialer> dialer(std::in_place, loop.worker(), io.get_executor(), empty_addresses);
        auto dial = dialer->connect();
        dialer.reset();
        EXPECT_THROW((void)co_await std::move(dial), std::logic_error);

        asio::ssl::context tls(asio::ssl::context::tls_client);
        ruvia::client_wire_counters counters;
        const ruvia::client_tcp_endpoint endpoint{.host_ = "127.0.0.1", .port_ = ruvia::port_number(80), .tls_ = nullptr, .tcp_ = {}};
        std::optional<ruvia::client_tcp_transport> transport(std::in_place, io, tls, loop.worker(), endpoint, counters);
        auto readable = transport->wait_readable();
        auto connect = transport->connect({});
        transport.reset();
        EXPECT_THROW((void)co_await readable, std::logic_error);
        EXPECT_THROW((void)co_await std::move(connect), std::logic_error);
    };
    ruvia::test::run_worker_tasks(attachment, exercise());
}

}  // namespace ruvia::test::dynamic_origin_tests

TEST(Ruvia, client_tcp_transport_scatter_gather_write_sends_more_than_eight_buffers) {
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    auto root = attachment.loop().submit(ruvia::test::dynamic_origin_tests::run_scatter_gather_write_test(attachment)).take_value();
    attachment.run();
    std::move(root).take_value();
}
