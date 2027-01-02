#pragma once

#include "ruvia/context.h"
#include "ruvia/http_response.h"
#include "ruvia/routes.h"
#include "ruvia/task.h"

namespace startup_test {

// Plain final controller whose method implementation lives in a separate
// ordinary static library (`ruvia_test_connection_controller`), linked without
// WHOLE_ARCHIVE or special CMake macros.
class connection_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/connection", &connection_controller::connection);
    }

private:
    ruvia::task<ruvia::http_response> connection(ruvia::buffered_context& context);
};

}  // namespace startup_test
