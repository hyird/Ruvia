#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "context/context_request_body.h"
#include "context/context_response_state.h"
#include "context/context_services.h"
#include "ruvia/capability_scope.h"
#include "ruvia/context.h"
#include "ruvia/context_request.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/request_state.h"

namespace ruvia::detail {

struct request_name_value_list_access final {
    [[nodiscard]] static request_name_value_list make(std::vector<http_header_view> fields = {}) noexcept {
        return request_name_value_list(std::move(fields));
    }
    [[nodiscard]] static request_name_value_list borrow_headers(std::span<const http_header_view> headers) noexcept {
        return request_name_value_list(headers);
    }

    static void reserve(request_name_value_list& list, std::size_t count) {
        list.reserve(count);
    }

    static void push_back(request_name_value_list& list, http_header_view value) {
        list.push_back(value);
    }
};

// Decoded views stay valid through the request, including when a scalar
// lookup is followed by enumeration. Never move the inline bytes.
class request_query_cache final {
public:
    request_query_cache() = default;
    request_query_cache(const request_query_cache&) = delete;
    request_query_cache& operator=(const request_query_cache&) = delete;

    [[nodiscard]] const request_name_value_list* materialized() const& noexcept RUVIA_LIFETIMEBOUND {
        const auto* expanded = std::get_if<expanded_fields>(&fields_);
        return expanded ? &expanded->list_ : nullptr;
    }
    const request_name_value_list* materialized() const&& = delete;
    // nullopt needs a lookup; an empty indexed range is a known miss.
    [[nodiscard]] std::optional<std::span<const std::string_view>> cached_values(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND;
    std::optional<std::span<const std::string_view>> cached_values(std::string_view) const&& = delete;
    [[nodiscard]] std::string_view decode_value(std::string_view raw_query, std::size_t index, std::string_view value, std::size_t bytes) & RUVIA_LIFETIMEBOUND;
    [[nodiscard]] const request_name_value_list& fields(std::string_view raw_query) & RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::span<const std::string_view> values(std::string_view raw_query, std::string_view name) & RUVIA_LIFETIMEBOUND;

private:
    // A scalar and either group can overlap. Count only newly decoded bytes.
    struct sparse_fields final {
        std::size_t decoded_index_{std::string_view::npos};
        std::string_view decoded_value_;
        std::string_view first_name_;
        std::size_t inline_used_{0};
        std::size_t group_bytes_{0};
    };
    struct expanded_fields final {
        std::unique_ptr<char[]> bytes_;
        request_name_value_list list_;
    };

    using value_pair = std::array<std::string_view, 2>;
    struct value_group final {
        std::size_t first_field_{std::string_view::npos};
        std::unique_ptr<char[]> bytes_;
        std::variant<std::monostate, std::string_view, value_pair, std::vector<std::string_view>> items_;

        [[nodiscard]] std::span<const std::string_view> view() const& noexcept RUVIA_LIFETIMEBOUND;
        std::span<const std::string_view> view() const&& = delete;
    };

    struct single_field final {
        std::size_t index_;
        std::string_view value_;
    };
    struct value_index final {
        std::unique_ptr<std::size_t[]> order_;
        std::unique_ptr<std::string_view[]> values_;
    };
    // The second wire name is needed only before enumeration. Reuse its
    // slot for the remaining selection without growing every request.
    struct additional_groups final {
        value_group second_;
        std::variant<std::string_view, single_field, value_index> remaining_;
    };

    std::array<char, 16> inline_bytes_;
    std::unique_ptr<char[]> scalar_bytes_;
    std::variant<sparse_fields, expanded_fields> fields_{sparse_fields{}};
    value_group first_;
    std::unique_ptr<additional_groups> more_;

    [[nodiscard]] char* reserve_decoded(std::size_t size, std::unique_ptr<char[]>& spill);
    [[nodiscard]] std::span<const std::string_view> collect_group(std::string_view raw_query, std::string_view name) & RUVIA_LIFETIMEBOUND;
    [[nodiscard]] const value_index& index_remaining_values(std::span<const http_header_view> fields, std::size_t remaining) & RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::span<const std::string_view> indexed_values(const value_index& index, std::span<const http_header_view> fields, std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND;
    std::span<const std::string_view> indexed_values(const value_index&, std::span<const http_header_view>, std::string_view) const&& = delete;
};

enum class route_param_status : std::uint8_t { unread,
    invalid };

// Route views borrow the resolution frame. Decoded captures are stored
// separately so materialization never moves bytes visible to the handler.
struct context_route_match final {
    std::string_view path_{};
    std::span<const std::string_view> names_{};
    std::span<const std::string_view> values_{};
    std::uintptr_t rate_limit_scope_{};
};

struct context_dispatch_state final {
    context_route_match match_{};
    request_state state_{};
    std::exception_ptr error_{};
    std::string decoded_route_params_{};
    // A scalar stores the sole decoded index, or the end for literal captures.
    std::variant<route_param_status, std::size_t, request_name_value_list> route_params_{};
};

// Pinned in the dispatch frame: the decoder borrows the service view so it
// observes scoped body ceilings. All request views share the same lazy caches.
class context_request_storage final {
public:
    context_request_storage(const http_request& request, const context_services& services, context_route_match match = {}) :
        request_(request),
        services_(services),
        dispatch_{match},
        body_stream_(request_, services_) {
        services_.enter_handler();
    }

    context_request_storage(const context_request_storage&) = delete;
    context_request_storage& operator=(const context_request_storage&) = delete;

    const http_request& request_;
    context_services services_;
    context_response_state response_state_;
    context_dispatch_state dispatch_;
    decoded_request_body_stream body_stream_;
    std::optional<request_name_value_list> headers_;
    std::optional<request_query_cache> query_;
    std::optional<request_name_value_list> cookies_;

    // The listener can hand the same exchange to middleware, a buffered
    // handler, or a streaming handler. Keep all three sibling views alive
    // until all cold tasks retire.
    context context_{*this};
    buffered_context buffered_{context_};
    stream_context stream_{context_};
    ::ruvia::capability_scope operation_scope_{services_.worker()};
};

}  // namespace ruvia::detail
