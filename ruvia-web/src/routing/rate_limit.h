#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_error.h"
#include "ruvia/ip_address.h"
#include "ruvia/rate_limiting.h"

// Worker-local sliding-window rate limiting: client keys, the per-worker
// table, the 429 rejection carried through error dispatch, and its headers.
namespace ruvia::detail {

enum class route_rate_limit_presence : std::uint8_t {
    absent,
    present,
};

// The counter family a decision consumes: the route a rule guards and the rule
// declaration itself, so stacked rules on one route each keep their own count
// and window.
struct rate_limit_bucket_key final {
    std::uintptr_t route_{0};
    std::uintptr_t rule_{0};

    friend constexpr bool operator==(const rate_limit_bucket_key&, const rate_limit_bucket_key&) noexcept = default;
};

inline constexpr rate_limit_bucket_key default_rate_limit_scope{.route_ = 1};

// A request table never accepts arbitrary strings. Only the standalone
// limiter needs space for user keys and reports counters on success.
enum class rate_limit_use : std::uint8_t {
    request,
    standalone,
};

inline constexpr std::size_t scoped_address_bytes = 16 + sizeof(std::uint32_t);

struct rate_limit_window final {
    std::chrono::steady_clock::time_point window_start_{};
    // Two windows must elapse before a different key can reclaim the slot.
    std::uint64_t stale_after_ms_{0};
    std::size_t current_count_{0};
    std::size_t previous_count_{0};
};

template <rate_limit_use use>
class rate_limit_table final {
public:
    explicit rate_limit_table(std::size_t capacity);

    [[nodiscard]] std::size_t capacity() const noexcept {
        return slots_.size();
    }

    [[nodiscard]] rate_limit_decision decide(rate_limit_bucket_key scope, std::string_view key, const rate_limit_rule& rule, std::chrono::steady_clock::time_point now) noexcept;

private:
    static constexpr std::size_t key_capacity = use == rate_limit_use::request ? scoped_address_bytes : 64;
    static constexpr std::uint8_t hashed_key_sentinel = 0xff;
    struct slot final {
        // Zero marks an empty slot. Hash hits still compare the full identity.
        std::uint64_t key_hash_{0};
        rate_limit_window window_{};
        rate_limit_bucket_key scope_{};
        std::uint8_t key_size_{0};
        std::array<char, key_capacity> key_{};
    };
    static_assert(sizeof(slot) <= (use == rate_limit_use::request ? 80U : 128U));

    std::vector<slot> slots_;
    std::array<std::uint64_t, 2> hash_key_{};
    std::conditional_t<use == rate_limit_use::standalone, std::array<std::byte, 32>, std::monostate> digest_key_{};
};

// The one validation of a configured app-wide or router-wide rule: a
// positive limit and window, a known overflow policy and a power-of-two
// table capacity. Throws std::invalid_argument.
void validate_rate_limit_config(const rate_limit_config& config);

// One sliding-window table owned and accessed by exactly one
// web_worker_runtime worker. Startup allocates every slot;
// request-path lookup mutates ordinary worker-local state and performs no
// allocation, locking, atomics, or cross-thread coordination. Keys are (route
// scope, rule declaration, normalized remote address). Home slots come from a
// keyed hash whose key each table draws at startup, so which keys share a
// probe window cannot be computed offline to lock a victim out or to escape
// counting.
class rate_limiter final {
public:
    rate_limiter(std::optional<rate_limit_rule> default_rule_per_worker, route_rate_limit_presence route_rules, std::size_t capacity_value);

    rate_limiter(const rate_limiter&) = delete;
    rate_limiter& operator=(const rate_limiter&) = delete;

    // Owner thread: adopts storage preallocated for the first routed listener.
    // An already active table, including global-rate-limit counters, is kept.
    void adopt_route_storage(rate_limiter& prepared) noexcept;

    [[nodiscard]] const std::optional<rate_limit_rule>& default_rule() const& noexcept RUVIA_LIFETIMEBOUND {
        return default_rule_per_worker_;
    }
    const std::optional<rate_limit_rule>& default_rule() const&& = delete;

    // Only refusals need to carry a decision to the response path.
    [[nodiscard]] std::optional<rate_limit_decision> admit(rate_limit_bucket_key scope, const ip_address& client, const rate_limit_rule& rule, std::chrono::steady_clock::time_point now) noexcept;

private:
    std::optional<rate_limit_rule> default_rule_per_worker_;
    rate_limit_table<rate_limit_use::request> table_;
};

// The instant a request's rate-limit decisions are made for: the arrival its
// owner recorded (test_app supplies one), else a steady-clock reading taken
// only once a rule is actually consulted.
[[nodiscard]] inline std::chrono::steady_clock::time_point rate_limit_instant(const std::optional<std::chrono::steady_clock::time_point>& arrival) noexcept {
    return arrival.has_value() ? *arrival : std::chrono::steady_clock::now();
}

[[nodiscard]] inline std::optional<rate_limit_decision> decide_request_rate_limit(rate_limiter* limiter, const ip_address& client_address, const std::optional<std::chrono::steady_clock::time_point>& arrival) noexcept {
    if (limiter == nullptr || !limiter->default_rule()) {
        return std::nullopt;
    }
    return limiter->admit(default_rate_limit_scope, client_address, *limiter->default_rule(), rate_limit_instant(arrival));
}

inline constexpr static_text rate_limit_error_code{"too_many_requests"};
[[nodiscard]] http_error_view rate_limit_rejection_error() noexcept;

}  // namespace ruvia::detail
