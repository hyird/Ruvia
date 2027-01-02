#pragma once

#include <string>

#include "ruvia/model_schema.h"

namespace website {

RUVIA_MODEL(request_headers, RUVIA_REQUIRED_FIELD_NAME("X-Request-ID", request_id, std::string));
RUVIA_MODEL(create_input, ruvia::validated,
    RUVIA_REQUIRED_FIELD(name, std::string),
    RUVIA_REQUIRED_FIELD(port, int),
    RUVIA_OPTIONAL_FIELD(description, std::string));

void validate(const create_input&, ruvia::validator&);

RUVIA_MODEL(create_output,
    RUVIA_REQUIRED_FIELD(name, std::string),
    RUVIA_REQUIRED_FIELD(port, int));

}  // namespace website
