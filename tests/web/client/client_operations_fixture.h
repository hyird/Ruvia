#pragma once

#include "ruvia/context.h"
#include "ruvia/http_response.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/routes.h"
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
        return handle_stalled_body(context);
    }
    ruvia::task<ruvia::http_response> held_upload(ruvia::buffered_context& context) {
        return handle_held_upload(context);
    }
    ruvia::task<ruvia::http_response> echo_upload(ruvia::buffered_context& context) {
        return handle_echo_upload(context);
    }
    ruvia::task<ruvia::http_response> late_head(ruvia::buffered_context& context) {
        return handle_late_head(context);
    }
    ruvia::task<void> echo_tunnel(ruvia::upgraded_context& context, ruvia::http_tunnel& tunnel) {
        return handle_echo_tunnel(context, tunnel);
    }
};

}  // namespace ruvia::test::client_operations
