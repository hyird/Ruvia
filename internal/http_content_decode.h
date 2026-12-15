#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <string_view>

#include "ruvia/http_content_codec.h"

namespace ruvia::detail {

// One fixed window per adjacent pair of active codings. The Web caller
// charges these windows and appends the final chunks to its accounted string.
inline constexpr std::size_t decode_edge_bytes = 4096;

// Both spans are nonempty; codings are validated, in application order and
// omit identity. The caller owns context for the duration of this call. Each
// append runs synchronously and must consume its borrowed chunk before return.
struct decoded_content_sink final {
    void* context_;
    void (*append_)(void*, std::string_view);
};

[[nodiscard]] std::optional<http_content_decode_error> decode_content_layers(std::span<const http_content_coding> codings, std::string_view input, http_content_decode_options options, decoded_content_sink sink);

}  // namespace ruvia::detail
