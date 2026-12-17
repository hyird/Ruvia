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

#include "redis_codec.h"
#include "redis_registry.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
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

task<redis_value> execute_redis_script(redis_pool& pool, redis_script script, redis_encoded_script_call call, request_io_metrics* io_metrics, operation_options options) {
    scoped_request_io_timer timer(io_metrics, "redis");
    const operation_deadline deadline(options.timeout_);
    {
        redis_value reply;
        co_await pool.execute_wire(borrowed_text(call.evalsha_wire_), reply, deadline, options.stop_token_);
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
    co_await pool.execute_wire(std::move(eval_wire), reply, deadline, std::move(options.stop_token_));
    co_return reply;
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

void require_bounded_redis_wait(const operation_options& options, const char* message) {
    if (!options.stop_token_.stoppable() && !options.timeout_.has_value()) {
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

task<bool> execute_pool_watched_transaction(
    redis_pool& pool,
    redis_owned_command watch_command,
    function_ref<task<void>(redis_watch_session&)> callback,
    operation_options options,
    stop_token request_stop,
    request_io_metrics* io_metrics) {
    return start_linked_operation(options, request_stop, [pool = &pool, watch_command = std::move(watch_command), callback, io_metrics](const operation_options& linked) mutable {
        return pool->execute_watched_transaction(std::move(watch_command), callback, linked, io_metrics);
    });
}

redis_executor redis_executor_access::make_scoped(
    redis_client_runtime& runtime,
    capability_scope& scope,
    request_io_metrics* io_metrics,
    operation_options options,
    stop_token request_stop) noexcept {
    redis_executor executor(runtime, scope, io_metrics);
    executor.operation_options_ = std::move(options);
    executor.request_stop_ = std::move(request_stop);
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
[[nodiscard]] std::optional<timeout_duration> redis_block_reply_timeout(const operation_options& options, redis_block_wait wait) {
    if (const auto duration = redis_block_wire_delay(wait); duration.has_value()) {
        return *duration + std::chrono::seconds(1);
    }
    detail::require_bounded_redis_wait(options, "infinite redis block requires a stop_token or finite operation timeout");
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

[[nodiscard]] detail::redis_typed_decoder<redis_set_result> select_redis_set_decoder(const redis_set_options& options) noexcept {
    if (!detail::redis_set_returns_previous(options.previous_value_)) {
        return detail::make_redis_typed_decoder<redis_set_result, &decode_redis_set_mode<redis_set_previous_value_policy::discard>>();
    }
    if (!options.condition_.has_value()) {
        return detail::make_redis_typed_decoder<redis_set_result, &decode_redis_set_mode<redis_set_previous_value_policy::return_>>();
    }
    if (*options.condition_ == redis_set_condition::if_absent) {
        return detail::make_redis_typed_decoder<redis_set_result, &decode_redis_set_mode<redis_set_previous_value_policy::return_, true, redis_set_condition::if_absent>>();
    }
    return detail::make_redis_typed_decoder<redis_set_result, &decode_redis_set_mode<redis_set_previous_value_policy::return_, true, redis_set_condition::if_present>>();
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

detail::redis_pool& redis_executor::blocking_pool() const noexcept {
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
        detail::require_bounded_redis_wait(bound_operation_options(operation_options_, request_stop_), "raw blocking redis command requires a stop_token or finite operation timeout");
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

task<redis_value> redis_executor::execute_script(redis_script script, detail::redis_encoded_script_call&& call) const {
    return start_linked_operation(operation_options_, request_stop_, [pool = &pool(), script = std::move(script), call = std::move(call), io_metrics = io_metrics_](const operation_options& options) mutable {
        return detail::execute_redis_script(*pool, std::move(script), std::move(call), io_metrics, options);
    });
}

task<redis_value> redis_executor::eval_script(const redis_script& script, std::span<const std::string_view> keys, std::span<const std::string_view> args) const {
    registration_.require_active();
    if (script.empty()) {
        throw std::logic_error("redis script has been moved from");
    }
    return registration_.attach(execute_script(script, detail::make_redis_encoded_script_call(script.sha1(), keys, args)));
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
    return execute_mapped<result_type>(pool(), std::move(command), decoder.decode_);
}

task<std::optional<redis_key_value>> redis_executor::blpop(std::span<const std::string_view> keys, redis_block_wait wait) const {
    registration_.require_active();
    const auto reply_timeout = redis_block_reply_timeout(bound_operation_options(operation_options_, request_stop_), wait);
    return execute_mapped<std::optional<redis_key_value>>(blocking_pool(), detail::redis_blocking_pop_args("BLPOP", keys, wait), detail::decode_redis_blocking_pop_reply, reply_timeout);
}

task<std::optional<redis_key_value>> redis_executor::brpop(std::span<const std::string_view> keys, redis_block_wait wait) const {
    registration_.require_active();
    const auto reply_timeout = redis_block_reply_timeout(bound_operation_options(operation_options_, request_stop_), wait);
    return execute_mapped<std::optional<redis_key_value>>(blocking_pool(), detail::redis_blocking_pop_args("BRPOP", keys, wait), detail::decode_redis_blocking_pop_reply, reply_timeout);
}

task<std::optional<std::vector<redis_stream_read_result>>> redis_executor::xread(std::span<const redis_stream_read_view> streams, redis_xread_options options) const {
    registration_.require_active();
    auto args = detail::redis_xread_args(streams, options);
    auto* selected_pool = &pool();
    std::optional<timeout_duration> reply_timeout;
    if (options.block_.has_value()) {
        selected_pool = &blocking_pool();
        reply_timeout = redis_block_reply_timeout(bound_operation_options(operation_options_, request_stop_), *options.block_);
    }
    return execute_mapped<std::optional<std::vector<redis_stream_read_result>>>(*selected_pool, std::move(args), detail::decode_redis_stream_read_reply, reply_timeout);
}

task<std::optional<std::vector<redis_stream_read_result>>> redis_executor::xread_group(std::string_view group, std::string_view consumer, std::span<const redis_stream_read_view> streams, redis_xread_group_options options) const {
    registration_.require_active();
    auto args = detail::redis_xread_group_args(group, consumer, streams, options);
    auto* selected_pool = &pool();
    std::optional<timeout_duration> reply_timeout;
    if (options.block_.has_value()) {
        selected_pool = &blocking_pool();
        reply_timeout = redis_block_reply_timeout(bound_operation_options(operation_options_, request_stop_), *options.block_);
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
    detail::require_bounded_redis_wait(bound_operation_options(operation_options_, request_stop_), "redis subscription requires a stop_token or finite operation timeout");
    return redis_subscription(runtime_->subscriptions(), registration_.scope(), operation_options_, request_stop_);
}

redis_executor redis_executor::bind_caller_scope(::ruvia::capability_scope& scope, request_io_metrics* io_metrics, const stop_token& stop_token_value) && {
    registration_.require_active();
    return detail::redis_executor_access::make_scoped(*runtime_, scope, io_metrics, std::move(operation_options_), stop_token_value);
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
    wire_(std::move(other.wire_)),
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
    return start_linked_operation(options, request_stop, [pool = std::exchange(pool_, nullptr), batch = std::move(wire_), io_metrics = io_metrics_](const operation_options& linked) mutable {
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
redis_batch<mode>& redis_batch<mode>::command(std::span<const std::string_view> args) & {
    require_ready();
    constexpr auto context = mode == redis_batch_mode::pipeline ? detail::redis_command_context::pipeline : detail::redis_command_context::transaction;
    const auto admission = detail::admit_redis_pooled_command(args, context);
    if (admission == detail::redis_command_admission::pipeline_barrier) {
        detail::require_bounded_redis_wait(bound_operation_options(options_, request_stop_), "redis barrier pipeline requires a stop_token or finite operation timeout");
    }
    return append_owned(detail::make_owned_redis_command(args), {.result_type_key_ = type_key<redis_value>()});
}

template <redis_batch_mode mode>
redis_batch<mode>& redis_batch<mode>::append_owned(detail::redis_owned_command&& command, detail::redis_batch_decoder_entry decoder) {
    decoders_.push_back(decoder);
    try {
        wire_.append(std::move(command));
    } catch (...) {
        decoders_.pop_back();
        throw;
    }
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
    } else if constexpr (std::same_as<surface_type, redis_watch_queue>) {
        self.require_ready();
        return self.append_owned(std::move(command));
    } else {
        self.require_ready();
        return self.append_owned(std::move(command), {.result_type_key_ = type_key<redis_value>()});
    }
}

// The typed command table: one encoding and one reply decoder per command,
// shared by redis_executor and both batch modes.
template <typename surface_type>
auto redis_command_set<surface_type>::ping_command(command_surface& self) -> reply<void> {
    return typed<void, detail::decode_redis_pong>(self, detail::make_owned_redis_command("PING"));
}

template <typename surface_type>
auto redis_command_set<surface_type>::ping_command(command_surface& self, std::string_view message) -> reply<std::string> {
    return typed<std::string, detail::take_redis_string>(self, detail::make_owned_redis_command({"PING", message}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::get_command(command_surface& self, std::string_view key) -> reply<std::optional<std::string>> {
    return typed<std::optional<std::string>, detail::decode_redis_optional_string>(self, detail::make_owned_redis_command({"GET", key}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::mget_command(command_surface& self, std::span<const std::string_view> keys) -> reply<std::vector<std::optional<std::string>>> {
    return typed<std::vector<std::optional<std::string>>, detail::decode_redis_optional_string_array>(self, detail::redis_command_with_keys("MGET", keys));
}

template <typename surface_type>
auto redis_command_set<surface_type>::set_command(command_surface& self, std::string_view key, std::string_view value, redis_set_options options) -> reply<redis_set_result> {
    auto command = detail::redis_set_args(key, value, options);
    return typed<redis_set_result>(self, std::move(command), select_redis_set_decoder(options));
}

template <typename surface_type>
auto redis_command_set<surface_type>::mset_command(command_surface& self, std::span<const std::pair<std::string_view, std::string_view>> items) -> reply<void> {
    return typed<void, detail::decode_redis_ok>(self, detail::redis_mset_args(items));
}

template <typename surface_type>
auto redis_command_set<surface_type>::get_del_command(command_surface& self, std::string_view key) -> reply<std::optional<std::string>> {
    return typed<std::optional<std::string>, detail::decode_redis_optional_string>(self, detail::make_owned_redis_command({"GETDEL", key}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::append_command(command_surface& self, std::string_view key, std::string_view value) -> reply<std::int64_t> {
    return typed<std::int64_t, detail::decode_redis_integer>(self, detail::make_owned_redis_command({"APPEND", key, value}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::strlen_command(command_surface& self, std::string_view key) -> reply<std::int64_t> {
    return typed<std::int64_t, detail::decode_redis_integer>(self, detail::make_owned_redis_command({"STRLEN", key}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::incr_command(command_surface& self, std::string_view key) -> reply<std::int64_t> {
    return typed<std::int64_t, detail::decode_redis_integer>(self, detail::make_owned_redis_command({"INCR", key}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::incr_by_command(command_surface& self, std::string_view key, std::int64_t value) -> reply<std::int64_t> {
    return typed<std::int64_t, detail::decode_redis_integer>(self, detail::make_redis_integer_command("INCRBY", key, value));
}

template <typename surface_type>
auto redis_command_set<surface_type>::decr_command(command_surface& self, std::string_view key) -> reply<std::int64_t> {
    return typed<std::int64_t, detail::decode_redis_integer>(self, detail::make_owned_redis_command({"DECR", key}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::decr_by_command(command_surface& self, std::string_view key, std::int64_t value) -> reply<std::int64_t> {
    return typed<std::int64_t, detail::decode_redis_integer>(self, detail::make_redis_integer_command("DECRBY", key, value));
}

template <typename surface_type>
auto redis_command_set<surface_type>::del_command(command_surface& self, std::string_view key) -> reply<std::int64_t> {
    return typed<std::int64_t, detail::decode_redis_integer>(self, detail::make_owned_redis_command({"DEL", key}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::del_command(command_surface& self, std::span<const std::string_view> keys) -> reply<std::int64_t> {
    return typed<std::int64_t, detail::decode_redis_integer>(self, detail::redis_command_with_keys("DEL", keys));
}

template <typename surface_type>
auto redis_command_set<surface_type>::unlink_command(command_surface& self, std::string_view key) -> reply<std::int64_t> {
    return typed<std::int64_t, detail::decode_redis_integer>(self, detail::make_owned_redis_command({"UNLINK", key}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::unlink_command(command_surface& self, std::span<const std::string_view> keys) -> reply<std::int64_t> {
    return typed<std::int64_t, detail::decode_redis_integer>(self, detail::redis_command_with_keys("UNLINK", keys));
}

template <typename surface_type>
auto redis_command_set<surface_type>::exists_command(command_surface& self, std::string_view key) -> reply<bool> {
    return typed<bool, detail::decode_redis_integer_bool>(self, detail::make_owned_redis_command({"EXISTS", key}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::touch_command(command_surface& self, std::string_view key) -> reply<bool> {
    return typed<bool, detail::decode_redis_integer_bool>(self, detail::make_owned_redis_command({"TOUCH", key}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::type_command(command_surface& self, std::string_view key) -> reply<std::string> {
    return typed<std::string, detail::take_redis_string>(self, detail::make_owned_redis_command({"TYPE", key}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::rename_command(command_surface& self, std::string_view key, std::string_view new_key) -> reply<void> {
    return typed<void, detail::decode_redis_ok>(self, detail::make_owned_redis_command({"RENAME", key, new_key}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::rename_nx_command(command_surface& self, std::string_view key, std::string_view new_key) -> reply<bool> {
    return typed<bool, detail::decode_redis_integer_bool>(self, detail::make_owned_redis_command({"RENAMENX", key, new_key}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::expire_command(command_surface& self, std::string_view key, timeout_duration ttl) -> reply<bool> {
    require_positive_redis_ttl(ttl, "redis expire TTL must be greater than zero");
    return typed<bool, detail::decode_redis_integer_bool>(self, detail::make_redis_integer_command("EXPIRE", key, saturating_duration_cast<std::chrono::seconds>(ttl.value()).count()));
}

template <typename surface_type>
auto redis_command_set<surface_type>::pexpire_command(command_surface& self, std::string_view key, timeout_duration ttl) -> reply<bool> {
    require_positive_redis_ttl(ttl, "redis pexpire TTL must be greater than zero");
    return typed<bool, detail::decode_redis_integer_bool>(self, detail::make_redis_integer_command("PEXPIRE", key, ceil_milliseconds(ttl.value()).count()));
}

template <typename surface_type>
auto redis_command_set<surface_type>::expire_at_command(command_surface& self, std::string_view key, std::chrono::system_clock::time_point expires_at) -> reply<bool> {
    const auto expires_ms = std::chrono::ceil<std::chrono::milliseconds>(expires_at.time_since_epoch()).count();
    return typed<bool, detail::decode_redis_integer_bool>(self, detail::make_redis_integer_command("PEXPIREAT", key, expires_ms));
}

template <typename surface_type>
auto redis_command_set<surface_type>::persist_command(command_surface& self, std::string_view key) -> reply<bool> {
    return typed<bool, detail::decode_redis_integer_bool>(self, detail::make_owned_redis_command({"PERSIST", key}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::ttl_command(command_surface& self, std::string_view key) -> reply<redis_ttl> {
    return typed<redis_ttl, decode_redis_seconds_ttl>(self, detail::make_owned_redis_command({"TTL", key}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::pttl_command(command_surface& self, std::string_view key) -> reply<redis_ttl> {
    return typed<redis_ttl, decode_redis_milliseconds_ttl>(self, detail::make_owned_redis_command({"PTTL", key}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::hget_command(command_surface& self, std::string_view key, std::string_view field) -> reply<std::optional<std::string>> {
    return typed<std::optional<std::string>, detail::decode_redis_optional_string>(self, detail::make_owned_redis_command({"HGET", key, field}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::hset_command(command_surface& self, std::string_view key, std::string_view field, std::string_view value) -> reply<std::int64_t> {
    return typed<std::int64_t, detail::decode_redis_integer>(self, detail::make_owned_redis_command({"HSET", key, field, value}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::hset_command(command_surface& self, std::string_view key, std::span<const std::pair<std::string_view, std::string_view>> fields) -> reply<std::int64_t> {
    return typed<std::int64_t, detail::decode_redis_integer>(self, detail::redis_hset_fields_args(key, fields));
}

template <typename surface_type>
auto redis_command_set<surface_type>::hmget_command(command_surface& self, std::string_view key, std::span<const std::string_view> fields) -> reply<std::vector<std::optional<std::string>>> {
    return typed<std::vector<std::optional<std::string>>, detail::decode_redis_optional_string_array>(self, detail::redis_command_with_key_fields("HMGET", key, fields));
}

template <typename surface_type>
auto redis_command_set<surface_type>::hget_all_command(command_surface& self, std::string_view key) -> reply<std::vector<redis_key_value>> {
    return typed<std::vector<redis_key_value>, decode_redis_hgetall_reply>(self, detail::make_owned_redis_command({"HGETALL", key}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::hdel_command(command_surface& self, std::string_view key, std::string_view field) -> reply<std::int64_t> {
    return typed<std::int64_t, detail::decode_redis_integer>(self, detail::make_owned_redis_command({"HDEL", key, field}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::hexists_command(command_surface& self, std::string_view key, std::string_view field) -> reply<bool> {
    return typed<bool, detail::decode_redis_integer_bool>(self, detail::make_owned_redis_command({"HEXISTS", key, field}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::hlen_command(command_surface& self, std::string_view key) -> reply<std::int64_t> {
    return typed<std::int64_t, detail::decode_redis_integer>(self, detail::make_owned_redis_command({"HLEN", key}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::hkeys_command(command_surface& self, std::string_view key) -> reply<std::vector<std::string>> {
    return typed<std::vector<std::string>, detail::decode_redis_string_array>(self, detail::make_owned_redis_command({"HKEYS", key}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::hvals_command(command_surface& self, std::string_view key) -> reply<std::vector<std::string>> {
    return typed<std::vector<std::string>, detail::decode_redis_string_array>(self, detail::make_owned_redis_command({"HVALS", key}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::hincr_by_command(command_surface& self, std::string_view key, std::string_view field, std::int64_t value) -> reply<std::int64_t> {
    std::array<char, max_decimal_size> value_scratch{};
    return typed<std::int64_t, detail::decode_redis_integer>(self, detail::make_owned_redis_command({"HINCRBY", key, field, format_decimal(value_scratch, value)}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::lpush_command(command_surface& self, std::string_view key, std::string_view value) -> reply<std::int64_t> {
    return typed<std::int64_t, detail::decode_redis_integer>(self, detail::make_owned_redis_command({"LPUSH", key, value}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::rpush_command(command_surface& self, std::string_view key, std::string_view value) -> reply<std::int64_t> {
    return typed<std::int64_t, detail::decode_redis_integer>(self, detail::make_owned_redis_command({"RPUSH", key, value}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::lpop_command(command_surface& self, std::string_view key) -> reply<std::optional<std::string>> {
    return typed<std::optional<std::string>, detail::decode_redis_optional_string>(self, detail::make_owned_redis_command({"LPOP", key}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::rpop_command(command_surface& self, std::string_view key) -> reply<std::optional<std::string>> {
    return typed<std::optional<std::string>, detail::decode_redis_optional_string>(self, detail::make_owned_redis_command({"RPOP", key}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::llen_command(command_surface& self, std::string_view key) -> reply<std::int64_t> {
    return typed<std::int64_t, detail::decode_redis_integer>(self, detail::make_owned_redis_command({"LLEN", key}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::lrange_command(command_surface& self, std::string_view key, std::int64_t start, std::int64_t stop) -> reply<std::vector<std::string>> {
    return typed<std::vector<std::string>, detail::decode_redis_string_array>(self, detail::make_redis_range_command("LRANGE", key, start, stop));
}

template <typename surface_type>
auto redis_command_set<surface_type>::lindex_command(command_surface& self, std::string_view key, std::int64_t index) -> reply<std::optional<std::string>> {
    return typed<std::optional<std::string>, detail::decode_redis_optional_string>(self, detail::make_redis_integer_command("LINDEX", key, index));
}

template <typename surface_type>
auto redis_command_set<surface_type>::lset_command(command_surface& self, std::string_view key, std::int64_t index, std::string_view value) -> reply<void> {
    std::array<char, max_decimal_size> index_scratch{};
    return typed<void, detail::decode_redis_ok>(self, detail::make_owned_redis_command({"LSET", key, format_decimal(index_scratch, index), value}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::ltrim_command(command_surface& self, std::string_view key, std::int64_t start, std::int64_t stop) -> reply<void> {
    return typed<void, detail::decode_redis_ok>(self, detail::make_redis_range_command("LTRIM", key, start, stop));
}

template <typename surface_type>
auto redis_command_set<surface_type>::lrem_command(command_surface& self, std::string_view key, std::int64_t count, std::string_view value) -> reply<std::int64_t> {
    std::array<char, max_decimal_size> count_scratch{};
    return typed<std::int64_t, detail::decode_redis_integer>(self, detail::make_owned_redis_command({"LREM", key, format_decimal(count_scratch, count), value}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::sadd_command(command_surface& self, std::string_view key, std::string_view member) -> reply<std::int64_t> {
    return typed<std::int64_t, detail::decode_redis_integer>(self, detail::make_owned_redis_command({"SADD", key, member}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::srem_command(command_surface& self, std::string_view key, std::string_view member) -> reply<std::int64_t> {
    return typed<std::int64_t, detail::decode_redis_integer>(self, detail::make_owned_redis_command({"SREM", key, member}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::smembers_command(command_surface& self, std::string_view key) -> reply<std::vector<std::string>> {
    return typed<std::vector<std::string>, detail::decode_redis_string_array>(self, detail::make_owned_redis_command({"SMEMBERS", key}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::scard_command(command_surface& self, std::string_view key) -> reply<std::int64_t> {
    return typed<std::int64_t, detail::decode_redis_integer>(self, detail::make_owned_redis_command({"SCARD", key}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::sis_member_command(command_surface& self, std::string_view key, std::string_view member) -> reply<bool> {
    return typed<bool, detail::decode_redis_integer_bool>(self, detail::make_owned_redis_command({"SISMEMBER", key, member}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::spop_command(command_surface& self, std::string_view key) -> reply<std::optional<std::string>> {
    return typed<std::optional<std::string>, detail::decode_redis_optional_string>(self, detail::make_owned_redis_command({"SPOP", key}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::srand_member_command(command_surface& self, std::string_view key) -> reply<std::optional<std::string>> {
    return typed<std::optional<std::string>, detail::decode_redis_optional_string>(self, detail::make_owned_redis_command({"SRANDMEMBER", key}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::sinter_command(command_surface& self, std::span<const std::string_view> keys) -> reply<std::vector<std::string>> {
    return typed<std::vector<std::string>, detail::decode_redis_string_array>(self, detail::redis_command_with_keys("SINTER", keys));
}

template <typename surface_type>
auto redis_command_set<surface_type>::sunion_command(command_surface& self, std::span<const std::string_view> keys) -> reply<std::vector<std::string>> {
    return typed<std::vector<std::string>, detail::decode_redis_string_array>(self, detail::redis_command_with_keys("SUNION", keys));
}

template <typename surface_type>
auto redis_command_set<surface_type>::sdiff_command(command_surface& self, std::span<const std::string_view> keys) -> reply<std::vector<std::string>> {
    return typed<std::vector<std::string>, detail::decode_redis_string_array>(self, detail::redis_command_with_keys("SDIFF", keys));
}

template <typename surface_type>
auto redis_command_set<surface_type>::zadd_command(command_surface& self, std::string_view key, double score, std::string_view member) -> reply<std::int64_t> {
    return typed<std::int64_t, detail::decode_redis_integer>(self, detail::make_redis_zadd_command(key, score, member));
}

template <typename surface_type>
auto redis_command_set<surface_type>::zrem_command(command_surface& self, std::string_view key, std::string_view member) -> reply<std::int64_t> {
    return typed<std::int64_t, detail::decode_redis_integer>(self, detail::make_owned_redis_command({"ZREM", key, member}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::zrange_command(command_surface& self, std::string_view key, std::int64_t start, std::int64_t stop) -> reply<std::vector<std::string>> {
    return typed<std::vector<std::string>, detail::decode_redis_string_array>(self, detail::make_redis_range_command("ZRANGE", key, start, stop));
}

template <typename surface_type>
auto redis_command_set<surface_type>::zrange_with_scores_command(command_surface& self, std::string_view key, std::int64_t start, std::int64_t stop) -> reply<std::vector<redis_scored_value>> {
    return typed<std::vector<redis_scored_value>, detail::decode_redis_scored_array>(self, detail::make_redis_range_command("ZRANGE", key, start, stop, true));
}

template <typename surface_type>
auto redis_command_set<surface_type>::zscore_command(command_surface& self, std::string_view key, std::string_view member) -> reply<std::optional<double>> {
    return typed<std::optional<double>, decode_redis_zscore_reply>(self, detail::make_owned_redis_command({"ZSCORE", key, member}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::zcard_command(command_surface& self, std::string_view key) -> reply<std::int64_t> {
    return typed<std::int64_t, detail::decode_redis_integer>(self, detail::make_owned_redis_command({"ZCARD", key}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::zcount_command(command_surface& self, std::string_view key, double min_value, double max_value) -> reply<std::int64_t> {
    std::array<char, detail::redis_score_scratch_size> min_scratch{};
    std::array<char, detail::redis_score_scratch_size> max_scratch{};
    const std::string_view args[]{
        "ZCOUNT",
        key,
        detail::format_redis_score(min_scratch, min_value),
        detail::format_redis_score(max_scratch, max_value),
    };
    return typed<std::int64_t, detail::decode_redis_integer>(self, detail::make_owned_redis_command(args));
}

template <typename surface_type>
auto redis_command_set<surface_type>::scan_command(command_surface& self, redis_scan_options options) -> reply<redis_scan_result> {
    return typed<redis_scan_result, detail::decode_redis_scan_result>(self, make_redis_scan_command("SCAN", std::nullopt, options));
}

template <typename surface_type>
auto redis_command_set<surface_type>::hscan_command(command_surface& self, std::string_view key, redis_scan_options options) -> reply<redis_hscan_result> {
    return typed<redis_hscan_result, detail::decode_redis_hscan_result>(self, make_redis_scan_command("HSCAN", key, options));
}

template <typename surface_type>
auto redis_command_set<surface_type>::sscan_command(command_surface& self, std::string_view key, redis_scan_options options) -> reply<redis_scan_result> {
    return typed<redis_scan_result, detail::decode_redis_scan_result>(self, make_redis_scan_command("SSCAN", key, options));
}

template <typename surface_type>
auto redis_command_set<surface_type>::zscan_command(command_surface& self, std::string_view key, redis_scan_options options) -> reply<redis_zscan_result> {
    return typed<redis_zscan_result, detail::decode_redis_zscan_result>(self, make_redis_scan_command("ZSCAN", key, options));
}

template <typename surface_type>
auto redis_command_set<surface_type>::eval_command(command_surface& self, std::string_view script, std::span<const std::string_view> keys, std::span<const std::string_view> args) -> reply<redis_value> {
    return raw(self, detail::redis_eval_args("EVAL", script, keys, args));
}

template <typename surface_type>
auto redis_command_set<surface_type>::eval_sha_command(command_surface& self, std::string_view sha1, std::span<const std::string_view> keys, std::span<const std::string_view> args) -> reply<redis_value> {
    return raw(self, detail::redis_eval_args("EVALSHA", sha1, keys, args));
}

template <typename surface_type>
auto redis_command_set<surface_type>::script_load_command(command_surface& self, std::string_view script) -> reply<std::string> {
    return typed<std::string, detail::take_redis_string>(self, detail::make_owned_redis_command({"SCRIPT", "LOAD", script}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::script_exists_command(command_surface& self, std::span<const std::string_view> sha1s) -> reply<std::vector<bool>> {
    return typed<std::vector<bool>, detail::decode_redis_bool_array>(self, detail::redis_command_with_key_fields("SCRIPT", "EXISTS", sha1s));
}

template <typename surface_type>
auto redis_command_set<surface_type>::info_command(command_surface& self, std::string_view section) -> reply<std::string> {
    if (section.empty()) {
        return typed<std::string, detail::take_redis_string>(self, detail::make_owned_redis_command({"INFO"}));
    }
    return typed<std::string, detail::take_redis_string>(self, detail::make_owned_redis_command({"INFO", section}));
}

template <typename surface_type>
auto redis_command_set<surface_type>::publish_command(command_surface& self, std::string_view channel, std::string_view payload) -> reply<std::int64_t> {
    return typed<std::int64_t, detail::decode_redis_integer>(self, detail::make_owned_redis_command({"PUBLISH", channel, payload}));
}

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

redis_watch_queue& redis_watch_queue::command(std::span<const std::string_view> args) & {
    require_ready();
    (void)detail::admit_redis_pooled_command(args, detail::redis_command_context::transaction);
    return append_owned(detail::make_owned_redis_command(args));
}

redis_watch_queue& redis_watch_queue::append_owned(detail::redis_owned_command&& command) {
    commands_.append(std::move(command));
    return *this;
}

detail::redis_watched_session& redis_watch_session::require_session() const {
    if (session_ == nullptr) {
        throw std::logic_error("redis watched transaction is no longer active");
    }
    return *session_;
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
