#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "http_server_fixture.h"
#include "ruvia/http_client.h"
#include "ruvia/router.h"
#include "ruvia/task.h"
#include "web/client/client_operations_common.h"
#include "web/client/http_client_fixture.h"
#include "worker_task_fixture.h"

TEST(Ruvia, http_client_operations_end_one_wait_or_abort_their_stream_over_http1_and_http2) {
    ruvia::test::standalone_server_runner server([](ruvia::router& routes) {
        ruvia::test::client_operations::register_routes(routes);
    });
    const std::string url = ruvia::http_client_test::make_url(server.endpoint().port());
    std::vector<ruvia::http_client_versions> protocols({ruvia::http_client_versions{.http2_ = false}});
#ifdef RUVIA_ENABLE_HTTP2
    protocols.push_back(ruvia::http_client_versions{.http1_ = false});
#endif
    for (const auto versions : protocols) {
        SCOPED_TRACE(versions.http1_ ? "HTTP/1.1" : "HTTP/2");
        ruvia::test::run_on_loop([&](const ruvia::event_loop_ref& loop, const ruvia::worker_ref&) {
            return ruvia::http_client_test::with_http_client(
                loop, {.base_url_ = url, .versions_ = versions},
                [](ruvia::http_client& owner, const ruvia::worker_ref& worker) -> ruvia::task<void> {
                co_await ruvia::test::client_operations::exercise(owner.executor(), worker);
            });
        });
        server.finish();
    }
    server.shutdown();
}
