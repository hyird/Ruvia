#include "ruvia/http_request.h"

#include <bitset>
#include <concepts>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "http_field_kind.h"
#include "http_field_text.h"
#include "http_field_validation.h"
#include "http_message_access.h"
#include "request_cookie.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_header.h"
#include "ruvia/url_encoding.h"

namespace ruvia {
http_request& http_request::operator=(http_request&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    // Publish the whole request before an old descriptor's allocator can
    // reenter. The return reference is fixed before retired storage is freed.
    auto retired = detail::http_request_access::retire_headers(*this);
    std::destroy_at(this);
    std::construct_at(this, std::move(other));
    return *this;
}

std::optional<std::string_view> http_request::header(std::string_view name) const& noexcept {
    const auto kind = detail::classify_http_field(name);
    const auto fields = headers();
    if (kind != detail::http_field_kind::other) {
        const auto index = headers_.first_index(detail::http_field_kind_known_slot(kind));
        if (index == fields.size()) {
            return std::nullopt;
        }
        return fields[index].value();
    }

    for (std::size_t index = 0; index < fields.size(); ++index) {
        if (headers_.kind_at(index) == detail::http_field_kind::other && http_ascii_equals_ignore_case(fields[index].name(), name)) {
            return fields[index].value();
        }
    }

    return std::nullopt;
}

http_unique_field_lookup http_request::unique_header(std::string_view name) const& noexcept {
    const auto kind = detail::classify_http_field(name);
    const auto fields = headers();
    if (kind != detail::http_field_kind::other) {
        const auto known_slot = detail::http_field_kind_known_slot(kind);
        const auto index = headers_.first_index(known_slot);
        if (index == fields.size()) {
            return {};
        }
        if (headers_.has_repeated_known_slot(known_slot)) {
            return {.status_ = unique_lookup_status::repeated};
        }
        return {.status_ = unique_lookup_status::found, .value_ = fields[index].value()};
    }

    http_unique_field_lookup result;
    for (std::size_t index = 0; index < fields.size() && result.status_ != unique_lookup_status::repeated; ++index) {
        if (headers_.kind_at(index) == detail::http_field_kind::other && http_ascii_equals_ignore_case(fields[index].name(), name)) {
            result.add_occurrence(fields[index].value());
        }
    }
    return result;
}

std::optional<std::string_view> http_request::last_raw_query_value(std::string_view raw_name) const& noexcept {
    std::optional<std::string_view> result;
    (void)visit_url_encoded_pairs(query_string_, [&](std::string_view name, std::string_view value) noexcept {
        if (name == raw_name) {
            result = value;
        }
        return true;
    });
    return result;
}

namespace {

template <typename visitor_type>
void visit_named_cookies(const http_request& request, std::string_view name, visitor_type&& visitor) {
    (void)detail::http_request_access::visit_known_headers(request, detail::http_field_kind::cookie, [name, &visitor](std::string_view field) {
        while (const auto pair = detail::next_cookie_pair(field)) {
            if (pair->name() == name && !visitor(pair->value())) {
                return false;
            }
        }
        return true;
    });
}

}  // namespace

std::optional<std::string_view> http_request::cookie(std::string_view name) const& noexcept {
    std::optional<std::string_view> result;
    visit_named_cookies(*this, name, [&result](std::string_view value) noexcept {
        result = value;
        return false;
    });
    return result;
}

http_unique_field_lookup detail::unique_request_cookie(const http_request& request, std::string_view name) noexcept {
    http_unique_field_lookup result;
    visit_named_cookies(request, name, [&result](std::string_view value) noexcept {
        result.add_occurrence(value);
        return result.status_ != unique_lookup_status::repeated;
    });
    return result;
}

std::vector<http_header_view> detail::request_cookie_fields(const http_request& request) {
    std::vector<http_header_view> fields;
    (void)http_request_access::visit_known_headers(request, http_field_kind::cookie, [&request, &fields](std::string_view field) {
        if (fields.empty()) {
            const auto first = next_cookie_pair(field);
            if (!first) {
                return true;
            }
            // Size short lists exactly; only the unparsed tail contributes to the growth estimate.
            const auto second = next_cookie_pair(field);
            if (!field.empty() || http_request_access::has_repeated_known_header(request, http_field_kind::cookie)) {
                fields.reserve((std::max)(std::size_t{4}, field.size() / sizeof(http_header_view)));
            } else if (second) {
                fields.reserve(2);
            }
            fields.push_back(*first);
            if (second) {
                fields.push_back(*second);
            }
        }
        while (const auto pair = next_cookie_pair(field)) {
            fields.push_back(*pair);
        }
        return true;
    });
    return fields;
}

namespace {

// Freeze only descriptors, not the strings, before a batch can invalidate
// later slices of the same arena. Trailer validation has excluded NUL.
void append_aliased_trailers(http_field_block& retained, std::span<const http_header_view> fields, std::size_t bytes) {
    struct field_source final {
        detail::http_append_text_source name_;
        detail::http_append_text_source value_;
    };
    detail::http_header_descriptor_storage<field_source, 16> sources;
    sources.reserve(fields.size());
    for (const auto& field : fields) {
        sources.append({{field.name(), retained.storage_view()}, {field.value(), retained.storage_view()}});
    }
    detail::http_field_block_access::reserve_append(retained, fields.size(), bytes);
    for (const auto& source : sources.view()) {
        retained.append_lowercase(source.name_.prefix(retained.storage_view()), source.value_.prefix(retained.storage_view()));
    }
}

template <typename range_type>
[[nodiscard]] http_request_trailer_status append_trailer_fields(http_field_block& retained, http_field_section_budget& retained_budget, const range_type& fields) {
    auto budget = retained_budget;
    std::size_t added_bytes = 0;
    bool aliases = false;
    if constexpr (std::same_as<range_type, http_field_block>) {
        aliases = &fields == &retained;
    }
    for (const auto& field : fields) {
        if (const auto status = detail::charge_http_request_trailer_field(budget, field.name(), field.value()); status != http_request_trailer_status::accepted) {
            return status;
        }
        added_bytes += field.name().size() + field.value().size();
        if constexpr (std::same_as<range_type, std::span<const http_header_view>>) {
            if (!aliases && !retained.empty()) {
                const auto storage = retained.storage_view();
                aliases = detail::http_text_overlaps(storage, field.name()) || detail::http_text_overlaps(storage, field.value());
            }
        }
    }

    if (!aliases) {
        detail::http_field_block_access::reserve_append(retained, fields.size(), added_bytes);
        for (const auto& field : fields) {
            detail::http_field_block_access::append_lowercase_reserved(retained, field.name(), field.value());
        }
    } else if constexpr (std::same_as<range_type, http_field_block>) {
        detail::http_field_block_access::append_block(retained, fields);
    } else if constexpr (std::same_as<range_type, std::span<const http_header_view>>) {
        if (fields.size() == 1) {
            retained.append_lowercase(fields.front().name(), fields.front().value());
        } else {
            append_aliased_trailers(retained, fields, added_bytes);
        }
    }
    retained_budget = budget;
    return http_request_trailer_status::accepted;
}

}  // namespace

http_request_trailer_status http_request_trailers::append(std::string_view name, std::string_view value) {
    const http_header_view field{name, value};
    return append(std::span<const http_header_view>(&field, 1));
}

http_request_trailer_status http_request_trailers::append(argument_list<http_header_view> fields) {
    return append_trailer_fields(fields_, budget_, fields.span());
}

http_request_trailer_status http_request_trailers::append(std::span<const http_header> fields) {
    return append_trailer_fields(fields_, budget_, fields);
}

http_request_trailer_status http_request_trailers::append(const http_field_block& fields) {
    return append_trailer_fields(fields_, budget_, fields);
}

http_request_trailer_status http_request_trailers::append_received(http_field_block&& fields) {
    auto budget = budget_;
    std::bitset<max_http_header_fields> discarded;
    std::size_t retained_count = 0;
    std::size_t retained_bytes = 0;
    for (std::size_t i = 0; i < fields.size(); ++i) {
        const auto field = fields[i];
        const auto classification = detail::parse_binary_field_name(field.name());
        if (!classification || !is_valid_http_header_value(field.value())) {
            return http_request_trailer_status::invalid_field;
        }
        if (!budget.add_field(field.name(), field.value())) {
            return http_request_trailer_status::section_too_large;
        }
        // The successful charge bounds i even when the field is discarded.
        if (detail::forbidden_request_trailer(field.name(), *classification)) {
            discarded[i] = true;
        } else {
            ++retained_count;
            retained_bytes += field.name().size() + field.value().size();
        }
    }

    if (retained_count == 0) {
        fields.clear();
    } else if (fields_.empty()) {
        if (retained_count != fields.size()) {
            fields.erase_if([&discarded, i = std::size_t{0}](http_header_view) mutable noexcept {
                return discarded[i++];
            });
        }
        fields_ = std::move(fields);
    } else {
        if (retained_count == fields.size()) {
            detail::http_field_block_access::append_block(fields_, fields);
        } else {
            detail::http_field_block_access::reserve_append(fields_, retained_count, retained_bytes);
            for (std::size_t i = 0; i < fields.size(); ++i) {
                if (!discarded[i]) {
                    const auto field = fields[i];
                    detail::http_field_block_access::append_reserved(fields_, field.name(), field.value());
                }
            }
        }
        fields.clear();
    }
    budget_ = budget;
    return http_request_trailer_status::accepted;
}

std::optional<std::string_view> http_request_trailers::field(std::string_view name) const& noexcept {
    return find_first_http_header(fields_, name);
}

http_request_trailer_status detail::http_validated_trailers_access::adopt_validated(http_request_trailers& target, http_field_block&& fields, const http_field_section_budget& budget) {
    const auto initial_budget = http_trailer_section_budget();
    if (target.fields_.empty() && target.budget_.bytes() == initial_budget.bytes()) {
        if (fields.empty()) {
            fields.clear();
        } else {
            target.fields_ = std::move(fields);
        }
        target.budget_ = budget;
        return http_request_trailer_status::accepted;
    }

    auto combined = target.budget_;
    for (const auto field : fields) {
        if (!combined.add_field(field.name(), field.value())) {
            return http_request_trailer_status::section_too_large;
        }
    }
    const auto retained_line_bytes = fields.storage_bytes() + fields.size() * http_field_line_overhead;
    const std::size_t section_delta = budget.bytes() > initial_budget.bytes() ? budget.bytes() - initial_budget.bytes() : 0;
    if (section_delta > retained_line_bytes && !combined.add(section_delta - retained_line_bytes)) {
        return http_request_trailer_status::section_too_large;
    }
    if (!fields.empty()) {
        http_field_block_access::append_block(target.fields_, fields);
        fields.clear();
    }
    target.budget_ = combined;
    return http_request_trailer_status::accepted;
}

}  // namespace ruvia
