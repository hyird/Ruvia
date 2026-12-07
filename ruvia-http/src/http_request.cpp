#include "ruvia/http_request.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>

#include <tl/expected.hpp>

#include "http_field_kind.h"
#include "http_field_text.h"
#include "http_field_validation.h"
#include "http_message_access.h"
#include "http_message_framing_fields.h"
#include "http_uri_syntax.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_cache.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_header.h"
#include "ruvia/http_response.h"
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

std::optional<std::string_view> http_request::cookie(std::string_view name) const& noexcept {
    // The first matching pair across field lines, in wire order, wins.
    std::optional<std::string_view> result;
    (void)detail::http_request_access::visit_known_headers(*this, detail::http_field_kind::cookie, [name, &result](std::string_view field_value) noexcept {
        http_visit_cookie_pairs(field_value, [name, &result](std::string_view key, std::string_view value) noexcept {
            if (key == name) {
                result = value;
                return false;
            }
            return true;
        });
        return !result.has_value();
    });
    return result;
}

namespace {

template <typename field_type>
[[nodiscard]] std::optional<std::size_t> trailer_alias_offset(std::span<const field_type> fields, const std::vector<http_header>& retained) noexcept {
    if constexpr (!std::is_same_v<field_type, http_header>) {
        return std::nullopt;
    } else {
        if (fields.empty() || retained.empty()) {
            return std::nullopt;
        }
        if (!detail::address_within_range(fields.data(), retained.data(), retained.size() * sizeof(http_header))) {
            return std::nullopt;
        }
        const auto byte_offset = static_cast<std::size_t>(reinterpret_cast<const std::byte*>(fields.data()) - reinterpret_cast<const std::byte*>(retained.data()));
        if ((byte_offset % sizeof(http_header)) != 0) {
            return std::nullopt;
        }
        const auto index_offset = byte_offset / sizeof(http_header);
        if (fields.size() <= retained.size() - index_offset) {
            return index_offset;
        }
        return std::nullopt;
    }
}

struct received_trailer_plan final {
    http_field_section_budget budget_;
    std::bitset<max_http_header_fields> discarded_{};
    std::size_t retained_count_{0};
};

// Received fields keep their names and use the validated discard plan;
// locally supplied fields are lower-cased.
// `fields` may alias `retained`, so aliased fields are re-read by offset once
// the reserve has settled the storage. An exception removes every field
// appended here.
template <typename field_type>
void append_trailer_copies(std::vector<http_header>& retained, std::span<const field_type> fields, const received_trailer_plan* received = nullptr) {
    const auto alias_offset = trailer_alias_offset(fields, retained);
    const auto checkpoint = retained.size();
    detail::reserve_geometric(retained, checkpoint + (received != nullptr ? received->retained_count_ : fields.size()));
    struct rollback_guard final {
        std::vector<http_header>& retained_;
        std::size_t checkpoint_;
        bool active_{true};
        ~rollback_guard() {
            if (active_) {
                retained_.erase(retained_.begin() + static_cast<std::ptrdiff_t>(checkpoint_), retained_.end());
            }
        }
    } rollback{retained, checkpoint};
    for (std::size_t i = 0; i < fields.size(); ++i) {
        if (received != nullptr && received->discarded_[i]) {
            continue;
        }
        const auto name = alias_offset.has_value() ? retained[*alias_offset + i].name() : fields[i].name();
        const auto value = alias_offset.has_value() ? retained[*alias_offset + i].value() : fields[i].value();
        if (received != nullptr) {
            retained.emplace_back(name, value);
        } else {
            retained.push_back(http_header::with_lowercase_name(name, value));
        }
    }
    rollback.active_ = false;
}

template <typename field_type>
[[nodiscard]] http_request_trailer_status append_trailer_fields(std::vector<http_header>& retained, http_field_section_budget& retained_budget, std::span<const field_type> fields) {
    auto budget = retained_budget;
    for (const auto& field : fields) {
        if (const auto status = detail::charge_http_request_trailer_field(budget, field.name(), field.value()); status != http_request_trailer_status::accepted) {
            return status;
        }
    }
    append_trailer_copies(retained, fields);
    retained_budget = budget;
    return http_request_trailer_status::accepted;
}

[[nodiscard]] tl::expected<received_trailer_plan, http_request_trailer_status> plan_received_trailers(http_field_section_budget budget, std::span<const http_header> fields) noexcept {
    received_trailer_plan plan{.budget_ = budget};
    for (std::size_t i = 0; i < fields.size(); ++i) {
        const auto name = fields[i].name();
        const auto value = fields[i].value();
        if (name.empty() || name.front() == ':' || !detail::is_valid_binary_field_name(name) || !is_valid_http_header_value(value)) {
            return tl::unexpected(http_request_trailer_status::invalid_field);
        }
        if (!plan.budget_.add_field(name, value)) {
            return tl::unexpected(http_request_trailer_status::section_too_large);
        }
        // The successful charge bounds i even when the field is discarded.
        if (is_forbidden_http_request_trailer_field_name(name)) {
            plan.discarded_[i] = true;
        } else {
            ++plan.retained_count_;
        }
    }
    return plan;
}

}  // namespace

http_request_trailer_status http_request_trailers::append(std::string_view name, std::string_view value) {
    const http_header_view field{name, value};
    return append(std::span<const http_header_view>(&field, 1));
}

http_request_trailer_status http_request_trailers::append(std::span<const http_header_view> fields) {
    return append_trailer_fields(fields_, budget_, fields);
}

http_request_trailer_status http_request_trailers::append(std::span<const http_header> fields) {
    return append_trailer_fields(fields_, budget_, fields);
}

http_request_trailer_status http_request_trailers::append_received(std::span<const http_header> fields) {
    const auto plan = plan_received_trailers(budget_, fields);
    if (!plan) {
        return plan.error();
    }
    if (plan->retained_count_ != 0) {
        append_trailer_copies(fields_, fields, &*plan);
    }
    budget_ = plan->budget_;
    return http_request_trailer_status::accepted;
}

http_request_trailer_status http_request_trailers::append_received_owned(std::vector<http_header>&& fields) {
    const auto plan = plan_received_trailers(budget_, fields);
    if (!plan) {
        return plan.error();
    }
    if (plan->retained_count_ == 0) {
        budget_ = plan->budget_;
        return http_request_trailer_status::accepted;
    }
    if (fields_.empty()) {
        if (plan->retained_count_ != fields.size()) {
            std::size_t retained = 0;
            for (std::size_t i = 0; i < fields.size(); ++i) {
                if (plan->discarded_[i]) {
                    continue;
                }
                if (retained != i) {
                    fields[retained] = std::move(fields[i]);
                }
                ++retained;
            }
            fields.erase(fields.begin() + static_cast<std::ptrdiff_t>(retained), fields.end());
        }
        fields_ = std::move(fields);
    } else {
        detail::reserve_geometric(fields_, fields_.size() + plan->retained_count_);
        for (std::size_t i = 0; i < fields.size(); ++i) {
            if (!plan->discarded_[i]) {
                fields_.push_back(std::move(fields[i]));
            }
        }
        fields.clear();
    }
    budget_ = plan->budget_;
    return http_request_trailer_status::accepted;
}

std::optional<std::string_view> http_request_trailers::field(std::string_view name) const& noexcept {
    return find_first_http_header(fields_, name);
}

}  // namespace ruvia
