#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "fields/http_field_kind.h"
#include "fields/http_field_validation.h"
#include "http1/http1_upgrade.h"
#include "message/http_connection_fields.h"
#include "ruvia/http1_client_request.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_head_view.h"

// What a caller-supplied request header section must satisfy before the writer
// will encode it, and the facts the encoder then needs from it: its field
// section budget, which singleton fields it already carries, and the
// connection and upgrade options it expresses.

namespace ruvia::detail {

struct http1_client_request_field_facts final {
    explicit http1_client_request_field_facts(http_request_field_source source, std::string_view method = "GET") noexcept :
        fields_(request_field_framing::http1, http_field_list_role::sender, source, method) {}

    // The caller's fields, charged by the shared field-section rule.
    http_field_section_budget section_;
    request_field_state fields_;
    detail::http_connection_options connection_options_;
    http_upgrade_protocols upgrade_protocols_;
    std::string_view first_upgrade_value_{};
    std::size_t upgrade_value_bytes_{0};
    std::size_t upgrade_field_count_{0};
    std::uint32_t known_bits_{0};
    http1_upgrade_kinds offers_;
    bool has_te_{false};
    bool has_cookie_{false};
    bool has_cookie_value_{false};
    bool join_cookies_{false};
    // The caller declared trailer fields; the writer requires chunked content.
    bool has_trailer_{false};
};

[[nodiscard]] bool analyze_http1_client_request_field(http_header_view header, const http_field_classification& field, http1_client_request_field_facts& facts, http1_client_request_prepare_error& error) noexcept;

[[nodiscard]] bool finish_http1_client_request_fields(const http1_client_request_field_facts& facts, std::span<const http_header_view> headers, http1_client_request_prepare_error& error) noexcept;

}  // namespace ruvia::detail
