#pragma once

#include <utility>

#include <tl/expected.hpp>

#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"

namespace ruvia::test {

[[nodiscard]] inline http_request unwrap_request(tl::expected<http_request, http_parse_error>&& result) {
    if (!result) {
        throw make_http_protocol_error(result.error());
    }
    return *std::move(result);
}

}  // namespace ruvia::test
