#include "ruvia/redis_executor.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <openssl/evp.h>

#include "redis/command/redis_codec.h"
#include "redis/connection/redis_registry.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/detail/worker_io_timer.h"
#include "ruvia/operation_abort.h"
#include "ruvia/redis_subscription.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"

namespace ruvia::detail {

redis_owned_command::redis_owned_command(const redis_owned_command& other) :
    wire_(other.wire_),
    inline_size_(other.inline_size_) {
    if (inline_size_ != 0) {
        std::memcpy(inline_.data(), other.inline_.data(), inline_size_);
    }
}

redis_owned_command& redis_owned_command::operator=(const redis_owned_command& other) {
    if (this != &other) {
        wire_ = other.wire_;
        inline_size_ = other.inline_size_;
        if (inline_size_ != 0) {
            std::memcpy(inline_.data(), other.inline_.data(), inline_size_);
        }
    }
    return *this;
}

redis_owned_command::redis_owned_command(redis_owned_command&& other) noexcept :
    wire_(std::move(other.wire_)),
    inline_size_(std::exchange(other.inline_size_, 0)) {
    if (inline_size_ != 0) {
        std::memcpy(inline_.data(), other.inline_.data(), inline_size_);
    }
}

redis_owned_command& redis_owned_command::operator=(redis_owned_command&& other) noexcept {
    if (this != &other) {
        wire_ = std::move(other.wire_);
        inline_size_ = std::exchange(other.inline_size_, 0);
        if (inline_size_ != 0) {
            std::memcpy(inline_.data(), other.inline_.data(), inline_size_);
        }
    }
    return *this;
}

redis_encoded_script_call make_redis_encoded_script_call(std::string_view sha1, std::span<const std::string_view> keys, std::span<const std::string_view> args) {
    std::size_t arg_count = 3;
    if (keys.size() > (std::numeric_limits<std::size_t>::max)() - arg_count) {
        throw std::length_error("Redis script argument count is not representable");
    }
    arg_count += keys.size();
    if (args.size() > (std::numeric_limits<std::size_t>::max)() - arg_count) {
        throw std::length_error("Redis script argument count is not representable");
    }
    arg_count += args.size();

    std::array<char, max_decimal_size> key_count_scratch{};
    const auto key_count = format_decimal(key_count_scratch, keys.size());

    auto tail_bytes = resp_bulk_serialized_size(key_count.size());
    for (const auto key : keys) {
        add_resp_serialized_size(tail_bytes, resp_bulk_serialized_size(key.size()));
    }
    for (const auto arg : args) {
        add_resp_serialized_size(tail_bytes, resp_bulk_serialized_size(arg.size()));
    }

    auto call = begin_redis_evalsha(sha1, {.argument_count_ = arg_count, .tail_capacity_ = tail_bytes});
    append_resp_bulk(call.evalsha_wire_, key_count);
    for (const auto key : keys) {
        append_resp_bulk(call.evalsha_wire_, key);
    }
    for (const auto arg : args) {
        append_resp_bulk(call.evalsha_wire_, arg);
    }
    return call;
}

task<redis_value> execute_redis_script(redis_pool& pool, redis_script script, redis_encoded_script_call call, request_io_metrics* io_metrics, operation_options options, retained_io_token retained_io) {
    scoped_request_io_timer timer(io_metrics, "redis");
    operation_deadline deadline(options.timeout_);
    {
        redis_value reply;
        co_await pool.execute_wire(borrowed_text(call.evalsha_wire_), reply, deadline, options.stop_token_, std::nullopt, retained_io);
        if (!reply.is_error() || (reply.error() != "NOSCRIPT" && !reply.error().starts_with("NOSCRIPT "))) {
            co_return reply;
        }
        // The error is consumed by this decision; release its storage before
        // the fallback waits for its connection and response.
    }
    // The server's script cache was flushed or never loaded this script:
    // EVAL runs the body and caches it under the same digest for later calls.
    auto eval_wire = encode_redis_eval_fallback(std::move(call), script);
    redis_value reply;
    co_await pool.execute_wire(std::move(eval_wire), reply, deadline, std::move(options.stop_token_), std::nullopt, retained_io);
    co_return reply;
}

task<void> execute_redis_script_direct(redis_pool& pool, redis_script script, redis_encoded_script_call call, redis_direct_sink& sink, request_io_metrics* io_metrics, operation_options options) {
    scoped_request_io_timer timer(io_metrics, "redis");
    operation_deadline deadline(options.timeout_);
    // A nested NOSCRIPT is part of a script result, not a cache miss.
    // Replaying after the root token was delivered could duplicate writes.
    bool reply_started = false;
    auto decode = [&sink, &reply_started](const redis_direct_token& token, std::size_t depth, std::size_t index) {
        reply_started = true;
        sink(token, depth, index);
    };
    try {
        co_await pool.execute_wire(borrowed_text(call.evalsha_wire_), redis_direct_sink(decode), deadline, options.stop_token_);
        co_return;
    } catch (const redis_error& err) {
        if (reply_started || err.code() != backend_error_code::command_failed || err.kind() != redis_error_kind::no_script) {
            throw;
        }
    }
    auto eval_wire = encode_redis_eval_fallback(std::move(call), script);
    co_await pool.execute_wire(std::move(eval_wire), sink, deadline, std::move(options.stop_token_));
}

void redis_batch_wire::append(redis_owned_command&& command) {
    if (!heap_tail_ && command.inline_size_ != 0) {
        tail_.append(command.view());
    } else {
        // Allocate the next chunk before moving the previous one: a failed
        // enqueue must leave all earlier commands and their decoders intact.
        auto next = command.inline_size_ == 0 ? std::move(command.wire_) : std::string(command.view());
        if (!tail_.empty()) {
            prefix_.push_back(std::move(tail_));
        }
        tail_ = std::move(next);
        heap_tail_ = command.inline_size_ == 0;
    }
    ++count_;
}

void redis_batch_wire::drain_to(std::string& output, std::string_view suffix) {
    if (prefix_.empty() && suffix.size() <= tail_.capacity() - tail_.size()) {
        output = std::move(tail_);
    } else {
        auto size = tail_.size();
        add_resp_serialized_size(size, suffix.size());
        for (const auto& chunk : prefix_) {
            add_resp_serialized_size(size, chunk.size());
        }
        output.clear();
        output.reserve(size);
        for (const auto& chunk : prefix_) {
            output.append(chunk);
        }
        output.append(tail_);
    }
    output.append(suffix);
    *this = {};
}

void redis_batch_decoders::push_back(const redis_batch_decoder_entry& entry) {
    if (repeated_ == 0) {
        first_ = entry;
        repeated_ = 1;
    } else if (rest_.empty() && entry == first_) {
        ++repeated_;
    } else {
        rest_.push_back(entry);
    }
}

void redis_batch_decoders::pop_back() noexcept {
    if (rest_.empty()) {
        --repeated_;
    } else {
        rest_.pop_back();
    }
}

bool redis_batch_decoders::accepts(const void* result_type_key) const noexcept {
    return repeated_ == 0 || (first_.result_type_key_ == result_type_key && std::ranges::all_of(rest_, [result_type_key](const auto& entry) {
        return entry.result_type_key_ == result_type_key;
    }));
}

namespace {

void append_batch_command(redis_batch_wire& wire, redis_batch_decoders& decoders, redis_owned_command&& command, const redis_batch_decoder_entry& decoder) {
    decoders.push_back(decoder);
    try {
        wire.append(std::move(command));
    } catch (...) {
        decoders.pop_back();
        throw;
    }
}

[[nodiscard]] bool is_redis_token(std::string_view value, std::string_view token) {
    return http_ascii_equals_ignore_case(value, token);
}

enum class redis_stream_read_kind : bool { read,
    read_group };

// Scans options up to STREAMS, consuming their operands before looking for
// BLOCK. Redis also accepts XREADGROUP's GROUP g c after other options.
// https://redis.io/docs/latest/commands/xreadgroup/
// A token outside this grammar may change how the server waits, so it is
// rejected rather than routed as non-blocking.
[[nodiscard]] bool stream_read_options_block(std::span<const std::string_view> args, redis_stream_read_kind kind) {
    const bool group = kind == redis_stream_read_kind::read_group;
    bool has_group = false;
    bool blocking = false;
    for (std::size_t i = 1; i < args.size();) {
        const auto token = args[i];
        if (is_redis_token(token, "STREAMS")) {
            const auto remaining = args.size() - (i + 1);
            if ((group && !has_group) || remaining < 2 || (remaining & 1U) != 0) {
                throw std::invalid_argument("unsupported redis XREAD/XREADGROUP option");
            }
            return blocking;
        }
        if (is_redis_token(token, "BLOCK")) {
            if (i + 1 >= args.size()) {
                throw std::invalid_argument("unsupported redis XREAD/XREADGROUP option");
            }
            blocking = true;
            i += 2;
        } else if (is_redis_token(token, "COUNT") || is_redis_token(token, "MAXCOUNT") || is_redis_token(token, "MAXSIZE") || (group && is_redis_token(token, "CLAIM"))) {
            if (i + 1 >= args.size()) {
                throw std::invalid_argument("unsupported redis XREAD/XREADGROUP option");
            }
            i += 2;
        } else if (group && is_redis_token(token, "GROUP")) {
            if (args.size() - i < 3) {
                throw std::invalid_argument("unsupported redis XREAD/XREADGROUP option");
            }
            has_group = true;
            i += 3;
        } else if (group && is_redis_token(token, "NOACK")) {
            ++i;
        } else {
            throw std::invalid_argument("unsupported redis XREAD/XREADGROUP option");
        }
    }
    throw std::invalid_argument("unsupported redis XREAD/XREADGROUP option");
}

enum class redis_command_context : std::uint8_t { standalone,
    pipeline,
    transaction };

enum class redis_command_admission : std::uint8_t { ordinary,
    blocking_pool,
    pipeline_barrier };

// Reject connection-stateful commands and unrecognized stream read options
// before encoding the command.
[[nodiscard]] redis_command_admission admit_redis_pooled_command(std::span<const std::string_view> args, redis_command_context context) {
    using enum redis_command_admission;
    if (args.empty() || args.front().empty()) {
        throw std::invalid_argument("redis command requires a command name");
    }
    const auto command = args.front();
    // Redis barriers use the current connection's last write offset, not the
    // client's other pooled connections: https://redis.io/docs/latest/commands/wait/
    if (is_redis_token(command, "WAIT") || is_redis_token(command, "WAITAOF")) {
        if (context != redis_command_context::pipeline) {
            throw std::invalid_argument("redis WAIT and WAITAOF require a non-transaction pipeline containing the writes");
        }
        return pipeline_barrier;
    }
    const auto reject_stateful = [] {
        throw std::invalid_argument("stateful redis commands are not allowed through pooled command()");
    };
    bool blocking = false;
    switch (command.size()) {
        case 4:
            if (is_redis_token(command, "AUTH") || is_redis_token(command, "EXEC") || is_redis_token(command, "QUIT") || is_redis_token(command, "SYNC")) {
                reject_stateful();
            }
            break;
        case 5:
            if (is_redis_token(command, "HELLO") || is_redis_token(command, "MULTI") || is_redis_token(command, "PSYNC") || is_redis_token(command, "RESET") || is_redis_token(command, "WATCH")) {
                reject_stateful();
            }
            if (is_redis_token(command, "BLPOP") || is_redis_token(command, "BRPOP")) {
                blocking = true;
            } else if (is_redis_token(command, "XREAD")) {
                blocking = stream_read_options_block(args, redis_stream_read_kind::read);
            }
            break;
        case 6:
            if (is_redis_token(command, "ASKING") || is_redis_token(command, "CLIENT") || is_redis_token(command, "SELECT")) {
                reject_stateful();
            }
            blocking = is_redis_token(command, "BLMOVE") || is_redis_token(command, "BLMPOP") || is_redis_token(command, "BZMPOP");
            break;
        case 7:
            if (is_redis_token(command, "DISCARD") || is_redis_token(command, "MONITOR") || is_redis_token(command, "UNWATCH")) {
                reject_stateful();
            }
            break;
        case 8:
            if (is_redis_token(command, "READONLY") || is_redis_token(command, "REPLCONF")) {
                reject_stateful();
            }
            blocking = is_redis_token(command, "BZPOPMIN") || is_redis_token(command, "BZPOPMAX");
            break;
        case 9:
            if (is_redis_token(command, "READWRITE") || is_redis_token(command, "SUBSCRIBE")) {
                reject_stateful();
            }
            break;
        case 10:
            if (is_redis_token(command, "PSUBSCRIBE") || is_redis_token(command, "SSUBSCRIBE")) {
                reject_stateful();
            }
            if (is_redis_token(command, "BRPOPLPUSH")) {
                blocking = true;
            } else if (is_redis_token(command, "XREADGROUP")) {
                blocking = stream_read_options_block(args, redis_stream_read_kind::read_group);
            }
            break;
        case 11:
            if (is_redis_token(command, "UNSUBSCRIBE")) {
                reject_stateful();
            }
            break;
        case 12:
            if (is_redis_token(command, "PUNSUBSCRIBE") || is_redis_token(command, "SUNSUBSCRIBE")) {
                reject_stateful();
            }
            break;
        default:
            return ordinary;
    }
    if (blocking && context != redis_command_context::standalone) {
        throw std::invalid_argument("blocking redis command is not allowed in a pipeline or transaction");
    }
    return blocking ? blocking_pool : ordinary;
}

}  // namespace

void require_bounded_redis_wait(const operation_options& options, const stop_token& host_stop, const char* message) {
    if (!options.stop_token_.stoppable() && !host_stop.stoppable() && !options.timeout_.has_value()) {
        throw std::invalid_argument(message);
    }
}

redis_pooled_admission_kind classify_redis_pooled_command(std::span<const std::string_view> args) {
    return admit_redis_pooled_command(args, redis_command_context::standalone) == redis_command_admission::blocking_pool
        ? redis_pooled_admission_kind::blocking_pool
        : redis_pooled_admission_kind::ordinary;
}

void validate_redis_watched_command(std::span<const std::string_view> args) {
    (void)admit_redis_pooled_command(args, redis_command_context::transaction);
}

void validate_redis_watch_options(const redis_watch_options& options) {
    if (options.retry_delay_.value() < timeout_duration::duration_type::zero()) {
        throw std::invalid_argument("redis watch retry delay must not be negative");
    }
}

redis_owned_command make_redis_watch_command(std::span<const std::string_view> keys) {
    if (keys.empty()) {
        throw std::invalid_argument("redis watched transaction requires at least one key");
    }
    return make_owned_redis_command("WATCH", keys);
}

redis_owned_command make_redis_watch_command(std::span<const std::string> keys) {
    if (keys.empty()) {
        throw std::invalid_argument("redis watched transaction requires at least one key");
    }
    return encode_redis_command([&](const auto& emit) {
        emit("WATCH");
        for (const auto& key : keys) {
            emit(std::string_view(key));
        }
    });
}

task<void> run_redis_direct_pool_command(
    redis_pool& pool,
    redis_owned_command command,
    redis_direct_sink& sink,
    operation_options options,
    stop_token request_stop,
    request_io_metrics* io_metrics) {
    return start_linked_operation(options, request_stop, [pool = &pool, command = std::move(command), sink = &sink, io_metrics](const operation_options& linked) mutable {
        return pool->execute_direct(std::move(command), *sink, linked, io_metrics);
    });
}

task<void> run_redis_direct_pool_script(
    redis_pool& pool,
    redis_script script,
    redis_encoded_script_call call,
    redis_direct_sink& sink,
    operation_options options,
    stop_token request_stop,
    request_io_metrics* io_metrics) {
    return start_linked_operation(options, request_stop, [pool = &pool, script = std::move(script), call = std::move(call), sink = &sink, io_metrics](const operation_options& linked) mutable {
        return execute_redis_script_direct(*pool, std::move(script), std::move(call), *sink, io_metrics, linked);
    });
}

task<bool> execute_pool_watched_transaction(
    redis_pool& pool,
    redis_owned_command watch_command,
    function_ref<task<void>(redis_watch_session&)> callback,
    redis_watch_options watch_options,
    operation_options options,
    stop_token request_stop,
    request_io_metrics* io_metrics) {
    return start_linked_operation(options, request_stop, [pool = &pool, watch_command = std::move(watch_command), callback, watch_options = std::move(watch_options), io_metrics](const operation_options& linked) mutable {
        return pool->execute_watched_transaction(std::move(watch_command), callback, std::move(watch_options), linked, io_metrics);
    });
}

redis_executor redis_executor_access::make_scoped(redis_client_runtime& runtime, const const_worker_services& services, stop_token client_stop) noexcept {
    redis_executor executor(runtime, services.capability_scope(), services.io_metrics());
    executor.operation_options_.timeout_ = services.handler_deadline().timeout();
    executor.operation_options_.stop_token_ = std::move(client_stop);
    executor.request_stop_ = services.stop_token();
    return executor;
}

}  // namespace ruvia::detail

namespace ruvia {

struct redis_script::storage_type final {
    explicit storage_type(std::string body) :
        body_(std::move(body)) {
        std::array<std::byte, 20> digest{};
        std::size_t size = 0;
        if (EVP_Q_digest(nullptr, "SHA1", nullptr, body_.data(), body_.size(), reinterpret_cast<unsigned char*>(digest.data()), &size) != 1 || size != digest.size()) {
            throw std::runtime_error("Redis script SHA1 computation failed");
        }
        (void)encode_lower_hex(sha1_, digest);
    }
    std::string body_;
    std::array<char, 40> sha1_;
};

redis_script::redis_script(std::string_view body) :
    storage_(own(std::string(body))) {}

std::shared_ptr<const redis_script::storage_type> redis_script::own(std::string body) {
    return std::make_shared<const storage_type>(std::move(body));
}

std::string_view redis_script::body() const& {
    if (!storage_) {
        throw std::logic_error("redis script has been moved from");
    }
    return storage_->body_;
}

std::string_view redis_script::sha1() const& {
    if (!storage_) {
        throw std::logic_error("redis script has been moved from");
    }
    return {storage_->sha1_.data(), storage_->sha1_.size()};
}

namespace {

void require_positive_redis_ttl(timeout_duration ttl, const char* message) {
    if (ttl.value().count() <= 0) {
        throw std::invalid_argument(message);
    }
}

[[nodiscard]] detail::redis_owned_command make_redis_scan_command(std::string_view command, std::optional<std::string_view> key, const redis_scan_options& options) {
    std::array<char, max_decimal_size> cursor_scratch{};
    std::array<char, max_decimal_size> count_scratch{};
    std::array<std::string_view, 7> args{};
    std::size_t count = 0;
    args[count++] = command;
    if (key.has_value()) {
        args[count++] = *key;
    }
    args[count++] = format_decimal(cursor_scratch, options.cursor_.has_value() ? detail::redis_types_access::cursor_value(*options.cursor_) : 0);
    if (options.match_.has_value()) {
        args[count++] = "MATCH";
        args[count++] = *options.match_;
    }
    if (options.count_.has_value()) {
        args[count++] = "COUNT";
        args[count++] = format_decimal(count_scratch, options.count_->value());
    }
    return detail::make_owned_redis_command(std::span<const std::string_view>(args.data(), count));
}

[[nodiscard]] std::optional<std::chrono::milliseconds> redis_block_wire_delay(redis_block_wait wait) noexcept {
    if (const auto duration = wait.duration(); duration.has_value()) {
        // Redis adds its wall-clock epoch milliseconds to the relative wait.
        // Reserve half the signed range for that clock, without assuming it
        // agrees with the client's; zero must remain reserved for infinity.
        constexpr std::chrono::milliseconds limit{(std::numeric_limits<std::int64_t>::max)() / 2};
        return (std::min)(*duration, limit);
    }
    return std::nullopt;
}

// The server-side wait starts when the command is written, so the reply
// deadline is armed at write time: slot acquisition and a lazy connect must not
// consume the block window. The grace covers the reply's network latency.
[[nodiscard]] std::optional<timeout_duration> redis_block_reply_timeout(const operation_options& options, const stop_token& host_stop, redis_block_wait wait) {
    if (const auto duration = redis_block_wire_delay(wait); duration.has_value()) {
        return *duration + std::chrono::seconds(1);
    }
    detail::require_bounded_redis_wait(options, host_stop, "infinite redis block requires a stop_token or finite operation timeout");
    return std::nullopt;
}

[[nodiscard]] redis_ttl decode_redis_seconds_ttl(redis_value&& reply) {
    return detail::decode_redis_ttl(std::move(reply), true);
}

[[nodiscard]] redis_ttl decode_redis_milliseconds_ttl(redis_value&& reply) {
    return detail::decode_redis_ttl(std::move(reply), false);
}

template <redis_set_previous_value_policy previous_policy, bool has_condition = false, redis_set_condition condition = redis_set_condition::if_absent>
[[nodiscard]] redis_set_result decode_redis_set_mode(redis_value&& reply_value) {
    return detail::decode_redis_set_reply(
        std::move(reply_value),
        redis_set_options{
            .condition_ = has_condition ? std::optional<redis_set_condition>(condition) : std::nullopt,
            .previous_value_ = previous_policy,
        });
}

[[nodiscard]] std::vector<redis_key_value> decode_redis_hgetall_reply(redis_value&& reply) {
    return detail::decode_redis_key_value_array(std::move(reply), "unexpected redis hgetall reply");
}

[[nodiscard]] std::optional<double> decode_redis_zscore_reply(redis_value&& reply) {
    return detail::decode_redis_optional_double(std::move(reply), "invalid redis zscore reply");
}

template <redis_set_previous_value_policy previous_policy>
[[nodiscard]] detail::redis_typed_decoder<redis_set_result> select_redis_set_decoder(std::optional<redis_set_condition> condition) noexcept {
    if (!condition) {
        return detail::make_redis_typed_decoder<redis_set_result, &decode_redis_set_mode<previous_policy>>();
    }
    if (*condition == redis_set_condition::if_absent) {
        return detail::make_redis_typed_decoder<redis_set_result, &decode_redis_set_mode<previous_policy, true, redis_set_condition::if_absent>>();
    }
    return detail::make_redis_typed_decoder<redis_set_result, &decode_redis_set_mode<previous_policy, true, redis_set_condition::if_present>>();
}

[[nodiscard]] detail::redis_typed_decoder<redis_set_result> select_redis_set_decoder(const redis_set_options& options) noexcept {
    return detail::redis_set_returns_previous(options.previous_value_)
        ? select_redis_set_decoder<redis_set_previous_value_policy::return_>(options.condition_)
        : select_redis_set_decoder<redis_set_previous_value_policy::discard>(options.condition_);
}

}  // namespace

redis_executor::redis_executor(detail::redis_client_runtime& runtime, ::ruvia::capability_scope& capability_scope, request_io_metrics* io_metrics) noexcept :
    runtime_(&runtime),
    io_metrics_(io_metrics),
    registration_(capability_scope, *this) {}

redis_executor::redis_executor(detail::redis_client_runtime& runtime, ::ruvia::capability_scope& capability_scope, operation_options options) noexcept :
    runtime_(&runtime),
    operation_options_(std::move(options)),
    registration_(capability_scope, *this) {}

redis_executor::redis_executor(const redis_executor& other) noexcept :
    redis_command_set<redis_executor>(other),
    runtime_(other.runtime_),
    io_metrics_(other.io_metrics_),
    operation_options_(other.operation_options_),
    request_stop_(other.request_stop_),
    registration_(other.registration_, *this) {}

redis_executor redis_executor::with_options(operation_options options) const {
    registration_.require_active();
    redis_executor configured(*this);
    configured.operation_options_ = override_operation_options(operation_options_, std::move(options));
    return configured;
}

const worker_ref& redis_executor::worker() const& {
    registration_.require_active();
    return runtime_->worker();
}

detail::redis_pool& redis_executor::pool() const noexcept {
    return runtime_->general();
}

detail::redis_pool& redis_executor::blocking_pool() const {
    return runtime_->blocking();
}

task<redis_value> redis_executor::execute(detail::redis_pool& pool_value, detail::redis_owned_command&& command, std::optional<timeout_duration> reply_timeout) const {
    return start_linked_operation(operation_options_, request_stop_, [pool = &pool_value, command = std::move(command), reply_timeout, io_metrics = io_metrics_](const operation_options& options) mutable {
        return pool->execute(std::move(command), options, reply_timeout, io_metrics);
    });
}

void redis_executor::expire_capability() noexcept {
    runtime_ = nullptr;
    io_metrics_ = nullptr;
    operation_options_ = {};
    request_stop_ = {};
}

task<redis_value> redis_executor::command_raw(std::span<const std::string_view> args) const {
    registration_.require_active();
    const auto admission = detail::admit_redis_pooled_command(args, detail::redis_command_context::standalone);
    if (admission == detail::redis_command_admission::blocking_pool) {
        detail::require_bounded_redis_wait(operation_options_, request_stop_, "raw blocking redis command requires a stop_token or finite operation timeout");
    }
    return registration_.attach(execute(admission == detail::redis_command_admission::blocking_pool ? blocking_pool() : pool(), detail::make_owned_redis_command(args)));
}

task<redis_value> redis_executor::command_owned(std::vector<std::string>&& args) const {
    registration_.require_active();
    return start_linked_operation(operation_options_, request_stop_, [pool = &pool(), args = std::move(args), io_metrics = io_metrics_](const operation_options& options) mutable {
        return pool->execute(std::move(args), options, std::nullopt, io_metrics);
    });
}

task<redis_value> redis_executor::command_owned(detail::redis_owned_command&& command) const {
    registration_.require_active();
    return execute(pool(), std::move(command));
}

task<redis_value> redis_executor::execute_script(redis_script script, detail::redis_encoded_script_call&& call, detail::retained_io_token retained_io) const {
    return start_linked_operation(operation_options_, request_stop_, [pool = &pool(), script = std::move(script), call = std::move(call), io_metrics = io_metrics_, retained_io](const operation_options& options) mutable {
        return detail::execute_redis_script(*pool, std::move(script), std::move(call), io_metrics, options, retained_io);
    });
}

task<redis_value> detail::redis_executor_access::eval_script(const redis_executor& executor, const redis_script& script, std::span<const std::string_view> keys, std::span<const std::string_view> args, retained_io_token retained_io) {
    executor.registration_.require_active();
    if (script.empty()) {
        throw std::logic_error("redis script has been moved from");
    }
    return executor.registration_.attach(executor.execute_script(script, make_redis_encoded_script_call(script.sha1(), keys, args), retained_io));
}

task<std::int64_t> redis_incr_with_expire(const redis_executor& redis, std::string_view key, timeout_duration ttl, std::int64_t delta) {
    redis.registration_.require_active();
    require_positive_redis_ttl(ttl, "redis incr_with_expire TTL must be greater than zero");
    // Lua numbers cannot represent every INCRBY result. Read the stored
    // decimal bytes before the script releases its atomic execution window.
    static const redis_script script(
        "redis.call('INCRBY', KEYS[1], ARGV[1]);"
        "if redis.call('PTTL', KEYS[1]) < 0 then redis.call('PEXPIRE', KEYS[1], ARGV[2]) end;"
        "return redis.call('GET', KEYS[1])");
    std::array<char, max_decimal_size> delta_buf{};
    std::array<char, max_decimal_size> ttl_buf{};
    const std::array<std::string_view, 1> keys{key};
    const std::array<std::string_view, 2> args{
        format_decimal(delta_buf, delta),
        format_decimal(ttl_buf, ceil_milliseconds(ttl.value()).count()),
    };
    return redis.script_mapped<std::int64_t>(script, detail::make_redis_encoded_script_call(script.sha1(), keys, args), detail::decode_redis_counter_text);
}

template <typename result_type, typename mapper_type>
task<result_type> redis_executor::execute_mapped(detail::redis_pool& pool_value, detail::redis_owned_command&& command, mapper_type mapper, std::optional<timeout_duration> reply_timeout) const {
    return registration_.attach(start_linked_operation(operation_options_, request_stop_, [pool = &pool_value, command = std::move(command), mapper = std::move(mapper), reply_timeout, io_metrics = io_metrics_](const operation_options& options) mutable {
        return pool->execute_decoded<result_type>(std::move(command), std::move(mapper), options, reply_timeout, io_metrics);
    }));
}

template <typename result_type>
task<result_type> redis_executor::issue(detail::redis_owned_command&& command, detail::redis_typed_decoder<result_type> decoder) const {
    registration_.require_active();
    return execute_mapped<result_type>(pool(), std::move(command), decoder);
}

task<std::optional<redis_key_value>> redis_executor::blpop(argument_list<std::string_view> keys, redis_block_wait wait) const {
    registration_.require_active();
    const auto reply_timeout = redis_block_reply_timeout(operation_options_, request_stop_, wait);
    return execute_mapped<std::optional<redis_key_value>>(blocking_pool(), detail::redis_blocking_pop_args("BLPOP", keys.span(), wait), detail::decode_redis_blocking_pop_reply, reply_timeout);
}

task<std::optional<redis_key_value>> redis_executor::brpop(argument_list<std::string_view> keys, redis_block_wait wait) const {
    registration_.require_active();
    const auto reply_timeout = redis_block_reply_timeout(operation_options_, request_stop_, wait);
    return execute_mapped<std::optional<redis_key_value>>(blocking_pool(), detail::redis_blocking_pop_args("BRPOP", keys.span(), wait), detail::decode_redis_blocking_pop_reply, reply_timeout);
}

task<std::optional<std::vector<redis_stream_read_result>>> redis_executor::xread(argument_list<redis_stream_read_view> streams, redis_xread_options options) const {
    registration_.require_active();
    auto args = detail::redis_xread_args(streams.span(), options);
    auto* selected_pool = &pool();
    std::optional<timeout_duration> reply_timeout;
    if (options.block_.has_value()) {
        selected_pool = &blocking_pool();
        reply_timeout = redis_block_reply_timeout(operation_options_, request_stop_, *options.block_);
    }
    return execute_mapped<std::optional<std::vector<redis_stream_read_result>>>(*selected_pool, std::move(args), detail::decode_redis_stream_read_reply, reply_timeout);
}

task<std::optional<std::vector<redis_stream_read_result>>> redis_executor::xread_group(std::string_view group, std::string_view consumer, argument_list<redis_stream_read_view> streams, redis_xread_group_options options) const {
    registration_.require_active();
    auto args = detail::redis_xread_group_args(group, consumer, streams.span(), options);
    auto* selected_pool = &pool();
    std::optional<timeout_duration> reply_timeout;
    if (options.block_.has_value()) {
        selected_pool = &blocking_pool();
        reply_timeout = redis_block_reply_timeout(operation_options_, request_stop_, *options.block_);
    }
    return execute_mapped<std::optional<std::vector<redis_stream_read_result>>>(*selected_pool, std::move(args), detail::decode_redis_stream_read_reply, reply_timeout);
}

redis_pipeline redis_executor::pipeline() const {
    registration_.require_active();
    return redis_pipeline(pool(), operation_options_, request_stop_, registration_.scope(), io_metrics_);
}

redis_transaction redis_executor::multi() const {
    registration_.require_active();
    return redis_transaction(pool(), operation_options_, request_stop_, registration_.scope(), io_metrics_);
}

redis_subscription redis_executor::subscription() const {
    registration_.require_active();
    detail::require_bounded_redis_wait(operation_options_, request_stop_, "redis subscription requires a stop_token or finite operation timeout");
    return redis_subscription(runtime_->subscriptions(), registration_.scope(), operation_options_, request_stop_);
}

namespace detail {

template <redis_batch_mode mode>
redis_batch<mode>::redis_batch(detail::redis_pool& pool, operation_options options, stop_token request_stop, ::ruvia::capability_scope& scope, request_io_metrics* io_metrics) noexcept :
    pool_(&pool),
    options_(std::move(options)),
    request_stop_(std::move(request_stop)),
    io_metrics_(io_metrics),
    registration_(scope, *this) {}

template <redis_batch_mode mode>
redis_batch<mode>::redis_batch(redis_batch&& other) noexcept :
    pool_(std::exchange(other.pool_, nullptr)),
    options_(std::move(other.options_)),
    request_stop_(std::move(other.request_stop_)),
    wire_(std::exchange(other.wire_, {})),
    decoders_(std::move(other.decoders_)),
    io_metrics_(other.io_metrics_),
    registration_(std::move(other.registration_), *this) {}

template <redis_batch_mode mode>
void redis_batch<mode>::require_ready() const {
    registration_.require_active();
    if (pool_ == nullptr) {
        throw std::logic_error("redis command batch has already been consumed or expired");
    }
}

template <redis_batch_mode mode>
task<std::vector<redis_value>> redis_batch<mode>::consume() {
    const auto options = std::move(options_);
    const auto request_stop = std::move(request_stop_);
    return start_linked_operation(options, request_stop, [pool = std::exchange(pool_, nullptr), batch = std::exchange(wire_, {}), io_metrics = io_metrics_](const operation_options& linked) mutable {
        return pool->execute_pipeline(std::move(batch), linked, io_metrics, mode);
    });
}

template <redis_batch_mode mode>
void redis_batch<mode>::expire_capability() noexcept {
    pool_ = nullptr;
    options_ = {};
    request_stop_ = {};
    io_metrics_ = nullptr;
    wire_ = {};
    decoders_ = {};
}

template <redis_batch_mode mode>
redis_batch<mode>& redis_batch<mode>::eval_script(const redis_script& script, argument_list<std::string_view> keys, argument_list<std::string_view> args) &
    requires(mode == redis_batch_mode::pipeline)
{
    return this->eval(script.body(), keys.span(), args.span());
}

template <redis_batch_mode mode>
redis_batch<mode>& redis_batch<mode>::command(argument_list<std::string_view> args) & {
    require_ready();
    const auto span = args.span();
    constexpr auto context = mode == redis_batch_mode::pipeline ? detail::redis_command_context::pipeline : detail::redis_command_context::transaction;
    const auto admission = detail::admit_redis_pooled_command(span, context);
    if (admission == detail::redis_command_admission::pipeline_barrier) {
        detail::require_bounded_redis_wait(options_, request_stop_, "redis barrier pipeline requires a stop_token or finite operation timeout");
    }
    append_owned(detail::make_owned_redis_command(span), {.result_type_key_ = type_key<redis_value>()});
    if (admission == detail::redis_command_admission::pipeline_barrier) {
        wire_.mark_barrier();
    }
    return *this;
}

template <redis_batch_mode mode>
redis_batch<mode>& redis_batch<mode>::append_owned(detail::redis_owned_command&& command, detail::redis_batch_decoder_entry decoder) {
    append_batch_command(wire_, decoders_, std::move(command), decoder);
    return *this;
}

template <redis_batch_mode mode>
task<std::vector<redis_value>> redis_batch<mode>::exec() && {
    require_ready();
    auto batch = consume();
    decoders_ = {};
    return registration_.attach(std::move(batch));
}

template class redis_batch<redis_batch_mode::pipeline>;
template class redis_batch<redis_batch_mode::transaction>;

}  // namespace detail

template <typename surface_type>
auto redis_command_set<surface_type>::raw(command_surface& self, detail::redis_owned_command&& command) -> reply<redis_value> {
    if constexpr (std::same_as<surface_type, redis_executor>) {
        return self.registration_.attach(self.command_owned(std::move(command)));
    } else if constexpr (std::same_as<surface_type, redis_watch_session>) {
        auto& session = self.require_session();
        return detail::watched_session_scope(session).attach(detail::run_redis_watched_session_raw(session, std::move(command)));
    } else {
        self.require_ready();
        return self.append_owned(std::move(command), {.result_type_key_ = type_key<redis_value>()});
    }
}

// The typed command table: one encoding and one reply decoder per command,
// shared by redis_executor and both batch modes.
#define RUVIA_DETAIL_REDIS_FORWARD(...) __VA_OPT__(, ) __VA_ARGS__
#define RUVIA_DETAIL_REDIS_IMPL(result, name, params, ...)                                                                         \
    template <typename surface_type>                                                                                               \
    auto redis_command_set<surface_type>::name##_command(command_surface& self RUVIA_DETAIL_REDIS_FORWARD params)->reply<result> { \
        __VA_ARGS__                                                                                                                \
    }
#define RUVIA_DETAIL_REDIS_TYPED(result, name, params, decoder, ...) \
    RUVIA_DETAIL_REDIS_IMPL(result, name, params, return typed<result, decoder>(self, __VA_ARGS__);)

RUVIA_DETAIL_REDIS_TYPED(void, ping, (), detail::decode_redis_pong, detail::make_owned_redis_command("PING"))
RUVIA_DETAIL_REDIS_TYPED(std::string, ping, (std::string_view message), detail::decode_redis_string<redis_value::kind_type::bulk_string>, detail::make_owned_redis_command({"PING", message}))
RUVIA_DETAIL_REDIS_TYPED(std::optional<std::string>, get, (std::string_view key), detail::decode_redis_optional_string, detail::make_owned_redis_command({"GET", key}))
RUVIA_DETAIL_REDIS_TYPED(std::vector<std::optional<std::string>>, mget, (std::span<const std::string_view> keys), detail::decode_redis_optional_string_array, detail::redis_command_with_keys("MGET", keys), keys.size())
RUVIA_DETAIL_REDIS_IMPL(redis_set_result, set, (std::string_view key, std::string_view value, redis_set_options options), auto command = detail::redis_set_args(key, value, options); return typed<redis_set_result>(self, std::move(command), select_redis_set_decoder(options));)
RUVIA_DETAIL_REDIS_TYPED(void, mset, (std::span<const std::pair<std::string_view, std::string_view>> items), detail::decode_redis_ok, detail::redis_mset_args(items))
RUVIA_DETAIL_REDIS_TYPED(std::optional<std::string>, get_del, (std::string_view key), detail::decode_redis_optional_string, detail::make_owned_redis_command({"GETDEL", key}))
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, append, (std::string_view key, std::string_view value), detail::decode_redis_integer, detail::make_owned_redis_command({"APPEND", key, value}))
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, strlen, (std::string_view key), detail::decode_redis_integer, detail::make_owned_redis_command({"STRLEN", key}))
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, incr, (std::string_view key), detail::decode_redis_integer, detail::make_owned_redis_command({"INCR", key}))
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, incr_by, (std::string_view key, std::int64_t value), detail::decode_redis_integer, detail::make_redis_integer_command("INCRBY", key, value))
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, decr, (std::string_view key), detail::decode_redis_integer, detail::make_owned_redis_command({"DECR", key}))
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, decr_by, (std::string_view key, std::int64_t value), detail::decode_redis_integer, detail::make_redis_integer_command("DECRBY", key, value))
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, del, (std::string_view key), detail::decode_redis_integer, detail::make_owned_redis_command({"DEL", key}))
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, del, (std::span<const std::string_view> keys), detail::decode_redis_integer, detail::redis_command_with_keys("DEL", keys))
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, unlink, (std::string_view key), detail::decode_redis_integer, detail::make_owned_redis_command({"UNLINK", key}))
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, unlink, (std::span<const std::string_view> keys), detail::decode_redis_integer, detail::redis_command_with_keys("UNLINK", keys))
RUVIA_DETAIL_REDIS_TYPED(bool, exists, (std::string_view key), detail::decode_redis_integer_bool, detail::make_owned_redis_command({"EXISTS", key}))
RUVIA_DETAIL_REDIS_TYPED(bool, touch, (std::string_view key), detail::decode_redis_integer_bool, detail::make_owned_redis_command({"TOUCH", key}))
RUVIA_DETAIL_REDIS_TYPED(std::string, type, (std::string_view key), detail::decode_redis_string<redis_value::kind_type::simple_string>, detail::make_owned_redis_command({"TYPE", key}))
RUVIA_DETAIL_REDIS_TYPED(void, rename, (std::string_view key, std::string_view new_key), detail::decode_redis_ok, detail::make_owned_redis_command({"RENAME", key, new_key}))
RUVIA_DETAIL_REDIS_TYPED(bool, rename_nx, (std::string_view key, std::string_view new_key), detail::decode_redis_integer_bool, detail::make_owned_redis_command({"RENAMENX", key, new_key}))
RUVIA_DETAIL_REDIS_IMPL(bool, expire, (std::string_view key, timeout_duration ttl), require_positive_redis_ttl(ttl, "redis expire TTL must be greater than zero"); return typed<bool, detail::decode_redis_integer_bool>(self, detail::make_redis_integer_command("EXPIRE", key, saturating_duration_cast<std::chrono::seconds>(ttl.value()).count()));)
RUVIA_DETAIL_REDIS_IMPL(bool, pexpire, (std::string_view key, timeout_duration ttl), require_positive_redis_ttl(ttl, "redis pexpire TTL must be greater than zero"); return typed<bool, detail::decode_redis_integer_bool>(self, detail::make_redis_integer_command("PEXPIRE", key, ceil_milliseconds(ttl.value()).count()));)
RUVIA_DETAIL_REDIS_IMPL(bool, expire_at, (std::string_view key, std::chrono::system_clock::time_point expires_at), const auto expires_ms = std::chrono::ceil<std::chrono::milliseconds>(expires_at.time_since_epoch()).count(); return typed<bool, detail::decode_redis_integer_bool>(self, detail::make_redis_integer_command("PEXPIREAT", key, expires_ms));)
RUVIA_DETAIL_REDIS_TYPED(bool, persist, (std::string_view key), detail::decode_redis_integer_bool, detail::make_owned_redis_command({"PERSIST", key}))
RUVIA_DETAIL_REDIS_TYPED(redis_ttl, ttl, (std::string_view key), decode_redis_seconds_ttl, detail::make_owned_redis_command({"TTL", key}))
RUVIA_DETAIL_REDIS_TYPED(redis_ttl, pttl, (std::string_view key), decode_redis_milliseconds_ttl, detail::make_owned_redis_command({"PTTL", key}))
RUVIA_DETAIL_REDIS_TYPED(std::optional<std::string>, hget, (std::string_view key, std::string_view field), detail::decode_redis_optional_string, detail::make_owned_redis_command({"HGET", key, field}))
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, hset, (std::string_view key, std::string_view field, std::string_view value), detail::decode_redis_integer, detail::make_owned_redis_command({"HSET", key, field, value}))
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, hset, (std::string_view key, std::span<const std::pair<std::string_view, std::string_view>> fields), detail::decode_redis_integer, detail::redis_hset_fields_args(key, fields))
RUVIA_DETAIL_REDIS_TYPED(std::vector<std::optional<std::string>>, hmget, (std::string_view key, std::span<const std::string_view> fields), detail::decode_redis_optional_string_array, detail::redis_command_with_key_fields("HMGET", key, fields), fields.size())
RUVIA_DETAIL_REDIS_TYPED(std::vector<redis_key_value>, hget_all, (std::string_view key), decode_redis_hgetall_reply, detail::make_owned_redis_command({"HGETALL", key}))
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, hdel, (std::string_view key, std::string_view field), detail::decode_redis_integer, detail::make_owned_redis_command({"HDEL", key, field}))
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, hdel, (std::string_view key, std::span<const std::string_view> fields), detail::decode_redis_integer, detail::redis_command_with_key_fields("HDEL", key, fields))
RUVIA_DETAIL_REDIS_TYPED(bool, hexists, (std::string_view key, std::string_view field), detail::decode_redis_integer_bool, detail::make_owned_redis_command({"HEXISTS", key, field}))
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, hlen, (std::string_view key), detail::decode_redis_integer, detail::make_owned_redis_command({"HLEN", key}))
RUVIA_DETAIL_REDIS_TYPED(std::vector<std::string>, hkeys, (std::string_view key), detail::decode_redis_string_array, detail::make_owned_redis_command({"HKEYS", key}))
RUVIA_DETAIL_REDIS_TYPED(std::vector<std::string>, hvals, (std::string_view key), detail::decode_redis_string_array, detail::make_owned_redis_command({"HVALS", key}))
RUVIA_DETAIL_REDIS_IMPL(std::int64_t, hincr_by, (std::string_view key, std::string_view field, std::int64_t value), std::array<char, max_decimal_size> value_scratch{}; return typed<std::int64_t, detail::decode_redis_integer>(self, detail::make_owned_redis_command({"HINCRBY", key, field, format_decimal(value_scratch, value)}));)
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, lpush, (std::string_view key, std::string_view value), detail::decode_redis_integer, detail::make_owned_redis_command({"LPUSH", key, value}))
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, lpush, (std::string_view key, std::span<const std::string_view> values), detail::decode_redis_integer, detail::redis_command_with_key_fields("LPUSH", key, values))
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, rpush, (std::string_view key, std::string_view value), detail::decode_redis_integer, detail::make_owned_redis_command({"RPUSH", key, value}))
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, rpush, (std::string_view key, std::span<const std::string_view> values), detail::decode_redis_integer, detail::redis_command_with_key_fields("RPUSH", key, values))
RUVIA_DETAIL_REDIS_TYPED(std::optional<std::string>, lpop, (std::string_view key), detail::decode_redis_optional_string, detail::make_owned_redis_command({"LPOP", key}))
RUVIA_DETAIL_REDIS_TYPED(std::optional<std::string>, rpop, (std::string_view key), detail::decode_redis_optional_string, detail::make_owned_redis_command({"RPOP", key}))
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, llen, (std::string_view key), detail::decode_redis_integer, detail::make_owned_redis_command({"LLEN", key}))
RUVIA_DETAIL_REDIS_TYPED(std::vector<std::string>, lrange, (std::string_view key, std::int64_t start, std::int64_t stop), detail::decode_redis_string_array, detail::make_redis_range_command("LRANGE", key, start, stop))
RUVIA_DETAIL_REDIS_TYPED(std::optional<std::string>, lindex, (std::string_view key, std::int64_t index), detail::decode_redis_optional_string, detail::make_redis_integer_command("LINDEX", key, index))
RUVIA_DETAIL_REDIS_IMPL(void, lset, (std::string_view key, std::int64_t index, std::string_view value), std::array<char, max_decimal_size> index_scratch{}; return typed<void, detail::decode_redis_ok>(self, detail::make_owned_redis_command({"LSET", key, format_decimal(index_scratch, index), value}));)
RUVIA_DETAIL_REDIS_TYPED(void, ltrim, (std::string_view key, std::int64_t start, std::int64_t stop), detail::decode_redis_ok, detail::make_redis_range_command("LTRIM", key, start, stop))
RUVIA_DETAIL_REDIS_IMPL(std::int64_t, lrem, (std::string_view key, std::int64_t count, std::string_view value), std::array<char, max_decimal_size> count_scratch{}; return typed<std::int64_t, detail::decode_redis_integer>(self, detail::make_owned_redis_command({"LREM", key, format_decimal(count_scratch, count), value}));)
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, sadd, (std::string_view key, std::string_view member), detail::decode_redis_integer, detail::make_owned_redis_command({"SADD", key, member}))
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, sadd, (std::string_view key, std::span<const std::string_view> members), detail::decode_redis_integer, detail::redis_command_with_key_fields("SADD", key, members))
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, srem, (std::string_view key, std::string_view member), detail::decode_redis_integer, detail::make_owned_redis_command({"SREM", key, member}))
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, srem, (std::string_view key, std::span<const std::string_view> members), detail::decode_redis_integer, detail::redis_command_with_key_fields("SREM", key, members))
RUVIA_DETAIL_REDIS_TYPED(std::vector<std::string>, smembers, (std::string_view key), detail::decode_redis_string_set, detail::make_owned_redis_command({"SMEMBERS", key}))
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, scard, (std::string_view key), detail::decode_redis_integer, detail::make_owned_redis_command({"SCARD", key}))
RUVIA_DETAIL_REDIS_TYPED(bool, sis_member, (std::string_view key, std::string_view member), detail::decode_redis_integer_bool, detail::make_owned_redis_command({"SISMEMBER", key, member}))
RUVIA_DETAIL_REDIS_TYPED(std::optional<std::string>, spop, (std::string_view key), detail::decode_redis_optional_string, detail::make_owned_redis_command({"SPOP", key}))
RUVIA_DETAIL_REDIS_TYPED(std::optional<std::string>, srand_member, (std::string_view key), detail::decode_redis_optional_string, detail::make_owned_redis_command({"SRANDMEMBER", key}))
RUVIA_DETAIL_REDIS_TYPED(std::vector<std::string>, sinter, (std::span<const std::string_view> keys), detail::decode_redis_string_set, detail::redis_command_with_keys("SINTER", keys))
RUVIA_DETAIL_REDIS_TYPED(std::vector<std::string>, sunion, (std::span<const std::string_view> keys), detail::decode_redis_string_set, detail::redis_command_with_keys("SUNION", keys))
RUVIA_DETAIL_REDIS_TYPED(std::vector<std::string>, sdiff, (std::span<const std::string_view> keys), detail::decode_redis_string_set, detail::redis_command_with_keys("SDIFF", keys))
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, zadd, (std::string_view key, double score, std::string_view member), detail::decode_redis_integer, detail::make_redis_zadd_command(key, score, member))
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, zadd, (std::string_view key, std::span<const std::pair<double, std::string_view>> members), detail::decode_redis_integer, detail::make_redis_zadd_command(key, members))
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, zrem, (std::string_view key, std::string_view member), detail::decode_redis_integer, detail::make_owned_redis_command({"ZREM", key, member}))
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, zrem, (std::string_view key, std::span<const std::string_view> members), detail::decode_redis_integer, detail::redis_command_with_key_fields("ZREM", key, members))
RUVIA_DETAIL_REDIS_TYPED(std::vector<std::string>, zrange, (std::string_view key, std::int64_t start, std::int64_t stop), detail::decode_redis_string_array, detail::make_redis_range_command("ZRANGE", key, start, stop))
RUVIA_DETAIL_REDIS_TYPED(std::vector<redis_scored_value>, zrange_with_scores, (std::string_view key, std::int64_t start, std::int64_t stop), detail::decode_redis_scored_array, detail::make_redis_range_command("ZRANGE", key, start, stop, true))
RUVIA_DETAIL_REDIS_TYPED(std::optional<double>, zscore, (std::string_view key, std::string_view member), decode_redis_zscore_reply, detail::make_owned_redis_command({"ZSCORE", key, member}))
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, zcard, (std::string_view key), detail::decode_redis_integer, detail::make_owned_redis_command({"ZCARD", key}))
RUVIA_DETAIL_REDIS_IMPL(std::int64_t, zcount, (std::string_view key, double min_value, double max_value), std::array<char, detail::redis_score_scratch_size> min_scratch{}; std::array<char, detail::redis_score_scratch_size> max_scratch{}; const std::string_view args[]{"ZCOUNT", key, detail::format_redis_score(min_scratch, min_value), detail::format_redis_score(max_scratch, max_value)}; return typed<std::int64_t, detail::decode_redis_integer>(self, detail::make_owned_redis_command(args));)
RUVIA_DETAIL_REDIS_TYPED(redis_scan_result, scan, (redis_scan_options options), detail::decode_redis_scan_result, make_redis_scan_command("SCAN", std::nullopt, options))
RUVIA_DETAIL_REDIS_TYPED(redis_hscan_result, hscan, (std::string_view key, redis_scan_options options), detail::decode_redis_hscan_result, make_redis_scan_command("HSCAN", key, options))
RUVIA_DETAIL_REDIS_TYPED(redis_scan_result, sscan, (std::string_view key, redis_scan_options options), detail::decode_redis_scan_result, make_redis_scan_command("SSCAN", key, options))
RUVIA_DETAIL_REDIS_TYPED(redis_zscan_result, zscan, (std::string_view key, redis_scan_options options), detail::decode_redis_zscan_result, make_redis_scan_command("ZSCAN", key, options))
RUVIA_DETAIL_REDIS_IMPL(redis_value, eval, (std::string_view script, std::span<const std::string_view> keys, std::span<const std::string_view> args), return raw(self, detail::redis_eval_args("EVAL", script, keys, args));)
RUVIA_DETAIL_REDIS_IMPL(redis_value, eval_sha, (std::string_view sha1, std::span<const std::string_view> keys, std::span<const std::string_view> args), return raw(self, detail::redis_eval_args("EVALSHA", sha1, keys, args));)
RUVIA_DETAIL_REDIS_TYPED(std::string, script_load, (std::string_view script), detail::decode_redis_string<redis_value::kind_type::bulk_string>, detail::make_owned_redis_command({"SCRIPT", "LOAD", script}))
RUVIA_DETAIL_REDIS_TYPED(std::vector<bool>, script_exists, (std::span<const std::string_view> sha1s), detail::decode_redis_bool_array, detail::redis_command_with_key_fields("SCRIPT", "EXISTS", sha1s), sha1s.size())
RUVIA_DETAIL_REDIS_IMPL(std::string, info, (std::string_view section), return typed<std::string, detail::decode_redis_string<redis_value::kind_type::bulk_string, redis_value::kind_type::verbatim_string>>(self, section.empty() ? detail::make_owned_redis_command({"INFO"}) : detail::make_owned_redis_command({"INFO", section}));)
RUVIA_DETAIL_REDIS_TYPED(std::int64_t, publish, (std::string_view channel, std::string_view payload), detail::decode_redis_integer, detail::make_owned_redis_command({"PUBLISH", channel, payload}))

#undef RUVIA_DETAIL_REDIS_TYPED
#undef RUVIA_DETAIL_REDIS_IMPL
#undef RUVIA_DETAIL_REDIS_FORWARD

template class redis_command_set<redis_executor>;
template class redis_command_set<redis_pipeline>;
template class redis_command_set<redis_transaction>;
template class redis_command_set<redis_watch_session>;
template class redis_command_set<redis_watch_queue>;

void redis_watch_queue::require_ready() const {
    if (!active_) {
        throw std::logic_error("redis watched transaction is no longer active");
    }
}

redis_watch_queue& redis_watch_queue::command(argument_list<std::string_view> args) & {
    require_ready();
    const auto span = args.span();
    (void)detail::admit_redis_pooled_command(span, detail::redis_command_context::transaction);
    return append_owned(detail::make_owned_redis_command(span), {.result_type_key_ = type_key<redis_value>()});
}

redis_watch_queue& redis_watch_queue::append_owned(detail::redis_owned_command&& command, detail::redis_batch_decoder_entry decoder) {
    detail::append_batch_command(commands_, decoders_, std::move(command), decoder);
    return *this;
}

detail::redis_watched_session& redis_watch_session::require_session() const {
    if (session_ == nullptr || settled_) {
        throw std::logic_error("redis watched transaction is no longer active");
    }
    return *session_;
}

task<std::optional<std::vector<redis_value>>> redis_watch_session::exec() & {
    auto& session = require_session();
    auto commands = std::exchange(queue_.commands_, {});
    queue_.decoders_.clear();
    settle();
    return detail::watched_session_scope(session).attach(detail::run_redis_watched_session_exec(session, std::move(commands)));
}

task<void> redis_watch_session::discard() & {
    auto& session = require_session();
    queue_.clear();
    settle();
    return detail::watched_session_scope(session).attach(detail::run_redis_watched_session_discard(session));
}

}  // namespace ruvia

namespace ruvia::detail {
namespace {

[[nodiscard]] bool redis_xread_group_uses_no_ack(redis_xread_group_acknowledgement_policy policy) {
    switch (policy) {
        case redis_xread_group_acknowledgement_policy::track_pending:
            return false;
        case redis_xread_group_acknowledgement_policy::no_ack:
            return true;
        default:
            throw std::invalid_argument("redis xreadgroup acknowledgement policy is invalid");
    }
}

[[nodiscard]] redis_owned_command encode_redis_pair_command(std::string_view command, std::optional<std::string_view> key, std::span<const std::pair<std::string_view, std::string_view>> pairs, const char* empty_message) {
    if (pairs.empty()) {
        throw std::invalid_argument(empty_message);
    }
    return encode_redis_command([&](const auto& emit) {
        emit(command);
        if (key.has_value()) {
            emit(*key);
        }
        for (const auto& [first, second] : pairs) {
            emit(first);
            emit(second);
        }
    });
}
}  // namespace

redis_owned_command make_owned_redis_command(std::span<const std::string_view> args) {
    return encode_redis_command([&](auto&& emit) {
        for (const auto arg : args) {
            emit(arg);
        }
    });
}

redis_owned_command make_owned_redis_command(std::span<const std::string> args) {
    return encode_redis_command([&](auto&& emit) {
        for (const auto& arg : args) {
            emit(std::string_view(arg));
        }
    });
}

redis_owned_command make_owned_redis_command(std::string_view first, std::span<const std::string_view> rest) {
    return encode_redis_command([&](auto&& emit) {
        emit(first);
        for (const auto arg : rest) {
            emit(arg);
        }
    });
}

redis_owned_command make_owned_redis_command(std::initializer_list<std::string_view> args) {
    return make_owned_redis_command(std::span<const std::string_view>(args.begin(), args.size()));
}

redis_owned_command make_redis_integer_command(std::string_view command, std::string_view key, std::int64_t value) {
    std::array<char, max_decimal_size> value_scratch{};
    return make_owned_redis_command({command, key, format_decimal(value_scratch, value)});
}

redis_owned_command make_redis_range_command(std::string_view command, std::string_view key, std::int64_t start, std::int64_t stop, bool with_scores) {
    std::array<char, max_decimal_size> start_scratch{};
    std::array<char, max_decimal_size> stop_scratch{};
    const std::string_view args[]{
        command,
        key,
        format_decimal(start_scratch, start),
        format_decimal(stop_scratch, stop),
        "WITHSCORES",
    };
    return make_owned_redis_command(std::span<const std::string_view>(args, with_scores ? 5U : 4U));
}

redis_owned_command make_redis_zadd_command(std::string_view key, double score, std::string_view member) {
    std::array<char, redis_score_scratch_size> score_scratch{};
    return make_owned_redis_command({"ZADD", key, format_redis_score(score_scratch, score), member});
}

redis_owned_command make_redis_zadd_command(std::string_view key, std::span<const std::pair<double, std::string_view>> members) {
    if (members.empty()) {
        throw std::invalid_argument("redis zadd requires at least one member");
    }
    return encode_redis_command([&](const auto& emit) {
        emit("ZADD");
        emit(key);
        std::array<char, redis_score_scratch_size> score_scratch{};
        for (const auto& [score, member] : members) {
            emit(format_redis_score(score_scratch, score));
            emit(member);
        }
    });
}

bool redis_set_returns_previous(redis_set_previous_value_policy policy) {
    switch (policy) {
        case redis_set_previous_value_policy::discard:
            return false;
        case redis_set_previous_value_policy::return_:
            return true;
        default:
            throw std::invalid_argument("redis set previous value policy is invalid");
    }
}

redis_owned_command redis_command_with_keys(std::string_view command, std::span<const std::string_view> keys) {
    if (keys.empty()) {
        throw std::invalid_argument("redis command requires at least one key");
    }
    return make_owned_redis_command(command, keys);
}

redis_owned_command redis_mset_args(std::span<const std::pair<std::string_view, std::string_view>> items) {
    return encode_redis_pair_command("MSET", std::nullopt, items, "redis mset requires at least one item");
}

redis_owned_command redis_set_args(std::string_view key, std::string_view value, const redis_set_options& options) {
    std::string_view condition_token;
    if (options.condition_) {
        switch (*options.condition_) {
            case redis_set_condition::if_absent:
                condition_token = "NX";
                break;
            case redis_set_condition::if_present:
                condition_token = "XX";
                break;
            default:
                throw std::invalid_argument("redis set condition is invalid");
        }
    }
    const bool returns_previous = redis_set_returns_previous(options.previous_value_);
    const auto duration = options.expiration_ ? options.expiration_->duration() : std::nullopt;
    const bool keeps_existing = options.expiration_ && options.expiration_->keeps_existing();
    std::array<char, max_decimal_size> duration_scratch{};
    const std::string_view duration_text = duration.has_value() ? format_decimal(duration_scratch, static_cast<std::int64_t>(duration->count())) : std::string_view();
    return encode_redis_command([&](const auto& emit) {
        emit("SET");
        emit(key);
        emit(value);
        if (duration.has_value()) {
            emit("PX");
            emit(duration_text);
        }
        if (!condition_token.empty()) {
            emit(condition_token);
        }
        if (returns_previous) {
            emit("GET");
        }
        if (keeps_existing) {
            emit("KEEPTTL");
        }
    });
}

redis_owned_command redis_hset_fields_args(std::string_view key, std::span<const std::pair<std::string_view, std::string_view>> fields_value) {
    return encode_redis_pair_command("HSET", key, fields_value, "redis hset requires at least one field");
}

redis_owned_command redis_command_with_key_fields(std::string_view command, std::string_view key, std::span<const std::string_view> fields_value) {
    if (fields_value.empty()) {
        throw std::invalid_argument("redis command requires at least one field");
    }
    return encode_redis_command([&](const auto& emit) {
        emit(command);
        emit(key);
        for (const auto field : fields_value) {
            emit(field);
        }
    });
}

redis_owned_command redis_eval_args(std::string_view command, std::string_view script, std::span<const std::string_view> keys, std::span<const std::string_view> argv) {
    std::array<char, max_decimal_size> key_count_scratch{};
    const auto key_count = format_decimal(key_count_scratch, keys.size());
    return encode_redis_command([&](const auto& emit) {
        emit(command);
        emit(script);
        emit(key_count);
        for (const auto key : keys) {
            emit(key);
        }
        for (const auto arg : argv) {
            emit(arg);
        }
    });
}

redis_owned_command redis_blocking_pop_args(std::string_view command, std::span<const std::string_view> keys, redis_block_wait wait) {
    if (keys.empty()) {
        throw std::invalid_argument("redis blocking pop requires at least one key");
    }
    // Seconds with millisecond precision: digits, '.', three fraction digits.
    std::array<char, max_decimal_size + 4> timeout_scratch{};
    std::string_view timeout_text = "0";
    if (const auto duration = redis_block_wire_delay(wait); duration.has_value()) {
        const auto milliseconds = duration->count();
        const auto seconds_text = format_decimal(std::span<char, max_decimal_size>(timeout_scratch.data(), max_decimal_size), milliseconds / 1000);
        auto len = seconds_text.size();
        const auto remainder = milliseconds % 1000;
        if (remainder != 0) {
            timeout_scratch[len++] = '.';
            timeout_scratch[len++] = static_cast<char>('0' + remainder / 100);
            timeout_scratch[len++] = static_cast<char>('0' + (remainder / 10) % 10);
            timeout_scratch[len++] = static_cast<char>('0' + remainder % 10);
        }
        timeout_text = std::string_view(timeout_scratch.data(), len);
    }
    return encode_redis_command([&](const auto& emit) {
        emit(command);
        for (const auto key : keys) {
            emit(key);
        }
        emit(timeout_text);
    });
}

namespace {

struct redis_stream_read_group final {
    std::string_view name_;
    std::string_view consumer_;
    redis_xread_group_acknowledgement_policy acknowledgement_;
};

[[nodiscard]] redis_owned_command encode_redis_stream_read(std::span<const redis_stream_read_view> streams, const std::optional<redis_positive_count>& count, const std::optional<redis_block_wait>& block, const redis_stream_read_group* group) {
    if (group != nullptr && (group->name_.empty() || group->consumer_.empty())) {
        throw std::invalid_argument("redis xreadgroup requires a group and consumer");
    }
    if (streams.empty()) {
        throw std::invalid_argument(group != nullptr ? "redis xreadgroup requires at least one stream" : "redis xread requires at least one stream");
    }
    for (const auto& stream : streams) {
        if (stream.id_.empty()) {
            throw std::invalid_argument(group != nullptr ? "redis xreadgroup id must not be empty" : "redis xread id must not be empty");
        }
    }
    const bool use_no_ack = group != nullptr && redis_xread_group_uses_no_ack(group->acknowledgement_);

    std::array<char, max_decimal_size> count_scratch;
    const std::string_view count_text = count ? format_decimal(count_scratch, count->value()) : std::string_view{};
    std::array<char, max_decimal_size> block_scratch;
    std::string_view block_text;
    if (block) {
        const auto delay = redis_block_wire_delay(*block).value_or(std::chrono::milliseconds::zero());
        block_text = format_decimal(block_scratch, static_cast<std::int64_t>(delay.count()));
    }
    return encode_redis_command([streams, group, count_text, block_text, use_no_ack](const auto& emit) {
        if (group == nullptr) {
            emit("XREAD");
        } else {
            emit("XREADGROUP");
            emit("GROUP");
            emit(group->name_);
            emit(group->consumer_);
        }
        if (!count_text.empty()) {
            emit("COUNT");
            emit(count_text);
        }
        if (!block_text.empty()) {
            emit("BLOCK");
            emit(block_text);
        }
        if (use_no_ack) {
            emit("NOACK");
        }
        emit("STREAMS");
        for (const auto& stream : streams) {
            emit(stream.stream_.view());
        }
        for (const auto& stream : streams) {
            emit(stream.id_.view());
        }
    });
}

}  // namespace

redis_owned_command redis_xread_args(std::span<const redis_stream_read_view> streams, const redis_xread_options& options) {
    return encode_redis_stream_read(streams, options.count_, options.block_, nullptr);
}

redis_owned_command redis_xread_group_args(std::string_view group, std::string_view consumer, std::span<const redis_stream_read_view> streams, const redis_xread_group_options& options) {
    const redis_stream_read_group reader{.name_ = group, .consumer_ = consumer, .acknowledgement_ = options.acknowledgement_};
    return encode_redis_stream_read(streams, options.count_, options.block_, &reader);
}

}  // namespace ruvia::detail
