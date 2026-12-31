#pragma once

#include <string>
#include <system_error>
#include <utility>

#include <tl/expected.hpp>

#include "ruvia/http_client_types.h"

namespace ruvia::http_client_test {

template <typename value_type>
void check_client(const tl::expected<value_type, http_client_failure>& result) {
    if (!result) {
        const auto& error = result.error();
        throw std::system_error(error.code(), std::string(error.message()));
    }
}

template <typename value_type>
[[nodiscard]] value_type unwrap_client(tl::expected<value_type, http_client_failure>&& result) {
    check_client(result);
    return *std::move(result);
}

template <typename value_type>
void check_client(const tl::expected<value_type, std::error_code>& result) {
    if (!result) {
        throw std::system_error(result.error(), "client I/O operation failed");
    }
}

template <typename value_type>
[[nodiscard]] value_type unwrap_client(tl::expected<value_type, std::error_code>&& result) {
    check_client(result);
    return *std::move(result);
}

}  // namespace ruvia::http_client_test
