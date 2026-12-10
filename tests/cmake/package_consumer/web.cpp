#include "ruvia/context.h"
#include "ruvia/http_response.h"
#include "ruvia/http_status.h"
#include "ruvia/task.h"
#include "ruvia/test_app.h"

namespace {

ruvia::task<ruvia::http_response> not_found(ruvia::context& context) {
    co_return context.body("installed fallback", {.status_ = ruvia::http_status::not_found});
}

}  // namespace

int main() {
    ruvia::test_app app;
    app.on_not_found(&not_found);
    const auto response = app.dispatch(ruvia::test_request::get("/missing"));
    return response.status() == ruvia::http_status::not_found && response.body() == "installed fallback" ? 0 : 1;
}
