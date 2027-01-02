#pragma once

#ifdef RUVIA_ENABLE_REDIS

#include <algorithm>
#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/capability_scope.h"
#include "ruvia/data_common.h"
#include "ruvia/function_ref.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_abort.h"
#include "ruvia/operation_options.h"
#include "ruvia/redis_config.h"
#include "ruvia/redis_value.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_services.h"

namespace ruvia {

class redis_watch_queue;
class redis_watch_session;
class redis_subscription;
class redis_executor;
class request_io_metrics;

// Retry policy for redis_executor::in_watched_transaction() on WATCH conflict
// (EXEC returning nil), paralleling db_transaction_options.
struct redis_watch_options final {
    std::uint32_t max_retries_{0};
    timeout_duration retry_delay_{std::chrono::milliseconds(5)};
};

namespace detail {
struct redis_executor_access;
class redis_client_runtime;
using ::ruvia::redis_argument;
using ::ruvia::redis_argument_pack;
using ::ruvia::redis_pair_argument_pack;

// One scoped operation owns the command and its decoding. Mappers return
// owning values; their storage does not borrow the handle or client.
template <typename result_type, typename mapper_type>
task<result_type> map_redis_command(task<redis_value> command, mapper_type mapper) {
    auto reply = co_await std::move(command);
    if constexpr (std::is_void_v<result_type>) {
        mapper(std::move(reply));
    } else {
        co_return mapper(std::move(reply));
    }
}

template <typename result_type>
using redis_batch_slot_type = std::conditional_t<std::is_void_v<result_type>, std::monostate, result_type>;

template <typename result_type, result_type (*decoder)(redis_value&&)>
void invoke_redis_batch_decoder(redis_value&& reply_val, void* out) {
    using slot_type = redis_batch_slot_type<result_type>;
    auto* const target = static_cast<std::optional<slot_type>*>(out);
    if constexpr (std::is_void_v<result_type>) {
        decoder(std::move(reply_val));
        target->emplace();
    } else {
        target->emplace(decoder(std::move(reply_val)));
    }
}

// Positional commands always have nonempty input. Preserve server errors for
// the regular decoder; a set cannot substitute for an ordered array.
inline void check_redis_reply_count(const redis_value& reply, std::size_t expected) {
    if (expected != 0 && !reply.is_error() && (!reply.is_array() || reply.array().size() != expected)) {
        throw redis_error(backend_error_code::protocol_error, "redis reply does not match requested positions");
    }
}

template <typename result_type>
struct redis_typed_decoder final {
    result_type (*decode_)(redis_value&&);
    void (*decode_slot_)(redis_value&&, void*);
    std::size_t expected_count_{0};

    result_type operator()(redis_value&& reply) const {
        check_redis_reply_count(reply, expected_count_);
        return decode_(std::move(reply));
    }
};

template <typename result_type, result_type (*decoder)(redis_value&&)>
[[nodiscard]] constexpr redis_typed_decoder<result_type> make_redis_typed_decoder() noexcept {
    return {decoder, &invoke_redis_batch_decoder<result_type, decoder>};
}

struct redis_owned_command final {
    static constexpr std::size_t inline_capacity = 256;

    redis_owned_command() noexcept = default;
    explicit redis_owned_command(std::string&& wire) noexcept :
        wire_(std::move(wire)) {}
    redis_owned_command(const redis_owned_command& other);
    redis_owned_command& operator=(const redis_owned_command& other);
    redis_owned_command(redis_owned_command&& other) noexcept;
    redis_owned_command& operator=(redis_owned_command&& other) noexcept;

    [[nodiscard]] std::string_view view() const& noexcept RUVIA_LIFETIMEBOUND {
        return inline_size_ != 0 ? std::string_view(inline_.data(), inline_size_) : std::string_view(wire_);
    }
    std::string_view view() const&& = delete;

    [[nodiscard]] bool empty() const noexcept {
        return inline_size_ == 0 && wire_.empty();
    }

    std::string wire_{};
    std::uint16_t inline_size_{0};
    std::array<char, inline_capacity> inline_;
};

// Pre-encoded EVALSHA RESP wire payload plus the byte offset right after the
// SHA-1 bulk string (`<numkeys>\r\n...`), so NOSCRIPT fallback builds EVAL
// by concatenating a new EVAL header + body with the remaining tail view.
struct redis_encoded_script_call final {
    std::string evalsha_wire_;
    std::size_t args_tail_offset_{0};
};

[[nodiscard]] redis_owned_command make_owned_redis_command(std::span<const std::string_view> args);
[[nodiscard]] redis_owned_command make_owned_redis_command(std::span<const std::string> args);
[[nodiscard]] redis_owned_command make_owned_redis_command(std::string_view first, std::span<const std::string_view> rest = {});
[[nodiscard]] redis_encoded_script_call make_redis_encoded_script_call(std::string_view sha1, std::span<const std::string_view> keys, std::span<const std::string_view> args);

// Shared typed command layouts for direct execution, pipelines and transactions.
[[nodiscard]] redis_owned_command make_redis_integer_command(std::string_view command, std::string_view key, std::int64_t value);
[[nodiscard]] redis_owned_command make_redis_range_command(std::string_view command, std::string_view key, std::int64_t start, std::int64_t stop, bool with_scores = false);
[[nodiscard]] redis_owned_command make_redis_zadd_command(std::string_view key, double score, std::string_view member);
[[nodiscard]] redis_owned_command make_redis_zadd_command(std::string_view key, std::span<const std::pair<double, std::string_view>> members);

// Adjacent inline commands share a chunk. A heap-backed command keeps its
// allocation until the complete request size is known.
class redis_batch_wire final {
public:
    void append(redis_owned_command&& command);
    void drain_to(std::string& output, std::string_view suffix = "");
    void clear() noexcept {
        tail_.clear();
        prefix_.clear();
        count_ = 0;
        heap_tail_ = false;
        has_barrier_ = false;
    }

    void mark_barrier() noexcept {
        has_barrier_ = true;
    }
    [[nodiscard]] bool has_barrier() const noexcept {
        return has_barrier_;
    }

    [[nodiscard]] std::size_t size() const noexcept {
        return count_;
    }

private:
    std::string tail_;
    std::vector<std::string> prefix_;
    std::size_t count_{0};
    bool heap_tail_{false};
    bool has_barrier_{false};
};

struct redis_direct_container final {
    std::size_t count_;
    std::size_t buffered_elements_;
    bool map_;
};

// The command coroutine owns the decoder. The connection's worker calls it
// synchronously per token until completion or detachment; text borrows the reader.
using redis_direct_token = std::variant<std::monostate, bool, std::int64_t, double, std::string_view, redis_direct_container>;
using redis_direct_sink = function_ref<void(const redis_direct_token&, std::size_t, std::size_t)>;

template <typename t_type>
struct unwrap_redis_optional {
    using type = t_type;
};
template <typename inner_type>
struct unwrap_redis_optional<std::optional<inner_type>> {
    using type = inner_type;
};
template <typename t_type>
using unwrap_redis_optional_t = typename unwrap_redis_optional<t_type>::type;

template <typename t_type>
struct redis_pair_traits;
template <typename key_type, typename value_type>
struct redis_pair_traits<std::pair<key_type, value_type>> {
    using first_t = key_type;
    using second_t = value_type;
};
template <>
struct redis_pair_traits<redis_key_value> : redis_pair_traits<std::pair<std::string, std::string>> {};
template <>
struct redis_pair_traits<redis_scored_value> : redis_pair_traits<std::pair<std::string, double>> {};

template <typename t_type>
concept redis_direct_scalar = std::same_as<t_type, std::remove_cvref_t<t_type>> && text_scalar<t_type> && !std::same_as<t_type, std::string_view>;

template <typename t_type>
concept redis_direct_element = redis_direct_scalar<unwrap_redis_optional_t<t_type>>;

template <typename t_type>
concept redis_direct_pair =
    redis_direct_element<typename redis_pair_traits<t_type>::first_t> &&
    redis_direct_element<typename redis_pair_traits<t_type>::second_t>;

template <typename t_type>
struct is_redis_vector : std::false_type {};
template <typename item_type, typename allocator_type>
struct is_redis_vector<std::vector<item_type, allocator_type>> : std::true_type {};
template <typename t_type>
inline constexpr bool is_redis_vector_v = is_redis_vector<t_type>::value;

template <typename t_type>
concept redis_direct_vector =
    is_redis_vector_v<t_type> &&
    (redis_direct_element<typename t_type::value_type> || redis_direct_pair<typename t_type::value_type>);

template <typename t_type>
concept redis_direct_associative_map =
    requires(t_type& map, typename t_type::key_type key, typename t_type::mapped_type mapped) {
        typename t_type::key_type;
        typename t_type::mapped_type;
        map.clear();
        map.emplace(std::move(key), std::move(mapped));
    } &&
    redis_direct_scalar<typename t_type::key_type> &&
    redis_direct_element<typename t_type::mapped_type>;

template <typename t_type>
concept redis_direct_result_inner =
    redis_direct_scalar<t_type> ||
    redis_direct_pair<t_type> ||
    redis_direct_vector<t_type> ||
    redis_direct_associative_map<t_type>;

template <typename t_type>
concept redis_direct_unpackable =
    std::same_as<t_type, void> || redis_direct_result_inner<unwrap_redis_optional_t<t_type>>;

template <redis_direct_element element_type>
[[nodiscard]] element_type decode_direct_element(const redis_direct_token& token) {
    using scalar_type = unwrap_redis_optional_t<element_type>;
    if (std::holds_alternative<std::monostate>(token)) {
        if constexpr (is_optional_v<element_type>) {
            return std::nullopt;
        } else {
            throw redis_error(backend_error_code::protocol_error, "unexpected nil redis reply");
        }
    }
    if (const auto* text = std::get_if<std::string_view>(&token)) {
        if constexpr (std::same_as<scalar_type, std::string>) {
            return element_type(*text);
        } else {
            if constexpr (std::floating_point<scalar_type>) {
                if (const auto special = redis_special_float<scalar_type>(*text)) {
                    return element_type(*special);
                }
            }
            return element_type(convert_text<scalar_type>(*text));
        }
    }
    const auto convert = [](auto number) -> element_type {
        auto parsed = try_redis_number<scalar_type>(number);
        if (!parsed) {
            throw std::move(parsed).error();
        }
        return element_type(std::move(*parsed));
    };
    if (const auto* integer = std::get_if<std::int64_t>(&token)) {
        if constexpr (std::is_arithmetic_v<scalar_type>) {
            return convert(*integer);
        } else {
            throw redis_error(backend_error_code::protocol_error, "unexpected integer redis reply");
        }
    }
    if (const auto* boolean = std::get_if<bool>(&token)) {
        return convert(*boolean);
    }
    return convert(std::get<double>(token));
}

template <typename result_type>
class redis_typed_direct_sink final {
    using unwrapped_type = unwrap_redis_optional_t<result_type>;

public:
    void operator()(const redis_direct_token& token, std::size_t depth, std::size_t index) {
        if constexpr (!std::is_void_v<result_type>) {
            if (const auto* container = std::get_if<redis_direct_container>(&token)) {
                begin_container(*container, depth, index);
            } else if (depth == 0) {
                if constexpr (redis_direct_scalar<unwrapped_type>) {
                    value_.emplace(decode_direct_element<result_type>(token));
                } else {
                    if constexpr (is_optional_v<result_type>) {
                        if (std::holds_alternative<std::monostate>(token)) {
                            value_.emplace(std::nullopt);
                            return;
                        }
                    }
                    throw redis_error(backend_error_code::protocol_error, "expected a redis container reply");
                }
            } else {
                accept_element(token, depth, index);
            }
        }
    }

    [[nodiscard]] result_type take_result() {
        // hiredis publishes only a complete frame, after all child callbacks.
        return std::move(*value_);
    }

private:
    [[nodiscard]] auto& storage() noexcept {
        if constexpr (is_optional_v<result_type>) {
            return **value_;
        } else {
            return *value_;
        }
    }

    static auto make_pending_key_slot() {
        if constexpr (redis_direct_vector<unwrapped_type>) {
            using item_type = typename unwrapped_type::value_type;
            if constexpr (redis_direct_pair<item_type>) {
                return std::optional<typename redis_pair_traits<item_type>::first_t>{};
            } else {
                return std::monostate{};
            }
        } else if constexpr (redis_direct_pair<unwrapped_type>) {
            return std::optional<typename redis_pair_traits<unwrapped_type>::first_t>{};
        } else if constexpr (redis_direct_associative_map<unwrapped_type>) {
            return std::optional<typename unwrapped_type::key_type>{};
        } else {
            return std::monostate{};
        }
    }

    void begin_container(const redis_direct_container& container, std::size_t depth, std::size_t index) {
        if (depth != 0) {
            if constexpr (redis_direct_vector<unwrapped_type>) {
                if constexpr (redis_direct_pair<typename unwrapped_type::value_type>) {
                    if (depth == 1 && !container.map_ && container.count_ == 2 && (index == 0 || nested_pairs_)) {
                        nested_pairs_ = true;
                        return;
                    }
                }
            }
            throw redis_error(backend_error_code::protocol_error, "unexpected nested container in redis reply");
        }
        if constexpr (redis_direct_vector<unwrapped_type>) {
            using item_type = typename unwrapped_type::value_type;
            if constexpr (redis_direct_pair<item_type>) {
                odd_count_ = container.count_ % 2 != 0;
            } else if (container.map_) {
                throw redis_error(backend_error_code::protocol_error, "unexpected redis map for scalar vector");
            }
            value_.emplace(unwrapped_type{});
            constexpr std::size_t initial_bytes = 64U * 1024U;
            const auto items = container.map_ ? container.buffered_elements_ / 2 : container.buffered_elements_;
            storage().reserve((std::min)(items, initial_bytes / sizeof(item_type)));
        } else if constexpr (redis_direct_pair<unwrapped_type>) {
            if (container.count_ != 2) {
                throw redis_error(backend_error_code::protocol_error, "unexpected redis pair reply");
            }
        } else if constexpr (redis_direct_associative_map<unwrapped_type>) {
            if (container.count_ % 2 != 0) {
                throw redis_error(backend_error_code::protocol_error, "unexpected redis map reply");
            }
            value_.emplace(unwrapped_type{});
        } else {
            throw redis_error(backend_error_code::protocol_error, "unexpected container for scalar redis reply");
        }
    }

    template <redis_direct_pair pair_type>
    void accept_pair(const redis_direct_token& token, std::size_t index) {
        using traits = redis_pair_traits<pair_type>;
        if (index % 2 == 0) {
            pending_key_.emplace(decode_direct_element<typename traits::first_t>(token));
            return;
        }
        auto second = decode_direct_element<typename traits::second_t>(token);
        pair_type pair(std::move(*pending_key_), std::move(second));
        pending_key_.reset();
        if constexpr (redis_direct_vector<unwrapped_type>) {
            storage().push_back(std::move(pair));
        } else {
            value_.emplace(std::move(pair));
        }
    }

    void accept_element(const redis_direct_token& token, std::size_t depth, std::size_t index) {
        if constexpr (redis_direct_vector<unwrapped_type>) {
            using item_type = typename unwrapped_type::value_type;
            if constexpr (redis_direct_pair<item_type>) {
                if (nested_pairs_ ? depth != 2 : odd_count_) {
                    throw redis_error(backend_error_code::protocol_error, "invalid redis pair sequence");
                }
                accept_pair<item_type>(token, index);
            } else {
                storage().push_back(decode_direct_element<item_type>(token));
            }
        } else if constexpr (redis_direct_pair<unwrapped_type>) {
            accept_pair<unwrapped_type>(token, index);
        } else if constexpr (redis_direct_associative_map<unwrapped_type>) {
            if (index % 2 == 0) {
                pending_key_.emplace(decode_direct_element<typename unwrapped_type::key_type>(token));
            } else {
                auto mapped = decode_direct_element<typename unwrapped_type::mapped_type>(token);
                storage().emplace(std::move(*pending_key_), std::move(mapped));
                pending_key_.reset();
            }
        }
    }

    [[no_unique_address]] std::conditional_t<std::is_void_v<result_type>, std::monostate, std::optional<result_type>> value_{};
    [[no_unique_address]] decltype(make_pending_key_slot()) pending_key_{};
    bool nested_pairs_{false};
    bool odd_count_{false};
};

class redis_watched_session;

enum class redis_pooled_admission_kind : std::uint8_t {
    ordinary,
    blocking_pool,
};

[[nodiscard]] redis_pooled_admission_kind classify_redis_pooled_command(std::span<const std::string_view> args);
void require_bounded_redis_wait(const operation_options& options, const stop_token& host_stop, const char* message);
void validate_redis_watched_command(std::span<const std::string_view> args);
void validate_redis_watch_options(const redis_watch_options& options);
[[nodiscard]] redis_owned_command make_redis_watch_command(std::span<const std::string_view> keys);
[[nodiscard]] redis_owned_command make_redis_watch_command(std::span<const std::string> keys);

[[nodiscard]] task<void> run_redis_direct_pool_command(
    redis_pool& pool,
    redis_owned_command command,
    redis_direct_sink& sink,
    operation_options options,
    stop_token request_stop,
    request_io_metrics* io_metrics);

[[nodiscard]] task<void> run_redis_direct_pool_script(
    redis_pool& pool,
    redis_script script,
    redis_encoded_script_call call,
    redis_direct_sink& sink,
    operation_options options,
    stop_token request_stop,
    request_io_metrics* io_metrics);

[[nodiscard]] capability_scope& watched_session_scope(redis_watched_session& session) noexcept;
[[nodiscard]] task<redis_value> run_redis_watched_session_raw(redis_watched_session& session, redis_owned_command command);
[[nodiscard]] task<void> run_redis_watched_session_direct(redis_watched_session& session, redis_owned_command command, redis_direct_sink& sink);
[[nodiscard]] task<std::optional<std::vector<redis_value>>> run_redis_watched_session_exec(redis_watched_session& session, redis_batch_wire commands);
[[nodiscard]] task<void> run_redis_watched_session_discard(redis_watched_session& session);

[[nodiscard]] task<bool> execute_pool_watched_transaction(
    redis_pool& pool,
    redis_owned_command watch_command,
    function_ref<task<void>(redis_watch_session&)> callback,
    redis_watch_options watch_options,
    operation_options options,
    stop_token request_stop,
    request_io_metrics* io_metrics);

template <typename result_type>
[[nodiscard]] task<result_type> run_direct_redis_command(
    redis_pool& pool,
    redis_owned_command command,
    operation_options options,
    stop_token request_stop,
    request_io_metrics* io_metrics) {
    redis_typed_direct_sink<result_type> decoder;
    redis_direct_sink sink(decoder);
    co_await run_redis_direct_pool_command(pool, std::move(command), sink, std::move(options), std::move(request_stop), io_metrics);
    if constexpr (!std::is_void_v<result_type>) {
        co_return decoder.take_result();
    }
}

template <typename result_type>
[[nodiscard]] task<result_type> run_direct_redis_script(
    redis_pool& pool,
    redis_script script,
    redis_encoded_script_call call,
    operation_options options,
    stop_token request_stop,
    request_io_metrics* io_metrics) {
    redis_typed_direct_sink<result_type> decoder;
    redis_direct_sink sink(decoder);
    co_await run_redis_direct_pool_script(pool, std::move(script), std::move(call), sink, std::move(options), std::move(request_stop), io_metrics);
    if constexpr (!std::is_void_v<result_type>) {
        co_return decoder.take_result();
    }
}

template <typename result_type>
[[nodiscard]] task<result_type> run_direct_watched_command(redis_watched_session& session, redis_owned_command command) {
    redis_typed_direct_sink<result_type> decoder;
    redis_direct_sink sink(decoder);
    co_await run_redis_watched_session_direct(session, std::move(command), sink);
    if constexpr (!std::is_void_v<result_type>) {
        co_return decoder.take_result();
    }
}

template <typename return_type>
struct redis_watched_task_traits;
template <typename inner_type>
struct redis_watched_task_traits<task<inner_type>> final {
    using inner_result_type = inner_type;
    using outer_result_type = std::conditional_t<std::is_void_v<inner_type>, bool, std::optional<inner_type>>;
};

template <typename fn_type, typename slot_type>
[[nodiscard]] task<void> invoke_watched_transaction_callback(fn_type& fn, slot_type& inner_result, redis_watch_session& tx) {
    using inner_result_t = typename redis_watched_task_traits<std::invoke_result_t<fn_type&, redis_watch_session&>>::inner_result_type;
    inner_result.reset();
    if constexpr (std::is_void_v<inner_result_t>) {
        co_await std::invoke(fn, tx);
        inner_result.emplace();
    } else {
        inner_result.emplace(co_await std::invoke(fn, tx));
    }
}

template <typename fn_type, typename slot_type>
struct watched_transaction_invoker final {
    fn_type& fn_;
    slot_type& inner_result_;

    [[nodiscard]] task<void> operator()(redis_watch_session& tx) const {
        return invoke_watched_transaction_callback(fn_, inner_result_, tx);
    }
};

template <typename fn_type>
[[nodiscard]] task<typename redis_watched_task_traits<std::invoke_result_t<fn_type&, redis_watch_session&>>::outer_result_type> run_watched_transaction(
    redis_pool& pool,
    operation_options options,
    stop_token request_stop,
    request_io_metrics* io_metrics,
    redis_owned_command watch_command,
    redis_watch_options watch_options,
    fn_type fn) {
    using inner_result_t = typename redis_watched_task_traits<std::invoke_result_t<fn_type&, redis_watch_session&>>::inner_result_type;
    using slot_type = std::optional<std::conditional_t<std::is_void_v<inner_result_t>, std::monostate, inner_result_t>>;
    slot_type inner_result;
    watched_transaction_invoker<fn_type, slot_type> invoker{.fn_ = fn, .inner_result_ = inner_result};
    const bool committed = co_await execute_pool_watched_transaction(
        pool,
        std::move(watch_command),
        function_ref<task<void>(redis_watch_session&)>(invoker),
        std::move(watch_options),
        std::move(options),
        std::move(request_stop),
        io_metrics);
    if constexpr (std::is_void_v<inner_result_t>) {
        co_return committed;
    } else {
        if (!committed) {
            co_return std::nullopt;
        }
        co_return std::move(*inner_result);
    }
}

}  // namespace detail

template <typename t_type>
concept redis_direct_unpackable = detail::redis_direct_unpackable<t_type>;

template <typename fn_type>
concept redis_watched_callback =
    std::move_constructible<fn_type> &&
    std::invocable<fn_type&, redis_watch_session&> &&
    requires {
        typename detail::redis_watched_task_traits<std::invoke_result_t<fn_type&, redis_watch_session&>>::outer_result_type;
    };

template <redis_watched_callback fn_type>
using redis_watched_result_t = typename detail::redis_watched_task_traits<std::invoke_result_t<fn_type&, redis_watch_session&>>::outer_result_type;

namespace detail {

enum class redis_batch_mode : std::uint8_t {
    pipeline,
    transaction,
};

template <redis_batch_mode mode>
class redis_batch;

// What one typed command returns on a command surface: the executor's awaited,
// decoded reply, or the batch itself after queueing the command.
template <typename surface_type>
struct redis_command_reply;

template <>
struct redis_command_reply<redis_executor> final {
    template <typename result_type>
    using type = task<result_type>;
};

template <>
struct redis_command_reply<redis_watch_session> final {
    template <typename result_type>
    using type = task<result_type>;
};

template <>
struct redis_command_reply<redis_watch_queue> final {
    template <typename result_type>
    using type = redis_watch_queue&;
};

template <redis_batch_mode mode>
struct redis_command_reply<redis_batch<mode>> final {
    template <typename result_type>
    using type = redis_batch<mode>&;
};

}  // namespace detail

// The single typed command table. redis_executor awaits each command and
// decodes its reply; redis_pipeline / redis_transaction queue the command and
// return themselves, and exec() yields the raw redis_value replies in queue
// order (an element decodes like the executor's result of the same command).
// Same shape as redis-plus-plus, whose Pipeline / Transaction mirror the Redis
// command set, and go-redis, whose Pipeliner implements Cmdable. Commands a
// batch cannot carry -- blocking reads and subscriptions -- are executor-only.
//
// Every call synchronously encodes its arguments into owned storage, so views
// only have to outlive the call. Pooled commands are const-callable; mutable
// batch commands preserve the builder's lvalue/rvalue category.
template <typename surface_type>
class redis_command_set {
    template <typename result_type>
    using reply = typename detail::redis_command_reply<surface_type>::template type<result_type>;

    using command_surface = std::conditional_t<std::same_as<surface_type, redis_executor>, const surface_type, surface_type>;

    static constexpr bool is_executor_surface = std::same_as<surface_type, redis_executor>;
    static constexpr bool is_watched_tx_surface = std::same_as<surface_type, redis_watch_session>;
    static constexpr bool is_queue_surface = std::same_as<surface_type, redis_watch_queue>;
    static constexpr bool is_lvalue_only_surface = is_watched_tx_surface || is_queue_surface;
    static constexpr bool is_batch_surface = !is_executor_surface && !is_lvalue_only_surface;

#define RUVIA_DETAIL_REDIS_COMMAND(result, name, parameters, bare_parameters, arguments)                     \
public:                                                                                                      \
    [[nodiscard]] reply<result> name parameters const&                                                       \
        requires is_executor_surface                                                                         \
    {                                                                                                        \
        return name##_command(static_cast<const surface_type&>(*this) RUVIA_DETAIL_REDIS_FORWARD arguments); \
    }                                                                                                        \
    [[nodiscard]] reply<result> name parameters& RUVIA_LIFETIMEBOUND                                         \
        requires is_watched_tx_surface                                                                       \
    {                                                                                                        \
        return name##_command(static_cast<surface_type&>(*this) RUVIA_DETAIL_REDIS_FORWARD arguments);       \
    }                                                                                                        \
    reply<result> name parameters& RUVIA_LIFETIMEBOUND                                                       \
        requires(is_batch_surface || is_queue_surface)                                                       \
    {                                                                                                        \
        return name##_command(static_cast<surface_type&>(*this) RUVIA_DETAIL_REDIS_FORWARD arguments);       \
    }                                                                                                        \
    surface_type&& name parameters&& RUVIA_LIFETIMEBOUND                                                     \
        requires is_batch_surface                                                                            \
    {                                                                                                        \
        name##_command(static_cast<surface_type&>(*this) RUVIA_DETAIL_REDIS_FORWARD arguments);              \
        return static_cast<surface_type&&>(*this);                                                           \
    }                                                                                                        \
                                                                                                             \
private:                                                                                                     \
    static reply<result> name##_command(command_surface& self RUVIA_DETAIL_REDIS_FORWARD bare_parameters);
#define RUVIA_DETAIL_REDIS_FORWARD(...) __VA_OPT__(, ) __VA_ARGS__
    RUVIA_DETAIL_REDIS_COMMAND(void, ping, (), (), ())
    RUVIA_DETAIL_REDIS_COMMAND(std::string, ping, (std::string_view message), (std::string_view message), (message))
    RUVIA_DETAIL_REDIS_COMMAND(std::string, info, (std::string_view section = {}), (std::string_view section), (section))
    RUVIA_DETAIL_REDIS_COMMAND(std::optional<std::string>, get, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::vector<std::optional<std::string>>, mget, (std::span<const std::string_view> keys), (std::span<const std::string_view> keys), (keys))
    RUVIA_DETAIL_REDIS_COMMAND(redis_set_result, set, (std::string_view key, std::string_view value, redis_set_options options = {}), (std::string_view key, std::string_view value, redis_set_options options), (key, value, options))
    RUVIA_DETAIL_REDIS_COMMAND(void, mset, (std::span<const std::pair<std::string_view, std::string_view>> items), (std::span<const std::pair<std::string_view, std::string_view>> items), (items))
    RUVIA_DETAIL_REDIS_COMMAND(std::optional<std::string>, get_del, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, append, (std::string_view key, std::string_view value), (std::string_view key, std::string_view value), (key, value))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, strlen, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, incr, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, incr_by, (std::string_view key, std::int64_t value), (std::string_view key, std::int64_t value), (key, value))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, decr, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, decr_by, (std::string_view key, std::int64_t value), (std::string_view key, std::int64_t value), (key, value))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, del, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, del, (std::span<const std::string_view> keys), (std::span<const std::string_view> keys), (keys))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, unlink, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, unlink, (std::span<const std::string_view> keys), (std::span<const std::string_view> keys), (keys))
    RUVIA_DETAIL_REDIS_COMMAND(bool, exists, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(bool, touch, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::string, type, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(void, rename, (std::string_view key, std::string_view new_key), (std::string_view key, std::string_view new_key), (key, new_key))
    RUVIA_DETAIL_REDIS_COMMAND(bool, rename_nx, (std::string_view key, std::string_view new_key), (std::string_view key, std::string_view new_key), (key, new_key))
    RUVIA_DETAIL_REDIS_COMMAND(bool, expire, (std::string_view key, timeout_duration ttl), (std::string_view key, timeout_duration ttl), (key, ttl))
    RUVIA_DETAIL_REDIS_COMMAND(bool, pexpire, (std::string_view key, timeout_duration ttl), (std::string_view key, timeout_duration ttl), (key, ttl))
    RUVIA_DETAIL_REDIS_COMMAND(bool, expire_at, (std::string_view key, std::chrono::system_clock::time_point expires_at), (std::string_view key, std::chrono::system_clock::time_point expires_at), (key, expires_at))
    RUVIA_DETAIL_REDIS_COMMAND(bool, persist, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(redis_ttl, ttl, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(redis_ttl, pttl, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::optional<std::string>, hget, (std::string_view key, std::string_view field), (std::string_view key, std::string_view field), (key, field))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, hset, (std::string_view key, std::string_view field, std::string_view value), (std::string_view key, std::string_view field, std::string_view value), (key, field, value))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, hset, (std::string_view key, std::span<const std::pair<std::string_view, std::string_view>> fields), (std::string_view key, std::span<const std::pair<std::string_view, std::string_view>> fields), (key, fields))
    RUVIA_DETAIL_REDIS_COMMAND(std::vector<std::optional<std::string>>, hmget, (std::string_view key, std::span<const std::string_view> fields), (std::string_view key, std::span<const std::string_view> fields), (key, fields))
    RUVIA_DETAIL_REDIS_COMMAND(std::vector<redis_key_value>, hget_all, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, hdel, (std::string_view key, std::string_view field), (std::string_view key, std::string_view field), (key, field))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, hdel, (std::string_view key, std::span<const std::string_view> fields), (std::string_view key, std::span<const std::string_view> fields), (key, fields))
    RUVIA_DETAIL_REDIS_COMMAND(bool, hexists, (std::string_view key, std::string_view field), (std::string_view key, std::string_view field), (key, field))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, hlen, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::vector<std::string>, hkeys, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::vector<std::string>, hvals, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, hincr_by, (std::string_view key, std::string_view field, std::int64_t value), (std::string_view key, std::string_view field, std::int64_t value), (key, field, value))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, lpush, (std::string_view key, std::string_view value), (std::string_view key, std::string_view value), (key, value))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, lpush, (std::string_view key, std::span<const std::string_view> values), (std::string_view key, std::span<const std::string_view> values), (key, values))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, rpush, (std::string_view key, std::string_view value), (std::string_view key, std::string_view value), (key, value))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, rpush, (std::string_view key, std::span<const std::string_view> values), (std::string_view key, std::span<const std::string_view> values), (key, values))
    RUVIA_DETAIL_REDIS_COMMAND(std::optional<std::string>, lpop, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::optional<std::string>, rpop, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, llen, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::vector<std::string>, lrange, (std::string_view key, std::int64_t start, std::int64_t stop), (std::string_view key, std::int64_t start, std::int64_t stop), (key, start, stop))
    RUVIA_DETAIL_REDIS_COMMAND(std::optional<std::string>, lindex, (std::string_view key, std::int64_t index), (std::string_view key, std::int64_t index), (key, index))
    RUVIA_DETAIL_REDIS_COMMAND(void, lset, (std::string_view key, std::int64_t index, std::string_view value), (std::string_view key, std::int64_t index, std::string_view value), (key, index, value))
    RUVIA_DETAIL_REDIS_COMMAND(void, ltrim, (std::string_view key, std::int64_t start, std::int64_t stop), (std::string_view key, std::int64_t start, std::int64_t stop), (key, start, stop))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, lrem, (std::string_view key, std::int64_t count, std::string_view value), (std::string_view key, std::int64_t count, std::string_view value), (key, count, value))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, sadd, (std::string_view key, std::string_view member), (std::string_view key, std::string_view member), (key, member))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, sadd, (std::string_view key, std::span<const std::string_view> members), (std::string_view key, std::span<const std::string_view> members), (key, members))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, srem, (std::string_view key, std::string_view member), (std::string_view key, std::string_view member), (key, member))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, srem, (std::string_view key, std::span<const std::string_view> members), (std::string_view key, std::span<const std::string_view> members), (key, members))
    RUVIA_DETAIL_REDIS_COMMAND(std::vector<std::string>, smembers, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, scard, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(bool, sis_member, (std::string_view key, std::string_view member), (std::string_view key, std::string_view member), (key, member))
    RUVIA_DETAIL_REDIS_COMMAND(std::optional<std::string>, spop, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::optional<std::string>, srand_member, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::vector<std::string>, sinter, (std::span<const std::string_view> keys), (std::span<const std::string_view> keys), (keys))
    RUVIA_DETAIL_REDIS_COMMAND(std::vector<std::string>, sunion, (std::span<const std::string_view> keys), (std::span<const std::string_view> keys), (keys))
    RUVIA_DETAIL_REDIS_COMMAND(std::vector<std::string>, sdiff, (std::span<const std::string_view> keys), (std::span<const std::string_view> keys), (keys))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, zadd, (std::string_view key, double score, std::string_view member), (std::string_view key, double score, std::string_view member), (key, score, member))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, zadd, (std::string_view key, std::span<const std::pair<double, std::string_view>> members), (std::string_view key, std::span<const std::pair<double, std::string_view>> members), (key, members))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, zrem, (std::string_view key, std::string_view member), (std::string_view key, std::string_view member), (key, member))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, zrem, (std::string_view key, std::span<const std::string_view> members), (std::string_view key, std::span<const std::string_view> members), (key, members))
    RUVIA_DETAIL_REDIS_COMMAND(std::vector<std::string>, zrange, (std::string_view key, std::int64_t start, std::int64_t stop), (std::string_view key, std::int64_t start, std::int64_t stop), (key, start, stop))
    RUVIA_DETAIL_REDIS_COMMAND(std::vector<redis_scored_value>, zrange_with_scores, (std::string_view key, std::int64_t start, std::int64_t stop), (std::string_view key, std::int64_t start, std::int64_t stop), (key, start, stop))
    RUVIA_DETAIL_REDIS_COMMAND(std::optional<double>, zscore, (std::string_view key, std::string_view member), (std::string_view key, std::string_view member), (key, member))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, zcard, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, zcount, (std::string_view key, double min, double max), (std::string_view key, double min, double max), (key, min, max))
    RUVIA_DETAIL_REDIS_COMMAND(redis_scan_result, scan, (redis_scan_options options = {}), (redis_scan_options options), (options))
    RUVIA_DETAIL_REDIS_COMMAND(redis_hscan_result, hscan, (std::string_view key, redis_scan_options options = {}), (std::string_view key, redis_scan_options options), (key, options))
    RUVIA_DETAIL_REDIS_COMMAND(redis_scan_result, sscan, (std::string_view key, redis_scan_options options = {}), (std::string_view key, redis_scan_options options), (key, options))
    RUVIA_DETAIL_REDIS_COMMAND(redis_zscan_result, zscan, (std::string_view key, redis_scan_options options = {}), (std::string_view key, redis_scan_options options), (key, options))
    RUVIA_DETAIL_REDIS_COMMAND(redis_value, eval, (std::string_view script, std::span<const std::string_view> keys = {}, std::span<const std::string_view> args = {}), (std::string_view script, std::span<const std::string_view> keys, std::span<const std::string_view> args), (script, keys, args))
    RUVIA_DETAIL_REDIS_COMMAND(redis_value, eval_sha, (std::string_view sha1, std::span<const std::string_view> keys = {}, std::span<const std::string_view> args = {}), (std::string_view sha1, std::span<const std::string_view> keys, std::span<const std::string_view> args), (sha1, keys, args))
    RUVIA_DETAIL_REDIS_COMMAND(std::string, script_load, (std::string_view script), (std::string_view script), (script))
    RUVIA_DETAIL_REDIS_COMMAND(std::vector<bool>, script_exists, (std::span<const std::string_view> sha1s), (std::span<const std::string_view> sha1s), (sha1s))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, publish, (std::string_view channel, std::string_view payload), (std::string_view channel, std::string_view payload), (channel, payload))
#undef RUVIA_DETAIL_REDIS_FORWARD
#undef RUVIA_DETAIL_REDIS_COMMAND

public:
    reply<std::vector<std::optional<std::string>>> mget(std::initializer_list<std::string_view> keys) const = delete;
    reply<void> mset(std::initializer_list<std::pair<std::string_view, std::string_view>> items) const = delete;
    reply<std::int64_t> del(std::initializer_list<std::string_view> keys) const = delete;
    reply<std::int64_t> unlink(std::initializer_list<std::string_view> keys) const = delete;
    reply<std::int64_t> hset(std::string_view key, std::initializer_list<std::pair<std::string_view, std::string_view>> fields) const = delete;
    reply<std::vector<std::optional<std::string>>> hmget(std::string_view key, std::initializer_list<std::string_view> fields) const = delete;
    reply<std::int64_t> hdel(std::string_view key, std::initializer_list<std::string_view> fields) const = delete;
    reply<std::int64_t> lpush(std::string_view key, std::initializer_list<std::string_view> values) const = delete;
    reply<std::int64_t> rpush(std::string_view key, std::initializer_list<std::string_view> values) const = delete;
    reply<std::int64_t> sadd(std::string_view key, std::initializer_list<std::string_view> members) const = delete;
    reply<std::int64_t> srem(std::string_view key, std::initializer_list<std::string_view> members) const = delete;
    reply<std::int64_t> zadd(std::string_view key, std::initializer_list<std::pair<double, std::string_view>> members) const = delete;
    reply<std::int64_t> zrem(std::string_view key, std::initializer_list<std::string_view> members) const = delete;
    reply<std::vector<std::string>> sinter(std::initializer_list<std::string_view> keys) const = delete;
    reply<std::vector<std::string>> sunion(std::initializer_list<std::string_view> keys) const = delete;
    reply<std::vector<std::string>> sdiff(std::initializer_list<std::string_view> keys) const = delete;
    reply<std::vector<bool>> script_exists(std::initializer_list<std::string_view> sha1s) const = delete;

    // Multi-argument commands as ordinary arguments: mget(a, b, c) instead of a
    // hand-built array plus a span. A span argument is not convertible to
    // string_view and therefore never selects one of these.
#define RUVIA_DETAIL_REDIS_EXPAND(...) __VA_ARGS__
#define RUVIA_DETAIL_REDIS_VARIADIC(result, name, pack, condition, parameters, arguments, ...)                 \
public:                                                                                                        \
    template <typename... pack>                                                                                \
        requires(is_executor_surface && (RUVIA_DETAIL_REDIS_EXPAND condition))                                 \
    [[nodiscard]] reply<result> name parameters const& {                                                       \
        return name##_arguments(static_cast<const surface_type&>(*this), RUVIA_DETAIL_REDIS_EXPAND arguments); \
    }                                                                                                          \
    template <typename... pack>                                                                                \
        requires(is_watched_tx_surface && (RUVIA_DETAIL_REDIS_EXPAND condition))                               \
    [[nodiscard]] reply<result> name parameters& RUVIA_LIFETIMEBOUND {                                         \
        return name##_arguments(static_cast<surface_type&>(*this), RUVIA_DETAIL_REDIS_EXPAND arguments);       \
    }                                                                                                          \
    template <typename... pack>                                                                                \
        requires((is_batch_surface || is_queue_surface) && (RUVIA_DETAIL_REDIS_EXPAND condition))              \
    reply<result> name parameters& RUVIA_LIFETIMEBOUND {                                                       \
        return name##_arguments(static_cast<surface_type&>(*this), RUVIA_DETAIL_REDIS_EXPAND arguments);       \
    }                                                                                                          \
    template <typename... pack>                                                                                \
        requires(is_batch_surface && (RUVIA_DETAIL_REDIS_EXPAND condition))                                    \
    surface_type&& name parameters&& RUVIA_LIFETIMEBOUND {                                                     \
        name##_arguments(static_cast<surface_type&>(*this), RUVIA_DETAIL_REDIS_EXPAND arguments);              \
        return static_cast<surface_type&&>(*this);                                                             \
    }                                                                                                          \
                                                                                                               \
private:                                                                                                       \
    template <typename... pack>                                                                                \
        requires(RUVIA_DETAIL_REDIS_EXPAND condition)                                                          \
    static reply<result> name##_arguments(command_surface& self, RUVIA_DETAIL_REDIS_EXPAND parameters) {       \
        __VA_ARGS__                                                                                            \
    }
    RUVIA_DETAIL_REDIS_VARIADIC(std::vector<std::optional<std::string>>, mget, keys_type, (redis_argument_pack<keys_type...>), (keys_type && ... keys), (std::forward<keys_type>(keys)...), const std::string_view views[]{std::string_view(keys)...}; return self.mget(std::span<const std::string_view>(views));)
    RUVIA_DETAIL_REDIS_VARIADIC(std::int64_t, del, keys_type, ((redis_argument_pack<keys_type...> && sizeof...(keys_type) >= 2)), (keys_type && ... keys), (std::forward<keys_type>(keys)...), const std::string_view views[]{std::string_view(keys)...}; return self.del(std::span<const std::string_view>(views));)
    RUVIA_DETAIL_REDIS_VARIADIC(std::int64_t, unlink, keys_type, ((redis_argument_pack<keys_type...> && sizeof...(keys_type) >= 2)), (keys_type && ... keys), (std::forward<keys_type>(keys)...), const std::string_view views[]{std::string_view(keys)...}; return self.unlink(std::span<const std::string_view>(views));)
    RUVIA_DETAIL_REDIS_VARIADIC(void, mset, args_type, (redis_pair_argument_pack<args_type...>), (args_type && ... args), (std::forward<args_type>(args)...), const auto items = pair_arguments(std::string_view(args)...); return self.mset(std::span<const std::pair<std::string_view, std::string_view>>(items));)
    RUVIA_DETAIL_REDIS_VARIADIC(std::int64_t, hset, args_type, ((redis_pair_argument_pack<args_type...> && sizeof...(args_type) >= 4)), (std::string_view key, args_type&&... args), (key, std::forward<args_type>(args)...), const auto fields = pair_arguments(std::string_view(args)...); return self.hset(key, std::span<const std::pair<std::string_view, std::string_view>>(fields));)
    RUVIA_DETAIL_REDIS_VARIADIC(std::vector<std::optional<std::string>>, hmget, fields_type, (redis_argument_pack<fields_type...>), (std::string_view key, fields_type&&... fields), (key, std::forward<fields_type>(fields)...), const std::string_view views[]{std::string_view(fields)...}; return self.hmget(key, std::span<const std::string_view>(views));)
    RUVIA_DETAIL_REDIS_VARIADIC(std::int64_t, hdel, fields_type, ((redis_argument_pack<fields_type...> && sizeof...(fields_type) >= 2)), (std::string_view key, fields_type&&... fields), (key, std::forward<fields_type>(fields)...), const std::string_view views[]{std::string_view(fields)...}; return self.hdel(key, std::span<const std::string_view>(views));)
    RUVIA_DETAIL_REDIS_VARIADIC(std::int64_t, lpush, values_type, ((redis_argument_pack<values_type...> && sizeof...(values_type) >= 2)), (std::string_view key, values_type&&... values), (key, std::forward<values_type>(values)...), const std::string_view views[]{std::string_view(values)...}; return self.lpush(key, std::span<const std::string_view>(views));)
    RUVIA_DETAIL_REDIS_VARIADIC(std::int64_t, rpush, values_type, ((redis_argument_pack<values_type...> && sizeof...(values_type) >= 2)), (std::string_view key, values_type&&... values), (key, std::forward<values_type>(values)...), const std::string_view views[]{std::string_view(values)...}; return self.rpush(key, std::span<const std::string_view>(views));)
    RUVIA_DETAIL_REDIS_VARIADIC(std::int64_t, sadd, members_type, ((redis_argument_pack<members_type...> && sizeof...(members_type) >= 2)), (std::string_view key, members_type&&... members), (key, std::forward<members_type>(members)...), const std::string_view views[]{std::string_view(members)...}; return self.sadd(key, std::span<const std::string_view>(views));)
    RUVIA_DETAIL_REDIS_VARIADIC(std::int64_t, srem, members_type, ((redis_argument_pack<members_type...> && sizeof...(members_type) >= 2)), (std::string_view key, members_type&&... members), (key, std::forward<members_type>(members)...), const std::string_view views[]{std::string_view(members)...}; return self.srem(key, std::span<const std::string_view>(views));)
    RUVIA_DETAIL_REDIS_VARIADIC(std::int64_t, zrem, members_type, ((redis_argument_pack<members_type...> && sizeof...(members_type) >= 2)), (std::string_view key, members_type&&... members), (key, std::forward<members_type>(members)...), const std::string_view views[]{std::string_view(members)...}; return self.zrem(key, std::span<const std::string_view>(views));)
    RUVIA_DETAIL_REDIS_VARIADIC(std::vector<std::string>, sinter, keys_type, (redis_argument_pack<keys_type...>), (keys_type && ... keys), (std::forward<keys_type>(keys)...), const std::string_view views[]{std::string_view(keys)...}; return self.sinter(std::span<const std::string_view>(views));)
    RUVIA_DETAIL_REDIS_VARIADIC(std::vector<std::string>, sunion, keys_type, (redis_argument_pack<keys_type...>), (keys_type && ... keys), (std::forward<keys_type>(keys)...), const std::string_view views[]{std::string_view(keys)...}; return self.sunion(std::span<const std::string_view>(views));)
    RUVIA_DETAIL_REDIS_VARIADIC(std::vector<std::string>, sdiff, keys_type, (redis_argument_pack<keys_type...>), (keys_type && ... keys), (std::forward<keys_type>(keys)...), const std::string_view views[]{std::string_view(keys)...}; return self.sdiff(std::span<const std::string_view>(views));)
    RUVIA_DETAIL_REDIS_VARIADIC(std::vector<bool>, script_exists, sha1s_type, (redis_argument_pack<sha1s_type...>), (sha1s_type && ... sha1s), (std::forward<sha1s_type>(sha1s)...), const std::string_view views[]{std::string_view(sha1s)...}; return self.script_exists(std::span<const std::string_view>(views));)
#undef RUVIA_DETAIL_REDIS_VARIADIC
#undef RUVIA_DETAIL_REDIS_EXPAND

protected:
    redis_command_set() noexcept = default;
    redis_command_set(const redis_command_set&) noexcept = default;
    redis_command_set(redis_command_set&&) noexcept = default;
    redis_command_set& operator=(const redis_command_set&) noexcept = default;
    redis_command_set& operator=(redis_command_set&&) noexcept = default;
    ~redis_command_set() = default;

private:
    // Hands one encoded command and its reply decoder to the surface.
    template <typename result_type, result_type (*decoder)(redis_value&&)>
    static reply<result_type> typed(command_surface& self, detail::redis_owned_command&& command, std::size_t expected_count = 0) {
        auto entry = detail::make_redis_typed_decoder<result_type, decoder>();
        entry.expected_count_ = expected_count;
        return self.template issue<result_type>(std::move(command), entry);
    }

    template <typename result_type>
    static reply<result_type> typed(command_surface& self, detail::redis_owned_command&& command, detail::redis_typed_decoder<result_type> decoder) {
        return self.template issue<result_type>(std::move(command), decoder);
    }

    static reply<redis_value> raw(command_surface& self, detail::redis_owned_command&& command);

    // Reassembles a flat alternating argument list into the pair sequence the
    // span overloads take.
    template <typename... args_type>
    [[nodiscard]] static constexpr auto pair_arguments(args_type... args) {
        static_assert(sizeof...(args_type) % 2 == 0);
        const std::string_view flat[]{args...};
        std::array<std::pair<std::string_view, std::string_view>, sizeof...(args_type) / 2> pairs{};
        for (std::size_t index = 0; index < pairs.size(); ++index) {
            pairs[index] = {flat[2 * index], flat[2 * index + 1]};
        }
        return pairs;
    }
};

template <typename result_type>
using redis_batch_slot_t = detail::redis_batch_slot_type<result_type>;

namespace detail {
using ::ruvia::redis_batch_slot_t;

struct redis_batch_decoder_entry final {
    const void* result_type_key_{nullptr};
    void (*invoke_)(redis_value&&, void*){nullptr};
    std::size_t expected_count_{0};

    friend bool operator==(const redis_batch_decoder_entry&, const redis_batch_decoder_entry&) noexcept = default;
};

// A homogeneous batch needs just one decoder. After the first change, store
// entries by position: two SET options can have the same type but different decoders.
class redis_batch_decoders final {
public:
    void push_back(const redis_batch_decoder_entry& entry);
    void pop_back() noexcept;
    void clear() noexcept {
        first_ = {};
        repeated_ = 0;
        rest_.clear();
    }
    [[nodiscard]] bool accepts(const void* result_type_key) const noexcept;

    [[nodiscard]] std::size_t size() const noexcept {
        return repeated_ + rest_.size();
    }
    [[nodiscard]] const redis_batch_decoder_entry& operator[](std::size_t index) const& noexcept RUVIA_LIFETIMEBOUND {
        return index < repeated_ ? first_ : rest_[index - repeated_];
    }
    const redis_batch_decoder_entry& operator[](std::size_t) const&& = delete;

private:
    redis_batch_decoder_entry first_;
    std::size_t repeated_{0};
    std::vector<redis_batch_decoder_entry> rest_;
};

template <typename requested_type>
[[nodiscard]] redis_batch_slot_t<requested_type> decode_redis_batch_slot(const redis_batch_decoder_entry& entry, redis_value&& reply) {
    using slot_type = redis_batch_slot_t<requested_type>;
    if constexpr (std::is_same_v<slot_type, redis_value>) {
        return std::move(reply);
    } else {
        check_redis_reply_count(reply, entry.expected_count_);
        std::optional<slot_type> out;
        entry.invoke_(std::move(reply), &out);
        return std::move(*out);
    }
}

template <typename... results_type>
[[nodiscard]] task<std::tuple<redis_batch_slot_t<results_type>...>> map_redis_batch_tuple(task<std::vector<redis_value>> batch_task, redis_batch_decoders decoders) {
    auto replies = co_await std::move(batch_task);
    if (replies.size() != sizeof...(results_type)) {
        throw redis_error(backend_error_code::protocol_error, "redis batch reply count does not match queued commands");
    }
    co_return [&]<std::size_t... indices>(std::index_sequence<indices...>) {
        return std::tuple<redis_batch_slot_t<results_type>...>{
            decode_redis_batch_slot<results_type>(decoders[indices], std::move(replies[indices]))...,
        };
    }(std::index_sequence_for<results_type...>{});
}

template <typename result_type>
[[nodiscard]] task<std::vector<redis_batch_slot_t<result_type>>> map_redis_batch_vector(task<std::vector<redis_value>> batch_task, redis_batch_decoders decoders) {
    using slot_type = redis_batch_slot_t<result_type>;
    auto replies = co_await std::move(batch_task);
    if (replies.size() != decoders.size()) {
        throw redis_error(backend_error_code::protocol_error, "redis batch reply count does not match queued commands");
    }
    if constexpr (std::is_same_v<slot_type, redis_value>) {
        co_return replies;
    } else {
        std::vector<slot_type> results;
        results.reserve(replies.size());
        for (std::size_t index = 0; index < replies.size(); ++index) {
            results.push_back(decode_redis_batch_slot<result_type>(decoders[index], std::move(replies[index])));
        }
        co_return results;
    }
}

template <typename... results_type>
[[nodiscard]] task<std::optional<std::tuple<redis_batch_slot_t<results_type>...>>> map_optional_redis_batch_tuple(task<std::optional<std::vector<redis_value>>> batch_task, redis_batch_decoders decoders) {
    auto replies = co_await std::move(batch_task);
    if (!replies) {
        co_return std::nullopt;
    }
    if (replies->size() != sizeof...(results_type)) {
        throw redis_error(backend_error_code::protocol_error, "redis batch reply count does not match queued commands");
    }
    co_return [&]<std::size_t... indices>(std::index_sequence<indices...>) {
        return std::tuple<redis_batch_slot_t<results_type>...>{
            decode_redis_batch_slot<results_type>(decoders[indices], std::move((*replies)[indices]))...,
        };
    }(std::index_sequence_for<results_type...>{});
}

template <typename result_type>
[[nodiscard]] task<std::optional<std::vector<redis_batch_slot_t<result_type>>>> map_optional_redis_batch_vector(task<std::optional<std::vector<redis_value>>> batch_task, redis_batch_decoders decoders) {
    using slot_type = redis_batch_slot_t<result_type>;
    auto replies = co_await std::move(batch_task);
    if (!replies) {
        co_return std::nullopt;
    }
    if (replies->size() != decoders.size()) {
        throw redis_error(backend_error_code::protocol_error, "redis batch reply count does not match queued commands");
    }
    if constexpr (std::is_same_v<slot_type, redis_value>) {
        co_return std::move(*replies);
    } else {
        std::vector<slot_type> results;
        results.reserve(replies->size());
        for (std::size_t index = 0; index < replies->size(); ++index) {
            results.push_back(decode_redis_batch_slot<result_type>(decoders[index], std::move((*replies)[index])));
        }
        co_return results;
    }
}

// Typed commands come from redis_command_set; exec() returns their raw replies,
// while exec_as<...>() and exec_each<...>() run each command's typed decoder.
template <redis_batch_mode mode>
class redis_batch final : public ::ruvia::redis_command_set<redis_batch<mode>> {
public:
    redis_batch(const redis_batch&) = delete;
    redis_batch& operator=(const redis_batch&) = delete;
    redis_batch(redis_batch&& other) noexcept;
    redis_batch& operator=(redis_batch&&) = delete;

    [[nodiscard]] std::size_t size() const noexcept {
        return wire_.size();
    }
    [[nodiscard]] bool empty() const noexcept {
        return wire_.size() == 0;
    }
    void clear() noexcept {
        wire_.clear();
        decoders_.clear();
    }

    // 非事务 pipeline 接受 WAIT/WAITAOF；其他阻塞命令以及事务内屏障均拒绝。
    // 屏障要求继承的 operation_options 有 timeout_ 或可取消的 stop_token_。
    redis_batch& command(argument_list<std::string_view> args) & RUVIA_LIFETIMEBOUND;
    redis_batch&& command(argument_list<std::string_view> args) && RUVIA_LIFETIMEBOUND {
        command(args.span());
        return std::move(*this);
    }

    // Every command owns its arguments before this call returns.
    template <typename... args_type>
        requires redis_argument_pack<args_type...>
    redis_batch& command(args_type&&... args) & RUVIA_LIFETIMEBOUND {
        const std::string_view views[]{std::string_view(args)...};
        return command(std::span<const std::string_view>(views));
    }

    template <typename... args_type>
        requires redis_argument_pack<args_type...>
    redis_batch&& command(args_type&&... args) && RUVIA_LIFETIMEBOUND {
        command(std::forward<args_type>(args)...);
        return std::move(*this);
    }

    // Queue EVAL in place: a cache miss must never move a script past a
    // subsequent command or barrier. Script errors stay in their reply slot.
    redis_batch& eval_script(const redis_script& script, argument_list<std::string_view> keys = {}, argument_list<std::string_view> args = {}) & RUVIA_LIFETIMEBOUND
        requires(mode == redis_batch_mode::pipeline);
    redis_batch&& eval_script(const redis_script& script, argument_list<std::string_view> keys = {}, argument_list<std::string_view> args = {}) && RUVIA_LIFETIMEBOUND
        requires(mode == redis_batch_mode::pipeline)
    {
        eval_script(script, keys.span(), args.span());
        return std::move(*this);
    }

    // Consumes the batch before returning the lazy task, so the coroutine frame
    // owns every command and never borrows this builder through `this`.
    [[nodiscard]] task<std::vector<redis_value>> exec() &&;

    // Executes the batch and decodes each reply into a heterogeneous tuple.
    // `void` commands map to `std::monostate` (pass `void` or `std::monostate`
    // in `results_type...`); `redis_value` preserves any slot undecoded.
    template <typename... results_type>
    [[nodiscard]] task<std::tuple<redis_batch_slot_t<results_type>...>> exec_as() && {
        require_ready();
        if (decoders_.size() != sizeof...(results_type)) {
            throw std::invalid_argument("redis batch command count does not match exec_as arity");
        }
        bool matched = true;
        [&]<std::size_t... indices>(std::index_sequence<indices...>) {
            ((matched = matched && (std::is_same_v<redis_batch_slot_t<results_type>, redis_value> || decoders_[indices].result_type_key_ == type_key<redis_batch_slot_t<results_type>>())), ...);
        }(std::index_sequence_for<results_type...>{});
        if (!matched) {
            throw std::invalid_argument("redis batch command result type does not match exec_as");
        }
        auto batch = consume();
        return registration_.attach(detail::map_redis_batch_tuple<results_type...>(std::move(batch), std::move(decoders_)));
    }

    // Executes a homogeneous batch and decodes every reply as `result_type`
    // (`void` commands produce `std::vector<std::monostate>`).
    template <typename result_type>
    [[nodiscard]] task<std::vector<redis_batch_slot_t<result_type>>> exec_each() && {
        using slot_type = redis_batch_slot_t<result_type>;
        // A pipeline reads one reply per command. Only EXEC takes its reply
        // count from a server-supplied array and needs the size check below.
        if constexpr (mode == redis_batch_mode::pipeline && std::is_same_v<slot_type, redis_value>) {
            return std::move(*this).exec();
        } else {
            require_ready();
            if constexpr (!std::is_same_v<slot_type, redis_value>) {
                if (!decoders_.accepts(type_key<slot_type>())) {
                    throw std::invalid_argument("redis batch command result type does not match exec_each");
                }
            }
            auto batch = consume();
            return registration_.attach(detail::map_redis_batch_vector<result_type>(std::move(batch), std::move(decoders_)));
        }
    }

private:
    friend class ::ruvia::redis_executor;
    friend class ::ruvia::redis_command_set<redis_batch>;

    // `io_metrics` is the request's counter block, or null outside a request;
    // `request_stop` is the caller request's cancellation, empty outside one.
    redis_batch(detail::redis_pool& pool, operation_options options, stop_token request_stop, ::ruvia::capability_scope& scope, request_io_metrics* io_metrics) noexcept;
    void require_ready() const;
    [[nodiscard]] task<std::vector<redis_value>> consume();
    redis_batch& append_owned(detail::redis_owned_command&& command, detail::redis_batch_decoder_entry decoder);

    template <typename result_type>
    redis_batch& issue(detail::redis_owned_command&& command, detail::redis_typed_decoder<result_type> decoder) {
        using slot_type = detail::redis_batch_slot_t<result_type>;
        require_ready();
        return append_owned(std::move(command), detail::redis_batch_decoder_entry{type_key<slot_type>(), decoder.decode_slot_, decoder.expected_count_});
    }

    void expire_capability() noexcept;

    detail::redis_pool* pool_;
    operation_options options_;
    stop_token request_stop_;
    detail::redis_batch_wire wire_;
    detail::redis_batch_decoders decoders_;
    request_io_metrics* io_metrics_;
    ::ruvia::capability_registration<&redis_batch::expire_capability> registration_;
};

}  // namespace detail

using redis_pipeline = detail::redis_batch<detail::redis_batch_mode::pipeline>;
using redis_transaction = detail::redis_batch<detail::redis_batch_mode::transaction>;

// Queued write buffer for an optimistic WATCH transaction. Every command is
// flushed inside MULTI ... EXEC either via explicit `tx.exec()` / `exec_as()` /
// `exec_each()` or automatically when the callback returns.
class redis_watch_queue final : public redis_command_set<redis_watch_queue> {
public:
    redis_watch_queue(const redis_watch_queue&) = delete;
    redis_watch_queue& operator=(const redis_watch_queue&) = delete;
    redis_watch_queue(redis_watch_queue&&) = delete;
    redis_watch_queue& operator=(redis_watch_queue&&) = delete;

    redis_watch_queue& command(argument_list<std::string_view> args) & RUVIA_LIFETIMEBOUND;

    template <typename... args_type>
        requires redis_argument_pack<args_type...>
    redis_watch_queue& command(args_type&&... args) & RUVIA_LIFETIMEBOUND {
        const std::string_view views[]{std::string_view(args)...};
        return command(std::span<const std::string_view>(views));
    }

    [[nodiscard]] bool empty() const noexcept {
        return commands_.size() == 0;
    }
    [[nodiscard]] std::size_t size() const noexcept {
        return commands_.size();
    }
    void clear() noexcept {
        commands_.clear();
        decoders_.clear();
    }

private:
    friend class redis_watch_session;
    friend class redis_command_set<redis_watch_queue>;
    friend class detail::redis_pool;

    redis_watch_queue() noexcept = default;
    void require_ready() const;
    void invalidate() noexcept {
        active_ = false;
    }

    redis_watch_queue& append_owned(detail::redis_owned_command&& command, detail::redis_batch_decoder_entry decoder);

    template <typename result_type>
    redis_watch_queue& issue(detail::redis_owned_command&& command, detail::redis_typed_decoder<result_type> decoder) {
        using slot_type = detail::redis_batch_slot_t<result_type>;
        require_ready();
        return append_owned(std::move(command), detail::redis_batch_decoder_entry{type_key<slot_type>(), decoder.decode_slot_, decoder.expected_count_});
    }

    detail::redis_batch_wire commands_;
    detail::redis_batch_decoders decoders_;
    bool active_{true};
};

// Connection-pinned optimistic WATCH transaction handle passed to
// `redis_executor::in_watched_transaction()`. Commands invoked directly on `*this`
// execute immediately on the WATCH-bound physical connection; commands queued
// via `queue()` execute atomically inside `MULTI ... EXEC` when `exec()` /
// `exec_as()` / `exec_each()` is awaited (returning the EXEC replies or
// `std::nullopt` on WATCH conflict), or automatically on return if neither
// `exec*()` nor `discard()` was called.
class redis_watch_session final : public redis_command_set<redis_watch_session> {
public:
    redis_watch_session(const redis_watch_session&) = delete;
    redis_watch_session& operator=(const redis_watch_session&) = delete;
    redis_watch_session(redis_watch_session&&) = delete;
    redis_watch_session& operator=(redis_watch_session&&) = delete;

    [[nodiscard]] redis_watch_queue& queue() & noexcept RUVIA_LIFETIMEBOUND {
        return queue_;
    }

    template <typename result_type = redis_value>
        requires(std::same_as<result_type, redis_value> || redis_direct_unpackable<result_type>)
    [[nodiscard]] task<result_type> command(argument_list<std::string_view> args) & RUVIA_LIFETIMEBOUND {
        auto& session = require_session();
        const auto span = args.span();
        detail::validate_redis_watched_command(span);
        auto owned = detail::make_owned_redis_command(span);
        if constexpr (std::same_as<result_type, redis_value>) {
            return detail::watched_session_scope(session).attach(detail::run_redis_watched_session_raw(session, std::move(owned)));
        } else {
            return detail::watched_session_scope(session).attach(detail::run_direct_watched_command<result_type>(session, std::move(owned)));
        }
    }

    template <typename result_type = redis_value, typename... args_type>
        requires((std::same_as<result_type, redis_value> || redis_direct_unpackable<result_type>) && redis_argument_pack<args_type...>)
    [[nodiscard]] task<result_type> command(args_type&&... args) & RUVIA_LIFETIMEBOUND {
        const std::string_view views[]{std::string_view(args)...};
        return command<result_type>(std::span<const std::string_view>(views));
    }

    // Atomically executes all commands queued in `queue()` inside MULTI ... EXEC.
    // Returns the EXEC reply array on commit, or std::nullopt if WATCH aborted
    // the transaction due to concurrent key modification.
    [[nodiscard]] task<std::optional<std::vector<redis_value>>> exec() & RUVIA_LIFETIMEBOUND;

    // Atomically executes `queue()` and decodes each EXEC reply into a
    // heterogeneous tuple; returns std::nullopt on WATCH conflict.
    template <typename... results_type>
    [[nodiscard]] task<std::optional<std::tuple<redis_batch_slot_t<results_type>...>>> exec_as() & RUVIA_LIFETIMEBOUND {
        auto& session = require_session();
        if (queue_.decoders_.size() != sizeof...(results_type)) {
            throw std::invalid_argument("redis watched transaction command count does not match exec_as arity");
        }
        bool matched = true;
        [&]<std::size_t... indices>(std::index_sequence<indices...>) {
            ((matched = matched && (std::is_same_v<redis_batch_slot_t<results_type>, redis_value> || queue_.decoders_[indices].result_type_key_ == type_key<redis_batch_slot_t<results_type>>())), ...);
        }(std::index_sequence_for<results_type...>{});
        if (!matched) {
            throw std::invalid_argument("redis watched transaction command result type does not match exec_as");
        }
        auto commands = std::exchange(queue_.commands_, {});
        auto decoders = std::exchange(queue_.decoders_, {});
        settle();
        auto raw_exec = detail::run_redis_watched_session_exec(session, std::move(commands));
        return detail::watched_session_scope(session).attach(detail::map_optional_redis_batch_tuple<results_type...>(std::move(raw_exec), std::move(decoders)));
    }

    // Atomically executes a homogeneous `queue()` and decodes every EXEC reply
    // as `result_type`; returns std::nullopt on WATCH conflict.
    template <typename result_type>
    [[nodiscard]] task<std::optional<std::vector<redis_batch_slot_t<result_type>>>> exec_each() & RUVIA_LIFETIMEBOUND {
        using slot_type = redis_batch_slot_t<result_type>;
        auto& session = require_session();
        if constexpr (!std::is_same_v<slot_type, redis_value>) {
            if (!queue_.decoders_.accepts(type_key<slot_type>())) {
                throw std::invalid_argument("redis watched transaction command result type does not match exec_each");
            }
        }
        auto commands = std::exchange(queue_.commands_, {});
        auto decoders = std::exchange(queue_.decoders_, {});
        settle();
        auto raw_exec = detail::run_redis_watched_session_exec(session, std::move(commands));
        return detail::watched_session_scope(session).attach(detail::map_optional_redis_batch_vector<result_type>(std::move(raw_exec), std::move(decoders)));
    }

    // Clears `queue()` and sends UNWATCH without committing. The enclosing
    // `in_watched_transaction` will not retry a discarded transaction and
    // returns `false` / `std::nullopt`.
    [[nodiscard]] task<void> discard() & RUVIA_LIFETIMEBOUND;

private:
    friend class detail::redis_pool;
    friend class redis_command_set<redis_watch_session>;

    explicit redis_watch_session(detail::redis_watched_session& session) noexcept :
        session_(&session) {}

    [[nodiscard]] detail::redis_watched_session& require_session() const;
    void settle() noexcept {
        settled_ = true;
        queue_.invalidate();
    }
    void invalidate() noexcept {
        session_ = nullptr;
        queue_.invalidate();
    }

    template <typename result_type>
    [[nodiscard]] task<result_type> issue(detail::redis_owned_command&& command, detail::redis_typed_decoder<result_type> decoder) {
        auto& session = require_session();
        return detail::watched_session_scope(session).attach(detail::map_redis_command<result_type>(detail::run_redis_watched_session_raw(session, std::move(command)), decoder));
    }

    detail::redis_watched_session* session_{nullptr};
    redis_watch_queue queue_{};
    bool settled_{false};
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_REDIS
