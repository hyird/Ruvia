#include "ruvia/http_representation.h"

#include <ctime>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>

#include "fields/http_field_kind.h"
#include "fields/http_field_validation.h"
#include "message/http_message_access.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/detail/parsed_http_date.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_request.h"

namespace ruvia {

http_conditional_headers get_http_conditional_headers(const http_header_range_view& headers) noexcept {
    http_unique_field_lookup if_unmodified_since;
    http_unique_field_lookup if_modified_since;
    http_unique_field_lookup range;
    http_unique_field_lookup if_range;
    for (const auto field : headers) {
        switch (detail::classify_http_field_name(field.name()).kind_) {
            case detail::http_field_kind::if_unmodified_since:
                if_unmodified_since.add_occurrence(field.value());
                break;
            case detail::http_field_kind::if_modified_since:
                if_modified_since.add_occurrence(field.value());
                break;
            case detail::http_field_kind::range:
                range.add_occurrence(field.value());
                break;
            case detail::http_field_kind::if_range:
                if_range.add_occurrence(field.value());
                break;
            default:
                break;
        }
    }
    return http_conditional_headers{
        if_unmodified_since.status_ == unique_lookup_status::found ? if_unmodified_since.value_ : std::string_view{},
        if_modified_since.status_ == unique_lookup_status::found ? if_modified_since.value_ : std::string_view{},
        range.status_ == unique_lookup_status::found ? range.value_ : std::string_view{},
        if_range.status_ == unique_lookup_status::found ? if_range.value_ : std::string_view{},
        if_range.status_ != unique_lookup_status::absent,
    };
}

void http_etag_field_condition::update(std::string_view value, std::string_view expected, bool strong) noexcept {
    const bool already_present = present_;
    present_ = true;
    const auto trimmed = http_trim_ows(value);
    if (trimmed == "*") {
        wildcard_ = true;
        if (already_present) {
            valid_ = false;
        }
        return;
    }
    if (wildcard_) {
        valid_ = false;
    }
    const auto result_value = detail::http_parse_etag_list(trimmed, http_field_list_role::recipient, expected, strong);
    valid_ = valid_ && result_value.valid_;
    matched_ = matched_ || result_value.matched_;
}

http_etag_preconditions get_http_etag_preconditions(const http_header_range_view& headers, std::string_view etag) noexcept {
    http_etag_preconditions result;
    // Both conditions are RFC list fields. Multiple field lines are equivalent
    // to comma-joining their values (RFC 9110 §5.3). Fold them line by line and
    // retain whole-list validity without allocating a joined string.
    for (const auto field : headers) {
        switch (detail::classify_http_field_name(field.name()).kind_) {
            case detail::http_field_kind::if_match:
                result.if_match_.update(field.value(), etag, true);
                break;
            case detail::http_field_kind::if_none_match:
                result.if_none_match_.update(field.value(), etag, false);
                break;
            default:
                break;
        }
    }
    return result;
}

namespace {

std::optional<bool> modified_at_or_before(std::string_view header_value, detail::parsed_http_date modified, std::optional<std::time_t> rfc850_reference) noexcept {
    const auto date = detail::parse_http_date_fields(header_value, rfc850_reference);
    if (!date) {
        return std::nullopt;
    }
    return modified <= *date;
}

bool if_range_allows(std::string_view header_value, std::string_view etag, std::optional<detail::parsed_http_date> strong_modified, std::optional<std::time_t> rfc850_reference) noexcept {
    if (header_value.empty()) {
        return false;
    }
    const auto value = http_trim_ows(header_value);
    if (!value.empty() && (value.front() == '"' || detail::http_is_weak_etag(value))) {
        return http_strong_etag_equals(value, etag);
    }
    return strong_modified && detail::parse_http_date_fields(value, rfc850_reference) == strong_modified;
}

}  // namespace

bool http_date_not_modified(std::string_view header_value, std::time_t modified_seconds, std::optional<std::time_t> rfc850_reference) noexcept {
    return modified_at_or_before(header_value, {modified_seconds}, rfc850_reference).value_or(false);
}

bool http_date_unmodified(std::string_view header_value, std::time_t modified_seconds, std::optional<std::time_t> rfc850_reference) noexcept {
    return modified_at_or_before(header_value, {modified_seconds}, rfc850_reference).value_or(true);
}

bool http_if_range_allows(std::string_view header_value, std::string_view etag, std::optional<std::time_t> modified_seconds, bool date_validator_strong, std::optional<std::time_t> rfc850_reference) noexcept {
    std::optional<detail::parsed_http_date> strong_modified;
    if (date_validator_strong && modified_seconds) {
        strong_modified = detail::parsed_http_date{*modified_seconds};
    }
    return if_range_allows(header_value, etag, strong_modified, rfc850_reference);
}

bool is_valid_http_entity_tag(std::string_view value) noexcept {
    const auto length = detail::http_scan_etag_prefix(value);
    return length != 0 && length == value.size();
}

bool is_weak_http_entity_tag(std::string_view value) noexcept {
    return detail::http_is_weak_etag(value) && is_valid_http_entity_tag(value);
}

bool is_strong_http_entity_tag(std::string_view value) noexcept {
    return !detail::http_is_weak_etag(value) && is_valid_http_entity_tag(value);
}

bool http_strong_etag_equals(std::string_view left, std::string_view right) noexcept {
    return detail::http_strong_etag_equals(left, right) && is_valid_http_entity_tag(left);
}

bool http_weak_etag_equals(std::string_view left, std::string_view right) noexcept {
    // Equal opaque tags share validity; the optional prefix was stripped exactly once.
    return detail::http_weak_etag_equals(left, right) && is_valid_http_entity_tag(left);
}

std::string weaken_http_etag(std::string_view etag) {
    etag = http_trim_ows(etag);
    if (is_strong_http_entity_tag(etag)) {
        std::string weakened;
        weakened.reserve(2U + etag.size());
        weakened.append("W/");
        weakened.append(etag);
        return weakened;
    }
    return std::string(etag);
}

const http_representation_response_plan::full_type* http_representation_response_plan::full() const& noexcept {
    return std::get_if<full_type>(&value_);
}

const http_representation_response_plan::not_modified_type* http_representation_response_plan::not_modified() const& noexcept {
    return std::get_if<not_modified_type>(&value_);
}

const http_representation_response_plan::precondition_failed_type* http_representation_response_plan::precondition_failed() const& noexcept {
    return std::get_if<precondition_failed_type>(&value_);
}

const http_representation_response_plan::range_unsatisfiable_type* http_representation_response_plan::range_unsatisfiable() const& noexcept {
    return std::get_if<range_unsatisfiable_type>(&value_);
}

const http_representation_response_plan::partial_type* http_representation_response_plan::partial() const& noexcept {
    return std::get_if<partial_type>(&value_);
}

const http_representation_response_plan::multipart_type* http_representation_response_plan::multipart_ranges() const& noexcept {
    return std::get_if<multipart_type>(&value_);
}

http_status_code http_representation_response_plan::status() const noexcept {
    if (const auto* outcome = full()) {
        return outcome->status_;
    }
    if (not_modified() != nullptr) {
        return http_status::not_modified;
    }
    if (precondition_failed() != nullptr) {
        return http_status::precondition_failed;
    }
    if (range_unsatisfiable() != nullptr) {
        return http_status::range_not_satisfiable;
    }
    return http_status::partial_content;
}

http_representation_response_plan plan_http_representation_response(const http_request& request, http_selected_representation_metadata representation, http_representation_response_options options) {
    switch (options.range_policy_) {
        case http_range_request_policy::ignore:
        case http_range_request_policy::honor_byte_ranges:
            break;
        default:
            throw std::invalid_argument("unknown HTTP range request policy");
    }

    const auto make_full = [&]() noexcept {
        return http_representation_response_plan(http_representation_response_plan::full_type{options.normal_status_});
    };
    auto method = plan_http_conditional_method(request.known_method());
    if (request.known_method() == http_known_method::unknown) {
        if (request.method() == "QUERY") {
            // RFC 10008 §§2.6, 2.8 and Appendix A.5: validate and slice the query result.
            method = plan_http_conditional_method(http_known_method::get);
        } else {
            method.evaluates_preconditions_ = !request.method().empty() && request.method() != "TRACE";
        }
    }
    if (!method.evaluates_preconditions_ || (!options.normal_status_.is_successful() && options.normal_status_ != http_status::precondition_failed)) {
        return make_full();
    }

    using detail::http_field_kind;
    using detail::http_request_access;
    const auto unique_known_header = [&](http_field_kind kind) noexcept -> std::string_view {
        return http_request_access::has_repeated_known_header(request, kind) ? std::string_view{} : http_request_access::known_header(request, kind);
    };
    const bool has_if_range = http_request_access::has_known_header(request, http_field_kind::if_range);
    const http_conditional_headers headers{
        unique_known_header(http_field_kind::if_unmodified_since),
        unique_known_header(http_field_kind::if_modified_since),
        unique_known_header(http_field_kind::range),
        unique_known_header(http_field_kind::if_range),
        has_if_range,
    };
    http_etag_preconditions etags;
    (void)http_request_access::visit_known_headers(request, http_field_kind::if_match, [&](std::string_view value) noexcept {
        etags.if_match_.update(value, representation.etag_, true);
        return true;
    });
    (void)http_request_access::visit_known_headers(request, http_field_kind::if_none_match, [&](std::string_view value) noexcept {
        etags.if_none_match_.update(value, representation.etag_, false);
        return true;
    });
    std::optional<detail::parsed_http_date> modified;
    if (representation.last_modified_) {
        modified = detail::parsed_http_date{*representation.last_modified_, representation.last_modified_leap_second_};
    }
    if (etags.if_match_.present_) {
        if (!etags.if_match_.matches()) {
            return http_representation_response_plan(http_representation_response_plan::precondition_failed_type{});
        }
    } else if (modified && !headers.if_unmodified_since_.empty() && !modified_at_or_before(headers.if_unmodified_since_, *modified, options.rfc850_date_reference_).value_or(true)) {
        return http_representation_response_plan(http_representation_response_plan::precondition_failed_type{});
    }

    if (etags.if_none_match_.present_) {
        if (etags.if_none_match_.matches()) {
            if (method.uses_not_modified_response_) {
                return http_representation_response_plan(http_representation_response_plan::not_modified_type{});
            }
            return http_representation_response_plan(http_representation_response_plan::precondition_failed_type{});
        }
    } else if (method.evaluates_if_modified_since_ && modified && !headers.if_modified_since_.empty() && modified_at_or_before(headers.if_modified_since_, *modified, options.rfc850_date_reference_).value_or(false)) {
        return http_representation_response_plan(http_representation_response_plan::not_modified_type{});
    }

    if (options.normal_status_ != http_status::ok || !method.evaluates_range_ || options.range_policy_ != http_range_request_policy::honor_byte_ranges || headers.range_.empty()) {
        return make_full();
    }

    if (headers.has_if_range_ && !if_range_allows(headers.if_range_, representation.etag_, representation.strong_date_validator_ ? modified : std::nullopt, options.rfc850_date_reference_)) {
        return make_full();
    }

    auto ranges = resolve_http_byte_range_set(headers.range_, representation.length_);
    if (ranges.ignored()) {
        return make_full();
    }
    if (ranges.unsatisfiable()) {
        return http_representation_response_plan(http_representation_response_plan::range_unsatisfiable_type{});
    }
    if (ranges.size() == 1) {
        return http_representation_response_plan(ranges[0], headers.has_if_range_);
    }
    if (representation.content_coded_) {
        return make_full();
    }
    return http_representation_response_plan(std::move(ranges), headers.has_if_range_);
}

}  // namespace ruvia
