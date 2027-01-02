#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/http_client.h"
#include "ruvia/router.h"
#include "ruvia/task.h"
#include "web/client/client_operations_fixture.h"
#include "web/client/http_client_fixture.h"
#include "worker_task_fixture.h"

TEST(Ruvia, http_client_operations_end_one_wait_or_abort_their_stream_over_http1_and_http2) {
    ruvia::test::standalone_server_runner server([](ruvia::router& routes) {
        routes.controller<ruvia::test::client_operations::controller>();
        struct route_controller final {
            static void routes(ruvia::routes& r) {
                r.connect("half-closed.test:443", &route_controller::half_close);
            }

        private:
            ruvia::task<void> half_close(ruvia::upgraded_context&, ruvia::http_tunnel& tunnel) {
                ruvia::http_client_test::check_client(co_await tunnel.finish());
            }
        };
        routes.controller<route_controller>();
    });
    const std::string url = ruvia::http_client_test::make_url(server.endpoint().port());
    std::vector<ruvia::http_client_versions> protocols({ruvia::http_client_versions{.http2_ = false}});
#ifdef RUVIA_ENABLE_HTTP2
    protocols.push_back(ruvia::http_client_versions{.http1_ = false});
#endif
    for (const auto versions : protocols) {
        SCOPED_TRACE(versions.http1_ ? "HTTP/1.1" : "HTTP/2");
        ruvia::test::run_on_loop([&](const ruvia::worker_ref& loop, const ruvia::worker_ref&) {
            return ruvia::http_client_test::with_http_client(
                loop, {.base_url_ = url, .versions_ = versions},
                [](ruvia::http_client& owner, const ruvia::worker_ref& worker) -> ruvia::task<void> {
                co_await ruvia::test::client_operations::exercise(owner.executor(), worker);
                auto opened = ruvia::http_client_test::unwrap_client(co_await owner.executor().connect("half-closed.test:443").open({.idle_timeout_ = ruvia::test::client_operations::interruption}));
                auto* tunnel = opened.tunnel();
                EXPECT_NE(tunnel, nullptr);
                if (tunnel != nullptr) {
                    EXPECT_FALSE(ruvia::http_client_test::unwrap_client(co_await tunnel->stream().read()));
                    EXPECT_TRUE(tunnel->stream().connected());
                    auto pending = tunnel->stream().write("before");
                    (void)co_await ruvia::sleep_for(worker, ruvia::test::client_operations::server_stall);
                    EXPECT_TRUE(tunnel->stream().aborted());
                    EXPECT_EQ(co_await ruvia::test::client_operations::failure_of(tunnel->stream().read()), ruvia::test::client_operations::timed_out);
                    EXPECT_EQ(co_await ruvia::test::client_operations::failure_of(std::move(pending)), ruvia::test::client_operations::timed_out);
                    EXPECT_EQ(co_await ruvia::test::client_operations::failure_of(tunnel->stream().write("after")), ruvia::test::client_operations::timed_out);
                    EXPECT_EQ(co_await ruvia::test::client_operations::failure_of(tunnel->stream().finish()), ruvia::test::client_operations::timed_out);
                }
            });
        });
        server.finish();
    }
    server.shutdown();
}
