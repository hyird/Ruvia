#include "archived_connection_controller.h"

#include <string>
#include <string_view>

#include "ruvia/connection_info.h"

namespace startup_test {

ruvia::task<ruvia::http_response> connection_controller::connection(ruvia::buffered_context& context) {
    const auto info = context.transport().connection();
    std::string result = info.client().address().to_string();
    result += info.via_trusted_proxy() ? ":proxy" : ":direct";
    result += info.scheme() == ruvia::http_scheme::https ? ":https" : ":http";
    co_return ruvia::response::text(std::string_view(result));
}

}  // namespace startup_test
