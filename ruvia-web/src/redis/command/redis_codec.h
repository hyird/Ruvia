#pragma once

#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <initializer_list>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <hiredis/read.h>

#include "ruvia/decimal_text.h"
#include "ruvia/redis_executor.h"
#include "ruvia/redis_subscription.h"
#include "ruvia/redis_value.h"

namespace ruvia::detail {

// Serializes a command into RESP multi-bulk form, appending directly to the
// reused connection write buffer. Both overloads avoid the extra heap
// allocation + copy that hiredis' redisFormatCommandArgv would impose; the
// std::string overload also lets owned-argument paths skip building an
// intermediate string_view vector.
[[nodiscard]] std::size_t resp_header_serialized_size(std::size_t arg_count);
[[nodiscard]] std::size_t resp_bulk_serialized_size(std::size_t arg_bytes);
// Non-throwing form of resp_bulk_serialized_size(): nullopt when the size does not fit std::size_t.
[[nodiscard]] std::optional<std::size_t> try_resp_bulk_serialized_size(std::size_t arg_bytes) noexcept;
void add_resp_serialized_size(std::size_t& current, std::size_t amount);
void append_resp_header(std::string& output, std::size_t arg_count);
void append_resp_bulk_prefix(std::string& output, std::size_t payload_size);
void append_resp_bulk(std::string& output, std::string_view arg);

struct redis_evalsha_layout final {
    std::size_t argument_count_;
    std::size_t tail_capacity_;
};

// The array count includes EVALSHA and the digest. The caller appends the
// key count, keys and arguments after the recorded fallback boundary.
[[nodiscard]] redis_encoded_script_call begin_redis_evalsha(std::string_view sha1, redis_evalsha_layout layout);
// Consumes the encoded EVALSHA call. Only the command and digest bulks change;
// reuse the wire allocation if it can hold the replacement.
[[nodiscard]] std::string encode_redis_eval_fallback(redis_encoded_script_call call, const redis_script& script);

void serialize_resp_command(std::string& output, std::span<const std::string_view> args);
void serialize_resp_command(std::string& output, std::span<const std::string> args);
void serialize_resp_command(std::string& output, std::string_view first, std::span<const std::string_view> rest);
void append_resp_command(std::string& output, std::span<const std::string_view> args);
void append_resp_command(std::string& output, std::span<const std::string> args);
void append_resp_command(std::string& output, std::string_view first, std::span<const std::string_view> rest);
void append_resp_command(std::string& output, std::span<const std::string_view> prefix, std::span<const std::string> rest);
// Throws std::invalid_argument when args is empty, or std::length_error when
// the complete RESP command size cannot be represented by std::size_t.
[[nodiscard]] std::size_t resp_command_serialized_size(std::span<const std::string_view> args);
[[nodiscard]] std::size_t resp_command_serialized_size(std::span<const std::string> args);
[[nodiscard]] std::size_t resp_command_serialized_size(std::string_view first, std::span<const std::string_view> rest);
[[nodiscard]] const char* hiredis_reader_error(const redisReader& reader_value) noexcept;

// The only RESP reply construction path: hiredis' reader calls these object
// functions while parsing. The root lives in the connection's builder;
// payload and nested storage are owned std::string / std::vector nodes. One
// builder serves one reader for its whole life and enforces the configured
// reply budget: total array elements (one per three reply bytes) and array
// nesting depth. A rejected or failed node makes the reader fail; the reader
// then frees the partial tree through the builder.
class redis_reply_builder final {
public:
    redis_reply_builder(std::optional<std::size_t> max_reply_bytes, std::size_t max_depth) noexcept;

    redis_reply_builder(const redis_reply_builder&) = delete;
    redis_reply_builder& operator=(const redis_reply_builder&) = delete;

    // Creates a reader that borrows this builder and its callback table for
    // its lifetime. Throws std::bad_alloc when hiredis cannot allocate it.
    [[nodiscard]] redisReader* create_reader();

    // Starts reading one reply into owned redis_value nodes: restores the
    // per-reply budget and disables direct streaming.
    void begin() noexcept;
    // Fix the decoding mode for this frame. A null sink drains an already
    // abandoned command; only a live direct sink can subsequently be detached.
    void begin_direct(redis_direct_sink* sink) noexcept;
    void detach_direct_sink() noexcept;

    // After the reader failed, reports a rejection raised by this builder:
    // a protocol error or the exception a node construction threw.
    // Returns when the failure was the reader's own protocol error.
    void throw_if_rejected();
    // Drain recoverable decoder errors; allocation failures reject the reader.
    [[nodiscard]] std::exception_ptr take_direct_failure() noexcept;
    void clear() noexcept;
    // redis_value normalizes all nil encodings, but only an aggregate null
    // (RESP2) or a protocol null (RESP3) can signal a WATCH conflict.
    [[nodiscard]] bool is_null_array(bool resp3) const noexcept {
        return root_nil_type_ == (resp3 ? REDIS_REPLY_NIL : REDIS_REPLY_ARRAY);
    }
    // Takes ownership of a complete reply returned by redisReaderGetReply.
    [[nodiscard]] static redis_value take(void* reply) noexcept;

private:
    enum class rejection_type : std::uint8_t { none,
        elements,
        depth,
        missing_digits,
        failed };

    template <typename factory_type>
    void* place(const redisReadTask* task_value, factory_type&& factory) noexcept;
    void* dispatch_direct(const redisReadTask* task_value, const redis_direct_token& token) noexcept;

    static void* create_string(const redisReadTask* task_value, char* data, std::size_t size) noexcept;
    static void* create_array(const redisReadTask* task_value, std::size_t elements) noexcept;
    static void* create_integer(const redisReadTask* task_value, long long value) noexcept;
    static void* create_double(const redisReadTask* task_value, double value, char* data, std::size_t size) noexcept;
    static void* create_nil(const redisReadTask* task_value) noexcept;
    static void* create_bool(const redisReadTask* task_value, int value) noexcept;
    static void free_object(void* reply) noexcept;

    redisReplyObjectFunctions functions_{
        .createString = &redis_reply_builder::create_string,
        .createArray = &redis_reply_builder::create_array,
        .createInteger = &redis_reply_builder::create_integer,
        .createDouble = &redis_reply_builder::create_double,
        .createNil = &redis_reply_builder::create_nil,
        .createBool = &redis_reply_builder::create_bool,
        .freeObject = &redis_reply_builder::free_object,
    };

    // hiredis holds the stable builder address as the root for both modes.
    // Direct replies leave root_ empty, including while draining a failure.
    std::optional<redis_value> root_;
    redisReader* reader_{nullptr};
    redis_direct_sink* direct_sink_{nullptr};
    bool direct_discarding_{false};
    int root_nil_type_{0};
    std::exception_ptr direct_failure_;
    std::optional<std::size_t> max_reply_bytes_;
    std::size_t maximum_elements_;
    std::size_t remaining_elements_;
    std::size_t max_depth_;
    rejection_type rejection_{rejection_type::none};
    std::exception_ptr failure_;
};

inline constexpr std::size_t redis_score_scratch_size = 64;

// Redis accepts "+inf"/"-inf" as sorted-set scores and range bounds, and
// replies them back, so the client round-trips infinities. NaN has no Redis
// spelling and is rejected.
[[nodiscard]] inline std::string_view format_redis_score(std::span<char, redis_score_scratch_size> scratch, double value) {
    if (std::isinf(value)) {
        return value > 0 ? "+inf" : "-inf";
    }
    if (!std::isfinite(value)) {
        throw std::invalid_argument("redis sorted set score must not be NaN");
    }
    const auto [ptr, ec] = std::to_chars(scratch.data(), scratch.data() + scratch.size(), value);
    if (ec != std::errc{}) {
        throw std::logic_error("redis sorted set score is invalid");
    }
    return {scratch.data(), static_cast<std::size_t>(ptr - scratch.data())};
}

using resp_header_buffer = std::array<char, max_decimal_size + 3>;

[[nodiscard]] inline std::string_view format_resp_header(resp_header_buffer& scratch, char marker, std::size_t count) noexcept {
    scratch.front() = marker;
    const auto digits = format_decimal(std::span<char, max_decimal_size>(scratch.data() + 1, max_decimal_size), static_cast<std::uint64_t>(count));
    const auto end = 1 + digits.size();
    scratch[end] = '\r';
    scratch[end + 1] = '\n';
    return {scratch.data(), end + 2};
}

[[nodiscard]] inline char* write_resp_header_to(char* out, char marker, std::size_t count) noexcept {
    resp_header_buffer scratch;
    const auto header = format_resp_header(scratch, marker, count);
    std::memcpy(out, header.data(), header.size());
    return out + header.size();
}

[[nodiscard]] inline char* write_resp_bulk_to(char* out, std::string_view arg) noexcept {
    out = write_resp_header_to(out, '$', arg.size());
    if (!arg.empty()) {
        std::memcpy(out, arg.data(), arg.size());
        out += arg.size();
    }
    *out++ = '\r';
    *out++ = '\n';
    return out;
}

// Encodes the arguments `enumerate_arguments(emit)` produces, in order, as one
// RESP command. The enumeration runs twice, once to size the request and once
// to append it, so the argument layout is written in exactly one place.
template <typename enumerate_type>
[[nodiscard]] redis_owned_command encode_redis_command(const enumerate_type& enumerate_arguments) {
    std::size_t arg_count = 0;
    std::size_t bulk_bytes = 0;
    enumerate_arguments([&](std::string_view arg) {
        ++arg_count;
        add_resp_serialized_size(bulk_bytes, resp_bulk_serialized_size(arg.size()));
    });
    std::size_t size = resp_header_serialized_size(arg_count);
    add_resp_serialized_size(size, bulk_bytes);
    redis_owned_command command;
    if (size <= redis_owned_command::inline_capacity) {
        char* cursor = write_resp_header_to(command.inline_.data(), '*', arg_count);
        enumerate_arguments([&](std::string_view arg) {
            cursor = write_resp_bulk_to(cursor, arg);
        });
        command.inline_size_ = static_cast<std::uint16_t>(size);
        return command;
    }
    command.wire_.reserve(size);
    append_resp_header(command.wire_, arg_count);
    enumerate_arguments([&](std::string_view arg) {
        append_resp_bulk(command.wire_, arg);
    });
    return command;
}

[[nodiscard]] redis_owned_command make_owned_redis_command(std::initializer_list<std::string_view> args);

[[nodiscard]] bool redis_set_returns_previous(redis_set_previous_value_policy policy);

[[nodiscard]] redis_owned_command redis_command_with_keys(std::string_view command, std::span<const std::string_view> keys);
[[nodiscard]] redis_owned_command redis_mset_args(std::span<const std::pair<std::string_view, std::string_view>> items);
[[nodiscard]] redis_owned_command redis_set_args(std::string_view key, std::string_view value, const redis_set_options& options);
[[nodiscard]] redis_owned_command redis_hset_fields_args(std::string_view key, std::span<const std::pair<std::string_view, std::string_view>> fields_value);
[[nodiscard]] redis_owned_command redis_command_with_key_fields(std::string_view command, std::string_view key, std::span<const std::string_view> fields_value);
[[nodiscard]] redis_owned_command redis_eval_args(std::string_view command, std::string_view script, std::span<const std::string_view> keys, std::span<const std::string_view> argv);
[[nodiscard]] redis_owned_command redis_blocking_pop_args(std::string_view command, std::span<const std::string_view> keys, redis_block_wait wait);
[[nodiscard]] redis_owned_command redis_xread_args(std::span<const redis_stream_read_view> streams, const redis_xread_options& options);
[[nodiscard]] redis_owned_command redis_xread_group_args(std::string_view group, std::string_view consumer, std::span<const redis_stream_read_view> streams, const redis_xread_group_options& options);

struct redis_types_access final {
    [[nodiscard]] static redis_set_result set_result(bool applied, std::optional<std::string> previous = std::nullopt) {
        return redis_set_result(applied, std::move(previous));
    }

    [[nodiscard]] static constexpr redis_scan_cursor scan_cursor(std::uint64_t value) noexcept {
        return redis_scan_cursor(value);
    }

    [[nodiscard]] static constexpr std::uint64_t cursor_value(redis_scan_cursor cursor_value) noexcept {
        return cursor_value.value_;
    }

    [[nodiscard]] static redis_key_value key_value(std::string&& key, std::string&& value) noexcept {
        return redis_key_value(std::move(key), std::move(value));
    }

    [[nodiscard]] static redis_scored_value scored_value(std::string&& value, double score) noexcept {
        return redis_scored_value(std::move(value), score);
    }

    template <typename entry_type>
    [[nodiscard]] static redis_scan_page<entry_type> scan_page() {
        return redis_scan_page<entry_type>{};
    }

    template <typename entry_type>
    [[nodiscard]] static std::optional<redis_scan_cursor>& next_cursor(redis_scan_page<entry_type>& page) noexcept {
        return page.next_cursor_;
    }

    template <typename entry_type>
    [[nodiscard]] static std::vector<entry_type>& entries(redis_scan_page<entry_type>& page) noexcept {
        return page.entries_;
    }

    [[nodiscard]] static redis_stream_entry stream_entry(std::string&& id) noexcept {
        return redis_stream_entry(std::move(id));
    }

    [[nodiscard]] static std::vector<redis_key_value>& fields(redis_stream_entry& entry_value) noexcept {
        return entry_value.fields_;
    }

    [[nodiscard]] static redis_stream_read_result stream_read_result(std::string&& stream) noexcept {
        return redis_stream_read_result(std::move(stream));
    }

    [[nodiscard]] static std::vector<redis_stream_entry>& entries(redis_stream_read_result& result_value) noexcept {
        return result_value.entries_;
    }

    [[nodiscard]] static constexpr redis_ttl ttl(redis_ttl_state state_value, std::optional<std::chrono::milliseconds> remaining = std::nullopt) noexcept {
        return redis_ttl(state_value, remaining);
    }

    [[nodiscard]] static redis_pubsub_event pubsub_confirmation(redis_pubsub_confirmation_kind kind, std::optional<std::string_view> name, std::int64_t subscription_count) noexcept {
        return redis_pubsub_event(redis_pubsub_confirmation(kind, name, subscription_count));
    }
    [[nodiscard]] static redis_pubsub_event pubsub_message(std::string_view channel, std::optional<std::string_view> pattern, std::string_view payload) noexcept {
        return redis_pubsub_event(redis_pubsub_message(channel, pattern, payload));
    }

    [[nodiscard]] static redis_value null_value() noexcept {
        return redis_value::null_value();
    }

    [[nodiscard]] static redis_value boolean_value(bool value) noexcept {
        return redis_value::boolean_value(value);
    }

    [[nodiscard]] static redis_value integer_value(std::int64_t value) noexcept {
        return redis_value::integer_value(value);
    }

    [[nodiscard]] static redis_value double_value(double value) noexcept {
        return redis_value::double_value_of(value);
    }

    [[nodiscard]] static redis_value big_number_value(std::string_view value) {
        return redis_value::big_number_value(value);
    }

    [[nodiscard]] static redis_value simple_string_value(std::string_view value) {
        return redis_value::simple_string_value(value);
    }

    [[nodiscard]] static redis_value string_value(std::string_view value) {
        return redis_value::bulk_string_value(value);
    }

    [[nodiscard]] static redis_value verbatim_string_value(std::array<char, 3> format, std::string_view value) {
        return redis_value::verbatim_string_value(format, value);
    }

    [[nodiscard]] static redis_value error_value(std::string_view value) {
        return redis_value::error_value(value);
    }

    [[nodiscard]] static redis_value array_value(std::size_t capacity) {
        return redis_value::array_value(capacity);
    }

    [[nodiscard]] static redis_value set_value(std::size_t capacity) {
        return redis_value::set_value(capacity);
    }

    [[nodiscard]] static redis_value pushed_value(std::size_t capacity) {
        return redis_value::pushed_value(capacity);
    }

    [[nodiscard]] static redis_value map_value(std::size_t capacity) {
        return redis_value::map_value(capacity);
    }

    [[nodiscard]] static std::vector<redis_value>& elements(redis_value& value) noexcept;
    [[nodiscard]] static std::vector<redis_map_entry>& map_entries(redis_value& value) noexcept;
    [[nodiscard]] static std::string& text(redis_value& value) noexcept;
};

// Moves the reply's string storage out after checking it is a string reply.
// Never returns a borrow into the discarded reply.
[[nodiscard]] std::string take_redis_string(redis_value&& value);
[[nodiscard]] std::int64_t redis_value_integer(const redis_value& value);
[[nodiscard]] bool redis_value_integer_bool(const redis_value& value);
[[nodiscard]] std::span<redis_value> redis_value_array(redis_value& value);
[[nodiscard]] redis_error redis_server_error(std::string_view payload);
void throw_if_redis_transaction_reply_error(const redis_value& value, std::size_t index);

// Reply decoders. Those taking only (redis_value&&) are mappers for
// map_redis_command; results own their storage.
template <redis_value::kind_type... allowed>
void require_redis_string_kind(const redis_value& value) {
    const auto kind = value.kind();
    if (kind == redis_value::kind_type::error_reply) {
        throw redis_server_error(value.error());
    }
    if (!((kind == allowed) || ...)) {
        throw redis_error(backend_error_code::protocol_error, "unexpected redis string reply kind");
    }
}

template <redis_value::kind_type... allowed>
[[nodiscard]] std::string decode_redis_string(redis_value&& value) {
    require_redis_string_kind<allowed...>(value);
    return std::move(value).take_string();
}
[[nodiscard]] std::optional<std::string> decode_redis_optional_string(redis_value&& value);
[[nodiscard]] std::int64_t decode_redis_integer(redis_value&& value);
[[nodiscard]] std::int64_t decode_redis_counter_text(redis_value&& value);
[[nodiscard]] bool decode_redis_integer_bool(redis_value&& value);
// Accept only the exact OK / PONG simple string.
void decode_redis_ok(redis_value&& value);
void decode_redis_pong(redis_value&& value);
[[nodiscard]] std::vector<bool> decode_redis_bool_array(redis_value&& value);
// Every element must be a string; a nil element is a protocol error.
[[nodiscard]] std::vector<std::string> decode_redis_string_array(redis_value&& value);
[[nodiscard]] std::vector<std::string> decode_redis_string_set(redis_value&& value);
[[nodiscard]] std::vector<std::optional<std::string>> decode_redis_optional_string_array(redis_value&& value);
[[nodiscard]] std::vector<redis_scored_value> decode_redis_scored_array(redis_value&& value);
[[nodiscard]] redis_scan_result decode_redis_scan_result(redis_value&& value);
[[nodiscard]] redis_hscan_result decode_redis_hscan_result(redis_value&& value);
[[nodiscard]] redis_zscan_result decode_redis_zscan_result(redis_value&& value);
[[nodiscard]] std::optional<redis_key_value> decode_redis_blocking_pop_reply(redis_value&& value);
[[nodiscard]] std::optional<std::vector<redis_stream_read_result>> decode_redis_stream_read_reply(redis_value&& value);

[[nodiscard]] double decode_redis_double(std::string_view value, std::string_view context_value);
[[nodiscard]] std::optional<double> decode_redis_optional_double(redis_value&& value, std::string_view context_value);
[[nodiscard]] std::vector<redis_key_value> decode_redis_key_value_array(redis_value&& value, std::string_view context_value);
[[nodiscard]] redis_set_result decode_redis_set_reply(redis_value&& value, const redis_set_options& options);
// TTL/PTTL: -2 is a missing key, -1 a key without expiry.
[[nodiscard]] redis_ttl decode_redis_ttl(redis_value&& value, bool seconds_precision);
// A pushed reply of a subscribed connection. Views borrow `value`.
[[nodiscard]] redis_pubsub_event decode_redis_pubsub_event(const redis_value& value);
// The reply to an argument-less PING on a subscription connection.
[[nodiscard]] bool is_redis_subscription_pong(const redis_value& value);

}  // namespace ruvia::detail
