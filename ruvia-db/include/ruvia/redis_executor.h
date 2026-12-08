#pragma once

#include <array>
#include <chrono>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/checked_integer.h"
#include "ruvia/client_transport_config.h"
#include "ruvia/entity_storage.h"
#include "ruvia/event_loop.h"
#include "ruvia/ip_address.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/model_value.h"
#include "ruvia/operation_options.h"
#include "ruvia/operation_scope.h"
#include "ruvia/redis_config.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_services.h"

namespace ruvia {

class application;
class router;
class test_app;
class redis_value;
class redis_key_value;
class redis_scored_value;

class redis_search_mapping;

// Immutable owned Lua source with its SHA1 computed once at construction.
// Copies share storage; a cold operation retains its own script ownership.
class redis_script final {
public:
    explicit redis_script(std::string_view body);
    template <std::same_as<std::string> string_type>
    explicit redis_script(string_type&& body) :
        storage_(own(std::move(body))) {}
    [[nodiscard]] std::string_view body() const& noexcept RUVIA_LIFETIMEBOUND;
    std::string_view body() const&& = delete;
    [[nodiscard]] std::string_view sha1() const& noexcept RUVIA_LIFETIMEBOUND;
    std::string_view sha1() const&& = delete;

private:
    struct storage_type;
    [[nodiscard]] static std::shared_ptr<const storage_type> own(std::string body);
    std::shared_ptr<const storage_type> storage_;
};

// Owns every command argument, including binary text, in standard strings.
class redis_compiled_command final {
public:
    redis_compiled_command(const redis_compiled_command&) = default;
    redis_compiled_command(redis_compiled_command&&) noexcept = default;
    redis_compiled_command& operator=(const redis_compiled_command&) = default;
    redis_compiled_command& operator=(redis_compiled_command&& other) noexcept {
        if (this != &other) {
            arguments_ = std::move(other.arguments_);
            other.arguments_.clear();
        }
        return *this;
    }

    [[nodiscard]] std::span<const std::string> arguments() const& noexcept RUVIA_LIFETIMEBOUND {
        return arguments_;
    }
    std::span<const std::string> arguments() const&& = delete;
    [[nodiscard]] std::vector<std::string> take_arguments() && noexcept {
        return std::move(arguments_);
    }

private:
    friend class redis_search_mapping;
    explicit redis_compiled_command(std::vector<std::string>&& arguments) noexcept :
        arguments_(std::move(arguments)) {}

    std::vector<std::string> arguments_;
};

class redis_block_wait final {
public:
    // Positive fractional milliseconds round up; values beyond the millisecond
    // range saturate. Non-positive waits must use an explicit policy instead.
    [[nodiscard]] static redis_block_wait for_duration(timeout_duration duration) {
        if (duration.value().count() <= 0) {
            throw std::invalid_argument("redis block duration must be greater than zero");
        }
        return redis_block_wait(duration);
    }

    [[nodiscard]] static redis_block_wait indefinitely() noexcept {
        return redis_block_wait(std::nullopt);
    }

    [[nodiscard]] bool infinite() const noexcept {
        return !duration_.has_value();
    }

    // Canonical, safely converted Redis wire duration; absence means infinite.
    [[nodiscard]] std::optional<std::chrono::milliseconds> duration() const noexcept {
        return duration_.has_value() ? std::optional(duration_->value()) : std::nullopt;
    }

private:
    explicit redis_block_wait(std::optional<timeout_duration> duration) noexcept :
        duration_(duration) {}

    std::optional<timeout_duration> duration_;
};

struct redis_stream_read_view final {
    borrowed_text stream_{};
    borrowed_text id_{};
};

enum class redis_xread_group_acknowledgement_policy : std::uint8_t {
    track_pending,
    no_ack,
};
namespace detail {
struct redis_positive_count_policy final {
    static constexpr std::uint64_t default_value = 1;
    static constexpr bool implicit_conversion = true;
    static constexpr const char* invalid_value_message = "Redis count must be in 1..9223372036854775807";

    template <std::integral integer_type>
    [[nodiscard]] static constexpr bool is_valid_value(integer_type value) noexcept {
        return std::cmp_greater(+value, 0) && std::in_range<std::int64_t>(+value);
    }
};
}  // namespace detail

// Strictly positive Redis batch count in signed 64-bit wire range. Checked
// before narrowing so negative or zero inputs cannot wrap into huge counts.
class redis_positive_count final : public checked_integer<redis_positive_count, std::uint64_t, detail::redis_positive_count_policy> {
public:
    using checked_integer::checked_integer;
};

static_assert(std::is_trivially_copyable_v<redis_positive_count>);
static_assert(sizeof(redis_positive_count) == sizeof(std::uint64_t));

struct redis_xread_options final {
    std::optional<redis_positive_count> count_{};
    std::optional<redis_block_wait> block_{};
};

struct redis_xread_group_options final {
    std::optional<redis_positive_count> count_{};
    std::optional<redis_block_wait> block_{};
    redis_xread_group_acknowledgement_policy acknowledgement_{redis_xread_group_acknowledgement_policy::track_pending};
};

enum class redis_set_condition : std::uint8_t {
    if_absent,
    if_present,
};

class redis_set_expiration final {
public:
    [[nodiscard]] static redis_set_expiration expires_after(std::chrono::milliseconds duration) {
        if (duration.count() <= 0) {
            throw std::invalid_argument("redis set expiration must be greater than zero");
        }
        return redis_set_expiration(duration);
    }

    [[nodiscard]] static redis_set_expiration keep_existing() noexcept {
        return redis_set_expiration(keep_existing_type{});
    }

    [[nodiscard]] const std::chrono::milliseconds* duration() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<std::chrono::milliseconds>(&value_);
    }
    [[nodiscard]] const std::chrono::milliseconds* duration() const&& = delete;

    [[nodiscard]] bool keeps_existing() const noexcept {
        return std::get_if<keep_existing_type>(&value_) != nullptr;
    }

private:
    struct keep_existing_type final {};
    using value_type = std::variant<std::chrono::milliseconds, keep_existing_type>;

    explicit redis_set_expiration(std::chrono::milliseconds duration) noexcept :
        value_(duration) {}

    explicit redis_set_expiration(keep_existing_type keep) noexcept :
        value_(keep) {}

    value_type value_;
};

enum class redis_set_previous_value_policy : std::uint8_t {
    discard,
    return_,
};

struct redis_set_options final {
    std::optional<redis_set_condition> condition_{};
    std::optional<redis_set_expiration> expiration_{};
    redis_set_previous_value_policy previous_value_{redis_set_previous_value_policy::discard};
};

namespace detail {
struct redis_types_access;
}

class redis_set_result final {
public:
    redis_set_result(const redis_set_result&) = default;
    redis_set_result(redis_set_result&&) noexcept = default;
    redis_set_result& operator=(const redis_set_result&) = default;
    redis_set_result& operator=(redis_set_result&&) noexcept = default;

    [[nodiscard]] constexpr bool applied() const noexcept {
        return applied_;
    }

    [[nodiscard]] const std::optional<std::string>& previous() const& noexcept RUVIA_LIFETIMEBOUND {
        return previous_;
    }
    const std::optional<std::string>& previous() const&& = delete;
    [[nodiscard]] std::optional<std::string> take_previous() && noexcept {
        return std::exchange(previous_, std::nullopt);
    }

private:
    friend struct detail::redis_types_access;

    redis_set_result(bool applied, std::optional<std::string> previous) noexcept :
        applied_(applied),
        previous_(std::move(previous)) {}
    bool applied_{false};
    std::optional<std::string> previous_;
};

class redis_scan_cursor final {
public:
    friend constexpr bool operator==(redis_scan_cursor, redis_scan_cursor) noexcept = default;

private:
    friend struct detail::redis_types_access;

    explicit constexpr redis_scan_cursor(std::uint64_t value) noexcept :
        value_(value) {}

    std::uint64_t value_{0};
};

enum class redis_ttl_state : std::uint8_t {
    missing,
    persistent,
    expiring,
};

class redis_ttl final {
public:
    [[nodiscard]] constexpr redis_ttl_state state() const noexcept {
        return state_;
    }

    [[nodiscard]] constexpr std::optional<std::chrono::milliseconds> remaining() const noexcept {
        return remaining_;
    }

private:
    friend struct detail::redis_types_access;

    constexpr redis_ttl(redis_ttl_state state_value, std::optional<std::chrono::milliseconds> remaining) noexcept :
        state_(state_value),
        remaining_(remaining) {}

    redis_ttl_state state_;
    std::optional<std::chrono::milliseconds> remaining_;
};

struct redis_scan_options final {
    // A scan options value may be retained before the command copies its
    // arguments. Keep MATCH zero-copy while rejecting owning-string rvalues
    // that would leave a saved options value with an already-dangling view.
    std::optional<redis_scan_cursor> cursor_{};
    // nullopt omits MATCH; an engaged empty pattern matches only empty names.
    // Assign nullopt (not "") to disable filtering.
    std::optional<::ruvia::borrowed_text> match_{};
    std::optional<redis_positive_count> count_{};
};

class redis_key_value final {
public:
    redis_key_value(const redis_key_value&) = default;
    redis_key_value& operator=(const redis_key_value&) = default;
    redis_key_value(redis_key_value&&) noexcept = default;
    redis_key_value& operator=(redis_key_value&&) noexcept = default;

    [[nodiscard]] std::string_view key() const& noexcept RUVIA_LIFETIMEBOUND {
        return key_;
    }
    [[nodiscard]] std::string_view key() const&& = delete;
    [[nodiscard]] std::string take_key() && noexcept {
        return std::exchange(key_, {});
    }

    [[nodiscard]] std::string_view value() const& noexcept RUVIA_LIFETIMEBOUND {
        return value_;
    }
    [[nodiscard]] std::string_view value() const&& = delete;
    [[nodiscard]] std::string take_value() && noexcept {
        return std::exchange(value_, {});
    }

private:
    friend struct detail::redis_types_access;

    redis_key_value(std::string&& key, std::string&& value) noexcept :
        key_(std::move(key)),
        value_(std::move(value)) {}

    std::string key_;
    std::string value_;
};

class redis_scored_value final {
public:
    redis_scored_value(const redis_scored_value&) = default;
    redis_scored_value& operator=(const redis_scored_value&) = default;
    redis_scored_value(redis_scored_value&&) noexcept = default;
    redis_scored_value& operator=(redis_scored_value&&) noexcept = default;

    [[nodiscard]] std::string_view value() const& noexcept RUVIA_LIFETIMEBOUND {
        return value_;
    }
    [[nodiscard]] std::string_view value() const&& = delete;
    [[nodiscard]] std::string take_value() && noexcept {
        return std::exchange(value_, {});
    }

    [[nodiscard]] double score() const noexcept {
        return score_;
    }

private:
    friend struct detail::redis_types_access;

    redis_scored_value(std::string&& value, double score) noexcept :
        value_(std::move(value)),
        score_(score) {}

    std::string value_;
    double score_{0};
};

// One page of a SCAN-family reply: this page's entries and the cursor that
// continues the iteration, absent once the server reports it complete.
template <typename entry_type>
class redis_scan_page final {
public:
    redis_scan_page(const redis_scan_page&) = delete;
    redis_scan_page& operator=(const redis_scan_page&) = delete;
    redis_scan_page(redis_scan_page&&) noexcept = default;
    redis_scan_page& operator=(redis_scan_page&& other) noexcept = default;

    [[nodiscard]] bool done() const noexcept {
        return !next_cursor_.has_value();
    }

    [[nodiscard]] std::optional<redis_scan_cursor> next_cursor() const noexcept {
        return next_cursor_;
    }

    [[nodiscard]] std::span<const entry_type> entries() const& noexcept RUVIA_LIFETIMEBOUND {
        return entries_;
    }
    [[nodiscard]] std::span<const entry_type> entries() const&& = delete;
    [[nodiscard]] std::vector<entry_type> take_entries() && noexcept {
        return std::exchange(entries_, {});
    }

private:
    friend struct detail::redis_types_access;

    redis_scan_page() noexcept = default;

    std::optional<redis_scan_cursor> next_cursor_;
    std::vector<entry_type> entries_;
};

// SCAN / SSCAN yield keys or members, HSCAN field-value pairs, ZSCAN scored members.
using redis_scan_result = redis_scan_page<std::string>;
using redis_hscan_result = redis_scan_page<redis_key_value>;
using redis_zscan_result = redis_scan_page<redis_scored_value>;

class redis_stream_entry final {
public:
    redis_stream_entry(const redis_stream_entry&) = default;
    redis_stream_entry& operator=(const redis_stream_entry&) = default;
    redis_stream_entry(redis_stream_entry&&) noexcept = default;
    redis_stream_entry& operator=(redis_stream_entry&&) noexcept = default;

    [[nodiscard]] std::string_view id() const& noexcept RUVIA_LIFETIMEBOUND {
        return id_;
    }
    [[nodiscard]] std::string_view id() const&& = delete;
    [[nodiscard]] std::string take_id() && noexcept {
        return std::exchange(id_, {});
    }

    // XREADGROUP retains the ID of a deleted pending message with no fields.
    [[nodiscard]] std::span<const redis_key_value> fields() const& noexcept RUVIA_LIFETIMEBOUND {
        return fields_;
    }
    [[nodiscard]] std::span<const redis_key_value> fields() const&& = delete;
    [[nodiscard]] std::vector<redis_key_value> take_fields() && noexcept {
        return std::exchange(fields_, {});
    }

private:
    friend struct detail::redis_types_access;

    explicit redis_stream_entry(std::string&& id) noexcept :
        id_(std::move(id)) {}

    std::string id_;
    std::vector<redis_key_value> fields_;
};

class redis_stream_read_result final {
public:
    redis_stream_read_result(const redis_stream_read_result&) = default;
    redis_stream_read_result& operator=(const redis_stream_read_result&) = default;
    redis_stream_read_result(redis_stream_read_result&&) noexcept = default;
    redis_stream_read_result& operator=(redis_stream_read_result&&) noexcept = default;

    [[nodiscard]] std::string_view stream() const& noexcept RUVIA_LIFETIMEBOUND {
        return stream_;
    }
    [[nodiscard]] std::string_view stream() const&& = delete;
    [[nodiscard]] std::string take_stream() && noexcept {
        return std::exchange(stream_, {});
    }

    [[nodiscard]] std::span<const redis_stream_entry> entries() const& noexcept RUVIA_LIFETIMEBOUND {
        return entries_;
    }
    [[nodiscard]] std::span<const redis_stream_entry> entries() const&& = delete;
    [[nodiscard]] std::vector<redis_stream_entry> take_entries() && noexcept {
        return std::exchange(entries_, {});
    }

private:
    friend struct detail::redis_types_access;

    explicit redis_stream_read_result(std::string&& stream) noexcept :
        stream_(std::move(stream)) {}

    std::string stream_;
    std::vector<redis_stream_entry> entries_;
};

namespace detail {

class redis_pool;

}  // namespace detail

class redis_error final : public std::system_error {
public:
    redis_error(backend_error_code code, std::string_view message);
};

class redis_value final {
public:
    enum class kind_type : std::uint8_t { null,
        string,
        integer,
        array,
        error };

    redis_value(const redis_value& other) = default;
    redis_value& operator=(const redis_value& other);
    redis_value(redis_value&&) noexcept = default;
    redis_value& operator=(redis_value&& other) noexcept;

    [[nodiscard]] kind_type kind() const noexcept;
    [[nodiscard]] bool is_null() const noexcept {
        return kind() == kind_type::null;
    }
    [[nodiscard]] bool is_string() const noexcept {
        return kind() == kind_type::string;
    }
    [[nodiscard]] bool is_integer() const noexcept {
        return kind() == kind_type::integer;
    }
    [[nodiscard]] bool is_array() const noexcept {
        return kind() == kind_type::array;
    }
    [[nodiscard]] bool is_error() const noexcept {
        return kind() == kind_type::error;
    }
    [[nodiscard]] std::string_view string() const& RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::string_view string() const&& = delete;
    [[nodiscard]] std::string take_string() &&;
    [[nodiscard]] std::string_view error() const& RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::string_view error() const&& = delete;
    [[nodiscard]] std::string take_error() &&;
    [[nodiscard]] std::int64_t integer() const;
    [[nodiscard]] std::span<const redis_value> array() const& RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::span<const redis_value> array() const&& = delete;
    [[nodiscard]] std::vector<redis_value> take_array() &&;

    template <detail::text_scalar t_type>
        requires(!std::same_as<t_type, std::string_view>)
    [[nodiscard]] std::optional<t_type> as() const& {
        if (is_null()) {
            return std::nullopt;
        }
        if (is_integer()) {
            if constexpr (std::is_same_v<t_type, bool>) {
                if (integer_ == 0) {
                    return false;
                }
                if (integer_ == 1) {
                    return true;
                }
                throw conversion_error(conversion_error::code_type::invalid_format, "redis integer is not a boolean");
            } else if constexpr (detail::is_model_integer<t_type>) {
                if (!std::in_range<t_type>(integer_)) {
                    throw conversion_error(conversion_error::code_type::out_of_range, "redis integer is out of range");
                }
                return static_cast<t_type>(integer_);
            } else if constexpr (std::is_floating_point_v<t_type>) {
                return static_cast<t_type>(integer_);
            }
        }
        return detail::convert_text<t_type>(string());
    }
    template <std::same_as<std::string_view> t_type>
    [[nodiscard]] std::optional<t_type> as() const& RUVIA_LIFETIMEBOUND {
        if (is_null()) {
            return std::nullopt;
        }
        return detail::convert_text<std::string_view>(string());
    }
    template <detail::text_scalar t_type>
    [[nodiscard]] std::optional<t_type> as() const&& = delete;

private:
    friend class detail::redis_pool;
    friend struct detail::redis_types_access;

    redis_value() noexcept;
    [[nodiscard]] static redis_value null_value() noexcept;
    [[nodiscard]] static redis_value string_value(std::string_view value);
    [[nodiscard]] static redis_value error_value(std::string_view value);
    [[nodiscard]] static redis_value integer_value(std::int64_t value) noexcept;
    [[nodiscard]] static redis_value array_value(std::size_t capacity);

    kind_type kind_{kind_type::null};
    std::string string_;
    std::int64_t integer_{0};
    std::vector<redis_value> array_;
};

class redis_executor;
class request_io_metrics;

namespace detail {
class redis_client_runtime;
class redis_client_state;
class redis_subscription_connection;
class redis_subscription_set;
[[nodiscard]] redis_executor redis_from_services(ruvia::worker_services services);
[[nodiscard]] redis_executor redis_from_services(ruvia::worker_services services, std::string_view alias);

// One textual argument the variadic Redis entry points accept. A span of
// string_view is not itself convertible to string_view, so a caller that already
// holds a contiguous sequence still selects the span overload.
//
// Variadic entry points synchronously clone every view into operation- or
// batch-owned storage, so owning-string temporaries remain alive long enough.
// Span command entry points likewise own every argument before returning.
template <typename arg_type>
concept redis_argument = std::convertible_to<arg_type&&, std::string_view>;

template <typename... args_type>
concept redis_argument_pack = sizeof...(args_type) > 0 && (redis_argument<args_type> && ...);

// Commands that take alternating name/value arguments (MSET, HSET). An odd
// count would leave a trailing name with no value, which Redis rejects at the
// wire level; requiring an even count turns that into a compile error.
template <typename... args_type>
concept redis_pair_argument_pack = redis_argument_pack<args_type...> && sizeof...(args_type) % 2 == 0;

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

struct redis_owned_command final {
    static constexpr std::size_t inline_capacity = 256;

    redis_owned_command() noexcept = default;
    explicit redis_owned_command(std::string&& wire) noexcept :
        wire_(std::move(wire)) {}
    redis_owned_command(const redis_owned_command& other) :
        wire_(other.wire_),
        inline_size_(other.inline_size_) {
        if (inline_size_ != 0) {
            std::memcpy(inline_.data(), other.inline_.data(), inline_size_);
        }
    }
    redis_owned_command& operator=(const redis_owned_command& other) {
        if (this != &other) {
            wire_ = other.wire_;
            inline_size_ = other.inline_size_;
            if (inline_size_ != 0) {
                std::memcpy(inline_.data(), other.inline_.data(), inline_size_);
            }
        }
        return *this;
    }
    redis_owned_command(redis_owned_command&& other) noexcept :
        wire_(std::move(other.wire_)),
        inline_size_(std::exchange(other.inline_size_, 0)) {
        if (inline_size_ != 0) {
            std::memcpy(inline_.data(), other.inline_.data(), inline_size_);
        }
    }
    redis_owned_command& operator=(redis_owned_command&& other) noexcept {
        if (this != &other) {
            wire_ = std::move(other.wire_);
            inline_size_ = std::exchange(other.inline_size_, 0);
            if (inline_size_ != 0) {
                std::memcpy(inline_.data(), other.inline_.data(), inline_size_);
            }
        }
        return *this;
    }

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
[[nodiscard]] redis_owned_command make_owned_redis_command(std::string_view first, std::span<const std::string_view> rest = {});
[[nodiscard]] redis_encoded_script_call make_redis_encoded_script_call(std::string_view sha1, std::span<const std::string_view> keys, std::span<const std::string_view> args);

// Shared typed command layouts for direct execution, pipelines and transactions.
[[nodiscard]] redis_owned_command make_redis_integer_command(std::string_view command, std::string_view key, std::int64_t value);
[[nodiscard]] redis_owned_command make_redis_range_command(std::string_view command, std::string_view key, std::int64_t start, std::int64_t stop, bool with_scores = false);
[[nodiscard]] redis_owned_command make_redis_zadd_command(std::string_view key, double score, std::string_view member);
struct redis_command_payload final {
    std::reference_wrapper<redis_pool> pool_;
    operation_options options_;
    // The caller request's cancellation, linked with options_ at execution.
    stop_token request_stop_;
    std::vector<redis_owned_command> commands_;
};

}  // namespace detail

enum class redis_batch_mode : std::uint8_t {
    pipeline,
    transaction,
};

template <redis_batch_mode mode>
class redis_batch;

namespace detail {

// What one typed command returns on a command surface: the executor's awaited,
// decoded reply, or the batch itself after queueing the command.
template <typename surface_type>
struct redis_command_reply;

template <>
struct redis_command_reply<redis_executor> final {
    template <typename result_type>
    using type = task<result_type>;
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

#define RUVIA_REDIS_COMMAND(result, name, parameters, bare_parameters, arguments)                     \
public:                                                                                               \
    reply<result> name parameters& {                                                                  \
        return name##_command(static_cast<surface_type&>(*this) RUVIA_REDIS_FORWARD arguments);       \
    }                                                                                                 \
    decltype(auto) name parameters&& {                                                                \
        if constexpr (std::same_as<surface_type, redis_executor>) {                                   \
            return name##_command(static_cast<surface_type&>(*this) RUVIA_REDIS_FORWARD arguments);   \
        } else {                                                                                      \
            name##_command(static_cast<surface_type&>(*this) RUVIA_REDIS_FORWARD arguments);          \
            return static_cast<surface_type&&>(*this);                                                \
        }                                                                                             \
    }                                                                                                 \
    reply<result> name parameters const&                                                              \
        requires std::same_as<surface_type, redis_executor>                                           \
    {                                                                                                 \
        return name##_command(static_cast<const surface_type&>(*this) RUVIA_REDIS_FORWARD arguments); \
    }                                                                                                 \
                                                                                                      \
private:                                                                                              \
    static reply<result> name##_command(command_surface& self RUVIA_REDIS_FORWARD bare_parameters);
#define RUVIA_REDIS_FORWARD(...) __VA_OPT__(, ) __VA_ARGS__
    RUVIA_REDIS_COMMAND(void, ping, (), (), ())
    RUVIA_REDIS_COMMAND(std::string, ping, (std::string_view message), (std::string_view message), (message))
    RUVIA_REDIS_COMMAND(std::string, info, (std::string_view section = {}), (std::string_view section), (section))
    RUVIA_REDIS_COMMAND(std::optional<std::string>, get, (std::string_view key), (std::string_view key), (key))
    RUVIA_REDIS_COMMAND(std::vector<std::optional<std::string>>, mget, (std::span<const std::string_view> keys), (std::span<const std::string_view> keys), (keys))
    RUVIA_REDIS_COMMAND(redis_set_result, set, (std::string_view key, std::string_view value, redis_set_options options = {}), (std::string_view key, std::string_view value, redis_set_options options), (key, value, options))
    RUVIA_REDIS_COMMAND(void, mset, (std::span<const std::pair<std::string_view, std::string_view>> items), (std::span<const std::pair<std::string_view, std::string_view>> items), (items))
    RUVIA_REDIS_COMMAND(std::optional<std::string>, get_del, (std::string_view key), (std::string_view key), (key))
    RUVIA_REDIS_COMMAND(std::int64_t, append, (std::string_view key, std::string_view value), (std::string_view key, std::string_view value), (key, value))
    RUVIA_REDIS_COMMAND(std::int64_t, strlen, (std::string_view key), (std::string_view key), (key))
    RUVIA_REDIS_COMMAND(std::int64_t, incr, (std::string_view key), (std::string_view key), (key))
    RUVIA_REDIS_COMMAND(std::int64_t, incr_by, (std::string_view key, std::int64_t value), (std::string_view key, std::int64_t value), (key, value))
    RUVIA_REDIS_COMMAND(std::int64_t, decr, (std::string_view key), (std::string_view key), (key))
    RUVIA_REDIS_COMMAND(std::int64_t, decr_by, (std::string_view key, std::int64_t value), (std::string_view key, std::int64_t value), (key, value))
    RUVIA_REDIS_COMMAND(std::int64_t, del, (std::string_view key), (std::string_view key), (key))
    RUVIA_REDIS_COMMAND(std::int64_t, del, (std::span<const std::string_view> keys), (std::span<const std::string_view> keys), (keys))
    RUVIA_REDIS_COMMAND(std::int64_t, unlink, (std::string_view key), (std::string_view key), (key))
    RUVIA_REDIS_COMMAND(std::int64_t, unlink, (std::span<const std::string_view> keys), (std::span<const std::string_view> keys), (keys))
    RUVIA_REDIS_COMMAND(bool, exists, (std::string_view key), (std::string_view key), (key))
    RUVIA_REDIS_COMMAND(bool, touch, (std::string_view key), (std::string_view key), (key))
    RUVIA_REDIS_COMMAND(std::string, type, (std::string_view key), (std::string_view key), (key))
    RUVIA_REDIS_COMMAND(void, rename, (std::string_view key, std::string_view new_key), (std::string_view key, std::string_view new_key), (key, new_key))
    RUVIA_REDIS_COMMAND(bool, rename_nx, (std::string_view key, std::string_view new_key), (std::string_view key, std::string_view new_key), (key, new_key))
    RUVIA_REDIS_COMMAND(bool, expire, (std::string_view key, std::chrono::seconds ttl), (std::string_view key, std::chrono::seconds ttl), (key, ttl))
    RUVIA_REDIS_COMMAND(bool, pexpire, (std::string_view key, std::chrono::milliseconds ttl), (std::string_view key, std::chrono::milliseconds ttl), (key, ttl))
    RUVIA_REDIS_COMMAND(bool, expire_at, (std::string_view key, std::chrono::system_clock::time_point expires_at), (std::string_view key, std::chrono::system_clock::time_point expires_at), (key, expires_at))
    RUVIA_REDIS_COMMAND(bool, persist, (std::string_view key), (std::string_view key), (key))
    RUVIA_REDIS_COMMAND(redis_ttl, ttl, (std::string_view key), (std::string_view key), (key))
    RUVIA_REDIS_COMMAND(redis_ttl, pttl, (std::string_view key), (std::string_view key), (key))
    RUVIA_REDIS_COMMAND(std::optional<std::string>, hget, (std::string_view key, std::string_view field), (std::string_view key, std::string_view field), (key, field))
    RUVIA_REDIS_COMMAND(std::int64_t, hset, (std::string_view key, std::string_view field, std::string_view value), (std::string_view key, std::string_view field, std::string_view value), (key, field, value))
    RUVIA_REDIS_COMMAND(std::int64_t, hset, (std::string_view key, std::span<const std::pair<std::string_view, std::string_view>> fields), (std::string_view key, std::span<const std::pair<std::string_view, std::string_view>> fields), (key, fields))
    RUVIA_REDIS_COMMAND(std::vector<std::optional<std::string>>, hmget, (std::string_view key, std::span<const std::string_view> fields), (std::string_view key, std::span<const std::string_view> fields), (key, fields))
    RUVIA_REDIS_COMMAND(std::vector<redis_key_value>, hget_all, (std::string_view key), (std::string_view key), (key))
    RUVIA_REDIS_COMMAND(std::int64_t, hdel, (std::string_view key, std::string_view field), (std::string_view key, std::string_view field), (key, field))
    RUVIA_REDIS_COMMAND(bool, hexists, (std::string_view key, std::string_view field), (std::string_view key, std::string_view field), (key, field))
    RUVIA_REDIS_COMMAND(std::int64_t, hlen, (std::string_view key), (std::string_view key), (key))
    RUVIA_REDIS_COMMAND(std::vector<std::string>, hkeys, (std::string_view key), (std::string_view key), (key))
    RUVIA_REDIS_COMMAND(std::vector<std::string>, hvals, (std::string_view key), (std::string_view key), (key))
    RUVIA_REDIS_COMMAND(std::int64_t, hincr_by, (std::string_view key, std::string_view field, std::int64_t value), (std::string_view key, std::string_view field, std::int64_t value), (key, field, value))
    RUVIA_REDIS_COMMAND(std::int64_t, lpush, (std::string_view key, std::string_view value), (std::string_view key, std::string_view value), (key, value))
    RUVIA_REDIS_COMMAND(std::int64_t, rpush, (std::string_view key, std::string_view value), (std::string_view key, std::string_view value), (key, value))
    RUVIA_REDIS_COMMAND(std::optional<std::string>, lpop, (std::string_view key), (std::string_view key), (key))
    RUVIA_REDIS_COMMAND(std::optional<std::string>, rpop, (std::string_view key), (std::string_view key), (key))
    RUVIA_REDIS_COMMAND(std::int64_t, llen, (std::string_view key), (std::string_view key), (key))
    RUVIA_REDIS_COMMAND(std::vector<std::string>, lrange, (std::string_view key, std::int64_t start, std::int64_t stop), (std::string_view key, std::int64_t start, std::int64_t stop), (key, start, stop))
    RUVIA_REDIS_COMMAND(std::optional<std::string>, lindex, (std::string_view key, std::int64_t index), (std::string_view key, std::int64_t index), (key, index))
    RUVIA_REDIS_COMMAND(void, lset, (std::string_view key, std::int64_t index, std::string_view value), (std::string_view key, std::int64_t index, std::string_view value), (key, index, value))
    RUVIA_REDIS_COMMAND(void, ltrim, (std::string_view key, std::int64_t start, std::int64_t stop), (std::string_view key, std::int64_t start, std::int64_t stop), (key, start, stop))
    RUVIA_REDIS_COMMAND(std::int64_t, lrem, (std::string_view key, std::int64_t count, std::string_view value), (std::string_view key, std::int64_t count, std::string_view value), (key, count, value))
    RUVIA_REDIS_COMMAND(std::int64_t, sadd, (std::string_view key, std::string_view member), (std::string_view key, std::string_view member), (key, member))
    RUVIA_REDIS_COMMAND(std::int64_t, srem, (std::string_view key, std::string_view member), (std::string_view key, std::string_view member), (key, member))
    RUVIA_REDIS_COMMAND(std::vector<std::string>, smembers, (std::string_view key), (std::string_view key), (key))
    RUVIA_REDIS_COMMAND(std::int64_t, scard, (std::string_view key), (std::string_view key), (key))
    RUVIA_REDIS_COMMAND(bool, sis_member, (std::string_view key, std::string_view member), (std::string_view key, std::string_view member), (key, member))
    RUVIA_REDIS_COMMAND(std::optional<std::string>, spop, (std::string_view key), (std::string_view key), (key))
    RUVIA_REDIS_COMMAND(std::optional<std::string>, srand_member, (std::string_view key), (std::string_view key), (key))
    RUVIA_REDIS_COMMAND(std::vector<std::string>, sinter, (std::span<const std::string_view> keys), (std::span<const std::string_view> keys), (keys))
    RUVIA_REDIS_COMMAND(std::vector<std::string>, sunion, (std::span<const std::string_view> keys), (std::span<const std::string_view> keys), (keys))
    RUVIA_REDIS_COMMAND(std::vector<std::string>, sdiff, (std::span<const std::string_view> keys), (std::span<const std::string_view> keys), (keys))
    RUVIA_REDIS_COMMAND(std::int64_t, zadd, (std::string_view key, double score, std::string_view member), (std::string_view key, double score, std::string_view member), (key, score, member))
    RUVIA_REDIS_COMMAND(std::int64_t, zrem, (std::string_view key, std::string_view member), (std::string_view key, std::string_view member), (key, member))
    RUVIA_REDIS_COMMAND(std::vector<std::string>, zrange, (std::string_view key, std::int64_t start, std::int64_t stop), (std::string_view key, std::int64_t start, std::int64_t stop), (key, start, stop))
    RUVIA_REDIS_COMMAND(std::vector<redis_scored_value>, zrange_with_scores, (std::string_view key, std::int64_t start, std::int64_t stop), (std::string_view key, std::int64_t start, std::int64_t stop), (key, start, stop))
    RUVIA_REDIS_COMMAND(std::optional<double>, zscore, (std::string_view key, std::string_view member), (std::string_view key, std::string_view member), (key, member))
    RUVIA_REDIS_COMMAND(std::int64_t, zcard, (std::string_view key), (std::string_view key), (key))
    RUVIA_REDIS_COMMAND(std::int64_t, zcount, (std::string_view key, double min, double max), (std::string_view key, double min, double max), (key, min, max))
    RUVIA_REDIS_COMMAND(redis_scan_result, scan, (redis_scan_options options = {}), (redis_scan_options options), (options))
    RUVIA_REDIS_COMMAND(redis_hscan_result, hscan, (std::string_view key, redis_scan_options options = {}), (std::string_view key, redis_scan_options options), (key, options))
    RUVIA_REDIS_COMMAND(redis_scan_result, sscan, (std::string_view key, redis_scan_options options = {}), (std::string_view key, redis_scan_options options), (key, options))
    RUVIA_REDIS_COMMAND(redis_zscan_result, zscan, (std::string_view key, redis_scan_options options = {}), (std::string_view key, redis_scan_options options), (key, options))
    RUVIA_REDIS_COMMAND(redis_value, eval, (std::string_view script, std::span<const std::string_view> keys = {}, std::span<const std::string_view> args = {}), (std::string_view script, std::span<const std::string_view> keys, std::span<const std::string_view> args), (script, keys, args))
    RUVIA_REDIS_COMMAND(redis_value, eval_sha, (std::string_view sha1, std::span<const std::string_view> keys = {}, std::span<const std::string_view> args = {}), (std::string_view sha1, std::span<const std::string_view> keys, std::span<const std::string_view> args), (sha1, keys, args))
    RUVIA_REDIS_COMMAND(std::string, script_load, (std::string_view script), (std::string_view script), (script))
    RUVIA_REDIS_COMMAND(std::vector<bool>, script_exists, (std::span<const std::string_view> sha1s), (std::span<const std::string_view> sha1s), (sha1s))
    RUVIA_REDIS_COMMAND(std::int64_t, publish, (std::string_view channel, std::string_view payload), (std::string_view channel, std::string_view payload), (channel, payload))
#undef RUVIA_REDIS_FORWARD
#undef RUVIA_REDIS_COMMAND

public:
    reply<std::vector<std::optional<std::string>>> mget(std::initializer_list<std::string_view> keys) const = delete;
    reply<void> mset(std::initializer_list<std::pair<std::string_view, std::string_view>> items) const = delete;
    reply<std::int64_t> del(std::initializer_list<std::string_view> keys) const = delete;
    reply<std::int64_t> unlink(std::initializer_list<std::string_view> keys) const = delete;
    reply<std::int64_t> hset(std::string_view key, std::initializer_list<std::pair<std::string_view, std::string_view>> fields) const = delete;
    reply<std::vector<std::optional<std::string>>> hmget(std::string_view key, std::initializer_list<std::string_view> fields) const = delete;
    reply<std::vector<std::string>> sinter(std::initializer_list<std::string_view> keys) const = delete;
    reply<std::vector<std::string>> sunion(std::initializer_list<std::string_view> keys) const = delete;
    reply<std::vector<std::string>> sdiff(std::initializer_list<std::string_view> keys) const = delete;
    reply<std::vector<bool>> script_exists(std::initializer_list<std::string_view> sha1s) const = delete;

    // Multi-argument commands as ordinary arguments: mget(a, b, c) instead of a
    // hand-built array plus a span. A span argument is not convertible to
    // string_view and therefore never selects one of these.
#define RUVIA_REDIS_EXPAND(...) __VA_ARGS__
#define RUVIA_REDIS_VARIADIC(result, name, pack, condition, parameters, arguments)                      \
public:                                                                                                 \
    template <typename... pack>                                                                         \
        requires(RUVIA_REDIS_EXPAND condition)                                                          \
    reply<result> name parameters& {                                                                    \
        return name##_arguments(static_cast<surface_type&>(*this), RUVIA_REDIS_EXPAND arguments);       \
    }                                                                                                   \
    template <typename... pack>                                                                         \
        requires(RUVIA_REDIS_EXPAND condition)                                                          \
    decltype(auto) name parameters&& {                                                                  \
        if constexpr (std::same_as<surface_type, redis_executor>) {                                     \
            return name##_arguments(static_cast<surface_type&>(*this), RUVIA_REDIS_EXPAND arguments);   \
        } else {                                                                                        \
            name##_arguments(static_cast<surface_type&>(*this), RUVIA_REDIS_EXPAND arguments);          \
            return static_cast<surface_type&&>(*this);                                                  \
        }                                                                                               \
    }                                                                                                   \
    template <typename... pack>                                                                         \
        requires(std::same_as<surface_type, redis_executor> && (RUVIA_REDIS_EXPAND condition))          \
    reply<result> name parameters const& {                                                              \
        return name##_arguments(static_cast<const surface_type&>(*this), RUVIA_REDIS_EXPAND arguments); \
    }                                                                                                   \
                                                                                                        \
private:
    RUVIA_REDIS_VARIADIC(std::vector<std::optional<std::string>>, mget, keys_type, (detail::redis_argument_pack<keys_type...>), (keys_type && ... keys), (std::forward<keys_type>(keys)...))
    template <typename... keys_type>
        requires detail::redis_argument_pack<keys_type...>
    static reply<std::vector<std::optional<std::string>>> mget_arguments(command_surface& self, keys_type&&... keys) {
        const std::string_view views[]{std::string_view(keys)...};
        return self.mget(std::span<const std::string_view>(views));
    }

    RUVIA_REDIS_VARIADIC(std::int64_t, del, keys_type, ((detail::redis_argument_pack<keys_type...> && sizeof...(keys_type) >= 2)), (keys_type && ... keys), (std::forward<keys_type>(keys)...))
    template <typename... keys_type>
        requires(detail::redis_argument_pack<keys_type...> && sizeof...(keys_type) >= 2)
    static reply<std::int64_t> del_arguments(command_surface& self, keys_type&&... keys) {
        const std::string_view views[]{std::string_view(keys)...};
        return self.del(std::span<const std::string_view>(views));
    }

    RUVIA_REDIS_VARIADIC(std::int64_t, unlink, keys_type, ((detail::redis_argument_pack<keys_type...> && sizeof...(keys_type) >= 2)), (keys_type && ... keys), (std::forward<keys_type>(keys)...))
    template <typename... keys_type>
        requires(detail::redis_argument_pack<keys_type...> && sizeof...(keys_type) >= 2)
    static reply<std::int64_t> unlink_arguments(command_surface& self, keys_type&&... keys) {
        const std::string_view views[]{std::string_view(keys)...};
        return self.unlink(std::span<const std::string_view>(views));
    }

    RUVIA_REDIS_VARIADIC(void, mset, args_type, (detail::redis_pair_argument_pack<args_type...>), (args_type && ... args), (std::forward<args_type>(args)...))
    template <typename... args_type>
        requires detail::redis_pair_argument_pack<args_type...>
    static reply<void> mset_arguments(command_surface& self, args_type&&... args) {
        const auto items = pair_arguments(std::string_view(args)...);
        return self.mset(std::span<const std::pair<std::string_view, std::string_view>>(items));
    }

    RUVIA_REDIS_VARIADIC(std::int64_t, hset, args_type, ((detail::redis_pair_argument_pack<args_type...> && sizeof...(args_type) >= 4)), (std::string_view key, args_type&&... args), (key, std::forward<args_type>(args)...))
    template <typename... args_type>
        requires(detail::redis_pair_argument_pack<args_type...> && sizeof...(args_type) >= 4)
    static reply<std::int64_t> hset_arguments(command_surface& self, std::string_view key, args_type&&... args) {
        const auto fields = pair_arguments(std::string_view(args)...);
        return self.hset(key, std::span<const std::pair<std::string_view, std::string_view>>(fields));
    }

    RUVIA_REDIS_VARIADIC(std::vector<std::optional<std::string>>, hmget, fields_type, (detail::redis_argument_pack<fields_type...>), (std::string_view key, fields_type&&... fields), (key, std::forward<fields_type>(fields)...))
    template <typename... fields_type>
        requires detail::redis_argument_pack<fields_type...>
    static reply<std::vector<std::optional<std::string>>> hmget_arguments(command_surface& self, std::string_view key, fields_type&&... fields) {
        const std::string_view views[]{std::string_view(fields)...};
        return self.hmget(key, std::span<const std::string_view>(views));
    }

    RUVIA_REDIS_VARIADIC(std::vector<std::string>, sinter, keys_type, (detail::redis_argument_pack<keys_type...>), (keys_type && ... keys), (std::forward<keys_type>(keys)...))
    template <typename... keys_type>
        requires detail::redis_argument_pack<keys_type...>
    static reply<std::vector<std::string>> sinter_arguments(command_surface& self, keys_type&&... keys) {
        const std::string_view views[]{std::string_view(keys)...};
        return self.sinter(std::span<const std::string_view>(views));
    }

    RUVIA_REDIS_VARIADIC(std::vector<std::string>, sunion, keys_type, (detail::redis_argument_pack<keys_type...>), (keys_type && ... keys), (std::forward<keys_type>(keys)...))
    template <typename... keys_type>
        requires detail::redis_argument_pack<keys_type...>
    static reply<std::vector<std::string>> sunion_arguments(command_surface& self, keys_type&&... keys) {
        const std::string_view views[]{std::string_view(keys)...};
        return self.sunion(std::span<const std::string_view>(views));
    }

    RUVIA_REDIS_VARIADIC(std::vector<std::string>, sdiff, keys_type, (detail::redis_argument_pack<keys_type...>), (keys_type && ... keys), (std::forward<keys_type>(keys)...))
    template <typename... keys_type>
        requires detail::redis_argument_pack<keys_type...>
    static reply<std::vector<std::string>> sdiff_arguments(command_surface& self, keys_type&&... keys) {
        const std::string_view views[]{std::string_view(keys)...};
        return self.sdiff(std::span<const std::string_view>(views));
    }

    RUVIA_REDIS_VARIADIC(std::vector<bool>, script_exists, sha1s_type, (detail::redis_argument_pack<sha1s_type...>), (sha1s_type && ... sha1s), (std::forward<sha1s_type>(sha1s)...))
    template <typename... sha1s_type>
        requires detail::redis_argument_pack<sha1s_type...>
    static reply<std::vector<bool>> script_exists_arguments(command_surface& self, sha1s_type&&... sha1s) {
        const std::string_view views[]{std::string_view(sha1s)...};
        return self.script_exists(std::span<const std::string_view>(views));
    }

#undef RUVIA_REDIS_VARIADIC
#undef RUVIA_REDIS_EXPAND

protected:
    redis_command_set() noexcept = default;
    redis_command_set(const redis_command_set&) noexcept = default;
    redis_command_set(redis_command_set&&) noexcept = default;
    redis_command_set& operator=(const redis_command_set&) noexcept = default;
    redis_command_set& operator=(redis_command_set&&) noexcept = default;
    ~redis_command_set() = default;

private:
    // Hands one encoded command and its reply decoder to the surface.
    template <typename result_type, typename decoder_type>
    static reply<result_type> typed(command_surface& self, detail::redis_owned_command&& command, decoder_type decoder) {
        return self.template issue<result_type>(std::move(command), std::move(decoder));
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

namespace detail {

template <typename result_type>
using redis_batch_slot_t = std::conditional_t<std::is_void_v<result_type>, std::monostate, result_type>;

struct redis_batch_decoder_entry final {
    const void* result_type_key_{nullptr};
    void (*raw_fn_)(){nullptr};
    void (*invoke_)(void (*raw_fn)(), redis_value&&, void*){nullptr};
};

template <typename requested_type>
[[nodiscard]] redis_batch_slot_t<requested_type> decode_redis_batch_slot(const redis_batch_decoder_entry& entry, redis_value&& reply) {
    using slot_type = redis_batch_slot_t<requested_type>;
    if constexpr (std::is_same_v<slot_type, redis_value>) {
        return std::move(reply);
    } else {
        std::optional<slot_type> out;
        entry.invoke_(entry.raw_fn_, std::move(reply), &out);
        return std::move(*out);
    }
}

template <typename... results_type>
[[nodiscard]] task<std::tuple<redis_batch_slot_t<results_type>...>> map_redis_batch_tuple(task<std::vector<redis_value>> batch_task, std::vector<redis_batch_decoder_entry> decoders) {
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
[[nodiscard]] task<std::vector<redis_batch_slot_t<result_type>>> map_redis_batch_vector(task<std::vector<redis_value>> batch_task, std::vector<redis_batch_decoder_entry> decoders) {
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

}  // namespace detail

// Typed commands come from redis_command_set; exec() returns their raw replies,
// while exec_as<...>() and exec_each<...>() run each command's typed decoder.
template <redis_batch_mode mode>
class redis_batch final : public redis_command_set<redis_batch<mode>> {
public:
    redis_batch(const redis_batch&) = delete;
    redis_batch& operator=(const redis_batch&) = delete;
    redis_batch(redis_batch&& other) noexcept;
    redis_batch& operator=(redis_batch&&) = delete;

    // 非事务 pipeline 接受 WAIT/WAITAOF；其他阻塞命令以及事务内屏障均拒绝。
    // 屏障要求继承的 operation_options 有 timeout_ 或可取消的 stop_token_。
    redis_batch& command(std::span<const std::string_view> args) & RUVIA_LIFETIMEBOUND;
    redis_batch&& command(std::span<const std::string_view> args) && RUVIA_LIFETIMEBOUND {
        command(args);
        return std::move(*this);
    }
    redis_batch& command(std::initializer_list<std::string_view> args) & = delete;
    redis_batch&& command(std::initializer_list<std::string_view> args) && = delete;

    // Every command owns its arguments before this call returns.
    template <typename... args_type>
        requires detail::redis_argument_pack<args_type...>
    redis_batch& command(args_type&&... args) & RUVIA_LIFETIMEBOUND {
        const std::string_view views[]{std::string_view(args)...};
        return command(std::span<const std::string_view>(views));
    }

    template <typename... args_type>
        requires detail::redis_argument_pack<args_type...>
    redis_batch&& command(args_type&&... args) && RUVIA_LIFETIMEBOUND {
        command(std::forward<args_type>(args)...);
        return std::move(*this);
    }

    // Consumes the batch before returning the lazy task, so the coroutine frame
    // owns every command and never borrows this builder through `this`.
    [[nodiscard]] task<std::vector<redis_value>> exec() &&;

    // Executes the batch and decodes each reply into a heterogeneous tuple.
    // `void` commands map to `std::monostate` (pass `void` or `std::monostate`
    // in `results_type...`); `redis_value` preserves any slot undecoded.
    template <typename... results_type>
    [[nodiscard]] task<std::tuple<detail::redis_batch_slot_t<results_type>...>> exec_as() && {
        require_ready();
        if (commands_.size() != sizeof...(results_type)) {
            throw std::invalid_argument("redis batch command count does not match exec_as arity");
        }
        bool matched = true;
        [&]<std::size_t... indices>(std::index_sequence<indices...>) {
            ((matched = matched && (std::is_same_v<detail::redis_batch_slot_t<results_type>, redis_value> || decoders_[indices].result_type_key_ == type_key<detail::redis_batch_slot_t<results_type>>())), ...);
        }(std::index_sequence_for<results_type...>{});
        if (!matched) {
            throw std::invalid_argument("redis batch command result type does not match exec_as");
        }
        auto payload_value = consume();
        auto decoders = std::move(decoders_);
        return registration_.attach(detail::map_redis_batch_tuple<results_type...>(execute_raw(std::move(payload_value)), std::move(decoders)));
    }

    // Executes a homogeneous batch and decodes every reply as `result_type`
    // (`void` commands produce `std::vector<std::monostate>`).
    template <typename result_type>
    [[nodiscard]] task<std::vector<detail::redis_batch_slot_t<result_type>>> exec_each() && {
        using slot_type = detail::redis_batch_slot_t<result_type>;
        // A pipeline reads one reply per command. Only EXEC takes its reply
        // count from a server-supplied array and needs the size check below.
        if constexpr (mode == redis_batch_mode::pipeline && std::is_same_v<slot_type, redis_value>) {
            return std::move(*this).exec();
        } else {
            require_ready();
            if constexpr (!std::is_same_v<slot_type, redis_value>) {
                for (const auto& entry : decoders_) {
                    if (entry.result_type_key_ != type_key<slot_type>()) {
                        throw std::invalid_argument("redis batch command result type does not match exec_each");
                    }
                }
            }
            auto payload_value = consume();
            auto decoders = std::move(decoders_);
            return registration_.attach(detail::map_redis_batch_vector<result_type>(execute_raw(std::move(payload_value)), std::move(decoders)));
        }
    }

private:
    friend class redis_executor;
    friend class redis_command_set<redis_batch>;

    // `io_metrics` is the request's counter block, or null outside a request;
    // `request_stop` is the caller request's cancellation, empty outside one.
    redis_batch(detail::redis_pool& pool, operation_options options, stop_token request_stop, ::ruvia::operation_scope& scope, request_io_metrics* io_metrics) noexcept;
    void require_ready() const;
    [[nodiscard]] detail::redis_command_payload consume();
    [[nodiscard]] task<std::vector<redis_value>> execute_raw(detail::redis_command_payload&& payload) const;
    redis_batch& append_owned(detail::redis_owned_command command, detail::redis_batch_decoder_entry decoder);

    template <typename result_type, typename decoder_type>
    redis_batch& issue(detail::redis_owned_command&& command, decoder_type decoder) {
        using slot_type = detail::redis_batch_slot_t<result_type>;
        static_assert(std::is_convertible_v<decoder_type, result_type (*)(redis_value&&)>);
        require_ready();
        result_type (*const typed_fn)(redis_value&&) = decoder;
        detail::redis_batch_decoder_entry entry{
            type_key<slot_type>(),
            reinterpret_cast<void (*)()>(typed_fn),
            +[](void (*raw_fn)(), redis_value&& reply_val, void* out) {
            auto* const fn = reinterpret_cast<result_type (*)(redis_value&&)>(raw_fn);
            auto* const target = static_cast<std::optional<slot_type>*>(out);
            if constexpr (std::is_void_v<result_type>) {
                fn(std::move(reply_val));
                target->emplace();
            } else {
                target->emplace(fn(std::move(reply_val)));
            }
        },
        };
        return append_owned(std::move(command), entry);
    }

    void expire_capability() noexcept;

    detail::redis_pool* pool_;
    operation_options options_;
    stop_token request_stop_;
    std::vector<detail::redis_owned_command> commands_;
    std::vector<detail::redis_batch_decoder_entry> decoders_;
    request_io_metrics* io_metrics_;
    ::ruvia::capability_registration<&redis_batch::expire_capability> registration_;
};

using redis_pipeline = redis_batch<redis_batch_mode::pipeline>;
using redis_transaction = redis_batch<redis_batch_mode::transaction>;

enum class redis_pubsub_confirmation_kind : std::uint8_t {
    subscribed,
    pattern_subscribed,
    unsubscribed,
    pattern_unsubscribed,
};

class redis_pubsub_confirmation final {
public:
    redis_pubsub_confirmation(const redis_pubsub_confirmation&) = delete;
    redis_pubsub_confirmation& operator=(const redis_pubsub_confirmation&) = delete;
    redis_pubsub_confirmation(redis_pubsub_confirmation&&) noexcept = default;
    redis_pubsub_confirmation& operator=(redis_pubsub_confirmation&&) noexcept = default;

    [[nodiscard]] redis_pubsub_confirmation_kind kind() const noexcept {
        return kind_;
    }
    // Present empty names are legal. Absence is Redis's nil confirmation when
    // an unsubscribe-all command has no matching subscriptions to remove.
    [[nodiscard]] std::optional<std::string_view> name() const& noexcept RUVIA_LIFETIMEBOUND {
        return name_;
    }
    std::optional<std::string_view> name() const&& = delete;
    [[nodiscard]] std::int64_t subscription_count() const noexcept {
        return subscription_count_;
    }

private:
    friend struct detail::redis_types_access;
    redis_pubsub_confirmation(redis_pubsub_confirmation_kind kind, std::optional<std::string_view> name, std::int64_t subscription_count) noexcept :
        kind_(kind),
        name_(name),
        subscription_count_(subscription_count) {}

    redis_pubsub_confirmation_kind kind_;
    std::optional<std::string_view> name_;
    std::int64_t subscription_count_;
};

class redis_pubsub_message final {
public:
    redis_pubsub_message(const redis_pubsub_message&) = delete;
    redis_pubsub_message& operator=(const redis_pubsub_message&) = delete;
    redis_pubsub_message(redis_pubsub_message&&) noexcept = default;
    redis_pubsub_message& operator=(redis_pubsub_message&&) noexcept = default;

    [[nodiscard]] std::string_view channel() const& noexcept RUVIA_LIFETIMEBOUND {
        return channel_;
    }
    std::string_view channel() const&& = delete;
    // Absence means a direct message; a present empty pattern is still a
    // pattern delivery. Neither channel nor payload has an absence sentinel.
    [[nodiscard]] std::optional<std::string_view> pattern() const& noexcept RUVIA_LIFETIMEBOUND {
        return pattern_;
    }
    std::optional<std::string_view> pattern() const&& = delete;
    [[nodiscard]] std::string_view payload() const& noexcept RUVIA_LIFETIMEBOUND {
        return payload_;
    }
    std::string_view payload() const&& = delete;

private:
    friend struct detail::redis_types_access;
    redis_pubsub_message(std::string_view channel, std::optional<std::string_view> pattern, std::string_view payload) noexcept :
        channel_(channel),
        pattern_(pattern),
        payload_(payload) {}

    std::string_view channel_;
    std::optional<std::string_view> pattern_;
    std::string_view payload_;
};

// Exactly one confirmation or message, in wire order. Every text view borrows
// the subscription's current reply until its next read() starts or destruction.
// Copy text that must outlive that boundary.
class redis_pubsub_event final {
public:
    redis_pubsub_event(const redis_pubsub_event&) = delete;
    redis_pubsub_event& operator=(const redis_pubsub_event&) = delete;
    redis_pubsub_event(redis_pubsub_event&&) noexcept = default;
    redis_pubsub_event& operator=(redis_pubsub_event&&) noexcept = default;

    [[nodiscard]] const redis_pubsub_confirmation* confirmation() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<redis_pubsub_confirmation>(&value_);
    }
    const redis_pubsub_confirmation* confirmation() const&& = delete;
    [[nodiscard]] const redis_pubsub_message* message() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<redis_pubsub_message>(&value_);
    }
    const redis_pubsub_message* message() const&& = delete;

private:
    friend struct detail::redis_types_access;
    explicit redis_pubsub_event(redis_pubsub_confirmation value) noexcept :
        value_(std::move(value)) {}
    explicit redis_pubsub_event(redis_pubsub_message value) noexcept :
        value_(std::move(value)) {}

    std::variant<redis_pubsub_confirmation, redis_pubsub_message> value_;
};

// One dedicated Pub/Sub connection, created by redis_executor::subscription().
// Channels and patterns are multiplexed on it; ordinary commands stay on the
// handle's pools. The connection is opened by the first subscribe() and lives
// until abort(), the handle's stop token, worker shutdown, a failed operation
// or destruction. There is no reconnect: Pub/Sub delivers at most once, and a
// closed subscription has lost whatever was published meanwhile, so the
// application decides how to recover.
//
// Commands only write; their confirmations arrive through read() in wire order,
// interleaved with messages. One command and one read may be in flight at a
// time (a second throws std::logic_error); unstarted operations may coexist.
// Reads observe the subscription's stop token and operation timeout; a timeout
// closes the subscription and throws redis_error(timeout). While a read waits,
// redis_config::subscription_ping_interval_ probes an idle connection with
// PING; a peer that stays silent for one more interval closes the
// subscription and the read throws redis_error(timeout). PING replies are
// consumed internally and never returned by read().
//
// Worker-affine: use and destroy it on the owning worker before the handle's
// scope ends. Destroying it with an operation in flight terminates.
class redis_subscription final {
public:
    redis_subscription(const redis_subscription&) = delete;
    redis_subscription& operator=(const redis_subscription&) = delete;
    redis_subscription(redis_subscription&&) = delete;
    redis_subscription& operator=(redis_subscription&&) = delete;
    ~redis_subscription();

    // Non-empty name lists; names are binary-safe.
    [[nodiscard]] task<void> subscribe(std::span<const std::string_view> channels) &;
    task<void> subscribe(std::span<const std::string_view>) && = delete;
    [[nodiscard]] task<void> psubscribe(std::span<const std::string_view> patterns) &;
    task<void> psubscribe(std::span<const std::string_view>) && = delete;
    // An empty list unsubscribes from every channel (pattern) of this connection.
    [[nodiscard]] task<void> unsubscribe(std::span<const std::string_view> channels = {}) &;
    task<void> unsubscribe(std::span<const std::string_view> = {}) && = delete;
    [[nodiscard]] task<void> punsubscribe(std::span<const std::string_view> patterns = {}) &;
    task<void> punsubscribe(std::span<const std::string_view> = {}) && = delete;

    template <typename... channels_type>
        requires detail::redis_argument_pack<channels_type...>
    [[nodiscard]] task<void> subscribe(channels_type&&... channels) & {
        const std::string_view views[]{std::string_view(channels)...};
        return subscribe(std::span<const std::string_view>(views));
    }
    template <typename... channels_type>
        requires detail::redis_argument_pack<channels_type...>
    task<void> subscribe(channels_type&&...) && = delete;

    template <typename... patterns_type>
        requires detail::redis_argument_pack<patterns_type...>
    [[nodiscard]] task<void> psubscribe(patterns_type&&... patterns) & {
        const std::string_view views[]{std::string_view(patterns)...};
        return psubscribe(std::span<const std::string_view>(views));
    }
    template <typename... patterns_type>
        requires detail::redis_argument_pack<patterns_type...>
    task<void> psubscribe(patterns_type&&...) && = delete;

    template <typename... channels_type>
        requires detail::redis_argument_pack<channels_type...>
    [[nodiscard]] task<void> unsubscribe(channels_type&&... channels) & {
        const std::string_view views[]{std::string_view(channels)...};
        return unsubscribe(std::span<const std::string_view>(views));
    }
    template <typename... channels_type>
        requires detail::redis_argument_pack<channels_type...>
    task<void> unsubscribe(channels_type&&...) && = delete;

    template <typename... patterns_type>
        requires detail::redis_argument_pack<patterns_type...>
    [[nodiscard]] task<void> punsubscribe(patterns_type&&... patterns) & {
        const std::string_view views[]{std::string_view(patterns)...};
        return punsubscribe(std::span<const std::string_view>(views));
    }
    template <typename... patterns_type>
        requires detail::redis_argument_pack<patterns_type...>
    task<void> punsubscribe(patterns_type&&...) && = delete;
    // The next confirmation or message. std::nullopt once the subscription is
    // closed by abort(), its stop token or worker shutdown. The server ending
    // the connection throws redis_error(io_error); an error reply (for example
    // a denied channel) throws redis_error(command_failed) and leaves the
    // connection open; a malformed push closes it with protocol_error; an
    // unanswered idle probe closes it with timeout.
    // Requires a completed subscribe() first: std::logic_error otherwise.
    // `operation` bounds this read only: its timeout may only tighten the
    // subscription's, and its token cancels the read while the subscription's
    // own token still ends the stream with std::nullopt. A non-positive
    // timeout throws std::invalid_argument at the call; an already-stopped
    // token throws redis_error(cancelled) and leaves the subscription open.
    // Once started, its timeout or stop request closes the connection -- a
    // Redis connection interrupted mid-reply is never reused -- and throws
    // redis_error(timeout / cancelled).
    [[nodiscard]] task<std::optional<redis_pubsub_event>> read(operation_options operation = {}) &;
    task<std::optional<redis_pubsub_event>> read(operation_options = {}) && = delete;

    // Closes the connection now; a pending read() completes with std::nullopt.
    void abort() noexcept;

private:
    friend class redis_executor;

    redis_subscription(detail::redis_subscription_set& subscriptions, ::ruvia::operation_scope& scope, const operation_options& options, const stop_token& request_stop);

    void expire_capability() noexcept;
    task<void> send(std::string_view command, std::span<const std::string_view> names, bool require_names);

    // The user/request cancellation link the connection observes; declared
    // first so it outlives the connection's registration on its token.
    linked_operation_options cancellation_;
    std::unique_ptr<detail::redis_subscription_connection> connection_;
    // Declared after the connection so it unlinks before the connection closes.
    ::ruvia::capability_registration<&redis_subscription::expire_capability> registration_;
};

template <typename entity_type>
class redis_repository;

// A request- or client-scoped view of the Redis pools that runs commands, in
// the sense of sqlx's Executor. Typed commands come from redis_command_set and
// await their decoded reply; handle factories and accessors are const.
class redis_executor final : public redis_command_set<redis_executor> {
public:
    redis_executor(const redis_executor& other) noexcept;
    redis_executor& operator=(const redis_executor&) = delete;

    // Returns a request-scoped view whose policy is applied to every typed
    // command and inherited by pipelines and transactions created from it.
    // Empty tokens inherit; supplied states replace user cancellation. Timeout
    // can only tighten. Accumulate with linked_operation_options. A
    // request-bound handle links the request's cancellation into every
    // operation; with_options() cannot replace it.
    [[nodiscard]] redis_executor with_options(operation_options options) const;

    // Borrows the owning worker; an expired capability cannot expose it.
    [[nodiscard]] const worker_ref& worker() const& RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;

    // 单次租约没有可依赖的前序写入历史；WAIT/WAITAOF 在此同步拒绝。
    // 将写入与屏障合并到同一非事务 pipeline，参见 pipeline()。
    // 在 STREAMS 前接受 COUNT、MAXCOUNT、MAXSIZE、BLOCK，以及 XREADGROUP 的 GROUP、CLAIM、NOACK；
    // 含 BLOCK 时走阻塞池，其他选项同步抛出 std::invalid_argument。
    [[nodiscard]] task<redis_value> command(std::span<const std::string_view> args) const;
    task<redis_value> command(std::initializer_list<std::string_view> args) const = delete;
    // Takes ownership synchronously, before the returned cold task can suspend.
    [[nodiscard]] task<redis_value> command(redis_compiled_command command) const {
        registration_.require_active();
        if (command.arguments().empty()) {
            throw std::invalid_argument("Redis compiled command has been consumed");
        }
        return registration_.attach(command_owned(std::move(command).take_arguments()));
    }

    // EVALSHA, falling back to EVAL only for NOSCRIPT, under one deadline.
    // Owns the script and all keys/arguments before returning the cold task.
    [[nodiscard]] task<redis_value> eval_script(const redis_script& script, std::span<const std::string_view> keys = {}, std::span<const std::string_view> args = {}) const;
    task<redis_value> eval_script(const redis_script&, std::initializer_list<std::string_view>, std::span<const std::string_view> = {}) const = delete;
    task<redis_value> eval_script(const redis_script&, std::span<const std::string_view>, std::initializer_list<std::string_view>) const = delete;
    task<redis_value> eval_script(const redis_script&, std::initializer_list<std::string_view>, std::initializer_list<std::string_view>) const = delete;

    // Every command owns its arguments before this call returns.
    template <typename... args_type>
        requires detail::redis_argument_pack<args_type...>
    [[nodiscard]] task<redis_value> command(args_type&&... args) const {
        const std::string_view views[]{std::string_view(args)...};
        return command(std::span<const std::string_view>(views));
    }

    // Blocking reads run on the blocking pool and never join a batch.
    [[nodiscard]] task<std::optional<redis_key_value>> blpop(std::string_view key, redis_block_wait wait) const {
        const std::string_view keys[]{key};
        return blpop(std::span<const std::string_view>(keys), wait);
    }
    [[nodiscard]] task<std::optional<redis_key_value>> blpop(std::span<const std::string_view> keys, redis_block_wait wait) const;
    task<std::optional<redis_key_value>> blpop(std::initializer_list<std::string_view> keys, redis_block_wait wait) const = delete;
    [[nodiscard]] task<std::optional<redis_key_value>> brpop(std::string_view key, redis_block_wait wait) const {
        const std::string_view keys[]{key};
        return brpop(std::span<const std::string_view>(keys), wait);
    }
    [[nodiscard]] task<std::optional<redis_key_value>> brpop(std::span<const std::string_view> keys, redis_block_wait wait) const;
    task<std::optional<redis_key_value>> brpop(std::initializer_list<std::string_view> keys, redis_block_wait wait) const = delete;
    // std::nullopt is the server's nil reply: no stream returned an entry.
    // With options.block_ set, runs on the blocking pool (requiring a stop_token
    // or finite timeout); without block_, runs on the regular pool.
    [[nodiscard]] task<std::optional<std::vector<redis_stream_read_result>>> xread(std::span<const redis_stream_read_view> streams, redis_xread_options options = {}) const;
    task<std::optional<std::vector<redis_stream_read_result>>> xread(std::initializer_list<redis_stream_read_view> streams, redis_xread_options options = {}) const = delete;
    // std::nullopt is the server's nil reply: no stream returned an entry.
    [[nodiscard]] task<std::optional<std::vector<redis_stream_read_result>>> xread_group(std::string_view group, std::string_view consumer, std::span<const redis_stream_read_view> streams, redis_xread_group_options options = {}) const;
    task<std::optional<std::vector<redis_stream_read_result>>> xread_group(std::string_view group, std::string_view consumer, std::initializer_list<redis_stream_read_view> streams, redis_xread_group_options options = {}) const = delete;

    // 每批命令共享一次租约及同一连接，WAIT/WAITAOF 只保护该批中位于
    // 屏障之前的写入，不保护此前通过独立 executor 调用完成的写入。
    // 迁移示例（不能写成先 co_await set()，再独立 command("WAIT", ...)）：
    //   auto batch = redis.with_options({.timeout_ = std::chrono::seconds(2)}).pipeline();
    //   batch.set("key", "value").command("WAIT", "1", "1000");
    //   auto replies = co_await std::move(batch).exec();
    // 检查每条写入回复是否为 error，再检查 replies[1].integer() >= 1；
    // WAITAOF 使用 command("WAITAOF", "1", "1", "1000")，检查返回数组的
    // 本地与副本 fsync 数量。服务端超时仍返回计数，不代表已达到目标。
    // 整批继承 operation_options 的总超时/取消；普通池 command_timeout_
    // 仍限制整批写入与全部回复，不因屏障而停用或逐条重启。
    // 屏障必须有 operation timeout 或可取消 token；timeout=0 的 Redis
    // 参数不绕过客户端限制。取消/传输失败关闭连接，已完成写入不回滚。
    // WAIT/WAITAOF 不赋予 Redis 强一致性；事务内不阻塞，故 transaction 拒绝。
    // Redis 的 current connection 契约：
    // https://redis.io/docs/latest/commands/wait/
    // https://redis.io/docs/latest/commands/waitaof/
    [[nodiscard]] redis_pipeline pipeline() const;
    [[nodiscard]] redis_transaction transaction() const;

    // A dedicated Pub/Sub connection bound to this executor's scope, stop token
    // and operation timeout. Like an infinite blocking wait, it requires a
    // stoppable token or a finite timeout (std::invalid_argument otherwise).
    [[nodiscard]] redis_subscription subscription() const;

    // A repository over `mapping`, which it borrows: keep the mapping alive
    // until the repository is destroyed. Build the mapping once
    // (redis_search_mapping::create) and reuse it for every request. A mapping
    // created for another entity type throws std::invalid_argument.
    template <typename entity_type>
    [[nodiscard]] redis_repository<entity_type> repository(const redis_search_mapping& mapping RUVIA_LIFETIMEBOUND) const;
    template <typename entity_type>
    redis_repository<entity_type> repository(redis_search_mapping&& mapping) const = delete;
    template <typename entity_type>
    redis_repository<entity_type> repository(const redis_search_mapping&& mapping) const = delete;
    // A repository over the entity's unindexed default mapping: key-addressed
    // operations only, since RediSearch queries need indexed columns.
    template <typename entity_type>
    [[nodiscard]] redis_repository<entity_type> repository() const;

private:
    friend class detail::redis_client_runtime;
    friend class redis_command_set<redis_executor>;
    template <typename entity_type>
    friend class redis_repository;

    // ORM commands are compiled straight into owned standard containers or RESP
    // wire buffers and moved into the operation; they are never stateful or blocking.
    [[nodiscard]] task<redis_value> command_owned(std::vector<std::string>&& args) const;
    [[nodiscard]] task<redis_value> command_owned(detail::redis_owned_command&& command) const;
    // ORM scripts run as EVALSHA; a NOSCRIPT reply loads the body through
    // EVAL within the same operation.
    [[nodiscard]] task<redis_value> execute_script(redis_script script, detail::redis_encoded_script_call&& call) const;

    template <typename result_type, typename mapper_type>
    [[nodiscard]] task<result_type> command_mapped(std::vector<std::string>&& args, mapper_type mapper) const {
        registration_.require_active();
        return registration_.attach(detail::map_redis_command<result_type>(command_owned(std::move(args)), std::move(mapper)));
    }

    template <typename result_type, typename mapper_type>
    [[nodiscard]] task<result_type> command_mapped(detail::redis_owned_command&& command, mapper_type mapper) const {
        registration_.require_active();
        return registration_.attach(detail::map_redis_command<result_type>(command_owned(std::move(command)), std::move(mapper)));
    }

    template <typename result_type, typename mapper_type>
    [[nodiscard]] task<result_type> script_mapped(const redis_script& script, detail::redis_encoded_script_call&& call, mapper_type mapper) const {
        registration_.require_active();
        return registration_.attach(detail::map_redis_command<result_type>(execute_script(script, std::move(call)), std::move(mapper)));
    }

    // `io_metrics` is the request's counter block, or null outside a request.
    redis_executor(detail::redis_client_runtime& runtime, ::ruvia::operation_scope& operation_scope, request_io_metrics* io_metrics) noexcept;
    // A standalone client handle: no request, so no request I/O metrics.
    redis_executor(detail::redis_client_runtime& runtime, ::ruvia::operation_scope& operation_scope, operation_options options) noexcept;

    // `reply_timeout` starts when the command is written (see redis_pool).
    [[nodiscard]] task<redis_value> execute(detail::redis_pool& pool, detail::redis_owned_command&& command, std::optional<timeout_duration> reply_timeout = std::nullopt) const;

    // One scoped pooled command whose decoder runs inside the pool task frame.
    template <typename result_type, typename mapper_type>
    [[nodiscard]] task<result_type> execute_mapped(detail::redis_pool& pool, detail::redis_owned_command&& command, mapper_type mapper, std::optional<timeout_duration> reply_timeout = std::nullopt) const;

    // A typed command from redis_command_set: trusted, neither blocking nor
    // connection-stateful, so it runs on the ordinary pool.
    template <typename result_type, typename decoder_type>
    [[nodiscard]] task<result_type> issue(detail::redis_owned_command&& command, decoder_type decoder) const;

    friend redis_executor detail::redis_from_services(ruvia::worker_services);
    friend redis_executor detail::redis_from_services(ruvia::worker_services, std::string_view);
    [[nodiscard]] redis_executor bind_caller_scope(::ruvia::operation_scope& scope, request_io_metrics* io_metrics, const stop_token& stop_token_value) &&;
    void expire_capability() noexcept;
    [[nodiscard]] detail::redis_pool& pool() const noexcept;
    [[nodiscard]] detail::redis_pool& blocking_pool() const noexcept;
    detail::redis_client_runtime* runtime_;
    request_io_metrics* io_metrics_{nullptr};
    operation_options operation_options_;
    // The caller request's cancellation, linked into every operation; empty
    // outside a request.
    stop_token request_stop_;
    ::ruvia::capability_registration<&redis_executor::expire_capability> registration_;
};

#ifdef RUVIA_ENABLE_REDIS
// One Redis client bound to one event_loop, independent of HTTP and application.
// Handles, repositories and operations are worker-affine capabilities. shutdown()
// retires their scope and joins started operations. Owning command results use
// standard containers and may outlive the client; Pub/Sub events still borrow
// their subscription's current reply.
class redis_client final {
public:
    redis_client(event_loop loop, const redis_config& config);
    ~redis_client();
    redis_client(const redis_client&) = delete;
    redis_client& operator=(const redis_client&) = delete;
    redis_client(redis_client&&) = delete;
    redis_client& operator=(redis_client&&) = delete;

    // Owns options at the call; lazy, single-start and worker-affine. The
    // relative budget starts when awaited and bounds all ordinary connections,
    // including DNS, TCP/TLS, AUTH and SELECT. Configuration limits still apply.
    [[nodiscard]] task<void> connect(operation_options options = {}) &;
    task<void> connect(operation_options = {}) && = delete;
    // Each call registers one allocation-free capability with the client
    // operation scope, so keep the returned handle for a sequence of commands
    // instead of calling redis() per command. Like worker_services_access::redis(), the
    // handle carries no operation options; derive them with with_options().
    [[nodiscard]] redis_executor redis() const& RUVIA_LIFETIMEBOUND;
    redis_executor redis() const&& = delete;

    // Immediate, non-blocking, thread-safe stop request; socket I/O runs only
    // on the bound loop. Await shutdown() to finish retiring resources.
    void request_stop() noexcept;
    // Await on the bound loop to cancel and join all started operations.
    [[nodiscard]] task<void> shutdown() &;
    task<void> shutdown() && = delete;
    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;

private:
    std::shared_ptr<detail::redis_client_state> state_;
};

// Registers a worker-local Redis pool on `app` or `test_app`. Pass nullptr to
// clear all registered Redis aliases before the host starts.
application& use_redis(application& app RUVIA_LIFETIMEBOUND, redis_registration_config config);
application& use_redis(application&&, redis_registration_config) = delete;
application& use_redis(application& app RUVIA_LIFETIMEBOUND, redis_config config);
application& use_redis(application&&, redis_config) = delete;
application& use_redis(application& app RUVIA_LIFETIMEBOUND, std::nullptr_t);
application& use_redis(application&&, std::nullptr_t) = delete;

test_app& use_redis(test_app& app RUVIA_LIFETIMEBOUND, redis_registration_config config);
test_app& use_redis(test_app&&, redis_registration_config) = delete;
test_app& use_redis(test_app& app RUVIA_LIFETIMEBOUND, redis_config config);
test_app& use_redis(test_app&&, redis_config) = delete;
test_app& use_redis(test_app& app RUVIA_LIFETIMEBOUND, std::nullptr_t);
test_app& use_redis(test_app&&, std::nullptr_t) = delete;

// Lends a caller-owned standalone redis_client to a standalone router or test_app.
router& bind_redis(router& target RUVIA_LIFETIMEBOUND, std::string_view alias, const redis_client& client);
router& bind_redis(router&&, std::string_view, const redis_client&) = delete;
router& bind_redis(router&, std::string_view, const redis_client&&) = delete;

test_app& bind_redis(test_app& target RUVIA_LIFETIMEBOUND, std::string_view alias, const redis_client& client);
test_app& bind_redis(test_app&&, std::string_view, const redis_client&) = delete;
test_app& bind_redis(test_app&, std::string_view, const redis_client&&) = delete;

namespace detail {

struct redis_capability_installer final {
    redis_registration_config config_;

    void operator()(application& app) && {
        use_redis(app, std::move(config_));
    }
    void operator()(test_app& app) && {
        use_redis(app, std::move(config_));
    }
    void operator()(application&) & = delete;
    void operator()(test_app&) & = delete;
    void operator&() const = delete;
};

struct redis_capability_clear_installer final {
    void operator()(application& app) && {
        use_redis(app, nullptr);
    }
    void operator()(test_app& app) && {
        use_redis(app, nullptr);
    }
    void operator()(application&) & = delete;
    void operator()(test_app&) & = delete;
    void operator&() const = delete;
};

struct borrowed_redis_installer final {
    std::string_view alias_;
    const redis_client* client_;

    void operator()(::ruvia::router& target) && {
        bind_redis(target, alias_, *client_);
    }
    void operator()(test_app& target) && {
        bind_redis(target, alias_, *client_);
    }
    void operator()(::ruvia::router&) & = delete;
    void operator()(test_app&) & = delete;
    void operator&() const = delete;
};

}  // namespace detail

// Immediate host installers for fluent `host.install(use_redis(...))` and
// `host.install(bind_redis(...))` chaining.
[[nodiscard]] inline detail::redis_capability_installer use_redis(redis_registration_config config) noexcept {
    return detail::redis_capability_installer{std::move(config)};
}
[[nodiscard]] inline detail::redis_capability_installer use_redis(redis_config config) noexcept {
    return detail::redis_capability_installer{redis_registration_config{.config_ = std::move(config)}};
}
[[nodiscard]] inline detail::redis_capability_clear_installer use_redis(std::nullptr_t) noexcept {
    return {};
}
[[nodiscard]] inline detail::borrowed_redis_installer bind_redis(std::string_view alias, const redis_client& client RUVIA_LIFETIMEBOUND) noexcept {
    return detail::borrowed_redis_installer{alias, &client};
}
detail::borrowed_redis_installer bind_redis(std::string_view, const redis_client&&) = delete;

// Resolves a worker-local Redis executor from context, request_stream, or
// web_worker_context.
template <typename host_type>
[[nodiscard]] redis_executor redis(const worker_services_access<host_type>& host) {
    return detail::redis_from_services(host.worker_services());
}
template <typename host_type>
[[nodiscard]] redis_executor redis(const worker_services_access<host_type>& host, std::string_view alias) {
    return detail::redis_from_services(host.worker_services(), alias);
}
template <typename host_type>
redis_executor redis(const worker_services_access<host_type>&&) = delete;
template <typename host_type>
redis_executor redis(const worker_services_access<host_type>&&, std::string_view) = delete;
#endif

}  // namespace ruvia
