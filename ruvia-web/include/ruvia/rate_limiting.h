#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_response.h"
#include "ruvia/ip_address.h"
#include "ruvia/middleware.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"

namespace ruvia {

// Buffer capacity required by format_rate_limit_address_key ("v6s/" + 32 hex
// digits + '/' + up to 10 scope digits).
inline constexpr std::size_t rate_limit_key_buffer_bytes = 48;
// Each worker preallocates this many sliding-window key entries when either
// the app-wide default rule or a route-specific rate-limit middleware is
// present. A key probes a bounded run of entries from its hash position; a
// key whose run holds only live entries of other keys takes the rule's
// overflow policy even when other parts of the table are free. An entry stays
// live until two of its key's windows have passed without a request.
inline constexpr std::size_t default_rate_limit_capacity_per_worker = 8192;

enum class rate_limit_overflow_policy : std::uint8_t {
    deny,
    allow,
};

// Per-worker, per-address sliding-window rule. Configuration remains a plain
// value; each owner validates it once before publishing runtime state.
// Each key's windows start at its first request and follow one another. A
// request is admitted while
//     previous * (unelapsed fraction of the current window) + current
// stays below max_requests_, where current and previous count the requests
// admitted in the current and the preceding window (a gap of two or more
// windows leaves previous at zero). The previous window's count fades out
// instead of vanishing at the boundary, so a client cannot spend one budget
// at the end of a window and a second right after it. Refused requests are
// not counted. A refusal's Retry-After is the earliest whole second at which
// the estimate admits again; X-RateLimit-Reset is when it has fallen to zero.
// Both app-wide and route rules key on the resolved client address: unscoped
// IPv6 shares a /64 budget, IPv4-mapped IPv6 shares its dotted IPv4 host budget,
// and scoped IPv6 keys on its full address plus numeric scope. Equivalent
// accepted IPv6 spellings do not create additional budgets.
struct rate_limit_rule final {
    std::size_t max_requests_{0};
    std::chrono::milliseconds window_{0};
    rate_limit_overflow_policy overflow_policy_{rate_limit_overflow_policy::deny};
};

struct rate_limit_config final {
    rate_limit_rule rule_{};
    std::size_t capacity_per_worker_{default_rate_limit_capacity_per_worker};
};

// Normalizes a client IP address into its per-client rate-limit key:
// - IPv4 and IPv4-mapped IPv6 share the canonical dotted IPv4 host key;
// - Unscoped IPv6 is grouped by its /64 network prefix ("v6/<16 hex>");
// - Scoped IPv6 keys on its full 128-bit address and numeric scope ("v6s/<32 hex>/<scope>").
[[nodiscard]] std::string_view format_rate_limit_address_key(const ip_address& address, std::span<char, rate_limit_key_buffer_bytes> buffer RUVIA_LIFETIMEBOUND) noexcept;
// Unrecognized text is returned unchanged, borrowing address instead of buffer.
[[nodiscard]] std::string_view format_rate_limit_address_key(borrowed_text address RUVIA_LIFETIMEBOUND, std::span<char, rate_limit_key_buffer_bytes> buffer RUVIA_LIFETIMEBOUND) noexcept;

struct rate_limit_decision final {
    bool allowed_{true};
    std::size_t limit_{0};
    std::size_t remaining_{0};
    std::uint64_t retry_after_ms_{0};
    std::uint64_t reset_after_ms_{0};

    [[nodiscard]] constexpr bool allowed() const noexcept {
        return allowed_;
    }
    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return allowed_;
    }
    [[nodiscard]] constexpr std::size_t limit() const noexcept {
        return limit_;
    }
    [[nodiscard]] constexpr std::size_t remaining() const noexcept {
        return remaining_;
    }
    [[nodiscard]] constexpr std::uint64_t retry_after_ms() const noexcept {
        return retry_after_ms_;
    }
    [[nodiscard]] constexpr std::uint64_t reset_after_ms() const noexcept {
        return reset_after_ms_;
    }
    [[nodiscard]] constexpr std::uint64_t retry_after_seconds() const noexcept {
        return retry_after_ms_ / 1000U + (retry_after_ms_ % 1000U == 0U ? 0U : 1U);
    }
    [[nodiscard]] constexpr std::uint64_t reset_after_seconds() const noexcept {
        return reset_after_ms_ / 1000U + (reset_after_ms_ % 1000U == 0U ? 0U : 1U);
    }

    friend constexpr bool operator==(const rate_limit_decision&, const rate_limit_decision&) noexcept = default;
};

class context_response_editor;
class context_response_overrides;

void apply_rate_limit_headers(http_response& response, const rate_limit_decision& decision);
void apply_rate_limit_headers(context_response_editor& response, const rate_limit_decision& decision);
void apply_rate_limit_headers(context_response_overrides& response, const rate_limit_decision& decision);

namespace detail {
[[nodiscard]] constexpr bool valid_rate_limit_overflow_policy(rate_limit_overflow_policy policy) noexcept {
    return policy == rate_limit_overflow_policy::deny || policy == rate_limit_overflow_policy::allow;
}
}  // namespace detail

// Single-worker SipHash-1-3 sliding-window rate limiter table. Preallocates a
// power-of-two slot array at construction and performs zero allocations or
// locks on the decision path.
class sliding_window_rate_limiter final {
public:
    explicit sliding_window_rate_limiter(const rate_limit_config& config);
    explicit sliding_window_rate_limiter(std::size_t capacity_per_worker = default_rate_limit_capacity_per_worker);
    sliding_window_rate_limiter(const sliding_window_rate_limiter&) = delete;
    sliding_window_rate_limiter& operator=(const sliding_window_rate_limiter&) = delete;
    sliding_window_rate_limiter(sliding_window_rate_limiter&&) noexcept;
    sliding_window_rate_limiter& operator=(sliding_window_rate_limiter&&) noexcept;
    ~sliding_window_rate_limiter();

    [[nodiscard]] bool has_default_rule() const noexcept;
    [[nodiscard]] std::size_t capacity() const noexcept;

    [[nodiscard]] rate_limit_decision decide(std::string_view key, std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());
    [[nodiscard]] rate_limit_decision decide(const ip_address& address, std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());

    // Reusing a scope keeps the key's counts. The supplied rule determines
    // admission, retry time and how long the slot remains live.
    [[nodiscard]] rate_limit_decision decide(std::string_view key, const rate_limit_rule& rule, std::uintptr_t scope = 1, std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());
    [[nodiscard]] rate_limit_decision decide(const ip_address& address, const rate_limit_rule& rule, std::uintptr_t scope = 1, std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());

private:
    struct state;
    std::unique_ptr<state> impl_;
};

// Thread-safe cross-worker sliding-window rate limiter keyed on arbitrary
// business identifiers (such as username, email, API key, or tenant ID).
// Guards a fixed-capacity SipHash-1-3 sliding-window table with a short
// non-blocking mutex; safe to share across all workers via shared_ptr.
class keyed_sliding_window_rate_limiter final {
public:
    explicit keyed_sliding_window_rate_limiter(const rate_limit_config& config);
    explicit keyed_sliding_window_rate_limiter(std::size_t capacity = default_rate_limit_capacity_per_worker);
    keyed_sliding_window_rate_limiter(const keyed_sliding_window_rate_limiter&) = delete;
    keyed_sliding_window_rate_limiter& operator=(const keyed_sliding_window_rate_limiter&) = delete;
    keyed_sliding_window_rate_limiter(keyed_sliding_window_rate_limiter&&) = delete;
    keyed_sliding_window_rate_limiter& operator=(keyed_sliding_window_rate_limiter&&) = delete;
    ~keyed_sliding_window_rate_limiter();

    [[nodiscard]] bool has_default_rule() const noexcept;
    [[nodiscard]] std::size_t capacity() const noexcept;

    [[nodiscard]] rate_limit_decision decide(std::string_view key, std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());
    [[nodiscard]] rate_limit_decision decide(std::string_view key, const rate_limit_rule& rule, std::uintptr_t scope = 1, std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());

private:
    mutable std::mutex mutex_;
    sliding_window_rate_limiter limiter_;
};
enum class rate_limit_scope_mode : std::uint8_t {
    per_route,
    shared,
};

struct rate_limit_options final {
    std::size_t max_requests_{0};
    std::size_t rps_{0};
    timeout_duration window_{std::chrono::seconds(1)};
    rate_limit_overflow_policy overflow_policy_{rate_limit_overflow_policy::deny};
    rate_limit_scope_mode scope_{rate_limit_scope_mode::per_route};
};

namespace detail {
[[nodiscard]] rate_limit_rule make_rate_limit_rule(const rate_limit_options& options);
[[nodiscard]] rate_limit_rule validate_route_rate_limit_rule(const rate_limit_rule& rule);
[[nodiscard]] constexpr bool valid_rate_limit_scope_mode(rate_limit_scope_mode scope) noexcept {
    return scope == rate_limit_scope_mode::per_route || scope == rate_limit_scope_mode::shared;
}
// `declaration` identifies the rule's declaration: stacked rules on one route
// each count in their own window. When `shared_scope` is true, every route
// inheriting the same rule shares a single counter bucket per worker and client
// address instead of isolating per route. Returns the refusal decision when rejected.
[[nodiscard]] std::optional<rate_limit_decision> check_route_rate_limit(context& context_value, const void* declaration, const rate_limit_rule& rule, bool shared_scope = false) noexcept;
[[nodiscard]] task<void> respond_rate_limit_rejected(context& context_value, rate_limit_decision decision);

}  // namespace detail

// A per-route or group-shared rate limit, configurable either via template arguments:
//     ruvia::rate_limit<10, 1000>{}
// or as a parameterized middleware value instance on a route or group:
//     routes.get("/login", handler, ruvia::rate_limit({.rps_ = 5}));
//     auto api = routes.group("/api", ruvia::rate_limit({.rps_ = 20, .scope_ = ruvia::rate_limit_scope_mode::shared}));
//
// Each declaration counts independently per route (or across all routes in a
// group when `scope_ == rate_limit_scope_mode::shared`) and client address using
// the same sliding-window estimate as application::rate_limit(); both apply, so
// the stricter wins. A refused request triggers respond_error (429 through
// on_error) with Retry-After and X-RateLimit-* headers.
template <std::size_t max_requests = 0, std::int64_t window_ms = 0, rate_limit_overflow_policy overflow_policy = rate_limit_overflow_policy::deny>
class rate_limit final {
public:
    static_assert((max_requests == 0 && window_ms == 0) || (max_requests > 0 && window_ms > 0), "route rate limit max_requests and window_ms must both be greater than 0");
    static_assert(detail::valid_rate_limit_overflow_policy(overflow_policy), "invalid route rate limit overflow policy");

    static constexpr bool ruvia_uses_route_rate_limit = true;

    constexpr rate_limit() noexcept
        requires(max_requests > 0 && window_ms > 0)
        :
        rule_{
            .max_requests_ = max_requests,
            .window_ = std::chrono::milliseconds(window_ms),
            .overflow_policy_ = overflow_policy,
        } {}

    explicit rate_limit(rate_limit_options options)
        requires(max_requests == 0 && window_ms == 0)
        :
        rule_(detail::make_rate_limit_rule(options)),
        shared_scope_(options.scope_ == rate_limit_scope_mode::shared ? std::make_shared<const std::uint8_t>(0) : nullptr) {}

    explicit rate_limit(rate_limit_rule rule, rate_limit_scope_mode scope = rate_limit_scope_mode::per_route)
        requires(max_requests == 0 && window_ms == 0)
        :
        rule_(detail::validate_route_rate_limit_rule(rule)),
        shared_scope_(scope == rate_limit_scope_mode::shared ? std::make_shared<const std::uint8_t>(0) : nullptr) {
        if (!detail::valid_rate_limit_scope_mode(scope)) {
            throw std::invalid_argument("rate limit scope mode is invalid");
        }
    }

    [[nodiscard]] task<void> invoke(context& context_value, next& next_value) {
        const void* const declaration = shared_scope_ ? static_cast<const void*>(shared_scope_.get()) : static_cast<const void*>(this);
        if (const auto rejection = detail::check_route_rate_limit(context_value, declaration, rule_, shared_scope_ != nullptr)) {
            co_await detail::respond_rate_limit_rejected(context_value, *rejection);
            co_return;
        }
        co_await next_value();
    }

private:
    rate_limit_rule rule_;
    std::shared_ptr<const std::uint8_t> shared_scope_{};
};

rate_limit(rate_limit_options) -> rate_limit<0, 0, rate_limit_overflow_policy::deny>;
rate_limit(rate_limit_rule, rate_limit_scope_mode = rate_limit_scope_mode::per_route) -> rate_limit<0, 0, rate_limit_overflow_policy::deny>;

}  // namespace ruvia
