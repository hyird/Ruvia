#pragma once

#include "fields/http_field_kind.h"
#include "ruvia/http_capsule.h"
#include "ruvia/http_header_views.h"

namespace ruvia::detail {

[[nodiscard]] inline bool indicates_capsules(const http_header_range_view& headers) noexcept {
    // RFC 9297 §3.4: a repeated field is not a Boolean Item.
    const auto field = find_unique_http_header(headers, "capsule-protocol");
    return field.status_ == unique_lookup_status::found && parse_http_capsule_protocol(field.value_) == true;
}

[[nodiscard]] inline bool has_capsule_content_fields(const http_header_range_view& headers) noexcept {
    // RFC 9297 §3.2 forbids even a zero Content-Length on either head.
    for (const auto field : headers) {
        const auto kind = classify_http_field_name(field.name()).kind_;
        if (kind == http_field_kind::content_length || kind == http_field_kind::content_type || kind == http_field_kind::transfer_encoding) {
            return true;
        }
    }
    return false;
}

}  // namespace ruvia::detail
