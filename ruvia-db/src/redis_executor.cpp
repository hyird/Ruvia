#include "ruvia/redis_executor.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <openssl/evp.h>

#include "client_support.h"
#include "redis_codec.h"
#include "redis_pool.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/operation_interrupt.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"

namespace ruvia::detail {

redis_encoded_script_call make_redis_encoded_script_call(std::string_view sha1, std::span<const std::string_view> keys, std::span<const std::string_view> args) {
    std::size_t arg_count = 3;
    if (keys.size() > std::numeric_limits<std::size_t>::max() - arg_count) {
        throw std::length_error("Redis script argument count is not representable");
    }
    arg_count += keys.size();
    if (args.size() > std::numeric_limits<std::size_t>::max() - arg_count) {
        throw std::length_error("Redis script argument count is not representable");
    }
    arg_count += args.size();

    std::array<char, max_decimal_size> key_count_scratch{};
    const auto key_count = format_decimal(key_count_scratch, keys.size());

    std::size_t total_bytes = resp_header_serialized_size(arg_count);
    add_resp_serialized_size(total_bytes, resp_bulk_serialized_size(7));
    add_resp_serialized_size(total_bytes, resp_bulk_serialized_size(sha1.size()));
    add_resp_serialized_size(total_bytes, resp_bulk_serialized_size(key_count.size()));
    for (const auto key : keys) {
        add_resp_serialized_size(total_bytes, resp_bulk_serialized_size(key.size()));
    }
    for (const auto arg : args) {
        add_resp_serialized_size(total_bytes, resp_bulk_serialized_size(arg.size()));
    }

    redis_encoded_script_call call;
    call.evalsha_wire_.reserve(total_bytes);
    append_resp_header(call.evalsha_wire_, arg_count);
    append_resp_bulk(call.evalsha_wire_, "EVALSHA");
    append_resp_bulk(call.evalsha_wire_, sha1);
    call.args_tail_offset_ = call.evalsha_wire_.size();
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
        auto reply = co_await pool.execute_borrowed_wire(call.evalsha_wire_, options, deadline);
        if (reply.kind() != redis_value::kind_type::error || (reply.error() != "NOSCRIPT" && !reply.error().starts_with("NOSCRIPT "))) {
            co_return reply;
        }
        // The error is consumed by this decision; release its storage before
        // the fallback waits for its connection and response.
    }
    // The server's script cache was flushed or never loaded this script:
    // EVAL runs the body and caches it under the same digest for later calls.
    const auto header_end = call.evalsha_wire_.find('\n');
    if (header_end == std::string::npos || call.args_tail_offset_ > call.evalsha_wire_.size()) {
        throw std::invalid_argument("invalid encoded Redis script call");
    }
    const auto header = std::string_view(call.evalsha_wire_).substr(0, header_end + 1);
    const auto tail = std::string_view(call.evalsha_wire_).substr(call.args_tail_offset_);
    const auto body = script.body();
    std::size_t wire_size = header.size();
    add_resp_serialized_size(wire_size, resp_bulk_serialized_size(4));
    add_resp_serialized_size(wire_size, resp_bulk_serialized_size(body.size()));
    add_resp_serialized_size(wire_size, tail.size());

    redis_owned_command eval_command{std::string()};
    eval_command.wire_.reserve(wire_size);
    eval_command.wire_.append(header);
    append_resp_bulk(eval_command.wire_, "EVAL");
    append_resp_bulk(eval_command.wire_, body);
    eval_command.wire_.append(tail);
    std::string{}.swap(call.evalsha_wire_);
    co_return co_await pool.execute(std::move(eval_command), std::move(options), std::nullopt, nullptr, deadline);
}

// Classifies a raw pooled command before it is encoded. Connection-stateful
// commands are rejected; WAIT/WAITAOF are accepted only where a barrier is
// allowed. Returns whether the command needs the blocking pool; a blocking
// command throws when `allow_blocking` is false. An XREAD/XREADGROUP option
// this classifier does not know throws instead of being guessed non-blocking.
[[nodiscard]] bool validate_redis_pooled_command(std::span<const std::string_view> args, bool allow_blocking, bool allow_barrier = false);

// A wait the server may hold open indefinitely (a blocking command, a barrier,
// a subscription) must be bounded by its owner: a stop token or a finite
// operation timeout. Throws std::invalid_argument with `message` otherwise.
void require_bounded_redis_wait(const operation_options& options, const char* message);

namespace {

task<std::vector<redis_value>> execute_redis_transaction(request_io_metrics* io_metrics, redis_command_payload payload) {
    scoped_request_io_timer timer(io_metrics, "redis");
    const linked_operation_options linked(payload.options_, payload.request_stop_);
    auto replies = co_await payload.pool_.get().execute_pipeline(std::move(payload.commands_), linked.options(), nullptr, true);
    if (replies.empty()) {
        throw redis_error(backend_error_code::protocol_error, "redis transaction returned no replies");
    }
    for (std::size_t i = 0; i < replies.size(); ++i) {
        throw_if_redis_transaction_reply_error(replies[i], i);
    }
    auto& exec_reply = replies.back();
    if (exec_reply.kind() != redis_value::kind_type::array) {
        throw redis_error(backend_error_code::command_failed, "unexpected redis transaction reply");
    }
    co_return std::move(redis_types_access::elements(exec_reply));
}

[[nodiscard]] bool is_redis_token(std::string_view value, std::string_view token) {
    return client_ascii_equals_ignore_case(value, token);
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

}  // namespace

bool validate_redis_pooled_command(std::span<const std::string_view> args, bool allow_blocking, bool allow_barrier) {
    if (args.empty() || args.front().empty()) {
        throw std::invalid_argument("redis command requires a command name");
    }
    const auto command = args.front();
    // Redis barriers use the current connection's last write offset, not the
    // client's other pooled connections: https://redis.io/docs/latest/commands/wait/
    if (is_redis_token(command, "WAIT") || is_redis_token(command, "WAITAOF")) {
        if (!allow_barrier) {
            throw std::invalid_argument("redis WAIT and WAITAOF require a non-transaction pipeline containing the writes");
        }
        return true;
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
            return false;
    }
    if (blocking && !allow_blocking) {
        throw std::invalid_argument("blocking redis command is not allowed in a pipeline or transaction");
    }
    return blocking;
}

void require_bounded_redis_wait(const operation_options& options, const char* message) {
    if (!options.stop_token_.stoppable() && !options.timeout_.has_value()) {
        throw std::invalid_argument(message);
    }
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

std::string_view redis_script::body() const& noexcept {
    return storage_->body_;
}

std::string_view redis_script::sha1() const& noexcept {
    return {storage_->sha1_.data(), storage_->sha1_.size()};
}

namespace {

template <typename duration_type>
void require_positive_redis_ttl(duration_type ttl, const char* message) {
    if (ttl.count() <= 0) {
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
        return std::min(*duration, limit);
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

// eval/eval_sha return the script's reply as is.
[[nodiscard]] redis_value take_redis_reply(redis_value&& reply) noexcept {
    return std::move(reply);
}

[[nodiscard]] redis_ttl decode_redis_seconds_ttl(redis_value&& reply) {
    return detail::decode_redis_ttl(std::move(reply), true);
}

[[nodiscard]] redis_ttl decode_redis_milliseconds_ttl(redis_value&& reply) {
    return detail::decode_redis_ttl(std::move(reply), false);
}

}  // namespace

redis_executor::redis_executor(detail::redis_client_runtime& runtime, ::ruvia::operation_scope& operation_scope, request_io_metrics* io_metrics) noexcept :
    runtime_(&runtime),
    io_metrics_(io_metrics),
    registration_(operation_scope, *this) {}

redis_executor::redis_executor(detail::redis_client_runtime& runtime, ::ruvia::operation_scope& operation_scope, operation_options options) noexcept :
    runtime_(&runtime),
    operation_options_(std::move(options)),
    registration_(operation_scope, *this) {}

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

task<redis_value> redis_executor::command(std::span<const std::string_view> args) const {
    registration_.require_active();
    const bool blocking = detail::validate_redis_pooled_command(args, true);
    if (blocking) {
        detail::require_bounded_redis_wait(bound_operation_options(operation_options_, request_stop_), "raw blocking redis command requires a stop_token or finite operation timeout");
    }
    return registration_.attach(execute(blocking ? blocking_pool() : pool(), detail::make_owned_redis_command(args)));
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
    registration_.require_active();
    return start_linked_operation(operation_options_, request_stop_, [pool = &pool(), script = std::move(script), call = std::move(call), io_metrics = io_metrics_](const operation_options& options) mutable {
        return detail::execute_redis_script(*pool, std::move(script), std::move(call), io_metrics, options);
    });
}

task<redis_value> redis_executor::eval_script(const redis_script& script, std::span<const std::string_view> keys, std::span<const std::string_view> args) const {
    registration_.require_active();
    return registration_.attach(execute_script(script, detail::make_redis_encoded_script_call(script.sha1(), keys, args)));
}

template <typename result_type, typename mapper_type>
task<result_type> redis_executor::execute_mapped(detail::redis_pool& pool_value, detail::redis_owned_command&& command, mapper_type mapper, std::optional<timeout_duration> reply_timeout) const {
    return registration_.attach(start_linked_operation(operation_options_, request_stop_, [pool = &pool_value, command = std::move(command), mapper = std::move(mapper), reply_timeout, io_metrics = io_metrics_](const operation_options& options) mutable {
        return pool->execute_decoded<result_type>(std::move(command), std::move(mapper), options, reply_timeout, io_metrics);
    }));
}

template <typename result_type, typename decoder_type>
task<result_type> redis_executor::issue(detail::redis_owned_command&& command, decoder_type decoder) const {
    registration_.require_active();
    return execute_mapped<result_type>(pool(), std::move(command), std::move(decoder));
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

redis_transaction redis_executor::transaction() const {
    registration_.require_active();
    return redis_transaction(pool(), operation_options_, request_stop_, registration_.scope(), io_metrics_);
}

redis_subscription redis_executor::subscription() const {
    registration_.require_active();
    detail::require_bounded_redis_wait(bound_operation_options(operation_options_, request_stop_), "redis subscription requires a stop_token or finite operation timeout");
    return redis_subscription(runtime_->subscriptions(), registration_.scope(), operation_options_, request_stop_);
}

redis_executor redis_executor::bind_caller_scope(::ruvia::operation_scope& scope, request_io_metrics* io_metrics, const stop_token& stop_token_value) && {
    registration_.require_active();
    redis_executor bound(*runtime_, scope, io_metrics);
    bound.request_stop_ = stop_token_value;
    bound.operation_options_ = std::move(operation_options_);
    return bound;
}

template <redis_batch_mode mode>
redis_batch<mode>::redis_batch(detail::redis_pool& pool, operation_options options, stop_token request_stop, ::ruvia::operation_scope& scope, request_io_metrics* io_metrics) noexcept :
    pool_(&pool),
    options_(std::move(options)),
    request_stop_(std::move(request_stop)),
    commands_(),
    io_metrics_(io_metrics),
    registration_(scope, *this) {}

template <redis_batch_mode mode>
redis_batch<mode>::redis_batch(redis_batch&& other) noexcept :
    pool_(std::exchange(other.pool_, nullptr)),
    options_(std::move(other.options_)),
    request_stop_(std::move(other.request_stop_)),
    commands_(std::move(other.commands_)),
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
detail::redis_command_payload redis_batch<mode>::consume() {
    require_ready();
    auto& pool = *std::exchange(pool_, nullptr);
    return {pool, std::move(options_), std::move(request_stop_), std::move(commands_)};
}

template <redis_batch_mode mode>
void redis_batch<mode>::expire_capability() noexcept {
    pool_ = nullptr;
    options_ = {};
    request_stop_ = {};
    io_metrics_ = nullptr;
    std::vector<detail::redis_owned_command> empty;
    commands_.swap(empty);
    std::vector<detail::redis_batch_decoder_entry> empty_decoders;
    decoders_.swap(empty_decoders);
}

template <redis_batch_mode mode>
redis_batch<mode>& redis_batch<mode>::command(std::span<const std::string_view> args) & {
    require_ready();
    const bool barrier = detail::validate_redis_pooled_command(args, false, mode == redis_batch_mode::pipeline);
    if (barrier) {
        detail::require_bounded_redis_wait(bound_operation_options(options_, request_stop_), "redis barrier pipeline requires a stop_token or finite operation timeout");
    }
    detail::redis_batch_decoder_entry raw_entry{
        type_key<redis_value>(),
        nullptr,
        +[](void (*)(), redis_value&& reply_val, void* out) {
        static_cast<std::optional<redis_value>*>(out)->emplace(std::move(reply_val));
    },
    };
    return append_owned(detail::make_owned_redis_command(args), raw_entry);
}

template <redis_batch_mode mode>
redis_batch<mode>& redis_batch<mode>::append_owned(detail::redis_owned_command command, detail::redis_batch_decoder_entry decoder) {
    decoders_.reserve(commands_.size() + 1);
    commands_.push_back(std::move(command));
    decoders_.push_back(decoder);
    return *this;
}

template <redis_batch_mode mode>
task<std::vector<redis_value>> redis_batch<mode>::execute_raw(detail::redis_command_payload&& payload_value) const {
    if constexpr (mode == redis_batch_mode::pipeline) {
        return start_linked_operation(payload_value.options_, payload_value.request_stop_, [pool = &payload_value.pool_.get(), commands = std::move(payload_value.commands_), io_metrics = io_metrics_](const operation_options& options) mutable {
            return pool->execute_pipeline(std::move(commands), options, io_metrics);
        });
    } else {
        return detail::execute_redis_transaction(io_metrics_, std::move(payload_value));
    }
}

template <redis_batch_mode mode>
task<std::vector<redis_value>> redis_batch<mode>::exec() && {
    auto payload_value = consume();
    std::vector<detail::redis_batch_decoder_entry>().swap(decoders_);
    return registration_.attach(execute_raw(std::move(payload_value)));
}

template class redis_batch<redis_batch_mode::pipeline>;
template class redis_batch<redis_batch_mode::transaction>;

// The typed command table: one encoding and one reply decoder per command,
// shared by redis_executor and both batch modes.
template <typename surface_type>
auto redis_command_set<surface_type>::ping_command(command_surface& self) -> reply<void> {
    return typed<void>(self, detail::make_owned_redis_command("PING"), detail::decode_redis_pong);
}

template <typename surface_type>
auto redis_command_set<surface_type>::ping_command(command_surface& self, std::string_view message) -> reply<std::string> {
    return typed<std::string>(self, detail::make_owned_redis_command({"PING", message}), detail::take_redis_string);
}

template <typename surface_type>
auto redis_command_set<surface_type>::get_command(command_surface& self, std::string_view key) -> reply<std::optional<std::string>> {
    return typed<std::optional<std::string>>(self, detail::make_owned_redis_command({"GET", key}), detail::decode_redis_optional_string);
}

template <typename surface_type>
auto redis_command_set<surface_type>::mget_command(command_surface& self, std::span<const std::string_view> keys) -> reply<std::vector<std::optional<std::string>>> {
    return typed<std::vector<std::optional<std::string>>>(self, detail::redis_command_with_keys("MGET", keys), detail::decode_redis_optional_string_array);
}

template <typename surface_type>
auto redis_command_set<surface_type>::set_command(command_surface& self, std::string_view key, std::string_view value, redis_set_options options) -> reply<redis_set_result> {
    auto command = detail::redis_set_args(key, value, options);
    if (!detail::redis_set_returns_previous(options.previous_value_)) {
        return typed<redis_set_result>(self, std::move(command), +[](redis_value&& reply_value) {
            return detail::decode_redis_set_reply(std::move(reply_value), redis_set_options{});
        });
    }
    if (!options.condition_.has_value()) {
        return typed<redis_set_result>(self, std::move(command), +[](redis_value&& reply_value) {
            return detail::decode_redis_set_reply(std::move(reply_value), redis_set_options{.previous_value_ = redis_set_previous_value_policy::return_});
        });
    }
    if (*options.condition_ == redis_set_condition::if_absent) {
        return typed<redis_set_result>(self, std::move(command), +[](redis_value&& reply_value) {
            return detail::decode_redis_set_reply(std::move(reply_value), redis_set_options{.condition_ = redis_set_condition::if_absent, .previous_value_ = redis_set_previous_value_policy::return_});
        });
    }
    return typed<redis_set_result>(self, std::move(command), +[](redis_value&& reply_value) {
        return detail::decode_redis_set_reply(std::move(reply_value), redis_set_options{.condition_ = redis_set_condition::if_present, .previous_value_ = redis_set_previous_value_policy::return_});
    });
}

template <typename surface_type>
auto redis_command_set<surface_type>::mset_command(command_surface& self, std::span<const std::pair<std::string_view, std::string_view>> items) -> reply<void> {
    return typed<void>(self, detail::redis_mset_args(items), detail::decode_redis_ok);
}

template <typename surface_type>
auto redis_command_set<surface_type>::get_del_command(command_surface& self, std::string_view key) -> reply<std::optional<std::string>> {
    return typed<std::optional<std::string>>(self, detail::make_owned_redis_command({"GETDEL", key}), detail::decode_redis_optional_string);
}

template <typename surface_type>
auto redis_command_set<surface_type>::append_command(command_surface& self, std::string_view key, std::string_view value) -> reply<std::int64_t> {
    return typed<std::int64_t>(self, detail::make_owned_redis_command({"APPEND", key, value}), detail::decode_redis_integer);
}

template <typename surface_type>
auto redis_command_set<surface_type>::strlen_command(command_surface& self, std::string_view key) -> reply<std::int64_t> {
    return typed<std::int64_t>(self, detail::make_owned_redis_command({"STRLEN", key}), detail::decode_redis_integer);
}

template <typename surface_type>
auto redis_command_set<surface_type>::incr_command(command_surface& self, std::string_view key) -> reply<std::int64_t> {
    return typed<std::int64_t>(self, detail::make_owned_redis_command({"INCR", key}), detail::decode_redis_integer);
}

template <typename surface_type>
auto redis_command_set<surface_type>::incr_by_command(command_surface& self, std::string_view key, std::int64_t value) -> reply<std::int64_t> {
    return typed<std::int64_t>(self, detail::make_redis_integer_command("INCRBY", key, value), detail::decode_redis_integer);
}

template <typename surface_type>
auto redis_command_set<surface_type>::decr_command(command_surface& self, std::string_view key) -> reply<std::int64_t> {
    return typed<std::int64_t>(self, detail::make_owned_redis_command({"DECR", key}), detail::decode_redis_integer);
}

template <typename surface_type>
auto redis_command_set<surface_type>::decr_by_command(command_surface& self, std::string_view key, std::int64_t value) -> reply<std::int64_t> {
    return typed<std::int64_t>(self, detail::make_redis_integer_command("DECRBY", key, value), detail::decode_redis_integer);
}

template <typename surface_type>
auto redis_command_set<surface_type>::del_command(command_surface& self, std::string_view key) -> reply<std::int64_t> {
    return typed<std::int64_t>(self, detail::make_owned_redis_command({"DEL", key}), detail::decode_redis_integer);
}

template <typename surface_type>
auto redis_command_set<surface_type>::del_command(command_surface& self, std::span<const std::string_view> keys) -> reply<std::int64_t> {
    return typed<std::int64_t>(self, detail::redis_command_with_keys("DEL", keys), detail::decode_redis_integer);
}

template <typename surface_type>
auto redis_command_set<surface_type>::unlink_command(command_surface& self, std::string_view key) -> reply<std::int64_t> {
    return typed<std::int64_t>(self, detail::make_owned_redis_command({"UNLINK", key}), detail::decode_redis_integer);
}

template <typename surface_type>
auto redis_command_set<surface_type>::unlink_command(command_surface& self, std::span<const std::string_view> keys) -> reply<std::int64_t> {
    return typed<std::int64_t>(self, detail::redis_command_with_keys("UNLINK", keys), detail::decode_redis_integer);
}

template <typename surface_type>
auto redis_command_set<surface_type>::exists_command(command_surface& self, std::string_view key) -> reply<bool> {
    return typed<bool>(self, detail::make_owned_redis_command({"EXISTS", key}), detail::decode_redis_integer_bool);
}

template <typename surface_type>
auto redis_command_set<surface_type>::touch_command(command_surface& self, std::string_view key) -> reply<bool> {
    return typed<bool>(self, detail::make_owned_redis_command({"TOUCH", key}), detail::decode_redis_integer_bool);
}

template <typename surface_type>
auto redis_command_set<surface_type>::type_command(command_surface& self, std::string_view key) -> reply<std::string> {
    return typed<std::string>(self, detail::make_owned_redis_command({"TYPE", key}), detail::take_redis_string);
}

template <typename surface_type>
auto redis_command_set<surface_type>::rename_command(command_surface& self, std::string_view key, std::string_view new_key) -> reply<void> {
    return typed<void>(self, detail::make_owned_redis_command({"RENAME", key, new_key}), detail::decode_redis_ok);
}

template <typename surface_type>
auto redis_command_set<surface_type>::rename_nx_command(command_surface& self, std::string_view key, std::string_view new_key) -> reply<bool> {
    return typed<bool>(self, detail::make_owned_redis_command({"RENAMENX", key, new_key}), detail::decode_redis_integer_bool);
}

template <typename surface_type>
auto redis_command_set<surface_type>::expire_command(command_surface& self, std::string_view key, std::chrono::seconds ttl) -> reply<bool> {
    require_positive_redis_ttl(ttl, "redis expire TTL must be greater than zero");
    return typed<bool>(self, detail::make_redis_integer_command("EXPIRE", key, ttl.count()), detail::decode_redis_integer_bool);
}

template <typename surface_type>
auto redis_command_set<surface_type>::pexpire_command(command_surface& self, std::string_view key, std::chrono::milliseconds ttl) -> reply<bool> {
    require_positive_redis_ttl(ttl, "redis pexpire TTL must be greater than zero");
    return typed<bool>(self, detail::make_redis_integer_command("PEXPIRE", key, ttl.count()), detail::decode_redis_integer_bool);
}

template <typename surface_type>
auto redis_command_set<surface_type>::expire_at_command(command_surface& self, std::string_view key, std::chrono::system_clock::time_point expires_at) -> reply<bool> {
    const auto expires_ms = std::chrono::ceil<std::chrono::milliseconds>(expires_at.time_since_epoch()).count();
    return typed<bool>(self, detail::make_redis_integer_command("PEXPIREAT", key, expires_ms), detail::decode_redis_integer_bool);
}

template <typename surface_type>
auto redis_command_set<surface_type>::persist_command(command_surface& self, std::string_view key) -> reply<bool> {
    return typed<bool>(self, detail::make_owned_redis_command({"PERSIST", key}), detail::decode_redis_integer_bool);
}

template <typename surface_type>
auto redis_command_set<surface_type>::ttl_command(command_surface& self, std::string_view key) -> reply<redis_ttl> {
    return typed<redis_ttl>(self, detail::make_owned_redis_command({"TTL", key}), decode_redis_seconds_ttl);
}

template <typename surface_type>
auto redis_command_set<surface_type>::pttl_command(command_surface& self, std::string_view key) -> reply<redis_ttl> {
    return typed<redis_ttl>(self, detail::make_owned_redis_command({"PTTL", key}), decode_redis_milliseconds_ttl);
}

template <typename surface_type>
auto redis_command_set<surface_type>::hget_command(command_surface& self, std::string_view key, std::string_view field) -> reply<std::optional<std::string>> {
    return typed<std::optional<std::string>>(self, detail::make_owned_redis_command({"HGET", key, field}), detail::decode_redis_optional_string);
}

template <typename surface_type>
auto redis_command_set<surface_type>::hset_command(command_surface& self, std::string_view key, std::string_view field, std::string_view value) -> reply<std::int64_t> {
    return typed<std::int64_t>(self, detail::make_owned_redis_command({"HSET", key, field, value}), detail::decode_redis_integer);
}

template <typename surface_type>
auto redis_command_set<surface_type>::hset_command(command_surface& self, std::string_view key, std::span<const std::pair<std::string_view, std::string_view>> fields) -> reply<std::int64_t> {
    return typed<std::int64_t>(self, detail::redis_hset_fields_args(key, fields), detail::decode_redis_integer);
}

template <typename surface_type>
auto redis_command_set<surface_type>::hmget_command(command_surface& self, std::string_view key, std::span<const std::string_view> fields) -> reply<std::vector<std::optional<std::string>>> {
    return typed<std::vector<std::optional<std::string>>>(self, detail::redis_command_with_key_fields("HMGET", key, fields), detail::decode_redis_optional_string_array);
}

template <typename surface_type>
auto redis_command_set<surface_type>::hget_all_command(command_surface& self, std::string_view key) -> reply<std::vector<redis_key_value>> {
    return typed<std::vector<redis_key_value>>(self, detail::make_owned_redis_command({"HGETALL", key}), [](redis_value&& value) {
        return detail::decode_redis_key_value_array(std::move(value), "unexpected redis hgetall reply");
    });
}

template <typename surface_type>
auto redis_command_set<surface_type>::hdel_command(command_surface& self, std::string_view key, std::string_view field) -> reply<std::int64_t> {
    return typed<std::int64_t>(self, detail::make_owned_redis_command({"HDEL", key, field}), detail::decode_redis_integer);
}

template <typename surface_type>
auto redis_command_set<surface_type>::hexists_command(command_surface& self, std::string_view key, std::string_view field) -> reply<bool> {
    return typed<bool>(self, detail::make_owned_redis_command({"HEXISTS", key, field}), detail::decode_redis_integer_bool);
}

template <typename surface_type>
auto redis_command_set<surface_type>::hlen_command(command_surface& self, std::string_view key) -> reply<std::int64_t> {
    return typed<std::int64_t>(self, detail::make_owned_redis_command({"HLEN", key}), detail::decode_redis_integer);
}

template <typename surface_type>
auto redis_command_set<surface_type>::hkeys_command(command_surface& self, std::string_view key) -> reply<std::vector<std::string>> {
    return typed<std::vector<std::string>>(self, detail::make_owned_redis_command({"HKEYS", key}), detail::decode_redis_string_array);
}

template <typename surface_type>
auto redis_command_set<surface_type>::hvals_command(command_surface& self, std::string_view key) -> reply<std::vector<std::string>> {
    return typed<std::vector<std::string>>(self, detail::make_owned_redis_command({"HVALS", key}), detail::decode_redis_string_array);
}

template <typename surface_type>
auto redis_command_set<surface_type>::hincr_by_command(command_surface& self, std::string_view key, std::string_view field, std::int64_t value) -> reply<std::int64_t> {
    std::array<char, max_decimal_size> value_scratch{};
    return typed<std::int64_t>(self, detail::make_owned_redis_command({"HINCRBY", key, field, format_decimal(value_scratch, value)}), detail::decode_redis_integer);
}

template <typename surface_type>
auto redis_command_set<surface_type>::lpush_command(command_surface& self, std::string_view key, std::string_view value) -> reply<std::int64_t> {
    return typed<std::int64_t>(self, detail::make_owned_redis_command({"LPUSH", key, value}), detail::decode_redis_integer);
}

template <typename surface_type>
auto redis_command_set<surface_type>::rpush_command(command_surface& self, std::string_view key, std::string_view value) -> reply<std::int64_t> {
    return typed<std::int64_t>(self, detail::make_owned_redis_command({"RPUSH", key, value}), detail::decode_redis_integer);
}

template <typename surface_type>
auto redis_command_set<surface_type>::lpop_command(command_surface& self, std::string_view key) -> reply<std::optional<std::string>> {
    return typed<std::optional<std::string>>(self, detail::make_owned_redis_command({"LPOP", key}), detail::decode_redis_optional_string);
}

template <typename surface_type>
auto redis_command_set<surface_type>::rpop_command(command_surface& self, std::string_view key) -> reply<std::optional<std::string>> {
    return typed<std::optional<std::string>>(self, detail::make_owned_redis_command({"RPOP", key}), detail::decode_redis_optional_string);
}

template <typename surface_type>
auto redis_command_set<surface_type>::llen_command(command_surface& self, std::string_view key) -> reply<std::int64_t> {
    return typed<std::int64_t>(self, detail::make_owned_redis_command({"LLEN", key}), detail::decode_redis_integer);
}

template <typename surface_type>
auto redis_command_set<surface_type>::lrange_command(command_surface& self, std::string_view key, std::int64_t start, std::int64_t stop) -> reply<std::vector<std::string>> {
    return typed<std::vector<std::string>>(self, detail::make_redis_range_command("LRANGE", key, start, stop), detail::decode_redis_string_array);
}

template <typename surface_type>
auto redis_command_set<surface_type>::lindex_command(command_surface& self, std::string_view key, std::int64_t index) -> reply<std::optional<std::string>> {
    return typed<std::optional<std::string>>(self, detail::make_redis_integer_command("LINDEX", key, index), detail::decode_redis_optional_string);
}

template <typename surface_type>
auto redis_command_set<surface_type>::lset_command(command_surface& self, std::string_view key, std::int64_t index, std::string_view value) -> reply<void> {
    std::array<char, max_decimal_size> index_scratch{};
    return typed<void>(self, detail::make_owned_redis_command({"LSET", key, format_decimal(index_scratch, index), value}), detail::decode_redis_ok);
}

template <typename surface_type>
auto redis_command_set<surface_type>::ltrim_command(command_surface& self, std::string_view key, std::int64_t start, std::int64_t stop) -> reply<void> {
    return typed<void>(self, detail::make_redis_range_command("LTRIM", key, start, stop), detail::decode_redis_ok);
}

template <typename surface_type>
auto redis_command_set<surface_type>::lrem_command(command_surface& self, std::string_view key, std::int64_t count, std::string_view value) -> reply<std::int64_t> {
    std::array<char, max_decimal_size> count_scratch{};
    return typed<std::int64_t>(self, detail::make_owned_redis_command({"LREM", key, format_decimal(count_scratch, count), value}), detail::decode_redis_integer);
}

template <typename surface_type>
auto redis_command_set<surface_type>::sadd_command(command_surface& self, std::string_view key, std::string_view member) -> reply<std::int64_t> {
    return typed<std::int64_t>(self, detail::make_owned_redis_command({"SADD", key, member}), detail::decode_redis_integer);
}

template <typename surface_type>
auto redis_command_set<surface_type>::srem_command(command_surface& self, std::string_view key, std::string_view member) -> reply<std::int64_t> {
    return typed<std::int64_t>(self, detail::make_owned_redis_command({"SREM", key, member}), detail::decode_redis_integer);
}

template <typename surface_type>
auto redis_command_set<surface_type>::smembers_command(command_surface& self, std::string_view key) -> reply<std::vector<std::string>> {
    return typed<std::vector<std::string>>(self, detail::make_owned_redis_command({"SMEMBERS", key}), detail::decode_redis_string_array);
}

template <typename surface_type>
auto redis_command_set<surface_type>::scard_command(command_surface& self, std::string_view key) -> reply<std::int64_t> {
    return typed<std::int64_t>(self, detail::make_owned_redis_command({"SCARD", key}), detail::decode_redis_integer);
}

template <typename surface_type>
auto redis_command_set<surface_type>::sis_member_command(command_surface& self, std::string_view key, std::string_view member) -> reply<bool> {
    return typed<bool>(self, detail::make_owned_redis_command({"SISMEMBER", key, member}), detail::decode_redis_integer_bool);
}

template <typename surface_type>
auto redis_command_set<surface_type>::spop_command(command_surface& self, std::string_view key) -> reply<std::optional<std::string>> {
    return typed<std::optional<std::string>>(self, detail::make_owned_redis_command({"SPOP", key}), detail::decode_redis_optional_string);
}

template <typename surface_type>
auto redis_command_set<surface_type>::srand_member_command(command_surface& self, std::string_view key) -> reply<std::optional<std::string>> {
    return typed<std::optional<std::string>>(self, detail::make_owned_redis_command({"SRANDMEMBER", key}), detail::decode_redis_optional_string);
}

template <typename surface_type>
auto redis_command_set<surface_type>::sinter_command(command_surface& self, std::span<const std::string_view> keys) -> reply<std::vector<std::string>> {
    return typed<std::vector<std::string>>(self, detail::redis_command_with_keys("SINTER", keys), detail::decode_redis_string_array);
}

template <typename surface_type>
auto redis_command_set<surface_type>::sunion_command(command_surface& self, std::span<const std::string_view> keys) -> reply<std::vector<std::string>> {
    return typed<std::vector<std::string>>(self, detail::redis_command_with_keys("SUNION", keys), detail::decode_redis_string_array);
}

template <typename surface_type>
auto redis_command_set<surface_type>::sdiff_command(command_surface& self, std::span<const std::string_view> keys) -> reply<std::vector<std::string>> {
    return typed<std::vector<std::string>>(self, detail::redis_command_with_keys("SDIFF", keys), detail::decode_redis_string_array);
}

template <typename surface_type>
auto redis_command_set<surface_type>::zadd_command(command_surface& self, std::string_view key, double score, std::string_view member) -> reply<std::int64_t> {
    return typed<std::int64_t>(self, detail::make_redis_zadd_command(key, score, member), detail::decode_redis_integer);
}

template <typename surface_type>
auto redis_command_set<surface_type>::zrem_command(command_surface& self, std::string_view key, std::string_view member) -> reply<std::int64_t> {
    return typed<std::int64_t>(self, detail::make_owned_redis_command({"ZREM", key, member}), detail::decode_redis_integer);
}

template <typename surface_type>
auto redis_command_set<surface_type>::zrange_command(command_surface& self, std::string_view key, std::int64_t start, std::int64_t stop) -> reply<std::vector<std::string>> {
    return typed<std::vector<std::string>>(self, detail::make_redis_range_command("ZRANGE", key, start, stop), detail::decode_redis_string_array);
}

template <typename surface_type>
auto redis_command_set<surface_type>::zrange_with_scores_command(command_surface& self, std::string_view key, std::int64_t start, std::int64_t stop) -> reply<std::vector<redis_scored_value>> {
    return typed<std::vector<redis_scored_value>>(self, detail::make_redis_range_command("ZRANGE", key, start, stop, true), detail::decode_redis_scored_array);
}

template <typename surface_type>
auto redis_command_set<surface_type>::zscore_command(command_surface& self, std::string_view key, std::string_view member) -> reply<std::optional<double>> {
    return typed<std::optional<double>>(self, detail::make_owned_redis_command({"ZSCORE", key, member}), [](redis_value&& value) {
        return detail::decode_redis_optional_double(std::move(value), "invalid redis zscore reply");
    });
}

template <typename surface_type>
auto redis_command_set<surface_type>::zcard_command(command_surface& self, std::string_view key) -> reply<std::int64_t> {
    return typed<std::int64_t>(self, detail::make_owned_redis_command({"ZCARD", key}), detail::decode_redis_integer);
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
    return typed<std::int64_t>(self, detail::make_owned_redis_command(args), detail::decode_redis_integer);
}

template <typename surface_type>
auto redis_command_set<surface_type>::scan_command(command_surface& self, redis_scan_options options) -> reply<redis_scan_result> {
    return typed<redis_scan_result>(self, make_redis_scan_command("SCAN", std::nullopt, options), detail::decode_redis_scan_result);
}

template <typename surface_type>
auto redis_command_set<surface_type>::hscan_command(command_surface& self, std::string_view key, redis_scan_options options) -> reply<redis_hscan_result> {
    return typed<redis_hscan_result>(self, make_redis_scan_command("HSCAN", key, options), detail::decode_redis_hscan_result);
}

template <typename surface_type>
auto redis_command_set<surface_type>::sscan_command(command_surface& self, std::string_view key, redis_scan_options options) -> reply<redis_scan_result> {
    return typed<redis_scan_result>(self, make_redis_scan_command("SSCAN", key, options), detail::decode_redis_scan_result);
}

template <typename surface_type>
auto redis_command_set<surface_type>::zscan_command(command_surface& self, std::string_view key, redis_scan_options options) -> reply<redis_zscan_result> {
    return typed<redis_zscan_result>(self, make_redis_scan_command("ZSCAN", key, options), detail::decode_redis_zscan_result);
}

template <typename surface_type>
auto redis_command_set<surface_type>::eval_command(command_surface& self, std::string_view script, std::span<const std::string_view> keys, std::span<const std::string_view> args) -> reply<redis_value> {
    return typed<redis_value>(self, detail::redis_eval_args("EVAL", script, keys, args), take_redis_reply);
}

template <typename surface_type>
auto redis_command_set<surface_type>::eval_sha_command(command_surface& self, std::string_view sha1, std::span<const std::string_view> keys, std::span<const std::string_view> args) -> reply<redis_value> {
    return typed<redis_value>(self, detail::redis_eval_args("EVALSHA", sha1, keys, args), take_redis_reply);
}

template <typename surface_type>
auto redis_command_set<surface_type>::script_load_command(command_surface& self, std::string_view script) -> reply<std::string> {
    return typed<std::string>(self, detail::make_owned_redis_command({"SCRIPT", "LOAD", script}), detail::take_redis_string);
}

template <typename surface_type>
auto redis_command_set<surface_type>::script_exists_command(command_surface& self, std::span<const std::string_view> sha1s) -> reply<std::vector<bool>> {
    return typed<std::vector<bool>>(self, detail::redis_command_with_key_fields("SCRIPT", "EXISTS", sha1s), detail::decode_redis_bool_array);
}

template <typename surface_type>
auto redis_command_set<surface_type>::info_command(command_surface& self, std::string_view section) -> reply<std::string> {
    if (section.empty()) {
        return typed<std::string>(self, detail::make_owned_redis_command({"INFO"}), detail::take_redis_string);
    }
    return typed<std::string>(self, detail::make_owned_redis_command({"INFO", section}), detail::take_redis_string);
}

template <typename surface_type>
auto redis_command_set<surface_type>::publish_command(command_surface& self, std::string_view channel, std::string_view payload) -> reply<std::int64_t> {
    return typed<std::int64_t>(self, detail::make_owned_redis_command({"PUBLISH", channel, payload}), detail::decode_redis_integer);
}

template class redis_command_set<redis_executor>;
template class redis_command_set<redis_pipeline>;
template class redis_command_set<redis_transaction>;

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
    const auto* duration = options.expiration_ ? options.expiration_->duration() : nullptr;
    const bool keeps_existing = options.expiration_ && options.expiration_->keeps_existing();
    std::array<char, max_decimal_size> duration_scratch{};
    const std::string_view duration_text = duration != nullptr ? format_decimal(duration_scratch, static_cast<std::int64_t>(duration->count())) : std::string_view();
    return encode_redis_command([&](const auto& emit) {
        emit("SET");
        emit(key);
        emit(value);
        if (duration != nullptr) {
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

redis_owned_command redis_xread_args(std::span<const redis_stream_read_view> streams, const redis_xread_options& options) {
    if (streams.empty()) {
        throw std::invalid_argument("redis xread requires at least one stream");
    }
    for (const auto& stream : streams) {
        if (stream.id_.empty()) {
            throw std::invalid_argument("redis xread id must not be empty");
        }
    }
    std::array<char, max_decimal_size> count_scratch{};
    std::string_view count_text;
    if (options.count_.has_value()) {
        count_text = format_decimal(count_scratch, options.count_->value());
    }
    std::array<char, max_decimal_size> block_scratch{};
    std::string_view block_text;
    if (options.block_.has_value()) {
        const auto delay = redis_block_wire_delay(*options.block_).value_or(std::chrono::milliseconds::zero());
        block_text = format_decimal(block_scratch, static_cast<std::int64_t>(delay.count()));
    }
    return encode_redis_command([&](const auto& emit) {
        emit("XREAD");
        if (options.count_.has_value()) {
            emit("COUNT");
            emit(count_text);
        }
        if (options.block_.has_value()) {
            emit("BLOCK");
            emit(block_text);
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

redis_owned_command redis_xread_group_args(std::string_view group, std::string_view consumer, std::span<const redis_stream_read_view> streams, const redis_xread_group_options& options) {
    if (group.empty() || consumer.empty()) {
        throw std::invalid_argument("redis xreadgroup requires a group and consumer");
    }
    if (streams.empty()) {
        throw std::invalid_argument("redis xreadgroup requires at least one stream");
    }
    for (const auto& stream : streams) {
        if (stream.id_.empty()) {
            throw std::invalid_argument("redis xreadgroup id must not be empty");
        }
    }
    const auto use_no_ack = redis_xread_group_uses_no_ack(options.acknowledgement_);
    std::array<char, max_decimal_size> count_scratch{};
    std::string_view count_text;
    if (options.count_.has_value()) {
        count_text = format_decimal(count_scratch, options.count_->value());
    }
    std::array<char, max_decimal_size> block_scratch{};
    std::string_view block_text;
    if (options.block_.has_value()) {
        const auto delay = redis_block_wire_delay(*options.block_).value_or(std::chrono::milliseconds::zero());
        block_text = format_decimal(block_scratch, static_cast<std::int64_t>(delay.count()));
    }
    return encode_redis_command([&](const auto& emit) {
        emit("XREADGROUP");
        emit("GROUP");
        emit(group);
        emit(consumer);
        if (options.count_.has_value()) {
            emit("COUNT");
            emit(count_text);
        }
        if (options.block_.has_value()) {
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

}  // namespace ruvia::detail
