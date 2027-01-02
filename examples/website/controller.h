#pragma once

#include "model.h"
#include "ruvia/model_binding.h"
#include "ruvia/routes.h"

namespace website {

class controller final {
public:
    static void routes(ruvia::routes& r);

private:
    ruvia::task<ruvia::http_response> create(ruvia::buffered_context& c, const request_headers& headers, const create_input& body);
};

}  // namespace website
