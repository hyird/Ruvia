#pragma once

#include <utility>

#include <tl/expected.hpp>

#include "ruvia/http_client_types.h"

namespace ruvia::http_client_test {

template <typename value_type>
void check_client(const tl::expected<value_type, http_client_failure>& result) {
    if (!result) {
        const auto& error = result.error();
        throw http_client_error(error.code(), error.message(), error.status(), error.connection_info(), error.request_written(), error.redirect_hops());
    }
}

template <typename value_type>
[[nodiscard]] value_type unwrap_client(tl::expected<value_type, http_client_failure>&& result) {
    check_client(result);
    return *std::move(result);
}

}  // namespace ruvia::http_client_test
