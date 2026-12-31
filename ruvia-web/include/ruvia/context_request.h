#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <tl/expected.hpp>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_error.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_priority.h"
#include "ruvia/lifetimebound.h"

namespace ruvia {

class context;
class http_request;

template <typename t_type>
concept request_integer = std::integral<t_type> && !std::same_as<std::remove_cv_t<t_type>, bool> && !std::same_as<std::remove_cv_t<t_type>, char> && !std::same_as<std::remove_cv_t<t_type>, wchar_t> && !std::same_as<std::remove_cv_t<t_type>, char8_t> && !std::same_as<std::remove_cv_t<t_type>, char16_t> && !std::same_as<std::remove_cv_t<t_type>, char32_t>;

namespace detail {

class context_request_storage;
struct request_name_value_list_access;

enum class request_param_source : std::uint8_t {
    query,
    param,
};

[[nodiscard]] tl::expected<bool, request_param_error> parse_request_bool_param(std::string_view raw, std::string_view parameter_name, request_param_source source);
[[nodiscard]] tl::expected<std::int64_t, request_param_error> parse_request_signed_param(std::string_view raw, std::int64_t min_value, std::int64_t max_value, std::string_view parameter_name, request_param_source source);
[[nodiscard]] tl::expected<std::uint64_t, request_param_error> parse_request_unsigned_param(std::string_view raw, std::uint64_t max_value, std::string_view parameter_name, request_param_source source);
[[nodiscard]] tl::expected<float, request_param_error> parse_request_float_param(std::string_view raw, std::string_view parameter_name, request_param_source source);
[[nodiscard]] tl::expected<double, request_param_error> parse_request_double_param(std::string_view raw, std::string_view parameter_name, request_param_source source);
[[nodiscard]] tl::expected<long double, request_param_error> parse_request_long_double_param(std::string_view raw, std::string_view parameter_name, request_param_source source);
[[nodiscard]] tl::expected<std::optional<std::string_view>, request_param_error> try_request_param(context_request_storage& storage, std::string_view name);

}  // namespace detail

// The fields of one request source -- headers, query, cookies or path
// parameters -- in request order, duplicates preserved. Views borrow the
// context's request storage.
class request_name_value_list final {
public:
    using value_type = http_header_view;
    using const_iterator = const http_header_view*;

    request_name_value_list(const request_name_value_list&) = delete;
    request_name_value_list& operator=(const request_name_value_list&) = delete;
    request_name_value_list(request_name_value_list&& other) noexcept;
    request_name_value_list& operator=(request_name_value_list&&) = delete;

    [[nodiscard]] const_iterator begin() const& noexcept RUVIA_LIFETIMEBOUND {
        return items_.data();
    }
    [[nodiscard]] const_iterator begin() const&& = delete;

    [[nodiscard]] const_iterator cbegin() const& noexcept RUVIA_LIFETIMEBOUND {
        return begin();
    }
    [[nodiscard]] const_iterator cbegin() const&& = delete;

    [[nodiscard]] const_iterator end() const& noexcept RUVIA_LIFETIMEBOUND {
        return items_.data() + items_.size();
    }
    [[nodiscard]] const_iterator end() const&& = delete;

    [[nodiscard]] const_iterator cend() const& noexcept RUVIA_LIFETIMEBOUND {
        return end();
    }
    [[nodiscard]] const_iterator cend() const&& = delete;

    [[nodiscard]] std::size_t size() const noexcept {
        return items_.size();
    }

    [[nodiscard]] bool empty() const noexcept {
        return items_.empty();
    }

    [[nodiscard]] const http_header_view* data() const& noexcept RUVIA_LIFETIMEBOUND {
        return items_.data();
    }
    [[nodiscard]] const http_header_view* data() const&& = delete;

    [[nodiscard]] const http_header_view& operator[](std::size_t index) const& noexcept RUVIA_LIFETIMEBOUND {
        return items_[index];
    }
    [[nodiscard]] const http_header_view& operator[](std::size_t) const&& = delete;

    // Duplicate fields are preserved in materialization order; scalar lookup uses
    // the first occurrence. Header lists compare names case-insensitively;
    // other field sources compare exactly. Enumeration preserves name spelling.
    [[nodiscard]] std::optional<std::string_view> get(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND;
    std::optional<std::string_view> get(std::string_view) const&& = delete;

    // Security-relevant single-valued fields must not pick one of several
    // occurrences: a repeated name reports repeated instead of a value.
    [[nodiscard]] http_unique_field_lookup unique(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND;
    http_unique_field_lookup unique(std::string_view) const&& = delete;

    [[nodiscard]] std::size_t count(std::string_view name) const noexcept;

    [[nodiscard]] std::span<const http_header_view> entries() const& noexcept RUVIA_LIFETIMEBOUND {
        return items_;
    }
    [[nodiscard]] std::span<const http_header_view> entries() const&& = delete;

private:
    friend struct detail::request_name_value_list_access;

    explicit request_name_value_list(std::vector<http_header_view> fields) noexcept;
    explicit request_name_value_list(std::span<const http_header_view> headers) noexcept;

    [[nodiscard]] bool names_equal(std::string_view left, std::string_view right) const noexcept;
    void reserve(std::size_t count);
    void push_back(http_header_view value);

    std::vector<http_header_view> owned_{};
    std::span<const http_header_view> items_{};
    bool case_insensitive_{false};
};

struct signed_cookie_lookup_options final {
    borrowed_text name_{};
    borrowed_text secret_{};
};

// Pure read-only request metadata and header/query/cookie/param lookup view.
// Returned field views belong to context, not this by-value facade. Request
// body consumption lives on context::body(), and typed model readers
// (`read_json`, `read_form`, `read_query`, ...) live in `ruvia/model_binding.h`.
class context_request final {
public:
    // The underlying parsed HTTP request head owned by this exchange.
    [[nodiscard]] const http_request& raw() const noexcept;
    [[nodiscard]] std::string_view method() const noexcept;
    [[nodiscard]] http_known_method known_method() const noexcept;
    [[nodiscard]] std::string_view path() const noexcept;
    [[nodiscard]] std::string_view scheme() const noexcept;
    [[nodiscard]] std::string_view authority() const noexcept;
    // Effective request host/authority across HTTP/1.1, HTTP/2 and HTTP/3:
    // returns authority() when present, else the unique Host header value,
    // else empty when absent or repeated.
    [[nodiscard]] std::string_view host() const noexcept;
    [[nodiscard]] std::string_view target() const noexcept;
    // Borrowed query without the leading '?', before form decoding.
    [[nodiscard]] std::string_view raw_query() const noexcept;
    // Extended CONNECT `:protocol` pseudo-header (RFC 8441/9220); empty otherwise.
    [[nodiscard]] std::string_view protocol() const noexcept;
    [[nodiscard]] http_protocol_version protocol_version() const noexcept;
    [[nodiscard]] http_request_target_form target_form() const noexcept;
    [[nodiscard]] std::string_view route_path() const noexcept;
    // Initial RFC 9218 Priority fields.
    [[nodiscard]] http_priority priority() const noexcept;

    // Accept uses media ranges; language uses RFC 4647 basic filtering;
    // charset matches tokens or '*'; encoding also handles coding aliases and
    // the default acceptability of identity.
    enum class negotiable_field : std::uint8_t { media_type,
        language,
        encoding,
        charset };
    [[nodiscard]] std::optional<std::string_view> header(std::string_view name) const;
    // The result borrows the selected offer's characters; keep them alive and
    // unchanged while using it. Server order breaks ties, a missing field selects
    // the first offer, and no acceptable offer yields nullopt.
    [[nodiscard]] std::optional<std::string_view> negotiate(negotiable_field field, argument_list<std::string_view> offers) const noexcept;
    [[nodiscard]] std::optional<std::string_view> query(std::string_view name) const;
    [[nodiscard]] std::span<const std::string_view> queries(std::string_view name) const;
    [[nodiscard]] std::optional<std::string_view> cookie(std::string_view name) const;
    // Absent / found / repeated, for fields that must not resolve one of
    // several occurrences (session ids, CSRF tokens).
    [[nodiscard]] http_unique_field_lookup unique_query(std::string_view name) const;
    [[nodiscard]] http_unique_field_lookup unique_cookie(std::string_view name) const;
    [[nodiscard]] http_unique_field_lookup unique_header(std::string_view name) const;
    [[nodiscard]] std::optional<std::string_view> param(std::string_view name) const;

    template <request_integer t_type>
    [[nodiscard]] tl::expected<std::optional<t_type>, request_param_error> query(std::string_view name) const;
    template <std::same_as<bool> t_type>
    [[nodiscard]] tl::expected<std::optional<bool>, request_param_error> query(std::string_view name) const;
    template <std::floating_point t_type>
        requires std::same_as<t_type, std::remove_cv_t<t_type>>
    [[nodiscard]] tl::expected<std::optional<t_type>, request_param_error> query(std::string_view name) const;
    template <request_integer t_type>
    [[nodiscard]] tl::expected<std::optional<t_type>, request_param_error> param(std::string_view name) const;
    template <std::same_as<bool> t_type>
    [[nodiscard]] tl::expected<std::optional<bool>, request_param_error> param(std::string_view name) const;
    template <std::floating_point t_type>
        requires std::same_as<t_type, std::remove_cv_t<t_type>>
    [[nodiscard]] tl::expected<std::optional<t_type>, request_param_error> param(std::string_view name) const;
    // Materialized once in request order, preserving duplicates. Header names
    // retain their semantic spelling; header get/count
    // and header_model binding compare names ASCII case-insensitively.
    [[nodiscard]] const request_name_value_list& header_fields() const;
    [[nodiscard]] const request_name_value_list& query_fields() const;
    [[nodiscard]] const request_name_value_list& cookie_fields() const;
    [[nodiscard]] const request_name_value_list& param_fields() const;
    [[nodiscard]] std::optional<std::string_view> signed_cookie(signed_cookie_lookup_options options) const;

private:
    friend class context;
    class http_request;
    explicit constexpr context_request(detail::context_request_storage& storage RUVIA_LIFETIMEBOUND) noexcept :
        storage_(&storage) {}

    template <typename t_type>
    [[nodiscard]] static tl::expected<std::optional<t_type>, request_param_error> parse_typed(std::string_view parameter_name, std::optional<std::string_view> raw, detail::request_param_source source);

    detail::context_request_storage* storage_;
};

template <typename t_type>
inline tl::expected<std::optional<t_type>, request_param_error> context_request::parse_typed(std::string_view parameter_name, std::optional<std::string_view> raw, detail::request_param_source source) {
    if (!raw) {
        return std::optional<t_type>{};
    }
    using value_type = std::remove_cv_t<t_type>;
    auto parsed = [&raw, parameter_name, source] {
        if constexpr (std::same_as<value_type, bool>) {
            return detail::parse_request_bool_param(*raw, parameter_name, source);
        } else if constexpr (std::same_as<value_type, float>) {
            return detail::parse_request_float_param(*raw, parameter_name, source);
        } else if constexpr (std::same_as<value_type, double>) {
            return detail::parse_request_double_param(*raw, parameter_name, source);
        } else if constexpr (std::same_as<value_type, long double>) {
            return detail::parse_request_long_double_param(*raw, parameter_name, source);
        } else if constexpr (std::is_signed_v<value_type>) {
            static_assert(sizeof(value_type) <= sizeof(std::int64_t), "unsupported signed integer width");
            return detail::parse_request_signed_param(*raw, (std::numeric_limits<value_type>::min)(), (std::numeric_limits<value_type>::max)(), parameter_name, source);
        } else {
            static_assert(sizeof(value_type) <= sizeof(std::uint64_t), "unsupported unsigned integer width");
            return detail::parse_request_unsigned_param(*raw, (std::numeric_limits<value_type>::max)(), parameter_name, source);
        }
    }();
    if (!parsed) {
        return tl::unexpected(std::move(parsed).error());
    }
    return std::optional<t_type>{static_cast<value_type>(*parsed)};
}

template <request_integer t_type>
inline tl::expected<std::optional<t_type>, request_param_error> context_request::query(std::string_view name) const {
    return parse_typed<t_type>(name, query(name), detail::request_param_source::query);
}

template <std::same_as<bool> t_type>
inline tl::expected<std::optional<bool>, request_param_error> context_request::query(std::string_view name) const {
    return parse_typed<bool>(name, query(name), detail::request_param_source::query);
}

template <std::floating_point t_type>
    requires std::same_as<t_type, std::remove_cv_t<t_type>>
inline tl::expected<std::optional<t_type>, request_param_error> context_request::query(std::string_view name) const {
    return parse_typed<t_type>(name, query(name), detail::request_param_source::query);
}

template <request_integer t_type>
inline tl::expected<std::optional<t_type>, request_param_error> context_request::param(std::string_view name) const {
    auto raw = detail::try_request_param(*storage_, name);
    if (!raw) {
        return tl::unexpected(std::move(raw).error());
    }
    return parse_typed<t_type>(name, *raw, detail::request_param_source::param);
}

template <std::same_as<bool> t_type>
inline tl::expected<std::optional<bool>, request_param_error> context_request::param(std::string_view name) const {
    auto raw = detail::try_request_param(*storage_, name);
    if (!raw) {
        return tl::unexpected(std::move(raw).error());
    }
    return parse_typed<bool>(name, *raw, detail::request_param_source::param);
}

template <std::floating_point t_type>
    requires std::same_as<t_type, std::remove_cv_t<t_type>>
inline tl::expected<std::optional<t_type>, request_param_error> context_request::param(std::string_view name) const {
    auto raw = detail::try_request_param(*storage_, name);
    if (!raw) {
        return tl::unexpected(std::move(raw).error());
    }
    return parse_typed<t_type>(name, *raw, detail::request_param_source::param);
}

}  // namespace ruvia
