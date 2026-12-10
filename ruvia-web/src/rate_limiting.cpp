#include "ruvia/rate_limiting.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "context_access.h"
#include "rate_limit.h"
#include "ruvia/context.h"
#include "ruvia/crypto.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_error.h"
#include "ruvia/http_response.h"
#include "ruvia/ip_address.h"
#include "ruvia/timeout_duration.h"

namespace ruvia::detail {

namespace {

constexpr std::uint64_t empty_hash = 0;
constexpr rate_limit_scope default_scope{.route_ = 1};
constexpr std::uintptr_t fallback_route_scope = 2;

[[nodiscard]] rate_limit_hash_key random_hash_key() {
    rate_limit_hash_key key{};
    if (!fill_random_bytes(std::as_writable_bytes(std::span(key)))) {
        throw std::runtime_error("rate limit hash key generation failed");
    }
    return key;
}

[[nodiscard]] std::uint64_t load_little_endian(std::span<const std::byte> bytes) noexcept {
    if constexpr (std::endian::native == std::endian::little) {
        if (bytes.size() == 8) {
            std::uint64_t value = 0;
            std::memcpy(&value, bytes.data(), 8);
            return value;
        }
    }
    std::uint64_t value = 0;
    for (std::size_t index = 0; index < bytes.size(); ++index) {
        value |= std::to_integer<std::uint64_t>(bytes[index]) << (8 * index);
    }
    return value;
}

struct siphash_state final {
    std::uint64_t v0_;
    std::uint64_t v1_;
    std::uint64_t v2_;
    std::uint64_t v3_;

    void round() noexcept {
        v0_ += v1_;
        v1_ = std::rotl(v1_, 13);
        v1_ ^= v0_;
        v0_ = std::rotl(v0_, 32);
        v2_ += v3_;
        v3_ = std::rotl(v3_, 16);
        v3_ ^= v2_;
        v0_ += v3_;
        v3_ = std::rotl(v3_, 21);
        v3_ ^= v0_;
        v2_ += v1_;
        v1_ = std::rotl(v1_, 17);
        v1_ ^= v2_;
        v2_ = std::rotl(v2_, 32);
    }

    void compress(std::uint64_t word) noexcept {
        v3_ ^= word;
        round();
        v0_ ^= word;
    }
};

// SipHash-1-3: the keyed PRF behind Rust's std hasher, the grade of keyed hash
// pingora-limits places its counters with. Streams `(scope.route_, scope.rule_,
// key)` directly without copying into an intermediate stack buffer.
[[nodiscard]] std::uint64_t key_hash(const rate_limit_hash_key& hash_key, rate_limit_scope scope, std::string_view key) noexcept {
    siphash_state state{
        .v0_ = hash_key[0] ^ 0x736f6d6570736575ULL,
        .v1_ = hash_key[1] ^ 0x646f72616e646f6dULL,
        .v2_ = hash_key[0] ^ 0x6c7967656e657261ULL,
        .v3_ = hash_key[1] ^ 0x7465646279746573ULL,
    };
    state.compress(static_cast<std::uint64_t>(scope.route_));
    state.compress(static_cast<std::uint64_t>(scope.rule_));
    const auto key_bytes = std::as_bytes(std::span(key));
    const auto whole_words = key.size() - key.size() % 8;
    for (std::size_t offset = 0; offset < whole_words; offset += 8) {
        state.compress(load_little_endian(key_bytes.subspan(offset, 8)));
    }
    const auto total_size = 16U + key.size();
    state.compress((static_cast<std::uint64_t>(total_size) << 56) | load_little_endian(key_bytes.subspan(whole_words)));
    state.v2_ ^= 0xff;
    state.round();
    state.round();
    state.round();
    const auto hash = state.v0_ ^ state.v1_ ^ state.v2_ ^ state.v3_;
    return hash == empty_hash ? 1 : hash;
}

// An unsigned 128-bit value, high word first so the defaulted ordering is the
// numeric one. The estimate's products need it: a count and a window length
// each span the full 64-bit range a rule allows.
struct wide_unsigned final {
    std::uint64_t high_{0};
    std::uint64_t low_{0};

    friend constexpr auto operator<=>(const wide_unsigned&, const wide_unsigned&) noexcept = default;
};

[[nodiscard]] constexpr wide_unsigned multiply_wide(std::uint64_t left, std::uint64_t right) noexcept {
    constexpr std::uint64_t half_mask = 0xffff'ffffULL;
    const auto low_low = (left & half_mask) * (right & half_mask);
    const auto low_high = (left & half_mask) * (right >> 32);
    const auto high_low = (left >> 32) * (right & half_mask);
    const auto high_high = (left >> 32) * (right >> 32);
    const auto middle = (low_low >> 32) + (low_high & half_mask) + (high_low & half_mask);
    return {.high_ = high_high + (low_high >> 32) + (high_low >> 32) + (middle >> 32), .low_ = (middle << 32) | (low_low & half_mask)};
}

// Requires a nonzero value.
[[nodiscard]] constexpr wide_unsigned wide_predecessor(wide_unsigned value) noexcept {
    return value.low_ == 0 ? wide_unsigned{.high_ = value.high_ - 1, .low_ = (std::numeric_limits<std::uint64_t>::max)()} : wide_unsigned{.high_ = value.high_, .low_ = value.low_ - 1};
}

// floor(dividend / divisor). Requires dividend.high_ < divisor, which is
// exactly when the quotient fits 64 bits.
[[nodiscard]] constexpr std::uint64_t divide_wide(wide_unsigned dividend, std::uint64_t divisor) noexcept {
    if (dividend.high_ == 0) {
        return dividend.low_ / divisor;
    }
    auto remainder = dividend.high_;
    std::uint64_t quotient = 0;
    for (int bit = 63; bit >= 0; --bit) {
        // A set top bit makes the shifted remainder 2^64 or more, above any
        // divisor; the wrapping subtraction below still yields the true value.
        const bool carry = (remainder >> 63) != 0;
        remainder = (remainder << 1) | ((dividend.low_ >> bit) & 1U);
        quotient <<= 1;
        if (carry || remainder >= divisor) {
            remainder -= divisor;
            quotient |= 1U;
        }
    }
    return quotient;
}

// Configuration validation and rate_limit's static_assert keep every window
// positive.
[[nodiscard]] std::uint64_t window_length_ms(const rate_limit_rule& rule) noexcept {
    return static_cast<std::uint64_t>(rule.window_.count());
}

// Quantize only the elapsed time, not the window start.
[[nodiscard]] std::uint64_t elapsed_ms(std::chrono::steady_clock::time_point start, std::chrono::steady_clock::time_point now) noexcept {
    if (now <= start) {
        return 0;
    }
    // The distance between ordered time points can exceed the signed tick range.
    using unsigned_ticks = std::chrono::duration<std::uint64_t, std::chrono::steady_clock::period>;
    using unsigned_milliseconds = std::chrono::duration<std::uint64_t, std::milli>;
    const auto ticks = static_cast<std::uint64_t>(now.time_since_epoch().count()) - static_cast<std::uint64_t>(start.time_since_epoch().count());
    return std::chrono::duration_cast<unsigned_milliseconds>(unsigned_ticks{ticks}).count();
}

[[nodiscard]] bool key_equals(const rate_limit_slot& slot, rate_limit_scope scope, std::string_view key, std::uint64_t hash) noexcept {
    return slot.key_hash_ == hash && slot.scope_ == scope && slot.key_size_ == key.size() && std::ranges::equal(key, std::span(slot.key_).first(slot.key_size_));
}

[[nodiscard]] bool stale(const rate_limit_slot& slot, std::chrono::steady_clock::time_point now) noexcept {
    return slot.key_hash_ != empty_hash && elapsed_ms(slot.window_start_, now) >= slot.stale_after_ms_;
}

// Moves the key to the window containing now. After one full window the
// current count becomes the previous one; after two or more neither count is
// inside the trailing window any more, so the key restarts as a new one.
[[nodiscard]] std::uint64_t roll_window(rate_limit_slot& slot, const rate_limit_rule& rule, std::uint64_t window_ms, std::chrono::steady_clock::time_point now) noexcept {
    const auto elapsed = elapsed_ms(slot.window_start_, now);
    if (elapsed < window_ms) {
        return elapsed;
    }
    if (elapsed - window_ms < window_ms) {
        slot.previous_count_ = slot.current_count_;
        slot.current_count_ = 0;
        // The elapsed check guarantees this advance fits before now.
        slot.window_start_ = deadline_after(slot.window_start_, rule.window_);
        // Quantize relative to the new origin, which deadline_after rounds up.
        return elapsed_ms(slot.window_start_, now);
    }
    slot.previous_count_ = 0;
    slot.current_count_ = 0;
    slot.window_start_ = now;
    return 0;
}

// Refusals leave the counts alone, so the estimate only decays: the previous
// count fades out across the current window, and at the boundary the current
// count becomes the previous one. Retry-After is the first millisecond at
// which the admission test passes again; the reset is when the estimate
// reaches zero.
[[nodiscard]] rate_limit_decision refusal(const rate_limit_rule& rule, std::uint64_t previous, std::uint64_t current, std::uint64_t window_ms, std::uint64_t remaining_ms) noexcept {
    const auto limit = static_cast<std::uint64_t>(rule.max_requests_);
    std::uint64_t retry_after_ms = 0;
    if (current >= limit) {
        // The next window opens with previous == limit and passes the test
        // once one millisecond of it has elapsed.
        retry_after_ms = saturating_add(remaining_ms, std::uint64_t{1});
    } else {
        // Refused with room left means previous * remaining >= room * window,
        // so previous > 0 and the largest passing remaining,
        // floor((room * window - 1) / previous), lies below remaining.
        const auto passing_remaining_ms = divide_wide(wide_predecessor(multiply_wide(limit - current, window_ms)), previous);
        retry_after_ms = remaining_ms - passing_remaining_ms;
    }
    // Windows are below 2^63 ms, so this sum and the retry sum above stay exact.
    const auto reset_after_ms = current == 0 ? remaining_ms : saturating_add(remaining_ms, window_ms);
    return {.allowed_ = false, .limit_ = rule.max_requests_, .retry_after_ms_ = retry_after_ms, .reset_after_ms_ = reset_after_ms};
}

}  // namespace

// Compare the weighted estimate against the limit in the scaled domain so
// both admission and the optional remaining budget use the same window.
rate_limit_decision rate_limiter::consume_decision(rate_limit_slot& slot, const rate_limit_rule& rule, std::uint64_t window_ms, std::uint64_t remaining_ms, decision_detail detail) noexcept {
    const auto limit = static_cast<std::uint64_t>(rule.max_requests_);
    const auto previous = static_cast<std::uint64_t>(slot.previous_count_);
    const auto current = static_cast<std::uint64_t>(slot.current_count_);
    const auto prev_weighted = multiply_wide(previous, remaining_ms);
    if (current < limit && prev_weighted < multiply_wide(limit - current, window_ms)) {
        ++slot.current_count_;
        std::size_t remaining_requests = 0;
        const bool report_counters = detail == decision_detail::full_counters;
        if (report_counters) {
            const auto room_after_scaled = multiply_wide(limit - slot.current_count_, window_ms);
            if (prev_weighted < room_after_scaled) {
                // Admission needs a positive margin, not a whole request's
                // worth: the last fractional unit admits one more request.
                const auto room_before_last = wide_predecessor(room_after_scaled);
                const std::uint64_t borrow = room_before_last.low_ < prev_weighted.low_ ? 1U : 0U;
                const wide_unsigned diff{
                    .high_ = room_before_last.high_ - prev_weighted.high_ - borrow,
                    .low_ = room_before_last.low_ - prev_weighted.low_,
                };
                remaining_requests = static_cast<std::size_t>(divide_wide(diff, window_ms)) + 1U;
            }
        }
        return rate_limit_decision{
            .allowed_ = true,
            .limit_ = rule.max_requests_,
            .remaining_ = remaining_requests,
            .retry_after_ms_ = 0,
            .reset_after_ms_ = report_counters ? saturating_add(remaining_ms, window_ms) : 0U,
        };
    }
    return refusal(rule, previous, current, window_ms, remaining_ms);
}

rate_limit_decision rate_limiter::consume_new_key_decision(rate_limit_slot& slot, rate_limit_scope scope, std::string_view key, std::uint64_t hash, const rate_limit_rule& rule, std::chrono::steady_clock::time_point now, decision_detail detail) noexcept {
    slot.scope_ = scope;
    slot.key_hash_ = hash;
    slot.window_start_ = now;
    const auto window_ms = window_length_ms(rule);
    slot.stale_after_ms_ = saturating_add(window_ms, window_ms);
    slot.current_count_ = 0;
    slot.previous_count_ = 0;
    slot.key_size_ = static_cast<std::uint8_t>(key.size());
    std::ranges::copy(key, slot.key_.begin());
    return consume_decision(slot, rule, window_ms, window_ms, detail);
}

namespace {

[[nodiscard]] rate_limit_decision overflow_rate_limit_decision(const rate_limit_rule& rule) noexcept {
    if (rule.overflow_policy_ == rate_limit_overflow_policy::allow) {
        return rate_limit_decision{
            .allowed_ = true,
            .limit_ = rule.max_requests_,
            .remaining_ = 0,
            .retry_after_ms_ = 0,
            .reset_after_ms_ = window_length_ms(rule),
        };
    }
    return rate_limit_decision{
        .allowed_ = false,
        .limit_ = rule.max_requests_,
        .remaining_ = 0,
        .retry_after_ms_ = 1,
        .reset_after_ms_ = 1,
    };
}

[[nodiscard]] std::optional<rate_limit_decision> rejection_for(const rate_limit_decision& decision) noexcept {
    if (decision.allowed()) {
        return std::nullopt;
    }
    return decision;
}
}  // namespace

void validate_rate_limit_config(const rate_limit_config& config) {
    const auto& rule = config.rule_;
    if (rule.max_requests_ == 0) {
        throw std::invalid_argument("rate limit max requests must be greater than zero");
    }
    if (rule.window_.count() <= 0) {
        throw std::invalid_argument("rate limit window must be greater than zero");
    }
    if (rule.overflow_policy_ != rate_limit_overflow_policy::deny && rule.overflow_policy_ != rate_limit_overflow_policy::allow) {
        throw std::invalid_argument("rate limit overflow policy is invalid");
    }
    if (!std::has_single_bit(config.capacity_per_worker_)) {
        throw std::invalid_argument("rate-limit capacity per worker must be a power of two");
    }
}

rate_limiter::rate_limiter(std::optional<rate_limit_rule> default_rule_per_worker, route_rate_limit_presence route_rules, std::size_t capacity_value) :
    default_rule_per_worker_(default_rule_per_worker) {
    // app_configuration::rate_limit, the only writer of the rule and the
    // capacity, validated both; the capacity is a power of two for the mask.
    if (default_rule_per_worker_.has_value() || route_rules == route_rate_limit_presence::present) {
        slots_.resize(capacity_value);
        hash_key_ = random_hash_key();
    }
}

void rate_limiter::adopt_route_storage(rate_limiter& prepared) noexcept {
    if (slots_.empty()) {
        slots_.swap(prepared.slots_);
        std::swap(hash_key_, prepared.hash_key_);
    }
}

std::optional<rate_limit_decision> rate_limiter::allow_default(std::string_view remote_address, std::chrono::steady_clock::time_point now) noexcept {
    return rejection_for(decide_default(remote_address, now, decision_detail::admission_only));
}

std::optional<rate_limit_decision> rate_limiter::allow_route(std::uintptr_t route_scope, const void* rule_declaration, std::string_view remote_address, const rate_limit_rule& rule, std::chrono::steady_clock::time_point now) noexcept {
    return rejection_for(decide_rule({.route_ = route_scope == 0 ? fallback_route_scope : route_scope, .rule_ = reinterpret_cast<std::uintptr_t>(rule_declaration)}, remote_address, rule, now, decision_detail::admission_only));
}

rate_limit_decision rate_limiter::decide_default(std::string_view key, std::chrono::steady_clock::time_point now) noexcept {
    return decide_default(key, now, decision_detail::full_counters);
}

rate_limit_decision rate_limiter::decide_rule(rate_limit_scope scope, std::string_view key, const rate_limit_rule& rule, std::chrono::steady_clock::time_point now) noexcept {
    return decide_rule(scope, key, rule, now, decision_detail::full_counters);
}

rate_limit_decision rate_limiter::decide_default(std::string_view key, std::chrono::steady_clock::time_point now, decision_detail detail) noexcept {
    if (!default_rule_per_worker_.has_value()) {
        return rate_limit_decision{};
    }
    return decide_rule(default_scope, key, *default_rule_per_worker_, now, detail);
}

rate_limit_decision rate_limiter::decide_rule(rate_limit_scope scope, std::string_view key, const rate_limit_rule& rule, std::chrono::steady_clock::time_point now, decision_detail detail) noexcept {
    if (slots_.empty() || key.size() > rate_limit_max_key_bytes) {
        return overflow_rate_limit_decision(rule);
    }
    const auto hash = key_hash(hash_key_, scope, key);
    const auto mask = slots_.size() - 1;
    const auto start = static_cast<std::size_t>(hash) & mask;
    rate_limit_slot* reclaimable = nullptr;

    // Slots never return to empty, so a key is installed and later found
    // within the same bounded probe window from its home slot.
    const auto probe_window = (std::min)(slots_.size(), rate_limit_probe_window);
    for (std::size_t probe_value = 0; probe_value < probe_window; ++probe_value) {
        auto& slot = slots_[(start + probe_value) & mask];
        if (slot.key_hash_ == empty_hash) {
            return consume_new_key_decision(reclaimable == nullptr ? slot : *reclaimable, scope, key, hash, rule, now, detail);
        }
        if (key_equals(slot, scope, key, hash)) {
            const auto window_ms = window_length_ms(rule);
            const auto elapsed = roll_window(slot, rule, window_ms, now);
            return consume_decision(slot, rule, window_ms, window_ms - elapsed, detail);
        }
        if (reclaimable == nullptr && stale(slot, now)) {
            reclaimable = &slot;
        }
    }
    if (reclaimable != nullptr) {
        return consume_new_key_decision(*reclaimable, scope, key, hash, rule, now, detail);
    }
    return overflow_rate_limit_decision(rule);
}

namespace {

[[nodiscard]] std::optional<rate_limit_decision> decide_route_rate_limit(context& context_value, const void* declaration, const rate_limit_rule& rule) noexcept {
    auto* limiter = context_access::rate_limiter(context_value);
    if (limiter == nullptr) {
        return std::nullopt;
    }

    char key_buffer[rate_limit_key_buffer_bytes];
    // The client, not the hop -- same as the app-wide limiter. Behind a trusted
    // proxy, remote() is the proxy and every caller would share one key.
    return limiter->allow_route(context_access::route_rate_limit_scope(context_value), declaration, rate_limit_key_for(context_value.connection().client().address(), key_buffer), rule, rate_limit_instant(context_access::rate_limit_arrival(context_value)));
}

void set_unsigned_header(http_response& response, std::string_view name, std::uint64_t value) {
    std::array<char, max_decimal_size> buffer;
    response.header(name, format_decimal(buffer, value));
}

}  // namespace

rate_limit_rule make_rate_limit_rule(const rate_limit_options& options) {
    if (options.rps_ > 0 && options.max_requests_ > 0) {
        throw std::invalid_argument("rate_limit requires either rps_ or max_requests_, not both");
    }
    rate_limit_rule rule{};
    if (options.rps_ > 0) {
        if (options.window_.value().count() <= 0 || options.window_ != timeout_duration(std::chrono::seconds(1))) {
            throw std::invalid_argument("rate_limit with rps_ requires a 1s window");
        }
        rule.max_requests_ = options.rps_;
        rule.window_ = std::chrono::seconds(1);
    } else {
        rule.max_requests_ = options.max_requests_;
        rule.window_ = ceil_milliseconds(options.window_.value());
    }
    rule.overflow_policy_ = options.overflow_policy_;
    return validate_route_rate_limit_rule(rule);
}

rate_limit_rule validate_route_rate_limit_rule(const rate_limit_rule& rule) {
    validate_rate_limit_config({.rule_ = rule, .capacity_per_worker_ = default_rate_limit_capacity_per_worker});
    return rule;
}

http_error_view rate_limit_rejection_error() noexcept {
    return http_error_view{.status_ = ruvia::http_status::too_many_requests, .code_ = rate_limit_error_code.view(), .message_ = "rate limit exceeded"};
}

std::optional<rate_limit_decision> check_route_rate_limit(context& context_value, const void* declaration, const rate_limit_rule& rule) noexcept {
    return decide_route_rate_limit(context_value, declaration, rule);
}

task<void> respond_rate_limit_rejected(context& context_value, rate_limit_decision decision) {
    const bool handler_succeeded = co_await context_access::respond_error_outcome(context_value, rate_limit_rejection_error());
    if (handler_succeeded && context_access::has_response(context_value)) {
        apply_rate_limit_headers(context_access::response(context_value), decision);
    }
}

}  // namespace ruvia::detail

namespace ruvia {

std::string_view format_rate_limit_address_key(const ip_address& address, std::span<char, rate_limit_key_buffer_bytes> buffer) noexcept {
    return detail::rate_limit_key_for(address, buffer);
}

std::string_view format_rate_limit_address_key(borrowed_text address, std::span<char, rate_limit_key_buffer_bytes> buffer) noexcept {
    const auto text = address.view();
    const auto parsed = ip_address::try_parse(text);
    return parsed ? detail::rate_limit_key_for(*parsed, buffer) : text;
}

namespace {

void write_rate_limit_headers(http_response& response, const rate_limit_decision& decision, bool forbid_storage) {
    response.reserve_headers(response.headers().size() + (decision.allowed() ? 3U : 4U) + (forbid_storage ? 1U : 0U));
    if (forbid_storage) {
        response.header("Cache-Control", "no-store");
    }
    if (!decision.allowed()) {
        detail::set_unsigned_header(response, "Retry-After", decision.retry_after_seconds());
    }
    detail::set_unsigned_header(response, "X-RateLimit-Limit", decision.limit());
    detail::set_unsigned_header(response, "X-RateLimit-Remaining", decision.remaining());
    detail::set_unsigned_header(response, "X-RateLimit-Reset", decision.reset_after_seconds());
}

}  // namespace

// A refusal reports Remaining 0: the refusal itself shows the estimate has no
// room. Retry-After names when the estimate admits the next request; Reset
// names when it has drained to zero and the whole limit is available again.
void apply_rate_limit_headers(http_response& response, const rate_limit_decision& decision) {
    // RFC 6585 section 4 forbids storage of 429 responses. Do not let
    // freshness directives from a custom error handler opt into storage.
    const bool forbid_storage = !decision.allowed() && response.status() == http_status::too_many_requests;
    write_rate_limit_headers(response, decision, forbid_storage);
}

void apply_rate_limit_headers(context_response_editor& response, const rate_limit_decision& decision) {
    auto& target = detail::context_access::editor_target(response);
    const auto effective_status = detail::context_access::editor_effective_status(response);
    const bool forbid_storage = !decision.allowed() && effective_status.has_value() && *effective_status == http_status::too_many_requests;
    write_rate_limit_headers(target, decision, forbid_storage);
}

struct sliding_window_rate_limiter::impl_type final {
    impl_type(std::optional<rate_limit_rule> default_rule, std::size_t capacity_value) :
        limiter_(default_rule, detail::route_rate_limit_presence::present, capacity_value) {}

    detail::rate_limiter limiter_;
};

sliding_window_rate_limiter::sliding_window_rate_limiter(const rate_limit_config& config) {
    detail::validate_rate_limit_config(config);
    impl_ = std::make_unique<impl_type>(config.rule_, config.capacity_per_worker_);
}

sliding_window_rate_limiter::sliding_window_rate_limiter(std::size_t capacity_per_worker) {
    if (!std::has_single_bit(capacity_per_worker)) {
        throw std::invalid_argument("rate-limit capacity per worker must be a power of two");
    }
    impl_ = std::make_unique<impl_type>(std::nullopt, capacity_per_worker);
}
sliding_window_rate_limiter::sliding_window_rate_limiter(sliding_window_rate_limiter&&) noexcept = default;
sliding_window_rate_limiter& sliding_window_rate_limiter::operator=(sliding_window_rate_limiter&&) noexcept = default;
sliding_window_rate_limiter::~sliding_window_rate_limiter() = default;

bool sliding_window_rate_limiter::has_default_rule() const noexcept {
    return impl_ != nullptr && impl_->limiter_.has_default_rule();
}

std::size_t sliding_window_rate_limiter::capacity() const noexcept {
    return impl_ != nullptr ? impl_->limiter_.capacity() : 0;
}

rate_limit_decision sliding_window_rate_limiter::decide(std::string_view key, std::chrono::steady_clock::time_point now) {
    if (impl_ == nullptr) {
        throw std::logic_error("sliding_window_rate_limiter has been moved from");
    }
    if (!impl_->limiter_.has_default_rule()) {
        throw std::logic_error("sliding_window_rate_limiter has no default rule configured");
    }
    return impl_->limiter_.decide_default(key, now);
}

rate_limit_decision sliding_window_rate_limiter::decide(const ip_address& address, std::chrono::steady_clock::time_point now) {
    char key_buffer[rate_limit_key_buffer_bytes];
    return decide(detail::rate_limit_key_for(address, key_buffer), now);
}

rate_limit_decision sliding_window_rate_limiter::decide(std::string_view key, const rate_limit_rule& rule, std::uintptr_t scope, std::chrono::steady_clock::time_point now) {
    if (impl_ == nullptr) {
        throw std::logic_error("sliding_window_rate_limiter has been moved from");
    }
    (void)detail::validate_route_rate_limit_rule(rule);
    return impl_->limiter_.decide_rule({.route_ = scope, .rule_ = scope == 0 ? 2U : 1U}, key, rule, now);
}

rate_limit_decision sliding_window_rate_limiter::decide(const ip_address& address, const rate_limit_rule& rule, std::uintptr_t scope, std::chrono::steady_clock::time_point now) {
    char key_buffer[rate_limit_key_buffer_bytes];
    return decide(detail::rate_limit_key_for(address, key_buffer), rule, scope, now);
}

}  // namespace ruvia
