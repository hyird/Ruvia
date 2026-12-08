#pragma once

#include <chrono>
#include <concepts>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "ruvia/borrowed_text.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_cookie.h"
#include "ruvia/middleware.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"

namespace ruvia::detail {

class context_session_state;
struct session_access;

}  // namespace ruvia::detail

namespace ruvia {

// A request-local capability bound by session_middleware. The handle borrows
// context state and therefore cannot escape the request.
// Changes are persisted automatically before the response head (including a
// stream head or a websocket/CONNECT handshake) is sent. Once that commit
// begins, set(), clear(), and regenerate() throw std::logic_error; payload()
// remains readable.
class session final {
public:
    [[nodiscard]] std::string_view payload() const& noexcept RUVIA_LIFETIMEBOUND;
    std::string_view payload() const&& = delete;
    [[nodiscard]] bool empty() const noexcept {
        return payload().empty();
    }
    // Every non-empty write replaces an existing session identity at commit.
    // Repeated writes in one request publish one new ID; reads keep the ID.
    void set(std::string_view payload);
    template <std::same_as<std::string> string_type>
    void set(string_type&& payload) {
        set_owned(std::move(payload));
    }
    void clear();
    // Rotate without changing the payload, for an authentication or privilege
    // transition that does not write the session. set() already requests rotation.
    // Replacing an expired or revoked session fails with HTTP 409.
    void regenerate();

private:
    explicit session(detail::context_session_state& state_value) noexcept :
        state_(&state_value) {}

    void set_owned(std::string&& payload);

    detail::context_session_state* state_;
    friend class context;
};

struct session_config final {
    std::string cookie_name_{"sid"};
    // Must be positive and representable in std::chrono::milliseconds;
    // otherwise construction throws std::invalid_argument.
    std::chrono::seconds ttl_{std::chrono::hours(24)};
    std::string path_{"/"};
    std::string domain_{};
    cookie_same_site same_site_{cookie_same_site::lax};
    // nullopt selects Secure from connection.scheme() == https; an explicit
    // bool forces emit or omit.
    std::optional<bool> secure_{};
    // Optional HMAC secret: when non-empty, signs the session ID cookie and
    // verifies incoming cookies with constant-time HMAC-SHA256 before store lookup.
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
    [[nodiscard]] std::optional<std::string_view> verify_cookie_id(std::string_view cookie_value RUVIA_LIFETIMEBOUND) const;
    template <detail::http_temporary_owning_char_string range_type>
    std::optional<std::string_view> verify_cookie_id(range_type&&) const = delete;
    // Formats the raw or HMAC-signed cookie value for `session_id`.
    [[nodiscard]] std::string format_cookie_value(std::string_view session_id) const;
    [[nodiscard]] cookie_options cookie_attributes(bool connection_secure) const noexcept;
    [[nodiscard]] cookie_options deletion_cookie_attributes(bool connection_secure) const noexcept;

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
// registering session_middleware on an application or router.
using session_store_factory = std::function<std::shared_ptr<session_store>()>;

// Executes one server-side session exchange around `next`: verifies the
// incoming cookie via `policy`, loads recognized sessions from `resolve_store`
// (invoked lazily at most once per request), and persists mutations or
// deletions before the response head commits.
[[nodiscard]] task<void> run_session(const session_cookie_policy& policy, function_ref<session_store&(context&)> resolve_store, context& c, next& next);
[[nodiscard]] task<void> run_session(const session_cookie_policy& policy, session_store& store, context& c, next& next);

// Server-side session middleware backed by a caller-supplied session_store or
// worker-local factory. Reads the configured cookie only when its ID is
// exactly 48 lowercase hexadecimal characters; other IDs are treated as absent.
// Before the response head is sent, persists changes with the configured TTL or
// deletes the session. A new or mutated session mints a random ID in an
// HttpOnly cookie.
class session_middleware final {
public:
    explicit session_middleware(std::shared_ptr<session_store> store, const session_config& config = {});
    explicit session_middleware(session_store_factory store_factory, const session_config& config = {});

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
