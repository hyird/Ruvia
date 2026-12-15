#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "ruvia/http_response.h"

namespace ruvia::detail {

struct http_response_header_batch_access final {
    // The caller owns an unpublished candidate and discards it on failure. Input
    // names and values are independent of that candidate and borrowed only here.
    // The first line replaces existing values; subsequent lines append in order.
    static void apply_fields(http_response_headers& candidate, std::span<const http_header_view> fields, std::size_t additional_fields = 0);
    static void apply_fields(http_response& candidate, std::span<const http_header_view> fields, std::size_t additional_fields) {
        apply_fields(candidate.headers_, fields, additional_fields);
    }

    // Distinct, already validated fields produced by the protocol layer.
    // Unlike apply_fields, this commits atomically to a live response.
    struct known_field final {
        http_header_view line_;
        std::uint32_t bit_;
    };
    static void set_known(http_response& response, std::span<const known_field> fields);

    static void set_content_type(http_response& response, http_content_type content_type);
    static void set_plain_text(http_response& response);
};

}  // namespace ruvia::detail
