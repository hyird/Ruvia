#include "ruvia/http_request.h"

#include <algorithm>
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
    http_request retired(std::move(*this));
    std::destroy_at(this);
    std::construct_at(this, std::move(other));
    return *this;
}

std::optional<std::string_view> http_request::header(std::string_view name) const& noexcept {
    const auto kind = detail::classify_http_field(name);
    if (kind != detail::http_field_kind::other) {
        const auto known_slot = detail::http_field_kind_known_slot(kind);
        const auto index = cached_headers_[known_slot];
        if (index == 0 || index > headers_.size()) {
            return std::nullopt;
        }
        return headers_[index - 1].value();
    }

    for (std::size_t index = 0; index < headers_.size(); ++index) {
        if (headers_.kind_at(index) == detail::http_field_kind::other && http_ascii_equals_ignore_case(headers_[index].name(), name)) {
            return headers_[index].value();
        }
    }

    return std::nullopt;
}

http_unique_field_lookup http_request::unique_header(std::string_view name) const& noexcept {
    const auto kind = detail::classify_http_field(name);
    if (kind != detail::http_field_kind::other) {
        const auto known_slot = detail::http_field_kind_known_slot(kind);
        const auto index = cached_headers_[known_slot];
        if (index == 0 || index > headers_.size()) {
            return {};
        }
        if (headers_.has_repeated_known_slot(known_slot)) {
            return {.status_ = unique_lookup_status::repeated};
        }
        return {.status_ = unique_lookup_status::found, .value_ = headers_[index - 1].value()};
    }

    http_unique_field_lookup result;
    for (std::size_t index = 0; index < headers_.size() && result.status_ != unique_lookup_status::repeated; ++index) {
        if (headers_.kind_at(index) == detail::http_field_kind::other && http_ascii_equals_ignore_case(headers_[index].name(), name)) {
            result.add_occurrence(headers_[index].value());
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

// Stage the directory only when both allocations must grow: if the arena
// then fails to grow, neither its published views nor heap_bytes() change.
void reserve_trailer_batch(http_field_block& block, std::size_t count, std::size_t bytes) {
    auto& entries = detail::http_field_block_access::entries(block);
    auto& storage = detail::http_field_block_access::storage(block);
    const auto required_entries = entries.size() + count;
    const auto required_bytes = storage.size() + bytes;
    if (required_entries > entries.capacity() && required_bytes > storage.capacity()) {
        std::vector<http_field_block::entry> grown;
        // The charged field-count limit bounds both terms here.
        grown.reserve((std::max)(required_entries, entries.capacity() * 2));
        grown.assign(entries.begin(), entries.end());
        detail::reserve_geometric(storage, required_bytes);
        entries.swap(grown);
    } else {
        detail::reserve_geometric(entries, required_entries);
        detail::reserve_geometric(storage, required_bytes);
    }
}

template <typename range_type>
void append_trailer_copies(http_field_block& retained, const range_type& fields, std::size_t additional_bytes) {
    const std::size_t source_count = fields.size();
    if (source_count == 0) {
        return;
    }
    if constexpr (std::same_as<range_type, std::span<const http_header_view>>) {
        const auto existing_storage = retained.storage_view();
        const auto& storage = detail::http_field_block_access::storage(retained);
        if (additional_bytes > storage.capacity() - storage.size() &&
            std::ranges::any_of(fields, [existing_storage](const http_header_view& item) noexcept {
            return detail::http_text_overlaps(existing_storage, item.name()) || detail::http_text_overlaps(existing_storage, item.value());
        })) {
            if (source_count == 1) {
                // Validation excludes NUL, so both slices can be rebased in full.
                const detail::http_append_text_source name(fields.front().name(), storage);
                const detail::http_append_text_source value(fields.front().value(), storage);
                reserve_trailer_batch(retained, 1, additional_bytes);
                retained.append_lowercase(name.prefix(storage), value.prefix(storage));
                return;
            }
            // Freeze the incoming batch while every view still points at live storage.
            http_field_block staged;
            staged.reserve(source_count, additional_bytes);
            for (const auto& field : fields) {
                staged.append(field.name(), field.value());
            }
            append_trailer_copies(retained, staged, additional_bytes);
            return;
        }
    }

    reserve_trailer_batch(retained, source_count, additional_bytes);
    for (std::size_t i = 0; i < source_count; ++i) {
        const auto& field = fields[i];
        retained.append_lowercase(field.name(), field.value());
    }
}

template <typename range_type>
[[nodiscard]] http_request_trailer_status append_trailer_fields(http_field_block& retained, http_field_section_budget& retained_budget, const range_type& fields) {
    auto budget = retained_budget;
    std::size_t added_bytes = 0;
    for (const auto& field : fields) {
        if (const auto status = detail::charge_http_request_trailer_field(budget, field.name(), field.value()); status != http_request_trailer_status::accepted) {
            return status;
        }
        added_bytes += field.name().size() + field.value().size();
    }
    append_trailer_copies(retained, fields, added_bytes);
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
        if (!detail::is_valid_binary_field_name(field.name()) || !is_valid_http_header_value(field.value())) {
            return http_request_trailer_status::invalid_field;
        }
        if (!budget.add_field(field.name(), field.value())) {
            return http_request_trailer_status::section_too_large;
        }
        // The successful charge bounds i even when the field is discarded.
        if (is_forbidden_http_request_trailer_field_name(field.name())) {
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
        // Reserve before consuming any input or committing the section budget.
        reserve_trailer_batch(fields_, retained_count, retained_bytes);
        for (std::size_t i = 0; i < fields.size(); ++i) {
            if (!discarded[i]) {
                fields_.append(fields[i]);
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
    std::size_t retained_bytes = 0;
    std::size_t retained_line_bytes = 0;
    for (std::size_t i = 0; i < fields.size(); ++i) {
        const auto field = fields[i];
        if (!combined.add_field(field.name(), field.value())) {
            return http_request_trailer_status::section_too_large;
        }
        const std::size_t field_bytes = field.name().size() + field.value().size();
        retained_bytes += field_bytes;
        retained_line_bytes += field_bytes + http_field_line_overhead;
    }
    const std::size_t section_delta = budget.bytes() > initial_budget.bytes() ? budget.bytes() - initial_budget.bytes() : 0;
    if (section_delta > retained_line_bytes && !combined.add(section_delta - retained_line_bytes)) {
        return http_request_trailer_status::section_too_large;
    }
    if (!fields.empty()) {
        reserve_trailer_batch(target.fields_, fields.size(), retained_bytes);
        for (std::size_t i = 0; i < fields.size(); ++i) {
            target.fields_.append(fields[i]);
        }
        fields.clear();
    }
    target.budget_ = combined;
    return http_request_trailer_status::accepted;
}

}  // namespace ruvia
