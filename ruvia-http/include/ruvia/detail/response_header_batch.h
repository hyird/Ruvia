#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_response.h"

namespace ruvia::detail {

struct http_response_header_batch_access final {
    [[nodiscard]] static bool prepare(http_response& response, const http_request& request, bool streaming);

    // The caller discards this unpublished response on failure. The first
    // line replaces inherited values; later lines append in input order.
    static void apply_fields(http_response& response, const http_header_range_view& fields, std::size_t additional_fields);

    // Consume a validated, one-use options head. The destination keeps its
    // status and body, and its fields remain intact if preparation fails.
    static void apply_owned(http_response& response, http_response_headers source);

    // The upstream message supplies its own framing. Keep the downstream
    // head intact until the caller can publish status and headers together.
    [[nodiscard]] static http_response_headers forwarded_fields(const http_response_headers& downstream, std::span<const http_header_view> fields);

    struct field_update final {
        const http_header_range_view& fields_;
        // Names to discard from the original even without a replacement.
        // Unlike field lines, these names must outlive the mutation.
        std::span<const std::string_view> discard_names_{};

        [[nodiscard]] bool discards(std::string_view name) const noexcept;
    };

    // The cache parser supplies normalized, eligible lines in wire order.
    // They may borrow the target until publication.
    static void freshen(editable_http_headers target, const field_update& update);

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
