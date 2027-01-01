#include "ruvia/http_content_coding.h"

#include <array>
#include <optional>
#include <span>
#include <string_view>

#include "fields/http_field_kind.h"
#include "message/http_message_access.h"
#include "message/http_message_framing_fields.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header_views.h"

namespace ruvia {

std::string_view http_content_coding_token(http_content_coding coding) noexcept {
    switch (coding) {
        case http_content_coding::brotli:
            return "br";
        case http_content_coding::zstd:
            return "zstd";
        case http_content_coding::gzip:
            return "gzip";
        case http_content_coding::deflate:
            return "deflate";
        case http_content_coding::identity:
            return "identity";
    }
    return {};
}

std::optional<http_content_coding> parse_http_content_coding_token(std::string_view token) noexcept {
    switch (token.size()) {
        case 2:
            if (http_ascii_equals_ignore_case(token, "br")) {
                return http_content_coding::brotli;
            }
            break;
        case 4:
            if (http_ascii_equals_ignore_case(token, "gzip")) {
                return http_content_coding::gzip;
            }
            if (http_ascii_equals_ignore_case(token, "zstd")) {
                return http_content_coding::zstd;
            }
            break;
        case 6:
            if (http_ascii_equals_ignore_case(token, "x-gzip")) {
                return http_content_coding::gzip;
            }
            break;
        case 7:
            if (http_ascii_equals_ignore_case(token, "deflate")) {
                return http_content_coding::deflate;
            }
            break;
        case 8:
            if (http_ascii_equals_ignore_case(token, "identity")) {
                return http_content_coding::identity;
            }
            break;
        default:
            break;
    }
    return std::nullopt;
}

}  // namespace ruvia

namespace ruvia::detail {

void http_content_coding_field_parser::update(std::string_view value) noexcept {
    if (invalid_) {
        return;
    }
    // Content-Encoding members are tokens (RFC 9110 section 8.4.1).
    invalid_ = visit_http_content_coding_field(value, http_field_list_role::recipient, [this](std::string_view, std::optional<http_content_coding> coding) noexcept {
        if (coding.has_value() && *coding == http_content_coding::identity) {
            return true;
        }
        if (members_ == max_content_codings) {
            // Keep scanning: later malformed members still invalidate the field.
            depth_exceeded_ = true;
        } else {
            // Unknown members count toward the depth cap too.
            ++members_;
            if (coding.has_value()) {
                codings_.push_back(*coding);
            }
        }
        if (!coding.has_value()) {
            unknown_coding_ = true;
        }
        return true;
    }) != http_field_list_parse_status::ok;
}

http_content_coding_field_result http_content_coding_field_parser::finish() const noexcept {
    if (invalid_) {
        return http_content_coding_field_result_access::invalid();
    }
    if (depth_exceeded_) {
        return http_content_coding_field_result_access::unsupported(true);
    }
    if (unknown_coding_) {
        return http_content_coding_field_result_access::unsupported(false);
    }
    return http_content_coding_field_result_access::coding(codings_);
}

bool is_valid_http_content_encoding_field_value(std::string_view value, http_field_list_role role) noexcept {
    // RFC 9110 §8.4 uses #content-coding, not 1#content-coding.
    return value.empty() || http_visit_token_list(value, role, [role](std::string_view token) noexcept {
        // RFC 9110 §8.4 reserves identity for Accept-Encoding. Preserve it only on receipt.
        return role == http_field_list_role::recipient || !http_ascii_equals_ignore_case(token, "identity");
    }) == http_field_list_parse_status::ok;
}

}  // namespace ruvia::detail

namespace ruvia {

http_content_coding_field_result parse_http_content_coding(std::string_view value) noexcept {
    detail::http_content_coding_field_parser parser;
    parser.update(value);
    return parser.finish();
}

http_content_coding_field_result parse_http_content_coding_headers(const http_header_range_view& headers) noexcept {
    detail::http_content_coding_field_parser parser;
    for (const auto header : headers) {
        if (http_ascii_equals_ignore_case(header.name(), "Content-Encoding")) {
            parser.update(header.value());
        }
    }
    return parser.finish();
}

http_content_coding_field_result parse_http_request_content_coding(const http_request& request) noexcept {
    detail::http_content_coding_field_parser parser;
    (void)detail::http_request_access::visit_known_headers(request, detail::http_field_kind::content_encoding, [&parser](std::string_view value) noexcept {
        parser.update(value);
        return true;
    });
    return parser.finish();
}

bool is_http_media_type_compressible(std::string_view content_type_value) noexcept {
    const auto media_type = http_media_type_only(content_type_value);
    if (media_type.empty()) {
        return false;
    }
    if (http_ascii_ends_with_ignore_case(media_type, "zip")) {
        return false;
    }
    if (http_ascii_starts_with_ignore_case(media_type, "text/") || http_ascii_ends_with_ignore_case(media_type, "+json") || http_ascii_ends_with_ignore_case(media_type, "+xml")) {
        return true;
    }
    static constexpr std::array<std::string_view, 14> compressible_types{
        "application/json",
        "application/javascript",
        "application/x-javascript",
        "application/ecmascript",
        "application/wasm",
        "application/xml",
        "application/x-ndjson",
        "application/vnd.ms-fontobject",
        "font/ttf",
        "font/otf",
        "application/x-font-ttf",
        "application/x-font-otf",
        "image/x-icon",
        "image/vnd.microsoft.icon",
    };
    for (const auto type : compressible_types) {
        if (http_ascii_equals_ignore_case(media_type, type)) {
            return true;
        }
    }
    return false;
}

}  // namespace ruvia
