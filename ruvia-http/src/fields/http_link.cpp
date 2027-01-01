#include <algorithm>
#include <string_view>
#include <utility>

#include "fields/http_field_text.h"
#include "fields/http_field_validation.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_uri.h"
#include "uri/http_uri_syntax.h"

namespace ruvia::detail {
namespace {

// RFC 8288 §§3.1–3.3: targets and anchors allow relative references;
// an extension relation must carry its own scheme.
[[nodiscard]] bool valid_link_reference(std::string_view value, bool require_scheme) noexcept {
    const auto ref = parse_uri_reference(value, http_request_target_policy::strict_rfc3986);
    return ref && (!require_scheme || !ref->scheme_.empty()) && is_valid_uri_reference_for_scheme(*ref);
}

[[nodiscard]] bool valid_link_relation(std::string_view relation) noexcept {
    if (relation.find(':') != std::string_view::npos) {
        return valid_link_reference(relation, true);
    }
    return !relation.empty() && is_uri_lower_alpha(static_cast<unsigned char>(relation.front())) && std::ranges::all_of(relation.substr(1), [](char c) noexcept {
        return is_uri_lower_alpha(static_cast<unsigned char>(c)) || is_decimal_digit(c) || c == '.' || c == '-';
    });
}

[[nodiscard]] bool valid_link_relations(std::string_view value) noexcept {
    for (;;) {
        const auto relation = value.substr(0, value.find(' '));
        if (!valid_link_relation(relation)) {
            return false;
        }
        if (relation.size() == value.size()) {
            return true;
        }
        value.remove_prefix(relation.size());
        while (value.starts_with(' ')) {
            value.remove_prefix(1);
        }
    }
}

// RFC 6838 §4.2 restricted-name, not HTTP's more general token.
[[nodiscard]] bool valid_link_media_name(std::string_view name) noexcept {
    const auto alnum = [](char c) noexcept {
        return is_uri_alpha(static_cast<unsigned char>(c)) || is_decimal_digit(c);
    };
    return !name.empty() && name.size() <= 127 && alnum(name.front()) && std::ranges::all_of(name.substr(1), [alnum](char c) noexcept {
        return alnum(c) || std::string_view("!#$&-^_.+").find(c) != std::string_view::npos;
    });
}

// Cardinality belongs to one link-value, not the whole field. In particular,
// hreflang can repeat and title and title* can coexist (RFC 8288 §3.4.1).
struct link_parameters final {
    bool rel_{false};
    bool anchor_{false};
    bool media_{false};
    bool title_{false};
    bool extended_title_{false};
    bool type_{false};

    [[nodiscard]] bool accept(std::string_view name, std::string_view value) noexcept {
        if (http_ascii_equals_ignore_case(name, "rel")) {
            return !std::exchange(rel_, true) && visit_http_parameter_value(value, valid_link_relations);
        }
        if (http_ascii_equals_ignore_case(name, "rev")) {
            return visit_http_parameter_value(value, valid_link_relations);
        }
        if (http_ascii_equals_ignore_case(name, "anchor")) {
            // A link has one context (§3.2); don't make recipients choose an override.
            return !std::exchange(anchor_, true) && !value.empty() && visit_http_parameter_value(value, [](std::string_view anchor) noexcept {
                return valid_link_reference(anchor, false);
            });
        }
        if (http_ascii_equals_ignore_case(name, "hreflang")) {
            return visit_http_parameter_value(value, valid_language_tag);
        }
        if (http_ascii_equals_ignore_case(name, "media")) {
            return !value.empty() && !std::exchange(media_, true);
        }
        if (http_ascii_equals_ignore_case(name, "title")) {
            return !value.empty() && !std::exchange(title_, true);
        }
        if (http_ascii_equals_ignore_case(name, "title*")) {
            return !std::exchange(extended_title_, true) && visit_http_parameter_value(value, valid_extended_parameter);
        }
        if (http_ascii_equals_ignore_case(name, "type")) {
            return !std::exchange(type_, true) && visit_http_parameter_value(value, [](std::string_view type) noexcept {
                const auto slash = type.find('/');
                return slash != std::string_view::npos && valid_link_media_name(type.substr(0, slash)) && valid_link_media_name(type.substr(slash + 1));
            });
        }
        return true;  // Extensions can be bare flags and need not be unique.
    }
};

}  // namespace

bool valid_generated_link(std::string_view value) noexcept {
    // A comma or semicolon in <...> is URI data. Consume the target before
    // interpreting parameter and list delimiters (RFC 8288 §3).
    if (value.empty()) {
        return true;
    }
    for (;;) {
        if (!value.starts_with('<')) {
            return false;
        }
        const auto end = value.find('>');
        if (end == std::string_view::npos || !valid_link_reference(value.substr(1, end - 1), false)) {
            return false;
        }
        value = http_trim_ows(value.substr(end + 1));
        link_parameters parameters;
        while (value.starts_with(';')) {
            value = http_trim_ows(value.substr(1));
            const auto name = value.substr(0, http_token_prefix_size(value));
            if (name.empty()) {
                return false;
            }
            value.remove_prefix(name.size());
            std::string_view argument;
            if (value.starts_with('=')) {
                value.remove_prefix(1);
                argument = consume_http_parameter_value(value);
                if (argument.empty()) {
                    return false;
                }
            }
            if (!parameters.accept(name, argument)) {
                return false;
            }
            value = http_trim_ows(value);
        }
        if (value.empty()) {
            return parameters.rel_;
        }
        if (!parameters.rel_ || !value.starts_with(',')) {
            return false;
        }
        value = http_trim_ows(value.substr(1));
    }
}

}  // namespace ruvia::detail
