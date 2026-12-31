#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <string_view>

#include "fields/http_field_kind.h"
#include "fields/http_field_text.h"
#include "fields/http_negotiation_common.h"
#include "message/http_message_access.h"
#include "message/http_message_framing_fields.h"
#include "ruvia/detail/request_negotiation.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"

namespace ruvia {

namespace {

// Keep the shared quote-aware list walk, but let each consumer decide
// whether the member's weight is relevant before parsing it.
template <typename visitor_type>
void visit_accept_encoding_members(std::string_view accept_encoding, visitor_type&& visitor) noexcept {
    detail::http_visit_comma_separated_quoted(accept_encoding, [&visitor](std::string_view item) noexcept {
        const auto [token, suffix] = detail::split_http_field_parameters(item);
        visitor(token, suffix);
        return true;
    });
}

void merge_encoding_weight(int& quality, std::string_view suffix) noexcept {
    quality = (std::max)(quality, detail::http_weight_parameter(suffix));
}

[[nodiscard]] std::string_view canonical_coding(std::string_view token) noexcept {
    if (is_http_gzip_coding_token(token)) {
        return "gzip";
    }
    return detail::is_http_compress_coding_token(token) ? std::string_view("compress") : token;
}

struct coding_preference final {
    std::string_view token_;
    int explicit_quality_{-1};
};

// Keep one wildcard for the whole set. A later explicit weight, even zero,
// takes precedence over it regardless of field order or spelling.
[[nodiscard]] int request_encoding_weights(const http_request& request, std::span<coding_preference> preferences) noexcept {
    int wildcard = -1;
    (void)detail::http_request_access::visit_known_headers(request, detail::http_field_kind::accept_encoding, [&](std::string_view value) noexcept {
        visit_accept_encoding_members(value, [&](std::string_view token, std::string_view suffix) noexcept {
            if (token == "*") {
                merge_encoding_weight(wildcard, suffix);
                return;
            }
            token = canonical_coding(token);
            for (auto& preference : preferences) {
                if (http_ascii_equals_ignore_case(preference.token_, token)) {
                    merge_encoding_weight(preference.explicit_quality_, suffix);
                }
            }
        });
        return true;
    });
    return wildcard;
}

}  // namespace

std::optional<std::string_view> detail::negotiate_request_encoding(const http_request& request, std::span<const std::string_view> offers) noexcept {
    if (!http_request_access::has_known_header(request, http_field_kind::accept_encoding)) {
        return offers.front();
    }
    offer_selection selection;
    while (!offers.empty() && selection.quality_ < 1000) {
        std::array<coding_preference, offer_batch_size> preferences;
        const auto batch = std::span(preferences).first((std::min)(preferences.size(), offers.size()));
        for (std::size_t i = 0; i < batch.size(); ++i) {
            batch[i].token_ = canonical_coding(offers[i]);
        }
        const auto wildcard = request_encoding_weights(request, batch);
        for (std::size_t i = 0; i < batch.size(); ++i) {
            const http_accepted_encoding_quality quality{batch[i].explicit_quality_, wildcard};
            selection.consider(offers[i], quality.quality(http_ascii_equals_ignore_case(batch[i].token_, "identity")));
        }
        offers = offers.subspan(batch.size());
    }
    return selection.best_;
}

void http_accepted_encoding_quality::update(std::string_view accept_encoding, std::string_view coding) noexcept {
    coding = canonical_coding(coding);
    visit_accept_encoding_members(accept_encoding, [coding, this](std::string_view token, std::string_view suffix) noexcept {
        if (http_ascii_equals_ignore_case(canonical_coding(token), coding)) {
            merge_encoding_weight(explicit_quality_, suffix);
        } else if (token == "*") {
            merge_encoding_weight(wildcard_quality_, suffix);
        }
    });
}

bool http_accepts_encoding(std::string_view accept_encoding, std::string_view coding) noexcept {
    if (accept_encoding.empty()) {
        return http_ascii_equals_ignore_case(coding, "identity");
    }
    http_accepted_encoding_quality quality;
    quality.update(accept_encoding, coding);
    return quality.accepts(http_ascii_equals_ignore_case(coding, "identity"));
}

void http_response_coding_qualities::update(std::string_view accept_encoding) noexcept {
    if (!field_present_) {
        field_present_ = true;
        if (accept_encoding == "gzip, deflate, br, zstd") {
            has_non_empty_item_ = true;
            gzip_.explicit_quality_ = 1000;
            deflate_.explicit_quality_ = 1000;
            brotli_.explicit_quality_ = 1000;
            zstd_.explicit_quality_ = 1000;
            return;
        }
        if (accept_encoding == "gzip, deflate, br" || accept_encoding == "br, gzip, deflate") {
            has_non_empty_item_ = true;
            gzip_.explicit_quality_ = 1000;
            deflate_.explicit_quality_ = 1000;
            brotli_.explicit_quality_ = 1000;
            return;
        }
        if (accept_encoding == "gzip, deflate") {
            has_non_empty_item_ = true;
            gzip_.explicit_quality_ = 1000;
            deflate_.explicit_quality_ = 1000;
            return;
        }
        if (accept_encoding == "gzip") {
            has_non_empty_item_ = true;
            gzip_.explicit_quality_ = 1000;
            return;
        }
        if (accept_encoding == "*") {
            has_non_empty_item_ = true;
            for (auto* coding_quality : {&gzip_, &deflate_, &brotli_, &zstd_, &identity_}) {
                coding_quality->wildcard_quality_ = 1000;
            }
            return;
        }
    }
    visit_accept_encoding_members(accept_encoding, [this](std::string_view token, std::string_view suffix) noexcept {
        has_non_empty_item_ = true;
        if (const auto coding = parse_http_content_coding_token(token)) {
            merge_encoding_weight((this->*quality_member(*coding)).explicit_quality_, suffix);
        } else if (token == "*") {
            const int weight = detail::http_weight_parameter(suffix);
            for (auto* coding_quality : {&gzip_, &deflate_, &brotli_, &zstd_, &identity_}) {
                coding_quality->wildcard_quality_ = (std::max)(coding_quality->wildcard_quality_, weight);
            }
        }
    });
}

bool http_accepts_encoding(const http_request& request, std::string_view coding) noexcept {
    http_accepted_encoding_quality quality;
    bool present = false;
    (void)detail::http_request_access::visit_known_headers(request, detail::http_field_kind::accept_encoding, [&](std::string_view value) noexcept {
        present = true;
        quality.update(value, coding);
        return true;
    });
    return !present || quality.accepts(http_ascii_equals_ignore_case(coding, "identity"));
}

bool http_response_coding_selection::accepts(std::string_view coding, const http_request& request) const noexcept {
    if (const auto known = parse_http_content_coding_token(coding)) {
        return accepts(*known);
    }
    return http_accepts_encoding(request, coding);
}

http_response_content_coding_status evaluate_http_response_content_coding(const http_response_coding_selection& selection, const http_response& response, const http_request* request) {
    if (!detail::response_has_known_header(response, detail::response_header_content_encoding)) {
        return http_response_content_coding_status::absent;
    }
    const bool evaluate_extensions = request != nullptr && detail::http_request_access::has_known_header(*request, detail::http_field_kind::accept_encoding);
    detail::http_header_descriptor_storage<coding_preference, 8> extensions;
    bool accepted = true;
    bool has_coding = false;
    const auto remember_extension = [&](std::string_view token) {
        token = canonical_coding(token);
        for (const auto& extension : extensions.view()) {
            if (http_ascii_equals_ignore_case(extension.token_, token)) {
                return;
            }
        }
        extensions.append({token});
    };
    for (const auto& header : response.headers()) {
        if (detail::http_response_header_access::known_bit(header) != detail::response_header_content_encoding) {
            continue;
        }
        const auto status = detail::visit_http_content_coding_field(header.value(), http_field_list_role::recipient, [&](std::string_view token, std::optional<http_content_coding> coding) {
            // RFC 9110 §12.5.3: identity describes an uncoded representation,
            // not an extra transformation in a stack of actual codings.
            if (coding == http_content_coding::identity) {
                return true;
            }
            has_coding = true;
            if (coding.has_value()) {
                accepted = accepted && selection.accepts(*coding);
            } else if (accepted && evaluate_extensions) {
                remember_extension(token);
            }
            return true;
        });
        // Grammar errors take precedence over the negotiated refusal.
        if (status != http_field_list_parse_status::ok) {
            return http_response_content_coding_status::invalid;
        }
    }
    if (!accepted || (!has_coding && !selection.identity_accepted())) {
        return http_response_content_coding_status::not_acceptable;
    }
    if (const auto values = extensions.mutable_view(); !values.empty()) {
        const int wildcard_quality = request_encoding_weights(*request, values);
        for (const auto& extension : values) {
            const http_accepted_encoding_quality quality{.explicit_quality_ = extension.explicit_quality_, .wildcard_quality_ = wildcard_quality};
            if (!quality.accepts()) {
                return http_response_content_coding_status::not_acceptable;
            }
        }
    }
    return http_response_content_coding_status::accepted;
}

http_response_coding_selection http_response_coding_selection_for(const http_request& request) noexcept {
    http_response_coding_qualities qualities;
    // Every field line contributes: RFC 9110 section 5.3 combines repeated list fields.
    (void)detail::http_request_access::visit_known_headers(request, detail::http_field_kind::accept_encoding, [&qualities](std::string_view value) noexcept {
        qualities.update(value);
        return true;
    });
    return http_response_coding_selection::from_qualities(qualities);
}

}  // namespace ruvia
