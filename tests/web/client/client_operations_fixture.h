#pragma once

#include "ruvia/context.h"
#include "ruvia/controller.h"
#include "ruvia/http_response.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/task.h"
#include "web/client/client_operations_common.h"

namespace ruvia::test::client_operations {

class routes final {
public:
    RUVIA_ROUTES_BEGIN(routes)
    RUVIA_GET("/operation/stalled-body", stalled_body);
    RUVIA_POST("/operation/held-upload", held_upload);
    RUVIA_POST("/operation/echo-upload", echo_upload);
    RUVIA_POST("/operation/late-head", late_head);
    RUVIA_CONNECT("operation.test:443", echo_tunnel, {});
    RUVIA_ROUTES_END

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
