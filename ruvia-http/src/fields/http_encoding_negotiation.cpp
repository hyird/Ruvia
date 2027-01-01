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
#include "ruvia/http_content_coding.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"

namespace ruvia {

namespace {

void merge_encoding_weight(int& quality, std::string_view suffix) noexcept {
    if (quality < 1000) {
        quality = (std::max)(quality, detail::http_weight_parameter(suffix));
    }
}

using detail::canonical_coding;

struct coding_preference final {
    std::string_view token_;
    int explicit_quality_{-1};
};

enum class coding_goal { best_offer,
    accept_stack };

// Keep one wildcard for the whole set. A later explicit weight, even zero,
// takes precedence over it regardless of field order or spelling.
[[nodiscard]] int request_encoding_weights(const http_request& request, std::span<coding_preference>& preferences, coding_goal goal) noexcept {
    int wildcard = -1;
    bool quoted = false;
    (void)detail::http_request_access::visit_known_headers(request, detail::http_field_kind::accept_encoding, [&](std::string_view value) noexcept {
        return detail::visit_accept_tokens(value, quoted, [&](std::string_view token, std::string_view suffix) noexcept {
            if (token == "*") {
                merge_encoding_weight(wildcard, suffix);
                return true;
            }
            token = canonical_coding(token);
            int weight = -1;
            for (std::size_t i = 0; i < preferences.size(); ++i) {
                auto& preference = preferences[i];
                if (!http_ascii_equals_ignore_case(preference.token_, token)) {
                    continue;
                }
                // Aliases and repeated offers share this member's weight.
                if (weight < 0) {
                    weight = detail::http_weight_parameter(suffix);
                }
                preference.explicit_quality_ = (std::max)(preference.explicit_quality_, weight);
                if (goal == coding_goal::accept_stack) {
                    // Unique stack tokens have no tie order. Retire confirmed
                    // matches; a later line can still override an explicit zero.
                    if (preference.explicit_quality_ > 0) {
                        preference = preferences.back();
                        preferences = preferences.first(preferences.size() - 1);
                    }
                    return !preferences.empty();
                }
                if (preference.explicit_quality_ == 1000) {
                    // Only earlier offers can win a tie with this explicit maximum.
                    preferences = preferences.first(i);
                    return !preferences.empty();
                }
            }
            return true;
        });
    });
    return wildcard;
}

}  // namespace

std::optional<std::string_view> negotiate_request_encoding(const http_request& request, std::span<const std::string_view> offers) noexcept {
    if (!offers.empty() && !detail::http_request_access::has_known_header(request, detail::http_field_kind::accept_encoding)) {
        return offers.front();
    }
    detail::offer_selection selection;
    while (!offers.empty() && selection.quality_ < 1000) {
        std::array<coding_preference, detail::offer_batch_size> preferences;
        const auto count = (std::min)(preferences.size(), offers.size());
        for (std::size_t i = 0; i < count; ++i) {
            preferences[i].token_ = canonical_coding(offers[i]);
        }
        auto pending = std::span(preferences).first(count);
        const auto wildcard = request_encoding_weights(request, pending, coding_goal::best_offer);
        for (std::size_t i = 0; i < count && selection.quality_ < 1000; ++i) {
            const http_accepted_encoding_quality quality{preferences[i].explicit_quality_, wildcard};
            selection.consider(offers[i], quality.quality(http_ascii_equals_ignore_case(preferences[i].token_, "identity")));
        }
        offers = offers.subspan(count);
    }
    return selection.best_;
}

void http_accepted_encoding_quality::update(std::string_view accept_encoding, std::string_view coding) noexcept {
    coding = canonical_coding(coding);
    detail::visit_accept_tokens(accept_encoding, quoted_, [coding, this](std::string_view token, std::string_view suffix) noexcept {
        if (http_ascii_equals_ignore_case(canonical_coding(token), coding)) {
            merge_encoding_weight(explicit_quality_, suffix);
        } else if (token == "*") {
            merge_encoding_weight(wildcard_quality_, suffix);
        }
        return true;
    });
}

bool http_accepts_encoding(std::string_view accept_encoding, std::string_view coding) noexcept {
    http_accepted_encoding_quality quality;
    quality.update(accept_encoding, coding);
    return quality.accepts(http_ascii_equals_ignore_case(coding, "identity"));
}

void http_response_coding_qualities::update(std::string_view accept_encoding) noexcept {
    if (!field_present_) {
        field_present_ = true;
        const bool zstd = accept_encoding == "gzip, deflate, br, zstd";
        const bool br = zstd || accept_encoding == "gzip, deflate, br" || accept_encoding == "br, gzip, deflate";
        const bool deflate = br || accept_encoding == "gzip, deflate";
        if (deflate || accept_encoding == "gzip") {
            has_non_empty_item_ = true;
            gzip_.explicit_quality_ = 1000;
            deflate_.explicit_quality_ = deflate ? 1000 : -1;
            brotli_.explicit_quality_ = br ? 1000 : -1;
            zstd_.explicit_quality_ = zstd ? 1000 : -1;
            return;
        }
    }
    detail::visit_accept_tokens(accept_encoding, quoted_, [this](std::string_view token, std::string_view suffix) noexcept {
        has_non_empty_item_ = true;
        if (const auto coding = parse_http_content_coding_token(token)) {
            merge_encoding_weight((this->*quality_member(*coding)).explicit_quality_, suffix);
        } else if (token == "*") {
            const int weight = detail::http_weight_parameter(suffix);
            for (auto* coding_quality : {&gzip_, &deflate_, &brotli_, &zstd_, &identity_}) {
                coding_quality->wildcard_quality_ = (std::max)(coding_quality->wildcard_quality_, weight);
            }
        }
        return true;
    });
}

bool http_accepts_encoding(const http_request& request, std::string_view coding) noexcept {
    http_accepted_encoding_quality quality;
    bool present = false;
    (void)detail::http_request_access::visit_known_headers(request, detail::http_field_kind::accept_encoding, [&](std::string_view value) noexcept {
        present = true;
        quality.update(value, coding);
        // A positive explicit weight survives later lines (maximum wins).
        // Wildcards and the implicit identity default can still be overridden.
        return quality.explicit_quality_ <= 0;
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
    if (auto pending = extensions.mutable_view(); !pending.empty()) {
        const int wildcard = request_encoding_weights(*request, pending, coding_goal::accept_stack);
        if (!pending.empty() && (wildcard <= 0 || std::ranges::find(pending, 0, &coding_preference::explicit_quality_) != pending.end())) {
            return http_response_content_coding_status::not_acceptable;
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
