#pragma once

#include <exception>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "context.h"
#include "context_response_state.h"
#include "http_cookie.h"
#include "http_response.h"
#include "secret_encoding.h"
#include "task.h"

namespace ruvia {
class session_middleware;
}  // namespace ruvia

namespace ruvia::detail {

struct session_untouched final {};

struct session_unrecognized final {
    std::string id_;
};

struct session_loaded final {
    std::string id_;
    std::string payload_;
};

struct session_persist_new final {
    std::string payload_;
};

struct session_rotate final {
    std::string old_id_;
    std::string payload_;
};

struct session_clear final {
    std::optional<std::string> old_id_;
};

class context_session_state final {
public:
    explicit context_session_state(const session_middleware* owner) noexcept :
        owner_(owner) {}

    context_session_state(const context_session_state&) = delete;
    context_session_state& operator=(const context_session_state&) = delete;

    [[nodiscard]] const session_middleware* owner() const noexcept {
        return owner_;
    }
    // The first commit freezes all mutation before any asynchronous storage I/O.
    // A failed commit is terminal: its external writes cannot safely be replayed.
    [[nodiscard]] bool try_commit_sync();
    [[nodiscard]] bool begin_commit();
    void finish_commit() noexcept;
    void fail_commit(std::exception_ptr exception) noexcept;
    void observe_presented_id(std::string_view id);
    void load_recognized(std::string_view payload);
    void load_recognized(std::string&& payload);
    void set(std::string_view payload);
    void set(std::string&& payload);
    void clear();
    void regenerate();

    [[nodiscard]] std::string_view payload() const& noexcept;
    [[nodiscard]] std::string_view payload() const&& = delete;

    [[nodiscard]] const session_untouched* untouched() const& noexcept {
        return std::get_if<session_untouched>(&value_);
    }
    [[nodiscard]] const session_untouched* untouched() const&& = delete;

    [[nodiscard]] const session_unrecognized* unrecognized() const& noexcept {
        return std::get_if<session_unrecognized>(&value_);
    }
    [[nodiscard]] const session_unrecognized* unrecognized() const&& = delete;

    [[nodiscard]] const session_loaded* loaded() const& noexcept {
        return std::get_if<session_loaded>(&value_);
    }
    [[nodiscard]] const session_loaded* loaded() const&& = delete;

    [[nodiscard]] const session_persist_new* persist_new() const& noexcept {
        return std::get_if<session_persist_new>(&value_);
    }
    [[nodiscard]] const session_persist_new* persist_new() const&& = delete;

    [[nodiscard]] const session_rotate* rotate() const& noexcept {
        return std::get_if<session_rotate>(&value_);
    }
    [[nodiscard]] const session_rotate* rotate() const&& = delete;

    [[nodiscard]] const session_clear* cleared() const& noexcept {
        return std::get_if<session_clear>(&value_);
    }
    [[nodiscard]] const session_clear* cleared() const&& = delete;

private:
    enum class phase_type : unsigned char { active,
        committing,
        committed,
        failed };
    void require_mutable() const;

    const session_middleware* owner_{nullptr};
    phase_type phase_{phase_type::active};
    std::exception_ptr failure_;
    std::variant<session_untouched, session_unrecognized, session_loaded, session_persist_new, session_rotate, session_clear> value_;
};

// Privileged access to a context's session slot, owned by session_middleware
// and wired into the response pre-commit hook chain.
struct session_access final {
    class binding_guard final {
    public:
        binding_guard(context& context_value, context_session_state& state_value);
        binding_guard(const binding_guard&) = delete;
        binding_guard& operator=(const binding_guard&) = delete;
        binding_guard(binding_guard&&) = delete;
        binding_guard& operator=(binding_guard&&) = delete;
        ~binding_guard();

    private:
        context& context_;
        before_commit_registration before_commit_;
    };

    [[nodiscard]] static bool available(const context& context_value) noexcept {
        return context_value.session_state_slot() != nullptr;
    }

    [[nodiscard]] static bool try_commit_sync(void* target, context& context_value);
    [[nodiscard]] static task<void> commit(void* target, context& context_value);
    [[nodiscard]] static task<void> commit(context& context_value, context_session_state& state_value);
};

#ifdef RUVIA_ENABLE_REDIS
inline constexpr std::string_view session_rotation_script =
    "if redis.call('EXISTS', KEYS[1]) == 0 then return 0 end "
    "if not redis.call('SET', KEYS[2], ARGV[1], 'EX', ARGV[2], 'NX') then return 0 end "
    "redis.call('DEL', KEYS[1]) return 1";
#endif

[[nodiscard]] inline bool is_valid_session_id(std::string_view id) noexcept {
    if (id.size() != secure_token_size) {
        return false;
    }
    for (const char ch : id) {
        const bool hex = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
        if (!hex) {
            return false;
        }
    }
    return true;
}

inline void set_session_cookie(http_response_headers& headers, std::string_view cookie_name, std::string_view value, const cookie_options& options) {
    headers.set_cookie(set_cookie_plan(cookie_name, value, options));
}

inline void append_session_cookie_header(http_response_headers& headers, std::string_view cookie_name, std::string_view id, bool secure) {
    set_session_cookie(headers, cookie_name, id,
        {
            .same_site_ = cookie_same_site::lax,
            .http_only_ = cookie_attribute_policy::emit,
            .secure_ = secure ? cookie_attribute_policy::emit : cookie_attribute_policy::omit,
        });
}

inline void append_expired_session_cookie_header(http_response_headers& headers, std::string_view cookie_name, bool secure) {
    set_session_cookie(headers, cookie_name, "",
        {
            .same_site_ = cookie_same_site::lax,
            .expires_ = cookie_deletion_expires,
            .http_only_ = cookie_attribute_policy::emit,
            .secure_ = secure ? cookie_attribute_policy::emit : cookie_attribute_policy::omit,
        });
}

}  // namespace ruvia::detail
