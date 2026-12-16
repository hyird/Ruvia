#pragma once

#ifdef RUVIA_ENABLE_REDIS

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <variant>

#include "ruvia/capability_scope.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/redis_value.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"

namespace ruvia {

class redis_executor;

namespace detail {
struct redis_types_access;
class redis_subscription_connection;
class redis_subscription_set;
}  // namespace detail

enum class redis_pubsub_confirmation_kind : std::uint8_t {
    subscribed,
    pattern_subscribed,
    unsubscribed,
    pattern_unsubscribed,
};

class redis_pubsub_confirmation final {
public:
    redis_pubsub_confirmation(const redis_pubsub_confirmation&) = delete;
    redis_pubsub_confirmation& operator=(const redis_pubsub_confirmation&) = delete;
    redis_pubsub_confirmation(redis_pubsub_confirmation&&) noexcept = default;
    redis_pubsub_confirmation& operator=(redis_pubsub_confirmation&&) noexcept = default;

    [[nodiscard]] redis_pubsub_confirmation_kind kind() const noexcept {
        return kind_;
    }
    // Present empty names are legal. Absence is Redis's nil confirmation when
    // an unsubscribe-all command has no matching subscriptions to remove.
    [[nodiscard]] std::optional<std::string_view> name() const& noexcept RUVIA_LIFETIMEBOUND {
        return name_;
    }
    std::optional<std::string_view> name() const&& = delete;
    [[nodiscard]] std::int64_t subscription_count() const noexcept {
        return subscription_count_;
    }

private:
    friend struct detail::redis_types_access;
    redis_pubsub_confirmation(redis_pubsub_confirmation_kind kind, std::optional<std::string_view> name, std::int64_t subscription_count) noexcept :
        kind_(kind),
        name_(name),
        subscription_count_(subscription_count) {}

    redis_pubsub_confirmation_kind kind_;
    std::optional<std::string_view> name_;
    std::int64_t subscription_count_;
};

class redis_pubsub_message final {
public:
    redis_pubsub_message(const redis_pubsub_message&) = delete;
    redis_pubsub_message& operator=(const redis_pubsub_message&) = delete;
    redis_pubsub_message(redis_pubsub_message&&) noexcept = default;
    redis_pubsub_message& operator=(redis_pubsub_message&&) noexcept = default;

    [[nodiscard]] std::string_view channel() const& noexcept RUVIA_LIFETIMEBOUND {
        return channel_;
    }
    std::string_view channel() const&& = delete;
    // Absence means a direct message; a present empty pattern is still a
    // pattern delivery. Neither channel nor payload has an absence sentinel.
    [[nodiscard]] std::optional<std::string_view> pattern() const& noexcept RUVIA_LIFETIMEBOUND {
        return pattern_;
    }
    std::optional<std::string_view> pattern() const&& = delete;
    [[nodiscard]] std::string_view payload() const& noexcept RUVIA_LIFETIMEBOUND {
        return payload_;
    }
    std::string_view payload() const&& = delete;

private:
    friend struct detail::redis_types_access;
    redis_pubsub_message(std::string_view channel, std::optional<std::string_view> pattern, std::string_view payload) noexcept :
        channel_(channel),
        pattern_(pattern),
        payload_(payload) {}

    std::string_view channel_;
    std::optional<std::string_view> pattern_;
    std::string_view payload_;
};

// Exactly one confirmation or message, in wire order. Every text view borrows
// the subscription's current reply until its next read() starts or destruction.
// Copy text that must outlive that boundary.
class redis_pubsub_event final {
public:
    redis_pubsub_event(const redis_pubsub_event&) = delete;
    redis_pubsub_event& operator=(const redis_pubsub_event&) = delete;
    redis_pubsub_event(redis_pubsub_event&&) noexcept = default;
    redis_pubsub_event& operator=(redis_pubsub_event&&) noexcept = default;

    [[nodiscard]] const redis_pubsub_confirmation* confirmation() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<redis_pubsub_confirmation>(&value_);
    }
    const redis_pubsub_confirmation* confirmation() const&& = delete;
    [[nodiscard]] const redis_pubsub_message* message() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<redis_pubsub_message>(&value_);
    }
    const redis_pubsub_message* message() const&& = delete;

private:
    friend struct detail::redis_types_access;
    explicit redis_pubsub_event(redis_pubsub_confirmation value) noexcept :
        value_(std::move(value)) {}
    explicit redis_pubsub_event(redis_pubsub_message value) noexcept :
        value_(std::move(value)) {}

    std::variant<redis_pubsub_confirmation, redis_pubsub_message> value_;
};

// One dedicated Pub/Sub connection, created by redis_executor::subscription().
// Channels and patterns are multiplexed on it; ordinary commands stay on the
// handle's pools. The connection is opened by the first control command and lives
// until abort(), the handle's stop token, worker shutdown, a failed operation
// or destruction. There is no reconnect: Pub/Sub delivers at most once, and a
// closed subscription has lost whatever was published meanwhile, so the
// application decides how to recover.
//
// Commands only write; their confirmations arrive through read() in wire order,
// interleaved with messages. One command and one read may be in flight at a
// time (a second throws std::logic_error); unstarted operations may coexist.
// Reads observe the subscription's stop token and operation timeout; a timeout
// closes the subscription and throws redis_error(timeout). While a read waits,
// redis_config::subscription_ping_interval_ probes an idle connection with
// PING; a peer that stays silent for one more interval closes the
// subscription and the read throws redis_error(timeout). PING replies are
// consumed internally and never returned by read().
//
// Worker-affine: use and destroy it on the owning worker before the handle's
// scope ends. Destroying it with an operation in flight terminates.
class redis_subscription final {
public:
    redis_subscription(const redis_subscription&) = delete;
    redis_subscription& operator=(const redis_subscription&) = delete;
    redis_subscription(redis_subscription&&) = delete;
    redis_subscription& operator=(redis_subscription&&) = delete;
    ~redis_subscription();

    // Non-empty name lists; names are binary-safe.
    [[nodiscard]] task<void> subscribe(std::span<const std::string_view> channels) & RUVIA_LIFETIMEBOUND;
    task<void> subscribe(std::span<const std::string_view>) && = delete;
    [[nodiscard]] task<void> psubscribe(std::span<const std::string_view> patterns) & RUVIA_LIFETIMEBOUND;
    task<void> psubscribe(std::span<const std::string_view>) && = delete;
    // An empty list unsubscribes from every channel (pattern) of this connection.
    [[nodiscard]] task<void> unsubscribe(std::span<const std::string_view> channels = {}) & RUVIA_LIFETIMEBOUND;
    task<void> unsubscribe(std::span<const std::string_view> = {}) && = delete;
    [[nodiscard]] task<void> punsubscribe(std::span<const std::string_view> patterns = {}) & RUVIA_LIFETIMEBOUND;
    task<void> punsubscribe(std::span<const std::string_view> = {}) && = delete;

    template <typename... channels_type>
        requires redis_argument_pack<channels_type...>
    [[nodiscard]] task<void> subscribe(channels_type&&... channels) & RUVIA_LIFETIMEBOUND {
        const std::string_view views[]{std::string_view(channels)...};
        return subscribe(std::span<const std::string_view>(views));
    }
    template <typename... channels_type>
        requires redis_argument_pack<channels_type...>
    task<void> subscribe(channels_type&&...) && = delete;

    template <typename... patterns_type>
        requires redis_argument_pack<patterns_type...>
    [[nodiscard]] task<void> psubscribe(patterns_type&&... patterns) & RUVIA_LIFETIMEBOUND {
        const std::string_view views[]{std::string_view(patterns)...};
        return psubscribe(std::span<const std::string_view>(views));
    }
    template <typename... patterns_type>
        requires redis_argument_pack<patterns_type...>
    task<void> psubscribe(patterns_type&&...) && = delete;

    template <typename... channels_type>
        requires redis_argument_pack<channels_type...>
    [[nodiscard]] task<void> unsubscribe(channels_type&&... channels) & RUVIA_LIFETIMEBOUND {
        const std::string_view views[]{std::string_view(channels)...};
        return unsubscribe(std::span<const std::string_view>(views));
    }
    template <typename... channels_type>
        requires redis_argument_pack<channels_type...>
    task<void> unsubscribe(channels_type&&...) && = delete;

    template <typename... patterns_type>
        requires redis_argument_pack<patterns_type...>
    [[nodiscard]] task<void> punsubscribe(patterns_type&&... patterns) & RUVIA_LIFETIMEBOUND {
        const std::string_view views[]{std::string_view(patterns)...};
        return punsubscribe(std::span<const std::string_view>(views));
    }
    template <typename... patterns_type>
        requires redis_argument_pack<patterns_type...>
    task<void> punsubscribe(patterns_type&&...) && = delete;
    // The next confirmation or message. std::nullopt once the subscription is
    // closed by abort(), its stop token or worker shutdown. The server ending
    // the connection throws redis_error(io_error); an error reply (for example
    // a denied channel) throws redis_error(command_failed) and leaves the
    // connection open; a malformed push closes it with protocol_error; an
    // unanswered idle probe closes it with timeout.
    // Requires a completed subscribe() or psubscribe() write first:
    // std::logic_error otherwise. The confirmation itself arrives through read().
    // `operation` bounds this read only: its timeout may only tighten the
    // subscription's, and its token cancels the read while the subscription's
    // own token still ends the stream with std::nullopt. A non-positive
    // timeout throws std::invalid_argument at the call; an already-stopped
    // token throws redis_error(cancelled) and leaves the subscription open.
    // Once started, its timeout or stop request closes the connection -- a
    // Redis connection interrupted mid-reply is never reused -- and throws
    // redis_error(timeout / cancelled).
    [[nodiscard]] task<std::optional<redis_pubsub_event>> read(operation_options operation = {}) & RUVIA_LIFETIMEBOUND;
    task<std::optional<redis_pubsub_event>> read(operation_options = {}) && = delete;

    // Closes the connection now; a pending read() completes with std::nullopt.
    void abort() noexcept;

private:
    friend class redis_executor;

    redis_subscription(detail::redis_subscription_set& subscriptions, ::ruvia::capability_scope& scope, const operation_options& options, const stop_token& request_stop);

    void expire_capability() noexcept;
    task<void> send(std::string_view command, std::span<const std::string_view> names, bool subscribes);

    // The user/request cancellation link the connection observes; declared
    // first so it outlives the connection's registration on its token.
    linked_operation_options cancellation_;
    std::unique_ptr<detail::redis_subscription_connection> connection_;
    // Declared after the connection so it unlinks before the connection closes.
    ::ruvia::capability_registration<&redis_subscription::expire_capability> registration_;
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_REDIS
