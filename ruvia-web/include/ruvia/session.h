#pragma once

#include <chrono>
#include <concepts>
#include <cstddef>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_message.h"
#include "ruvia/middleware.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"

namespace ruvia {

class context;
class upgraded_context;
class request_session;

}  // namespace ruvia

namespace ruvia::detail {

class context_session_state;
struct session_access;

struct session_state_binding final {
    request_session* session_{nullptr};
};

}  // namespace ruvia::detail

namespace ruvia {

// A request-local session capability bound by session_middleware. The capability
// lives inside the middleware's request state and cannot outlive the request.
// Key-value updates mutate an in-memory map in place without cloning the map
// or re-serializing on each set(); changes are serialized and persisted once
// before the response head (including stream/websocket/CONNECT) is sent. Once
// commit begins, mutating methods throw std::logic_error; readers stay valid.
class request_session final {
public:
    request_session(const request_session&) = delete;
    request_session& operator=(const request_session&) = delete;
    request_session(request_session&&) = delete;
    request_session& operator=(request_session&&) = delete;

    // Active loaded session ID (48 lowercase hex chars), or empty when no
    // persistent session exists yet or after clear().
    [[nodiscard]] std::string_view id() const& noexcept RUVIA_LIFETIMEBOUND;
    std::string_view id() const&& = delete;

    // In-memory key-value map access (backed by JSON object serialization).
    [[nodiscard]] std::optional<std::string_view> get(std::string_view key) const& RUVIA_LIFETIMEBOUND;
    std::optional<std::string_view> get(std::string_view) const&& = delete;
    [[nodiscard]] bool contains(std::string_view key) const;
    [[nodiscard]] std::size_t size() const;

    // Mutates `key` in-memory in place without rebuilding the full map copy.
    void set(std::string_view key, std::string_view value);
    template <std::same_as<std::string> string_type>
    void set(std::string_view key, string_type&& value) {
        set_entry_owned(key, std::move(value));
    }
    bool remove(std::string_view key);

    // Raw serialized payload access / replacement.
    [[nodiscard]] std::string_view payload() const& RUVIA_LIFETIMEBOUND;
    std::string_view payload() const&& = delete;
    [[nodiscard]] bool empty() const noexcept;

    // Every non-empty write replaces an existing session identity at commit.
    // Repeated writes in one request publish one new ID; reads keep the ID.
    void set_raw_payload(std::string_view payload);
    void set_raw_payload(byte_view payload);
    template <std::same_as<std::string> string_type>
    void set_raw_payload(string_type&& payload) {
        set_raw_payload_owned(std::move(payload));
    }
    void clear();
    // Rotate without changing the data, for an authentication or privilege
    // transition (prevents Session Fixation). Replacing an expired or revoked
    // session fails with HTTP 409.
    void regenerate();

private:
    friend class detail::context_session_state;
    friend struct detail::session_access;

    explicit request_session(detail::context_session_state& state_value) noexcept :
        state_(&state_value) {}

    void set_entry_owned(std::string_view key, std::string&& value);
    void set_raw_payload_owned(std::string&& payload);

    detail::context_session_state* state_;
};

}  // namespace ruvia

namespace ruvia::detail {

struct session_access final {
    class binding_guard;
    [[nodiscard]] static bool try_commit_sync(void* target, context& context_value);
    [[nodiscard]] static task<void> commit(void* target, context& context_value);
    enum class commit_target { buffered_response,
        stream_or_upgrade_head };
    [[nodiscard]] static task<void> commit(context& context_value, context_session_state& state_value, commit_target target);
};

}  // namespace ruvia::detail

namespace ruvia {

[[nodiscard]] request_session* try_session(context& c RUVIA_LIFETIMEBOUND) noexcept;
[[nodiscard]] const request_session* try_session(const context& c RUVIA_LIFETIMEBOUND) noexcept;
[[nodiscard]] request_session* try_session(upgraded_context& c RUVIA_LIFETIMEBOUND) noexcept;
[[nodiscard]] const request_session* try_session(const upgraded_context& c RUVIA_LIFETIMEBOUND) noexcept;
request_session* try_session(context&&) = delete;
const request_session* try_session(const context&&) = delete;
request_session* try_session(upgraded_context&&) = delete;
const request_session* try_session(const upgraded_context&&) = delete;

[[nodiscard]] request_session& session(context& c RUVIA_LIFETIMEBOUND);
[[nodiscard]] const request_session& session(const context& c RUVIA_LIFETIMEBOUND);
[[nodiscard]] request_session& session(upgraded_context& c RUVIA_LIFETIMEBOUND);
[[nodiscard]] const request_session& session(const upgraded_context& c RUVIA_LIFETIMEBOUND);
request_session& session(context&&) = delete;
const request_session& session(const context&&) = delete;
request_session& session(upgraded_context&&) = delete;
const request_session& session(const upgraded_context&&) = delete;

inline constexpr std::size_t min_session_secret_bytes = 32;

struct session_config final {
    std::string cookie_name_{"sid"};
    // Must be positive and representable in std::chrono::milliseconds;
    // otherwise construction throws std::invalid_argument.
    std::chrono::seconds ttl_{std::chrono::hours(24)};
    std::string path_{"/"};
    std::string domain_{};
    cookie_same_site same_site_{cookie_same_site::lax};
    // nullopt selects Secure from connection.scheme() == https; an explicit
    // bool forces emit or omit. Configurations requiring Secure (__Host-,
    // __Secure-, SameSite=None, Partitioned) require secure_ = true at startup.
    std::optional<bool> secure_{};
    cookie_attribute_policy partitioned_{cookie_attribute_policy::omit};
    // Optional HMAC secret (>= 32 bytes when non-empty): signs the session ID
    // cookie and verifies incoming cookies with constant-time HMAC-SHA256.
    std::string secret_{};
};

// Cookie signing, ID validation, and attribute policy for server-side sessions.
// Standalone handlers and WebSocket handshakes can compose this with any
// session_store outside session_middleware.
class session_cookie_policy final {
public:
    explicit session_cookie_policy(const session_config& config = {});

    [[nodiscard]] std::string_view cookie_name() const& noexcept RUVIA_LIFETIMEBOUND {
        return cookie_name_;
    }
    std::string_view cookie_name() const&& = delete;
    [[nodiscard]] std::chrono::seconds ttl() const noexcept {
        return ttl_;
    }

    // Extracts and (when secret_ is configured) verifies the 48-hex session ID
    // from a raw cookie value; returns nullopt if invalid or tampered. Throws
    // only when the HMAC itself cannot be computed (allocation, OpenSSL).
    [[nodiscard]] std::optional<std::string_view> verify_cookie_id(borrowed_text cookie_value RUVIA_LIFETIMEBOUND) const;
    // Formats the raw or HMAC-signed cookie value for `session_id`.
    [[nodiscard]] std::string format_cookie_value(std::string_view session_id) const;
    [[nodiscard]] cookie_options cookie_attributes(http_scheme scheme) const;
    [[nodiscard]] cookie_options deletion_cookie_attributes(http_scheme scheme) const;

    // Generates a cryptographically random 48-character lowercase hex session ID.
    [[nodiscard]] static std::string generate_id();
    [[nodiscard]] static bool is_valid_id(std::string_view session_id) noexcept;

private:
    std::string cookie_name_;
    std::chrono::seconds ttl_;
    std::string path_;
    std::string domain_;
    cookie_same_site same_site_;
    std::optional<bool> secure_;
    cookie_attribute_policy partitioned_;
    std::string secret_;
};

// Pluggable storage backend for server-side sessions.
//
// Virtual operations take owning std::string parameters by value so overrides
// may be implemented directly as lazy coroutines without dangling views.
// session_middleware validates cookie format and mints 48-character lowercase
// hex session IDs before calling save() or rotate().
class session_store {
public:
    virtual ~session_store() = default;

    session_store(const session_store&) = delete;
    session_store& operator=(const session_store&) = delete;
    session_store(session_store&&) = delete;
    session_store& operator=(session_store&&) = delete;

    // Loads the stored payload for `session_id`, or std::nullopt if absent or expired.
    [[nodiscard]] virtual task<std::optional<std::string>> load(std::string session_id, operation_options options = {}) = 0;

    // Persists a newly minted `session_id` with `payload` and positive `ttl`
    // only when `session_id` does not already exist (insert-only). Returns
    // false on ID collision.
    [[nodiscard]] virtual task<bool> save(std::string session_id, std::string payload, std::chrono::seconds ttl, operation_options options = {}) = 0;

    // Atomically replaces an existing `old_session_id` with `new_session_id`
    // carrying `payload` and positive `ttl`. Returns false if `old_session_id`
    // already expired or was revoked, or if `new_session_id` already exists.
    [[nodiscard]] virtual task<bool> rotate(std::string old_session_id, std::string new_session_id, std::string payload, std::chrono::seconds ttl, operation_options options = {}) = 0;

    // Removes `session_id`. Returns true if an entry existed and was deleted.
    [[nodiscard]] virtual task<bool> destroy(std::string session_id, operation_options options = {}) = 0;

protected:
    session_store() noexcept = default;
};

// Per-worker factory for creating worker-local session_store instances when
// registering session_middleware on an application or router. Supports move-only
// state captured into the factory.
using session_store_factory = move_only_function<std::shared_ptr<session_store>() const>;
using session_store_resolver = move_only_function<session_store&(context&)>;

// Executes one server-side session exchange around `next`: verifies the
// incoming cookie via `policy`, loads recognized sessions from `resolve_store`
// (owned synchronously before suspension and invoked lazily at most once per
// request), and persists mutations or deletions before the response head commits.
[[nodiscard]] task<void> run_session(const session_cookie_policy& policy RUVIA_LIFETIMEBOUND, session_store_resolver resolve_store, context& c RUVIA_LIFETIMEBOUND, next& next RUVIA_LIFETIMEBOUND);
task<void> run_session(const session_cookie_policy&&, session_store_resolver, context&, next&) = delete;
[[nodiscard]] task<void> run_session(const session_cookie_policy& policy RUVIA_LIFETIMEBOUND, session_store& store RUVIA_LIFETIMEBOUND, context& c RUVIA_LIFETIMEBOUND, next& next RUVIA_LIFETIMEBOUND);
task<void> run_session(const session_cookie_policy&&, session_store&, context&, next&) = delete;

// Server-side session middleware backed by a caller-supplied session_store or
// worker-local factory. Reads the configured cookie only when its ID is
// exactly 48 lowercase hexadecimal characters; other IDs are treated as absent.
// Before the response head is sent, persists changes with the configured TTL or
// deletes the session. A new or mutated session mints a random ID in an
// HttpOnly cookie.
class session_middleware final {
public:
    explicit session_middleware(std::shared_ptr<session_store> store, const session_config& config = {});
    explicit session_middleware(const session_store_factory& store_factory, const session_config& config = {});

    session_middleware(const session_middleware&) = delete;
    session_middleware& operator=(const session_middleware&) = delete;
    session_middleware(session_middleware&&) = delete;
    session_middleware& operator=(session_middleware&&) = delete;

    [[nodiscard]] task<void> invoke(context& c, next& next);

private:
    session_cookie_policy cookie_policy_;
    std::shared_ptr<session_store> store_;
};

}  // namespace ruvia
