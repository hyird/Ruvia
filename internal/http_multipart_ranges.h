#pragma once

#include <string_view>

namespace ruvia {
class http_byte_range_set;
class http_response;

namespace detail {

// Synchronous input. The part media type may borrow the response header
// that the outer multipart type replaces.
struct http_multipart_ranges final {
    const http_byte_range_set& ranges_;
    std::string_view media_type_;
    std::string_view boundary_;
};

void set_buffered_multipart_ranges(http_response& response, std::string_view representation, const http_multipart_ranges& input);

}  // namespace detail
}  // namespace ruvia
