#include "ruvia/redis_session.h"

#ifdef RUVIA_ENABLE_REDIS

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "ruvia/context.h"
#include "ruvia/decimal_text.h"
#include "ruvia/redis_executor.h"
#include "ruvia/redis_installer.h"
#include "ruvia/task.h"

namespace ruvia {
namespace {

inline constexpr std::string_view session_rotation_script =
    "if redis.call('EXISTS', KEYS[1]) == 0 then return 0 end "
    "if not redis.call('SET', KEYS[2], ARGV[1], 'EX', ARGV[2], 'NX') then return 0 end "
    "redis.call('DEL', KEYS[1]) return 1";

// "<key prefix><session id>", stack SBO for typical key sizes.
class session_key final {
public:
    session_key(std::string_view prefix, std::string_view id) {
        const std::size_t total = prefix.size() + id.size();
        if (total <= inline_.size()) {
            if (!prefix.empty()) {
                std::memcpy(inline_.data(), prefix.data(), prefix.size());
            }
            if (!id.empty()) {
                std::memcpy(inline_.data() + prefix.size(), id.data(), id.size());
            }
            size_ = total;
            return;
        }
        spilled_.reserve(total);
        spilled_.append(prefix);
        spilled_.append(id);
    }

    session_key(const session_key&) = delete;
    session_key& operator=(const session_key&) = delete;

    [[nodiscard]] std::string_view view() const& noexcept RUVIA_LIFETIMEBOUND {
        return spilled_.empty() ? std::string_view(inline_.data(), size_) : std::string_view(spilled_);
    }
    std::string_view view() const&& = delete;

private:
    std::array<char, 128> inline_{};
    std::size_t size_{0};
    std::string spilled_{};
};

void validate_redis_session_ttl(std::chrono::seconds ttl) {
    if (ttl.count() <= 0) {
        throw std::invalid_argument("session TTL must be greater than zero");
    }
    if (ttl > std::chrono::duration_cast<std::chrono::seconds>((std::chrono::milliseconds::max)())) {
        throw std::invalid_argument("session TTL must be representable in milliseconds");
    }
}

[[nodiscard]] bool has_operation_overrides(const operation_options& options) noexcept {
    return options.timeout_.has_value() || options.stop_token_.has_state();
}

[[nodiscard]] task<std::optional<std::string>> make_empty_session_payload() {
    co_return std::nullopt;
}

class redis_session_store final : public session_store {
public:
    redis_session_store(redis_executor redis, std::string key_prefix) :
        redis_(std::move(redis)),
        key_prefix_(std::move(key_prefix)) {}

    task<std::optional<std::string>> load(std::string session_id, operation_options options) override {
        if (!session_cookie_policy::is_valid_id(session_id)) {
            return make_empty_session_payload();
        }
        const session_key key(key_prefix_, session_id);
        if (has_operation_overrides(options)) {
            return redis_.with_options(std::move(options)).get(key.view());
        }
        return redis_.get(key.view());
    }

    task<bool> save(std::string session_id, std::string payload, std::chrono::seconds ttl, operation_options options) override {
        if (!session_cookie_policy::is_valid_id(session_id)) {
            throw std::invalid_argument("session ID must be 48 lowercase hexadecimal characters");
        }
        if (payload.empty()) {
            throw std::invalid_argument("session payload must not be empty");
        }
        return write(session_id, payload, ttl, redis_set_condition::if_absent, std::move(options));
    }

    task<bool> update(std::string session_id, std::string payload, std::chrono::seconds ttl, operation_options options) override {
        if (!session_cookie_policy::is_valid_id(session_id) || payload.empty()) {
            return rejected();
        }
        return write(session_id, payload, ttl, redis_set_condition::if_present, std::move(options));
    }

    task<bool> rotate(std::string old_session_id, std::string new_session_id, std::string payload, std::chrono::seconds ttl, operation_options options) override {
        if (!session_cookie_policy::is_valid_id(old_session_id) || !session_cookie_policy::is_valid_id(new_session_id) || payload.empty()) {
            return rejected();
        }
        validate_redis_session_ttl(ttl);
        static const redis_script rotation_script(session_rotation_script);
        const session_key old_key(key_prefix_, old_session_id);
        const session_key new_key(key_prefix_, new_session_id);
        std::array<char, max_decimal_size> ttl_buffer;
        const auto ttl_text = format_decimal(ttl_buffer, static_cast<std::uint64_t>(ttl.count()));
        const std::array<std::string_view, 2> keys{old_key.view(), new_key.view()};
        const std::array<std::string_view, 2> args{payload, ttl_text};
        if (has_operation_overrides(options)) {
            return finish_rotation(redis_.with_options(std::move(options)).eval_script(rotation_script, keys, args));
        }
        return finish_rotation(redis_.eval_script(rotation_script, keys, args));
    }

    task<bool> destroy(std::string session_id, operation_options options) override {
        if (!session_cookie_policy::is_valid_id(session_id)) {
            return rejected();
        }
        const session_key key(key_prefix_, session_id);
        if (has_operation_overrides(options)) {
            return finish_delete(redis_.with_options(std::move(options)).del(key.view()));
        }
        return finish_delete(redis_.del(key.view()));
    }

private:
    // Encode while the store is alive. Only the scope-bound Redis task
    // crosses into the cold coroutine, never this or the key views.
    task<bool> write(std::string_view id, std::string_view payload, std::chrono::seconds ttl, redis_set_condition condition, operation_options options) {
        validate_redis_session_ttl(ttl);
        const session_key key(key_prefix_, id);
        redis_set_options set_opts{.condition_ = condition, .expiration_ = redis_set_expiration::expires_after(ttl)};
        if (has_operation_overrides(options)) {
            return finish_write(redis_.with_options(std::move(options)).set(key.view(), payload, std::move(set_opts)));
        }
        return finish_write(redis_.set(key.view(), payload, std::move(set_opts)));
    }

    static task<bool> rejected() {
        co_return false;
    }

    static task<bool> finish_write(task<redis_set_result> command) {
        co_return (co_await std::move(command)).applied();
    }

    static task<bool> finish_rotation(task<redis_value> command) {
        const auto result_value = co_await std::move(command);
        if (result_value.is_error()) {
            throw redis_error(backend_error_code::command_failed, result_value.error());
        }
        if (!result_value.is_integer()) {
            throw redis_error(backend_error_code::protocol_error, "redis session rotation returned non-integer reply");
        }
        co_return result_value.integer() == 1;
    }

    static task<bool> finish_delete(task<std::int64_t> command) {
        co_return (co_await std::move(command)) > 0;
    }

    redis_executor redis_;
    std::string key_prefix_;
};

}  // namespace

std::shared_ptr<session_store> make_redis_session_store(const redis_executor& redis, std::string key_prefix) {
    if (key_prefix.empty()) {
        throw std::invalid_argument("session key prefix must not be empty");
    }
    return std::make_shared<redis_session_store>(redis, std::move(key_prefix));
}

session_store_resolver redis_session_store_resolver(std::string redis_alias, redis_session_store_config config) {
    if (redis_alias.empty()) {
        throw std::invalid_argument("session Redis alias must not be empty");
    }
    if (config.key_prefix_.empty()) {
        throw std::invalid_argument("session key prefix must not be empty");
    }
    return session_store_resolver([alias = std::move(redis_alias), prefix = std::move(config.key_prefix_)](context& ctx) -> std::shared_ptr<session_store> {
        return make_redis_session_store(ruvia::redis(ctx, alias), prefix);
    });
}

}  // namespace ruvia

#endif  // RUVIA_ENABLE_REDIS
