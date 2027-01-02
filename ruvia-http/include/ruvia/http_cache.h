#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_header_views.h"

namespace ruvia {

namespace detail {
struct targeted_cache_control_access;
}  // namespace detail

enum class cache_control_directive : std::uint16_t {
    no_store = 1U << 0,
    no_cache = 1U << 1,
    no_transform = 1U << 2,
    must_revalidate = 1U << 3,
    proxy_revalidate = 1U << 4,
    private_ = 1U << 5,
    public_ = 1U << 6,
    immutable = 1U << 7,
    only_if_cached = 1U << 8,
    max_stale_any = 1U << 9,
    private_unqualified = 1U << 10,
    no_cache_unqualified = 1U << 11,
    must_understand = 1U << 12,
};

// Parsed HTTP Cache-Control directives (RFC 9111 section 5.2). Unknown directives are ignored.
// Boolean directives are queried by directive enum; delta-seconds directives are optional (absent = not present).
// This type reports wire directives only; cache freshness and reuse policy belong to the caller.
class cache_control final {
public:
    [[nodiscard]] constexpr bool has(cache_control_directive directive) const noexcept {
        const auto mask = static_cast<std::uint16_t>(directive);
        return mask != 0U && (mask & (mask - 1U)) == 0U && (directives_ & mask) != 0U;
    }

    [[nodiscard]] constexpr bool no_store() const noexcept {
        return has(cache_control_directive::no_store);
    }
    [[nodiscard]] constexpr bool no_cache() const noexcept {
        return has(cache_control_directive::no_cache);
    }
    [[nodiscard]] constexpr bool no_transform() const noexcept {
        return has(cache_control_directive::no_transform);
    }
    [[nodiscard]] constexpr bool must_revalidate() const noexcept {
        return has(cache_control_directive::must_revalidate);
    }
    // Only the caller knows whether it implements the status code's caching
    // requirements. Preserve any accompanying no-store (RFC 9111 §5.2.2.3).
    [[nodiscard]] constexpr bool must_understand() const noexcept {
        return has(cache_control_directive::must_understand);
    }
    [[nodiscard]] constexpr bool proxy_revalidate() const noexcept {
        return has(cache_control_directive::proxy_revalidate);
    }
    [[nodiscard]] constexpr bool is_private() const noexcept {
        return has(cache_control_directive::private_);
    }
    [[nodiscard]] constexpr bool is_unqualified_private() const noexcept {
        return has(cache_control_directive::private_unqualified);
    }
    [[nodiscard]] constexpr bool is_field_qualified_private() const noexcept {
        return is_private() && !is_unqualified_private();
    }
    [[nodiscard]] constexpr bool is_unqualified_no_cache() const noexcept {
        return has(cache_control_directive::no_cache_unqualified);
    }
    [[nodiscard]] constexpr bool is_field_qualified_no_cache() const noexcept {
        return no_cache() && !is_unqualified_no_cache();
    }
    [[nodiscard]] constexpr bool is_public() const noexcept {
        return has(cache_control_directive::public_);
    }
    [[nodiscard]] constexpr bool immutable() const noexcept {
        return has(cache_control_directive::immutable);
    }
    [[nodiscard]] constexpr bool only_if_cached() const noexcept {
        return has(cache_control_directive::only_if_cached);
    }
    [[nodiscard]] constexpr bool max_stale_any() const noexcept {
        return has(cache_control_directive::max_stale_any);
    }

    [[nodiscard]] constexpr std::optional<std::uint64_t> max_age() const noexcept {
        return max_age_;
    }

    [[nodiscard]] constexpr std::optional<std::uint64_t> max_stale() const noexcept {
        return max_stale_;
    }

    [[nodiscard]] constexpr std::optional<std::uint64_t> min_fresh() const noexcept {
        return min_fresh_;
    }

    [[nodiscard]] constexpr std::optional<std::uint64_t> s_maxage() const noexcept {
        return s_max_age_;
    }

    [[nodiscard]] constexpr std::optional<std::uint64_t> stale_while_revalidate() const noexcept {
        return stale_while_revalidate_;
    }

    [[nodiscard]] constexpr std::optional<std::uint64_t> stale_if_error() const noexcept {
        return stale_if_error_;
    }

    [[nodiscard]] constexpr std::size_t private_field_count() const noexcept {
        return is_unqualified_private() ? 0U : private_fields_.count_;
    }
    [[nodiscard]] constexpr std::string_view private_field(std::size_t index) const& noexcept RUVIA_LIFETIMEBOUND {
        return is_unqualified_private() ? std::string_view{} : private_fields_.at(index);
    }
    std::string_view private_field(std::size_t) const&& = delete;
    [[nodiscard]] bool has_private_field(std::string_view field_name) const noexcept;

    [[nodiscard]] constexpr std::size_t no_cache_field_count() const noexcept {
        return is_unqualified_no_cache() ? 0U : no_cache_fields_.count_;
    }
    [[nodiscard]] constexpr std::string_view no_cache_field(std::size_t index) const& noexcept RUVIA_LIFETIMEBOUND {
        return is_unqualified_no_cache() ? std::string_view{} : no_cache_fields_.at(index);
    }
    std::string_view no_cache_field(std::size_t) const&& = delete;
    [[nodiscard]] bool has_no_cache_field(std::string_view field_name) const noexcept;

private:
    friend class cache_control_field_parser;
    friend struct detail::targeted_cache_control_access;
    friend std::optional<cache_control> parse_targeted_cache_control(std::string_view value) noexcept;

    static constexpr std::size_t max_nominated_fields = 16;
    static constexpr std::size_t max_nominated_field_bytes = 256;

    struct nominated_field_set final {
        std::array<char, max_nominated_field_bytes> storage_{};
        std::array<std::uint16_t, max_nominated_fields> offsets_{};
        std::array<std::uint8_t, max_nominated_fields> lengths_{};
        std::uint16_t storage_used_{0};
        std::uint8_t count_{0};

        constexpr void clear() noexcept {
            storage_used_ = 0;
            count_ = 0;
        }

        [[nodiscard]] constexpr std::string_view at(std::size_t index) const noexcept {
            if (index >= count_) {
                return {};
            }
            return std::string_view(storage_.data() + offsets_[index], lengths_[index]);
        }

        [[nodiscard]] bool contains(std::string_view field_name) const noexcept;
        [[nodiscard]] bool add_lowercase(std::string_view field_name) noexcept;
    };

    constexpr void set(cache_control_directive directive) noexcept {
        directives_ |= static_cast<std::uint16_t>(directive);
    }
    constexpr void clear_directive(cache_control_directive directive) noexcept {
        directives_ &= static_cast<std::uint16_t>(~static_cast<std::uint16_t>(directive));
    }

    std::uint16_t directives_{0};
    std::optional<std::uint64_t> max_age_;
    std::optional<std::uint64_t> max_stale_;
    std::optional<std::uint64_t> min_fresh_;
    std::optional<std::uint64_t> s_max_age_;
    std::optional<std::uint64_t> stale_while_revalidate_;
    std::optional<std::uint64_t> stale_if_error_;
    nominated_field_set private_fields_{};
    nominated_field_set no_cache_fields_{};
};

// Incrementally parses every Cache-Control field line as one logical directive
// list (RFC 9110 section 5.2). State spans updates so duplicate freshness
// directives keep the first occurrence even when they appear on different lines.
class cache_control_field_parser final {
public:
    void update(std::string_view field_value) noexcept;
    void reset() noexcept {
        *this = {};
    }

    [[nodiscard]] const cache_control& control() const& noexcept RUVIA_LIFETIMEBOUND {
        return value_;
    }
    const cache_control& control() const&& = delete;
    [[nodiscard]] cache_control take_control() && noexcept {
        auto result = std::move(value_);
        reset();
        return result;
    }
    cache_control take_control() & = delete;

private:
    cache_control value_;
    cache_control_directive pending_directive_{};
    bool quoted_{false};
    bool saw_field_name_{false};
    bool max_age_seen_{false};
    bool max_stale_seen_{false};
    bool min_fresh_seen_{false};
    bool s_max_age_seen_{false};
    bool stale_while_revalidate_seen_{false};
    bool stale_if_error_seen_{false};
};

struct targeted_cache_control_selection final {
    cache_control control_{};
    std::string_view selected_header_{};
    bool targeted_{false};
};

// Parse a Cache-Control field value (a single line, or several joined by
// commas), or every Cache-Control line of a header block.
[[nodiscard]] cache_control parse_cache_control(std::string_view value) noexcept;
[[nodiscard]] cache_control parse_cache_control(const http_header_range_view& headers) noexcept;

// RFC 9213 Targeted HTTP Cache Control (e.g. CDN-Cache-Control).
// Parses an RFC 9651 Structured Field Dictionary of response directives;
// request-only directives are ignored. Returns std::nullopt when absent,
// empty, or syntactically invalid per RFC 9213 §2.1.
[[nodiscard]] std::optional<cache_control> parse_targeted_cache_control(std::string_view value) noexcept;
[[nodiscard]] std::optional<cache_control> parse_targeted_cache_control(const http_header_range_view& headers, std::string_view header_name = "CDN-Cache-Control");

// RFC 9213 §2.2 target-list selection: evaluates `target_headers` in priority
// order and returns the first present, valid non-empty targeted policy.
// Cache-Control and Expires are not targeted fields. Only when no targeted
// policy matches does this fall back to standard Cache-Control.
[[nodiscard]] targeted_cache_control_selection resolve_targeted_cache_control(const http_header_range_view& headers, std::span<const borrowed_text> target_headers RUVIA_LIFETIMEBOUND);

// RFC 9111 field-qualified stripping. Rejection (no-store, unqualified
// private, or a nominated protected name) leaves the entire block unchanged.
[[nodiscard]] bool strip_http_cache_private_headers(editable_http_headers headers, const cache_control& control, argument_list<std::string_view> protected_fields = {}) noexcept;
// The no-cache="field1, field2" counterpart: false if `no-store` or
// unqualified `no-cache` forbids reuse without validation.
[[nodiscard]] bool strip_http_cache_no_cache_headers(editable_http_headers headers, const cache_control& control) noexcept;

[[nodiscard]] bool has_http_cache_no_transform(std::string_view field_value) noexcept;
[[nodiscard]] bool has_http_cache_no_transform(const http_header_range_view& headers) noexcept;

// Rewrites only max-age, preserving s-maxage and every other directive.
// nullopt removes max-age without imposing a browser freshness lifetime.
[[nodiscard]] std::string rewrite_http_cache_control_max_age(std::string_view field_value, std::optional<std::uint64_t> client_max_age);
[[nodiscard]] std::string rewrite_http_cache_control_max_age(const http_header_range_view& headers, std::optional<std::uint64_t> client_max_age);
// Replaces Cache-Control atomically and clears Expires only when setting a TTL.
void rewrite_http_response_cache_max_age(editable_http_headers response_headers, std::optional<std::uint64_t> client_max_age);

// Parsed multi-line Vary specification (RFC 9111 section 4.1). Field names are
// normalized to lowercase, deduplicated, and sorted in fixed ASCII order.
class http_vary_spec final {
public:
    http_vary_spec() noexcept = default;
    http_vary_spec(const http_vary_spec&) = default;
    http_vary_spec(http_vary_spec&&) = default;
    http_vary_spec& operator=(const http_vary_spec& other);
    http_vary_spec& operator=(http_vary_spec&&) noexcept = default;

    void update(std::string_view field_value);
    void update_headers(const http_header_range_view& headers);
    void reset() noexcept {
        field_names_.clear();
        wildcard_ = false;
    }

    [[nodiscard]] constexpr bool is_wildcard() const noexcept {
        return wildcard_;
    }
    [[nodiscard]] bool empty() const noexcept {
        return !wildcard_ && field_names_.empty();
    }
    [[nodiscard]] std::span<const std::string> field_names() const& noexcept RUVIA_LIFETIMEBOUND {
        return field_names_;
    }
    std::span<const std::string> field_names() const&& = delete;
    [[nodiscard]] std::vector<std::string> take_field_names() && noexcept {
        wildcard_ = false;
        return std::exchange(field_names_, {});
    }

private:
    std::vector<std::string> field_names_;
    bool wildcard_{false};
};

[[nodiscard]] http_vary_spec parse_http_vary(std::string_view field_value);
[[nodiscard]] http_vary_spec parse_http_vary(const http_header_range_view& headers);

// Normalizes the request header values nominated by `vary` in canonical field
// order. Wildcards, invalid field bytes and unterminated quoted strings
// in negotiation fields prevent key generation and matching.
[[nodiscard]] std::optional<std::string> format_http_vary_cache_key(const http_vary_spec& vary, const http_header_range_view& request_headers);

[[nodiscard]] bool http_vary_requests_match(const http_vary_spec& vary, const http_header_range_view& first_request, const http_header_range_view& second_request) noexcept;

// RFC 9111 section 4.2.3 Age calculation.
struct http_cache_age_input final {
    std::optional<std::time_t> date_value_{};
    std::optional<std::uint64_t> age_value_{};
    std::time_t request_time_{0};
    std::time_t response_time_{0};
    std::time_t now_{0};
};

// RFC 9111 section 5.1: parse the first Age member and discard any others.
[[nodiscard]] std::optional<std::uint64_t> parse_http_age(std::string_view field_value) noexcept;

[[nodiscard]] constexpr std::uint64_t compute_http_cache_age(const http_cache_age_input& input) noexcept {
    const std::uint64_t apparent_age = (input.date_value_.has_value() && input.response_time_ > *input.date_value_) ? static_cast<std::uint64_t>(input.response_time_) - static_cast<std::uint64_t>(*input.date_value_) : 0U;
    const std::uint64_t response_delay = input.response_time_ > input.request_time_ ? static_cast<std::uint64_t>(input.response_time_) - static_cast<std::uint64_t>(input.request_time_) : 0U;
    const std::uint64_t corrected_age_value = saturating_add(input.age_value_.value_or(0U), response_delay);
    const std::uint64_t corrected_initial_age = (std::max)(apparent_age, corrected_age_value);
    const std::uint64_t resident_time = input.now_ > input.response_time_ ? static_cast<std::uint64_t>(input.now_) - static_cast<std::uint64_t>(input.response_time_) : 0U;
    return saturating_add(corrected_initial_age, resident_time);
}

[[nodiscard]] constexpr std::uint64_t compute_http_cache_age(std::optional<std::time_t> date_value, std::optional<std::uint64_t> age_value, std::time_t request_time, std::time_t response_time, std::time_t now) noexcept {
    return compute_http_cache_age(http_cache_age_input{
        .date_value_ = date_value,
        .age_value_ = age_value,
        .request_time_ = request_time,
        .response_time_ = response_time,
        .now_ = now,
    });
}

[[nodiscard]] std::uint64_t compute_http_cache_age(const http_header_range_view& response_headers, std::time_t request_time, std::time_t response_time, std::time_t now) noexcept;

// Fields excluded by this library when preparing a 304 for sending
// (RFC 9110 section 15.4.5). This is not the cache freshening filter.
[[nodiscard]] bool is_http_304_forbidden_header(std::string_view field_name) noexcept;

void sanitize_http_304_response_headers(editable_http_headers headers) noexcept;

enum class http_cache_validator_match : std::uint8_t { none,
    unvalidated,
    weak,
    strong };

// RFC 9111 section 4.3.4: either a matching strong tag or a shared strong
// Last-Modified (Date at least 60 seconds later in both responses) identifies
// the stored response, even if the other validator changes. Invalid or repeated
// tags reject the update. A weak tag match cannot override a strong validator.
// With no new ETag or strong date, a matching Last-Modified is weak:
// only the most recent matching stored response is eligible for update.
// An explicitly supplied Content-Encoding must match the stored coding stack;
// its absence in a 304 preserves the stored coding.
[[nodiscard]] http_cache_validator_match match_http_cache_validators(const http_header_range_view& cached_headers, const http_header_range_view& validating_headers, std::optional<std::time_t> rfc850_reference = std::nullopt) noexcept;

// Returns false without mutation when validators, encoding, or Connection
// syntax do not match. Otherwise atomically replaces eligible stored fields.
// Content-Language and Content-Disposition can change without altering the body
// (RFC 9111 sections 3.2 and 4.3.4).
// The RFC 850 reference applies to both responses, as in match_http_cache_validators.
// Inputs may alias wholly or in part. No CDN policy is inferred.
[[nodiscard]] bool merge_http_304_response_headers(editable_http_headers cached_headers, const http_header_range_view& not_modified_headers, std::optional<std::time_t> rfc850_reference = std::nullopt);

// Reuses representation ETag semantics when a cache transforms content coding.
// Invalid or repeated tags reject without mutation; absence is a no-op success.
[[nodiscard]] bool weaken_http_cache_etag(editable_http_headers headers);

}  // namespace ruvia
