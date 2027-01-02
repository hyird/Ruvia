#pragma once

#include "ruvia/context.h"
#include "ruvia/http_response.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/routes.h"
#include "ruvia/streaming.h"
#include "ruvia/task.h"
#include "web/client/client_operations_common.h"

namespace ruvia::test::client_operations {

class controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/operation/stalled-body", &controller::stalled_body);
        r.post("/operation/held-upload", &controller::held_upload);
        r.post("/operation/echo-upload", &controller::echo_upload);
        r.post("/operation/late-head", &controller::late_head);
        r.connect("operation.test:443", &controller::echo_tunnel);
    }

private:
    ruvia::task<void> stalled_body(ruvia::stream_context& context) {
        auto writer = co_await context.response().stream_text().commit();
        if (!writer) {
            co_return;
        }
        co_await writer->write("first-");
        (void)co_await writer->sleep(server_stall);
        co_await writer->write("second");
        co_await std::move(*writer).finish();
    }

    ruvia::task<ruvia::http_response> held_upload(ruvia::buffered_context& context) {
        (void)co_await ruvia::sleep_for(context.worker(), std::chrono::seconds(1), context.stop_token());
        co_return ruvia::response::text("held");
    }

    ruvia::task<ruvia::http_response> echo_upload(ruvia::buffered_context& context) {
        std::string echoed("echo:");
        auto& reader = context.body().stream();
        while (auto chunk = co_await reader.read_text()) {
            echoed.append(*chunk);
        }
        co_return ruvia::response::text(echoed);
    }

    ruvia::task<ruvia::http_response> late_head(ruvia::buffered_context& context) {
        auto& reader = context.body().stream();
        while (co_await reader.read()) {
        }
        (void)co_await ruvia::sleep_for(context.worker(), server_stall, context.stop_token());
        co_return ruvia::response::text("late");
    }

    ruvia::task<void> echo_tunnel(ruvia::upgraded_context&, ruvia::http_tunnel& tunnel) {
        while (auto chunk = http_client_test::unwrap_client(co_await tunnel.read())) {
            http_client_test::check_client(co_await tunnel.write(*chunk));
        }
        http_client_test::check_client(co_await tunnel.finish());
    }
};

}  // namespace ruvia::test::client_operations
