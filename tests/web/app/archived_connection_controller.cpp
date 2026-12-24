#include <string>
#include <string_view>

#include "ruvia/connection_info.h"
#include "ruvia/context.h"
#include "ruvia/controller.h"

namespace startup_test {

class connection_controller final {
    RUVIA_ROUTES_BEGIN(connection_controller)
    RUVIA_GET("/connection", connection);
    RUVIA_ROUTES_END

    ruvia::task<ruvia::http_response> connection(ruvia::buffered_context& context) {
        const auto info = context.connection();
        std::string result = info.client().address().to_string();
        result += info.via_trusted_proxy() ? ":proxy" : ":direct";
        result += info.scheme() == ruvia::http_scheme::https ? ":https" : ":http";
        co_return context.text(std::string_view(result));
    }
};

}  // namespace startup_test
