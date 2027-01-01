#pragma once

#include <cstddef>
#include <initializer_list>
#include <string_view>
#include <vector>

#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/lifetimebound.h"

namespace ruvia {

// Owns ordered request fields. A line's provenance does not change the
// outbound request's validation policy (http_client_request_options).
class request_headers final {
public:
    request_headers() = default;
    request_headers(std::initializer_list<http_header_view> fields);

    // A borrowed source can be passed directly to a builder's headers().
    template <http_header_field_source source_type>
    request_headers(const source_type& fields) {
        append(fields);
    }

    void set(std::string_view name, std::string_view value);
    void append(std::string_view name, std::string_view value);
    void append(http_header_view field);
    void append(const http_header_range_view& fields);

    [[nodiscard]] std::size_t size() const noexcept {
        return fields_.size();
    }
    [[nodiscard]] auto begin() const& noexcept RUVIA_LIFETIMEBOUND {
        return fields_.begin();
    }
    [[nodiscard]] auto end() const& noexcept RUVIA_LIFETIMEBOUND {
        return fields_.end();
    }
    void begin() const&& = delete;
    void end() const&& = delete;

private:
    friend class http_client_request;
    std::vector<http_header> fields_;
};

}  // namespace ruvia
