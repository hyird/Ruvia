#include "ruvia/rate_limiting.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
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

#include "context/context_access.h"
#include "routing/rate_limit.h"
#include "routing/route_table.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/byte_view.h"
#include "ruvia/connection_info.h"
#include "ruvia/context.h"
#include "ruvia/crypto.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_error.h"
#include "ruvia/http_response.h"
#include "ruvia/ip_address.h"
#include "ruvia/timeout_duration.h"
#include "security/siphash.h"

namespace ruvia::detail {

namespace {

constexpr std::size_t rate_limit_probe_window = 32;
constexpr std::uintptr_t fallback_route_scope = 2;

// Both key encodings use the same address partition. A scoped address
// keeps all 128 bits even if its bit pattern is IPv4-mapped.
[[nodiscard]] std::span<const std::uint8_t> address_key_bytes(const ip_address& address RUVIA_LIFETIMEBOUND) noexcept {
    const auto bytes = address.bytes();
    if (address.family() == ip_address_family::ipv4 || address.scope_id() != 0) {
        return bytes;
    }
    if (address.is_ipv4_mapped()) {
        return bytes.last<4>();
    }
    return bytes.first<8>();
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

// Configuration validation keeps every window positive.
[[nodiscard]] std::uint64_t window_length_ms(const rate_limit_rule& rule) noexcept {
    return static_cast<std::uint64_t>(ceil_milliseconds(rule.window_.value()).count());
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

// Moves the key to the window containing now. After one full window the
// current count becomes the previous one; after two or more neither count is
// inside the trailing window any more, so the key restarts as a new one.
[[nodiscard]] std::uint64_t roll_window(rate_limit_window& slot, const rate_limit_rule& rule, std::uint64_t window_ms, std::chrono::steady_clock::time_point now) noexcept {
    const auto elapsed = elapsed_ms(slot.window_start_, now);
    if (elapsed < window_ms) {
        return elapsed;
    }
    if (elapsed - window_ms < window_ms) {
        slot.previous_count_ = slot.current_count_;
        slot.current_count_ = 0;
        // The elapsed check guarantees this advance fits before now.
        slot.window_start_ = deadline_after(slot.window_start_, ceil_milliseconds(rule.window_.value()));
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
    // If the current count alone blocks admission it must first roll into
    // the previous window. A lowered limit can leave more than one unit to fade.
    const bool next_window = current >= limit;
    const auto room = next_window ? limit : limit - current;
    const auto fading = next_window ? current : previous;
    const auto until_end = next_window ? remaining_ms + window_ms : remaining_ms;
    // Strict admission requires fading * remaining < room * window. Refusal
    // guarantees a nonzero fading count and a quotient below one window.
    const auto passing_remaining_ms = fading == room ? window_ms - 1 : divide_wide(wide_predecessor(multiply_wide(room, window_ms)), fading);
    const auto retry_after_ms = until_end - passing_remaining_ms;
    // Windows are below 2^63 ms, so this sum and the retry sum above stay exact.
    const auto reset_after_ms = current == 0 ? remaining_ms : saturating_add(remaining_ms, window_ms);
    return {.allowed_ = false, .limit_ = rule.max_requests_, .retry_after_ms_ = retry_after_ms, .reset_after_ms_ = reset_after_ms};
}

// With no previous admissions the estimate is just the current count.
// Otherwise compare in the scaled domain before rounding the reported budget.
[[nodiscard]] rate_limit_decision consume_decision(rate_limit_window& slot, const rate_limit_rule& rule, std::uint64_t window_ms, std::uint64_t remaining_ms, rate_limit_use use) noexcept {
    const auto limit = static_cast<std::uint64_t>(rule.max_requests_);
    const auto previous = static_cast<std::uint64_t>(slot.previous_count_);
    const auto current = static_cast<std::uint64_t>(slot.current_count_);
    slot.stale_after_ms_ = saturating_add(window_ms, window_ms);
    if (current >= limit) {
        return refusal(rule, previous, current, window_ms, remaining_ms);
    }
    std::size_t spent = 0;
    if (previous != 0) {
        const auto weighted = multiply_wide(previous, remaining_ms);
        if (weighted >= multiply_wide(limit - current, window_ms)) {
            // A refusal alone cannot keep an empty current window alive.
            if (current == 0) {
                slot.stale_after_ms_ = window_ms;
            }
            return refusal(rule, previous, current, window_ms, remaining_ms);
        }
        if (use == rate_limit_use::standalone) {
            // Admission proves floor(previous weight) fits the post-admission room.
            spent = static_cast<std::size_t>(divide_wide(weighted, window_ms));
        }
    }
    ++slot.current_count_;
    if (use == rate_limit_use::request) {
        return {};
    }
    return {
        .allowed_ = true,
        .limit_ = rule.max_requests_,
        .remaining_ = rule.max_requests_ - slot.current_count_ - spent,
        .reset_after_ms_ = saturating_add(remaining_ms, window_ms),
    };
}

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

void validate_rate_limit_capacity(std::size_t capacity) {
    if (!std::has_single_bit(capacity)) {
        throw std::invalid_argument("rate-limit capacity per worker must be a power of two");
    }
}

}  // namespace

rate_limit_rule validate_route_rate_limit_rule(const rate_limit_rule& rule) {
    if (rule.max_requests_ == 0) {
        throw std::invalid_argument("rate limit max requests must be greater than zero");
    }
    if (rule.window_.value().count() <= 0) {
        throw std::invalid_argument("rate limit window must be greater than zero");
    }
    if (!valid_rate_limit_overflow_policy(rule.overflow_policy_)) {
        throw std::invalid_argument("rate limit overflow policy is invalid");
    }
    return rule;
}

void validate_rate_limit_config(const rate_limit_config& config) {
    (void)validate_route_rate_limit_rule(config.rule_);
    validate_rate_limit_capacity(config.capacity_per_worker_);
}

template <rate_limit_use use>
rate_limit_table<use>::rate_limit_table(std::size_t capacity) :
    slots_(capacity) {
    if (capacity != 0) {
        if (!fill_random_bytes(std::as_writable_bytes(std::span(hash_key_)))) {
            throw std::runtime_error("rate limit hash key generation failed");
        }
        if constexpr (use == rate_limit_use::standalone) {
            if (!fill_random_bytes(digest_key_)) {
                throw std::runtime_error("rate limit digest key generation failed");
            }
        }
    }
}

template <rate_limit_use use>
rate_limit_decision rate_limit_table<use>::decide(rate_limit_bucket_key scope, std::string_view key, const rate_limit_rule& rule, std::chrono::steady_clock::time_point now) noexcept {
    if (slots_.empty()) {
        return overflow_rate_limit_decision(rule);
    }
    std::array<std::byte, sha256_digest_size> key_digest{};
    std::string_view stored_key = key;
    std::uint8_t stored_key_size = static_cast<std::uint8_t>(key.size());
    if constexpr (use == rate_limit_use::standalone) {
        if (key.size() > key_capacity) {
            if (!compute_hmac(hmac_digest::sha256, digest_key_, as_bytes(key), key_digest)) {
                return overflow_rate_limit_decision(rule);
            }
            stored_key = as_chars(byte_view(key_digest));
            stored_key_size = hashed_key_sentinel;
        }
    }
    siphash_1_3 hasher(hash_key_);
    hasher.append_word(scope.route_);
    hasher.append_word(scope.rule_);
    if constexpr (use == rate_limit_use::standalone) {
        hasher.append_word(stored_key_size == hashed_key_sentinel ? 1U : 0U);
    }
    const auto hash = hasher.finish(stored_key);
    const auto mask = slots_.size() - 1;
    const auto start = static_cast<std::size_t>(hash) & mask;
    const auto window_ms = window_length_ms(rule);
    slot* available = nullptr;

    // A stale slot may precede the matching key. Only a never-used slot
    // terminates the search before the end of the bounded probe window.
    const auto probe_window = (std::min)(slots_.size(), rate_limit_probe_window);
    for (std::size_t probe = 0; probe < probe_window; ++probe) {
        auto& entry = slots_[(start + probe) & mask];
        if (entry.key_hash_ == 0) {
            if (available == nullptr) {
                available = &entry;
            }
            break;
        }
        if (entry.key_hash_ == hash && entry.scope_ == scope && entry.key_size_ == stored_key_size && std::string_view(entry.key_.data(), stored_key.size()) == stored_key) {
            const auto elapsed = roll_window(entry.window_, rule, window_ms, now);
            return consume_decision(entry.window_, rule, window_ms, window_ms - elapsed, use);
        }
        if (available == nullptr && elapsed_ms(entry.window_.window_start_, now) >= entry.window_.stale_after_ms_) {
            available = &entry;
        }
    }
    if (available == nullptr) {
        return overflow_rate_limit_decision(rule);
    }
    available->key_hash_ = hash;
    available->scope_ = scope;
    available->key_size_ = stored_key_size;
    std::ranges::copy(stored_key, available->key_.begin());
    available->window_ = {.window_start_ = now};
    return consume_decision(available->window_, rule, window_ms, window_ms, use);
}

rate_limiter::rate_limiter(const std::optional<rate_limit_config>& config) :
    default_rule_per_worker_(config ? std::optional<rate_limit_rule>(config->rule_) : std::nullopt),
    table_(config ? config->capacity_per_worker_ : default_rate_limit_capacity_per_worker) {}

std::optional<rate_limit_decision> rate_limiter::admit(rate_limit_bucket_key scope, const ip_address& client, const rate_limit_rule& rule, std::chrono::steady_clock::time_point now) noexcept {
    // Length separates IPv4 (4), unscoped IPv6 /64 (8) and scoped IPv6 (20).
    // Only the last needs scratch space. The zone is local to this worker.
    const auto bytes = address_key_bytes(client);
    std::array<char, scoped_address_bytes> scoped;
    auto key = as_chars(as_bytes(bytes));
    if (const auto zone = client.scope_id(); zone != 0) {
        std::memcpy(scoped.data(), bytes.data(), 16);
        std::memcpy(scoped.data() + 16, &zone, sizeof(zone));
        key = {scoped.data(), scoped.size()};
    }
    const auto decision = table_.decide(scope, key, rule, now);
    if (decision.allowed()) {
        return std::nullopt;
    }
    return decision;
}

namespace {

std::optional<rate_limit_decision> check_route_rate_limit(context& context_value, std::uintptr_t declaration, const rate_limit_rule& rule, bool shared_scope) noexcept {
    auto* limiter = context_access::services(context_value).routes()->limiter();
    if (limiter == nullptr) {
        return std::nullopt;
    }

    // The client, not the hop -- same as the app-wide limiter. Behind a trusted
    // proxy, remote() is the proxy and every caller would share one key.
    const std::uintptr_t route = shared_scope ? 0 : [&context_value] {
        const auto id = context_access::route_rate_limit_scope(context_value);
        return id == 0 ? fallback_route_scope : id;
    }();
    const rate_limit_bucket_key scope{.route_ = route, .rule_ = declaration};
    return limiter->admit(scope, context_value.transport().connection().client().address(), rule, rate_limit_instant(context_access::rate_limit_arrival(context_value)));
}

void set_unsigned_header(http_response& response, std::string_view name, std::uint64_t value) {
    std::array<char, max_decimal_size> buffer;
    response.header(name, format_decimal(buffer, value));
}

}  // namespace

http_error_view rate_limit_rejection_error() noexcept {
    return http_error_view{.status_ = ruvia::http_status::too_many_requests, .code_ = rate_limit_error_code.view(), .message_ = "rate limit exceeded"};
}

namespace {

task<void> apply_route_rate_limit(context& context_value, next& next_value, rate_limit_rule rule, std::uintptr_t declaration, std::shared_ptr<const std::uint8_t> shared_scope) {
    const auto rejection = check_route_rate_limit(context_value, declaration, rule, shared_scope != nullptr);
    if (!rejection) {
        co_await next_value();
        co_return;
    }
    auto outcome = co_await invoke_error_handler_outcome(context_value, rate_limit_rejection_error(), response_builder(context_value).error_handler());
    if (!outcome.handler_failed_) {
        apply_rate_limit_headers(outcome.response_, *rejection);
    }
    context_value.response().set(std::move(outcome.response_));
}

}  // namespace

}  // namespace ruvia::detail

namespace ruvia {

task<void> rate_limit::invoke(context& context_value, next& next_value) {
    // Snapshot the rule without changing the identity of stacked declarations.
    const auto declaration = shared_scope_ ? reinterpret_cast<std::uintptr_t>(shared_scope_.get()) : reinterpret_cast<std::uintptr_t>(this);
    return detail::context_access::capability_scope(context_value).attach(detail::apply_route_rate_limit(context_value, next_value, rule_, declaration, shared_scope_));
}

std::string_view format_rate_limit_address_key(const ip_address& address, std::span<char, rate_limit_key_buffer_bytes> buffer) noexcept {
    const auto bytes = detail::address_key_bytes(address);
    if (bytes.size() == 4) {
        std::array<char, ip_address::max_text_size> text;
        const auto formatted = ip_address::ipv4({bytes[0], bytes[1], bytes[2], bytes[3]}).format_to(text);
        std::ranges::copy(formatted, buffer.begin());
        return {buffer.data(), formatted.size()};
    }
    if (bytes.size() == 8) {
        std::ranges::copy(std::string_view("v6/"), buffer.begin());
        (void)encode_lower_hex(buffer.subspan(3, 16), as_bytes(bytes));
        return {buffer.data(), 19};
    }
    std::ranges::copy(std::string_view("v6s/"), buffer.begin());
    (void)encode_lower_hex(buffer.subspan(4, 32), as_bytes(bytes));
    buffer[36] = '/';
    const auto end = std::to_chars(buffer.data() + 37, buffer.data() + buffer.size(), address.scope_id()).ptr;
    return {buffer.data(), static_cast<std::size_t>(end - buffer.data())};
}

std::string_view format_rate_limit_address_key(borrowed_text address, std::span<char, rate_limit_key_buffer_bytes> buffer) noexcept {
    const auto text = address.view();
    const auto parsed = ip_address::try_parse(text);
    return parsed ? format_rate_limit_address_key(*parsed, buffer) : text;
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

void apply_rate_limit_headers(context_response_overrides& response, const rate_limit_decision& decision) {
    auto& target = detail::context_access::editor_target(response);
    const auto effective_status = detail::context_access::editor_effective_status(response);
    const bool forbid_storage = !decision.allowed() && effective_status.has_value() && *effective_status == http_status::too_many_requests;
    write_rate_limit_headers(target, decision, forbid_storage);
}

struct sliding_window_rate_limiter::state final {
    state(std::optional<rate_limit_rule> rule, std::size_t capacity) :
        default_rule_(rule),
        table_(capacity) {}

    std::optional<rate_limit_rule> default_rule_;
    detail::rate_limit_table<detail::rate_limit_use::standalone> table_;
};

sliding_window_rate_limiter::sliding_window_rate_limiter(const rate_limit_config& config) {
    detail::validate_rate_limit_config(config);
    impl_ = std::make_unique<state>(config.rule_, config.capacity_per_worker_);
}

sliding_window_rate_limiter::sliding_window_rate_limiter(std::size_t capacity_per_worker) {
    detail::validate_rate_limit_capacity(capacity_per_worker);
    impl_ = std::make_unique<state>(std::nullopt, capacity_per_worker);
}

sliding_window_rate_limiter::sliding_window_rate_limiter(sliding_window_rate_limiter&&) noexcept = default;
sliding_window_rate_limiter& sliding_window_rate_limiter::operator=(sliding_window_rate_limiter&&) noexcept = default;
sliding_window_rate_limiter::~sliding_window_rate_limiter() = default;

bool sliding_window_rate_limiter::has_default_rule() const noexcept {
    return impl_ != nullptr && impl_->default_rule_.has_value();
}

std::size_t sliding_window_rate_limiter::capacity() const noexcept {
    return impl_ != nullptr ? impl_->table_.capacity() : 0;
}

rate_limit_decision sliding_window_rate_limiter::decide(std::string_view key, std::chrono::steady_clock::time_point now) {
    if (impl_ == nullptr) {
        throw std::logic_error("sliding_window_rate_limiter has been moved from");
    }
    if (!impl_->default_rule_) {
        throw std::logic_error("sliding_window_rate_limiter has no default rule configured");
    }
    return impl_->table_.decide(detail::default_rate_limit_scope, key, *impl_->default_rule_, now);
}

rate_limit_decision sliding_window_rate_limiter::decide(const ip_address& address, std::chrono::steady_clock::time_point now) {
    char key_buffer[rate_limit_key_buffer_bytes];
    return decide(format_rate_limit_address_key(address, key_buffer), now);
}

rate_limit_decision sliding_window_rate_limiter::decide(std::string_view key, const rate_limit_rule& rule, std::uintptr_t scope, std::chrono::steady_clock::time_point now) {
    if (impl_ == nullptr) {
        throw std::logic_error("sliding_window_rate_limiter has been moved from");
    }
    (void)detail::validate_route_rate_limit_rule(rule);
    return impl_->table_.decide({.route_ = scope, .rule_ = scope == 0 ? 2U : 1U}, key, rule, now);
}

rate_limit_decision sliding_window_rate_limiter::decide(const ip_address& address, const rate_limit_rule& rule, std::uintptr_t scope, std::chrono::steady_clock::time_point now) {
    char key_buffer[rate_limit_key_buffer_bytes];
    return decide(format_rate_limit_address_key(address, key_buffer), rule, scope, now);
}

keyed_sliding_window_rate_limiter::keyed_sliding_window_rate_limiter(const rate_limit_config& config) :
    limiter_(config) {}

keyed_sliding_window_rate_limiter::keyed_sliding_window_rate_limiter(std::size_t capacity) :
    limiter_(capacity) {}

keyed_sliding_window_rate_limiter::~keyed_sliding_window_rate_limiter() = default;

bool keyed_sliding_window_rate_limiter::has_default_rule() const noexcept {
    std::lock_guard lock(mutex_);
    return limiter_.has_default_rule();
}

std::size_t keyed_sliding_window_rate_limiter::capacity() const noexcept {
    std::lock_guard lock(mutex_);
    return limiter_.capacity();
}

rate_limit_decision keyed_sliding_window_rate_limiter::decide(std::string_view key, std::chrono::steady_clock::time_point now) {
    std::lock_guard lock(mutex_);
    return limiter_.decide(key, now);
}

rate_limit_decision keyed_sliding_window_rate_limiter::decide(std::string_view key, const rate_limit_rule& rule, std::uintptr_t scope, std::chrono::steady_clock::time_point now) {
    std::lock_guard lock(mutex_);
    return limiter_.decide(key, rule, scope, now);
}

}  // namespace ruvia
