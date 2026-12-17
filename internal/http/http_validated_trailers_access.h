#pragma once

#include "ruvia/http_field_section_budget.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request.h"

namespace ruvia::detail {

struct http_validated_trailers_access final {
    static http_request_trailer_status adopt_validated(http_request_trailers& target, http_header_block&& fields, const http_field_section_budget& budget);
};

}  // namespace ruvia::detail
