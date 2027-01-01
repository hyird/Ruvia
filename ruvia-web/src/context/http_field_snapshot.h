#pragma once

#include <cstddef>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

#include "ruvia/http_field_section_budget.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_request.h"

namespace ruvia::detail {

// Cold operations need a contiguous descriptor span, not just iterable fields.
// Neither the descriptors nor the packed text relocate when the owner moves.
class http_field_snapshot final {
public:
    // Bound snapshot storage before allocation. The protocol driver applies
    // its own framing, peer limits and field semantics when the task starts.
    [[nodiscard]] static std::optional<http_field_snapshot> interim(const http_header_range_view& fields) {
        http_field_section_budget budget;
        for (const auto& field : fields) {
            if (!budget.add_field(field.name(), field.value())) {
                return std::nullopt;
            }
        }
        return http_field_snapshot(fields, budget.bytes() - fields.size() * http_field_line_overhead);
    }

    [[nodiscard]] static http_field_snapshot response_trailers(std::span<const http_header_view> fields, http_field_list_role role) {
        auto budget = http_trailer_section_budget();
        for (const auto& field : fields) {
            if (!budget.add_field(field.name(), field.value())) {
                throw std::invalid_argument("HTTP response trailer section exceeds its budget");
            }
        }
        const auto framing = http_trailer_section_budget().bytes() + fields.size() * http_field_line_overhead;
        return http_field_snapshot(fields, budget.bytes() - framing, role);
    }

    [[nodiscard]] http_field_list_role role() const noexcept {
        return role_;
    }

    [[nodiscard]] static http_field_snapshot subrequest(std::span<const http_header_view> fields, std::size_t limit) {
        std::size_t bytes = 0;
        for (const auto& field : fields) {
            if (!is_valid_http_header_name(field.name()) || !is_valid_http_header_value(field.value())) {
                throw std::invalid_argument("invalid subrequest header");
            }
            if (is_http_protocol_managed_request_field(field.name())) {
                throw std::invalid_argument("subrequest framing headers are owned by dispatch");
            }
            const auto remaining = limit - bytes;
            if (field.name().size() > remaining || field.value().size() > remaining - field.name().size()) {
                throw std::invalid_argument("subrequest headers exceed the configured limit");
            }
            bytes += field.name().size() + field.value().size();
        }
        return http_field_snapshot(fields, bytes);
    }

    [[nodiscard]] std::span<http_header_view> mutable_view() & noexcept RUVIA_LIFETIMEBOUND {
        return fields_;
    }

    [[nodiscard]] std::span<const http_header_view> view() const& noexcept RUVIA_LIFETIMEBOUND {
        return fields_;
    }
    std::span<const http_header_view> view() const&& = delete;

private:
    // The admission pass measured the sum of the name and value lengths,
    // excluding any framing bytes. Empty slices need no backing storage.
    http_field_snapshot(const http_header_range_view& fields, std::size_t text_bytes, http_field_list_role role = http_field_list_role::sender) :
        role_(role) {
        fields_.reserve(fields.size());
        if (text_bytes != 0) {
            text_ = std::make_unique_for_overwrite<char[]>(text_bytes);
        }
        auto* cursor = text_.get();
        const auto copy = [&cursor](std::string_view text) noexcept -> std::string_view {
            if (text.empty()) {
                return {};
            }
            auto* const start = cursor;
            std::memcpy(start, text.data(), text.size());
            cursor += text.size();
            return {start, text.size()};
        };
        for (const auto& field : fields) {
            const auto name = copy(field.name());
            const auto value = copy(field.value());
            fields_.push_back(field.forwarded() ? http_header_view::forward(name, value) : http_header_view(name, value));
        }
    }

    std::unique_ptr<char[]> text_;
    std::vector<http_header_view> fields_;
    http_field_list_role role_;
};

}  // namespace ruvia::detail
