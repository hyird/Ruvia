#include "controller.h"

#include "ruvia/context_response.h"
#include "ruvia/db_installer.h"
#include "ruvia/db_result.h"
#include "service.h"

namespace website {

void controller::routes(ruvia::routes& r) {
    r.post("/websites", &controller::create, ruvia::header_model<request_headers>{}, ruvia::json_body<create_input>{});
}

ruvia::task<ruvia::http_response> controller::create(ruvia::buffered_context& c, const request_headers& headers, const create_input& body) {
    [[maybe_unused]] const auto& request_id = headers.get<"request_id">();
    try {
        auto result = co_await service::create(ruvia::db(c), body);
        co_return ruvia::response::json(result, {.status_ = ruvia::http_status::created});
    } catch (const ruvia::db_error& error) {
        if (error.kind() != ruvia::db_error_kind::unique_violation) {
            throw;
        }
        co_return ruvia::response::error({.status_ = ruvia::http_status::conflict, .message_ = "网站名称已存在"});
    }
}

}  // namespace website
