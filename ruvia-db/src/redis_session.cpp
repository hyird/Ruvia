#include "ruvia/redis_session.h"

#ifdef RUVIA_ENABLE_REDIS

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "inline_storage.h"
#include "ruvia/context.h"
#include "ruvia/decimal_text.h"
#include "ruvia/middleware.h"
#include "ruvia/redis_executor.h"
#include "ruvia/task.h"
#include "session_state.h"

namespace ruvia {
namespace {

inline constexpr std::string_view session_rotation_script =
    "if redis.call('EXISTS', KEYS[1]) == 0 then return 0 end "
    "if not redis.call('SET', KEYS[2], ARGV[1], 'EX', ARGV[2], 'NX') then return 0 end "
    "redis.call('DEL', KEYS[1]) return 1";

// "<key prefix><session id>", inline for typical key sizes.
using session_key = detail::inline_text_concat<128>;

void validate_redis_session_ttl(std::chrono::seconds ttl) {
    if (ttl.count() <= 0) {
        throw std::invalid_argument("session TTL must be greater than zero");
    }
    if (ttl > std::chrono::duration_cast<std::chrono::seconds>(std::chrono::milliseconds::max())) {
        throw std::invalid_argument("session TTL must be representable in milliseconds");
    }
}

[[nodiscard]] task<std::optional<std::string>> redis_load_session(const redis_executor& redis, std::string_view key_prefix, std::string_view session_id, operation_options options) {
    if (!detail::is_valid_session_id(session_id)) {
        co_return std::nullopt;
    }
    auto get_task = [&] {
        const session_key key({key_prefix, session_id});
        return redis.with_options(std::move(options)).get(key.view());
    }();
    co_return co_await std::move(get_task);
}

[[nodiscard]] task<bool> redis_save_session(const redis_executor& redis, std::string_view key_prefix, std::string_view session_id, std::string_view payload, std::chrono::seconds ttl, operation_options options) {
    if (!detail::is_valid_session_id(session_id)) {
        throw std::invalid_argument("session ID must be 48 lowercase hexadecimal characters");
    }
    if (payload.empty()) {
        throw std::invalid_argument("session payload must not be empty");
    }
    validate_redis_session_ttl(ttl);
    auto set_task = [&] {
        const session_key key({key_prefix, session_id});
        redis_set_options set_opts;
        set_opts.condition_ = redis_set_condition::if_absent;
        set_opts.expiration_ = redis_set_expiration::expires_after(ttl);
        return redis.with_options(std::move(options)).set(key.view(), payload, std::move(set_opts));
    }();
    const auto result_value = co_await std::move(set_task);
    co_return result_value.applied();
}

[[nodiscard]] task<bool> redis_rotate_session(const redis_executor& redis, std::string_view key_prefix, std::string_view old_session_id, std::string_view new_session_id, std::string_view payload, std::chrono::seconds ttl, operation_options options) {
    if (!detail::is_valid_session_id(old_session_id) || !detail::is_valid_session_id(new_session_id) || payload.empty()) {
        co_return false;
    }
    validate_redis_session_ttl(ttl);
    static const redis_script rotation_script(session_rotation_script);
    auto eval_task = [&] {
        const session_key old_key({key_prefix, old_session_id});
        const session_key new_key({key_prefix, new_session_id});
        std::array<char, max_decimal_size> ttl_buffer;
        const auto ttl_text = format_decimal(ttl_buffer, static_cast<std::uint64_t>(ttl.count()));
        const std::array<std::string_view, 2> keys{old_key.view(), new_key.view()};
        const std::array<std::string_view, 2> args{payload, ttl_text};
        return redis.with_options(std::move(options)).eval_script(rotation_script, keys, args);
    }();
    const auto result_value = co_await std::move(eval_task);
    if (result_value.kind() == redis_value::kind_type::error) {
        throw redis_error(backend_error_code::command_failed, result_value.error());
    }
    co_return result_value.integer() == 1;
}

[[nodiscard]] task<bool> redis_destroy_session(const redis_executor& redis, std::string_view key_prefix, std::string_view session_id, operation_options options) {
    if (!detail::is_valid_session_id(session_id)) {
        co_return false;
    }
    auto del_task = [&] {
        const session_key key({key_prefix, session_id});
        return redis.with_options(std::move(options)).del(key.view());
    }();
    co_return (co_await std::move(del_task)) > 0;
}

class redis_session_store final : public session_store {
public:
    redis_session_store(redis_executor redis, std::string key_prefix) :
        redis_(std::move(redis)),
        key_prefix_(std::move(key_prefix)) {
        if (key_prefix_.empty()) {
            throw std::invalid_argument("session key prefix must not be empty");
        }
    }

    task<std::optional<std::string>> load(std::string session_id, operation_options options) override {
        co_return co_await redis_load_session(redis_, key_prefix_, session_id, std::move(options));
    }

    task<bool> save(std::string session_id, std::string payload, std::chrono::seconds ttl, operation_options options) override {
        co_return co_await redis_save_session(redis_, key_prefix_, session_id, payload, ttl, std::move(options));
    }

    task<bool> rotate(std::string old_session_id, std::string new_session_id, std::string payload, std::chrono::seconds ttl, operation_options options) override {
        co_return co_await redis_rotate_session(redis_, key_prefix_, old_session_id, new_session_id, payload, ttl, std::move(options));
    }

    task<bool> destroy(std::string session_id, operation_options options) override {
        co_return co_await redis_destroy_session(redis_, key_prefix_, session_id, std::move(options));
    }

private:
    redis_executor redis_;
    std::string key_prefix_;
};

[[nodiscard]] session_store_resolver make_redis_session_resolver(const redis_session_config& config) {
    if (config.redis_alias_.empty()) {
        throw std::invalid_argument("session Redis alias must not be empty");
    }
    if (config.key_prefix_.empty()) {
        throw std::invalid_argument("session key prefix must not be empty");
    }
    return [alias = config.redis_alias_, key_prefix = config.key_prefix_](context& c) -> std::shared_ptr<session_store> {
        return make_redis_session_store(ruvia::redis(c, alias), key_prefix);
    };
}

}  // namespace

std::shared_ptr<session_store> make_redis_session_store(const redis_executor& redis, std::string key_prefix) {
    return std::make_shared<redis_session_store>(redis, std::move(key_prefix));
}

redis_session_middleware::redis_session_middleware() :
    redis_session_middleware(redis_session_config{}) {}

redis_session_middleware::redis_session_middleware(const redis_session_config& config) :
    inner_(make_redis_session_resolver(config), config.session_) {}

task<void> redis_session_middleware::invoke(context& c, next& next_value) {
    return inner_.invoke(c, next_value);
}

}  // namespace ruvia

#endif  // RUVIA_ENABLE_REDIS
