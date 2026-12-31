#pragma once

#include <chrono>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>

#include "ruvia/context.h"
#include "ruvia/http_client.h"
#include "ruvia/http_response.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/router.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"

// Per-operation timeouts and stop tokens of the public outbound client, driven
// against real routes over each protocol's real transport.
namespace ruvia::test::client_operations {

inline constexpr auto server_stall = std::chrono::milliseconds(300);
inline constexpr auto interruption = std::chrono::milliseconds(30);

inline ruvia::task<void> handle_stalled_body(ruvia::stream_context& context) {
    auto writer = co_await context.response().stream_text().commit();
    if (!writer) {
        co_return;
    }
    co_await writer->write("first-");
    (void)co_await writer->sleep(server_stall);
    co_await writer->write("second");
    co_await std::move(*writer).finish();
}

inline ruvia::task<ruvia::http_response> handle_held_upload(ruvia::buffered_context& context) {
    (void)co_await ruvia::sleep_for(context.worker(), std::chrono::seconds(1), context.stop_token());
    co_return ruvia::response::text("held");
}

inline ruvia::task<ruvia::http_response> handle_echo_upload(ruvia::buffered_context& context) {
    std::string echoed("echo:");
    auto& reader = context.body().stream();
    while (auto chunk = co_await reader.read_text()) {
        echoed.append(*chunk);
    }
    co_return ruvia::response::text(echoed);
}

inline ruvia::task<ruvia::http_response> handle_late_head(ruvia::buffered_context& context) {
    auto& reader = context.body().stream();
    while (co_await reader.read()) {
    }
    (void)co_await ruvia::sleep_for(context.worker(), server_stall, context.stop_token());
    co_return ruvia::response::text("late");
}

inline ruvia::task<void> handle_echo_tunnel(ruvia::upgraded_context&, ruvia::http_tunnel& tunnel) {
    while (auto chunk = co_await tunnel.read()) {
        if (!*chunk) {
            break;
        }
        if (!(co_await tunnel.write(std::move(**chunk)))) {
            co_return;
        }
    }
    (void)co_await tunnel.finish();
}

inline void register_routes(ruvia::router& target) {
    target.routes([](ruvia::routes& r) {
        r.get("/operation/stalled-body", &handle_stalled_body)
            .post("/operation/held-upload", &handle_held_upload)
            .post("/operation/echo-upload", &handle_echo_upload)
            .post("/operation/late-head", &handle_late_head)
            .connect("operation.test:443", &handle_echo_tunnel);
    });
}

template <typename operation_type>
[[nodiscard]] inline ruvia::task<std::optional<std::error_code>> failure_of(operation_type operation) {
    try {
        using result_type = typename std::remove_cvref_t<operation_type>::value_type;
        if constexpr (std::is_void_v<result_type>) {
            co_await std::move(operation);
        } else {
            auto result = co_await std::move(operation);
            if constexpr (requires { result.has_value(); result.error().code(); }) {
                if (!result.has_value()) {
                    co_return result.error().code();
                }
            } else if constexpr (requires { result.has_value(); std::error_code(result.error()); }) {
                if (!result.has_value()) {
                    co_return result.error();
                }
            }
        }
    } catch (const std::system_error& error) {
        co_return error.code();
    }
    co_return std::nullopt;
}

[[nodiscard]] inline ruvia::task<void> stop_after(const ruvia::worker_ref& worker, ruvia::stop_source& stop) {
    (void)co_await ruvia::sleep_for(worker, interruption);
    stop.request_stop();
}

inline const auto timed_out = std::make_error_code(std::errc::timed_out);
inline const auto cancelled = std::make_error_code(std::errc::operation_canceled);

inline void append(std::string& target, const std::optional<std::span<const std::byte>>& chunk) {
    if (chunk) {
        target.append(reinterpret_cast<const char*>(chunk->data()), chunk->size());
    }
}

[[nodiscard]] inline ruvia::task<void> check_body_reads(ruvia::http_executor client, const ruvia::worker_ref& worker) {
    auto response_result = co_await client.get("/operation/stalled-body").send();
    EXPECT_TRUE(response_result.has_value());
    if (!response_result) {
        co_return;
    }
    auto& response = *response_result;
    std::string body;
    auto first = co_await response.body().read();
    EXPECT_TRUE(first.has_value());
    if (first) {
        append(body, *first);
    }
    EXPECT_EQ(body, "first-");
    EXPECT_EQ(co_await failure_of(response.body().read({.timeout_ = interruption})), timed_out);
    ruvia::stop_source stop;
    ruvia::task_group stopper(worker);
    stopper.spawn(stop_after(worker, stop));
    EXPECT_EQ(co_await failure_of(response.body().read_text({.stop_token_ = stop.token()})), cancelled);
    co_await stopper.join();
    EXPECT_EQ(co_await failure_of(response.body().read({.stop_token_ = stop.token()})), cancelled);
    EXPECT_THROW((void)response.body().read({.timeout_ = std::chrono::milliseconds(0)}), std::invalid_argument);
    while (true) {
        auto chunk = co_await response.body().read();
        EXPECT_TRUE(chunk.has_value());
        if (!chunk || !*chunk) {
            break;
        }
        append(body, *chunk);
    }
    EXPECT_EQ(body, "first-second");
}

[[nodiscard]] inline ruvia::task<void> check_body_collection(ruvia::http_executor client) {
    auto response_result = co_await client.get("/operation/stalled-body").send();
    EXPECT_TRUE(response_result.has_value());
    if (!response_result) {
        co_return;
    }
    EXPECT_EQ(co_await failure_of(response_result->bytes(ruvia::default_max_buffered_body_bytes, {.timeout_ = interruption})), timed_out);
    const auto rest = co_await response_result->bytes();
    EXPECT_TRUE(rest.has_value());
    if (rest) {
        EXPECT_EQ(rest->text(), "first-second");
    }
}

[[nodiscard]] inline ruvia::task<void> check_upload_abort(ruvia::http_executor client, const ruvia::worker_ref& worker, bool cancel) {
    auto exchange_result = co_await client.post("/operation/held-upload").upload({.expectation_ = ruvia::http_client_request_expectation::continue_, .continue_timeout_ = std::chrono::seconds(10)});
    EXPECT_TRUE(exchange_result.has_value());
    if (!exchange_result) {
        co_return;
    }
    auto& exchange = *exchange_result;
    ruvia::stop_source stop;
    ruvia::task_group stopper(worker);
    ruvia::operation_options operation{.timeout_ = interruption};
    if (cancel) {
        operation = {.stop_token_ = stop.token()};
        stopper.spawn(stop_after(worker, stop));
    }
    EXPECT_EQ(co_await failure_of(exchange.body().write("held", std::move(operation))), cancel ? cancelled : timed_out);
    co_await stopper.join();
    EXPECT_EQ(co_await failure_of(exchange.body().write("more")), cancelled);
    EXPECT_TRUE((co_await failure_of(exchange.response())).has_value());
}

[[nodiscard]] inline ruvia::task<void> check_stopped_upload(ruvia::http_executor client) {
    ruvia::stop_source stop;
    stop.request_stop();
    auto exchange_result = co_await client.post("/operation/echo-upload").upload({});
    EXPECT_TRUE(exchange_result.has_value());
    if (!exchange_result) {
        co_return;
    }
    auto& exchange = *exchange_result;
    EXPECT_EQ(co_await failure_of(exchange.body().write("lost", {.stop_token_ = stop.token()})), cancelled);
    EXPECT_THROW((void)exchange.body().write("lost", {.timeout_ = std::chrono::milliseconds(0)}), std::invalid_argument);
    EXPECT_TRUE((co_await exchange.body().write("kept")).has_value());
    EXPECT_EQ(co_await failure_of(exchange.body().finish({}, {.stop_token_ = stop.token()})), cancelled);
    EXPECT_TRUE((co_await exchange.body().finish()).has_value());
    auto response_result = co_await exchange.response();
    EXPECT_TRUE(response_result.has_value());
    if (!response_result) {
        co_return;
    }
    const auto echoed = co_await response_result->bytes();
    EXPECT_TRUE(echoed.has_value());
    if (echoed) {
        EXPECT_EQ(echoed->text(), "echo:kept");
    }
}

[[nodiscard]] inline ruvia::task<void> check_response_wait(ruvia::http_executor client) {
    auto exchange_result = co_await client.post("/operation/late-head").upload({});
    EXPECT_TRUE(exchange_result.has_value());
    if (!exchange_result) {
        co_return;
    }
    auto& exchange = *exchange_result;
    EXPECT_TRUE((co_await exchange.body().finish()).has_value());
    EXPECT_EQ(co_await failure_of(exchange.response({.timeout_ = interruption})), timed_out);
    auto response_result = co_await exchange.response();
    EXPECT_TRUE(response_result.has_value());
    if (!response_result) {
        co_return;
    }
    const auto text = co_await response_result->bytes();
    EXPECT_TRUE(text.has_value());
    if (text) {
        EXPECT_EQ(text->text(), "late");
    }
}

[[nodiscard]] inline ruvia::task<void> check_tunnel(ruvia::http_executor client) {
    auto opened = co_await client.connect("operation.test:443").open();
    EXPECT_TRUE(opened.has_value());
    if (!opened) {
        co_return;
    }
    auto* tunnel = opened->tunnel();
    EXPECT_NE(tunnel, nullptr);
    if (tunnel == nullptr) {
        co_return;
    }
    EXPECT_EQ(co_await failure_of(tunnel->stream().read({.timeout_ = interruption})), timed_out);
    ruvia::stop_source stop;
    stop.request_stop();
    EXPECT_EQ(co_await failure_of(tunnel->stream().write("lost", {.stop_token_ = stop.token()})), cancelled);
    EXPECT_EQ(co_await failure_of(tunnel->stream().finish({.stop_token_ = stop.token()})), cancelled);
    EXPECT_THROW((void)tunnel->stream().read_text({.timeout_ = std::chrono::milliseconds(0)}), std::invalid_argument);
    EXPECT_TRUE((co_await tunnel->stream().write("ping")).has_value());
    EXPECT_TRUE((co_await tunnel->stream().finish()).has_value());
    std::string echoed;
    while (true) {
        auto chunk = co_await tunnel->stream().read_text();
        EXPECT_TRUE(chunk.has_value());
        if (!chunk || !*chunk) {
            break;
        }
        echoed.append(**chunk);
    }
    EXPECT_EQ(echoed, "ping");
}

[[nodiscard]] inline ruvia::task<void> exercise(ruvia::http_executor client, const ruvia::worker_ref& worker) {
    co_await check_body_reads(client, worker);
    co_await check_body_collection(client);
    co_await check_upload_abort(client, worker, false);
    co_await check_upload_abort(client, worker, true);
    co_await check_stopped_upload(client);
    co_await check_response_wait(client);
    co_await check_tunnel(client);
}

}  // namespace ruvia::test::client_operations
