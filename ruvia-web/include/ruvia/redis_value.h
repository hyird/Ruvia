#pragma once

#ifdef RUVIA_ENABLE_REDIS

#include <array>
#include <chrono>
#include <cmath>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <tl/expected.hpp>

#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/checked_integer.h"
#include "ruvia/data_common.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/timeout_duration.h"

namespace ruvia {

class redis_value;
struct redis_map_entry;
class redis_key_value;
class redis_scored_value;

namespace detail {
struct redis_orm_command_access;
}

// Immutable owned Lua source with its SHA1 computed once at construction.
// Copies share storage; a cold operation retains its own script ownership.
class redis_script final {
public:
    explicit redis_script(std::string_view body);
    template <std::same_as<std::string> string_type>
    explicit redis_script(string_type&& body) :
        storage_(own(std::move(body))) {}
    [[nodiscard]] bool empty() const noexcept {
        return storage_ == nullptr;
    }
    [[nodiscard]] explicit operator bool() const noexcept {
        return storage_ != nullptr;
    }
    [[nodiscard]] std::string_view body() const& RUVIA_LIFETIMEBOUND;
    std::string_view body() const&& = delete;
    [[nodiscard]] std::string_view sha1() const& RUVIA_LIFETIMEBOUND;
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
    friend struct detail::redis_orm_command_access;
    explicit redis_compiled_command(std::vector<std::string>&& arguments) noexcept :
        arguments_(std::move(arguments)) {}

    std::vector<std::string> arguments_;
};

class redis_block_wait final {
public:
    // Positive fractional milliseconds round up; values beyond the millisecond
    // range saturate. Non-positive waits must use an explicit policy instead.
    template <std::integral rep_type, typename period_type>
    [[nodiscard]] static redis_block_wait for_duration(std::chrono::duration<rep_type, period_type> duration) {
        if (duration <= std::chrono::duration<rep_type, period_type>::zero()) {
            throw std::invalid_argument("redis block duration must be greater than zero");
        }
        return redis_block_wait(saturating_duration_cast<std::chrono::milliseconds>(duration));
    }

    [[nodiscard]] static redis_block_wait for_duration(timeout_duration duration) {
        if (duration.value().count() <= 0) {
            throw std::invalid_argument("redis block duration must be greater than zero");
        }
        return redis_block_wait(ceil_milliseconds(duration.value()));
    }

    [[nodiscard]] static redis_block_wait indefinitely() noexcept {
        return redis_block_wait(std::nullopt);
    }

    [[nodiscard]] bool infinite() const noexcept {
        return !duration_.has_value();
    }

    // Canonical, safely converted Redis wire duration; absence means infinite.
    [[nodiscard]] std::optional<std::chrono::milliseconds> duration() const noexcept {
        return duration_;
    }

private:
    explicit redis_block_wait(std::optional<std::chrono::milliseconds> duration) noexcept :
        duration_(duration) {}

    std::optional<std::chrono::milliseconds> duration_;
};

struct redis_stream_read_view final {
    borrowed_text stream_{};
    borrowed_text id_{};
};

enum class redis_xread_group_acknowledgement_policy : std::uint8_t {
    track_pending,
    no_ack,
};

struct redis_positive_count_policy final {
    static constexpr std::uint64_t default_value = 1;
    static constexpr bool implicit_conversion = true;
    static constexpr const char* invalid_value_message = "Redis count must be in 1..9223372036854775807";

    template <std::integral integer_type>
    [[nodiscard]] static constexpr bool is_valid_value(integer_type value) noexcept {
        return std::cmp_greater(+value, 0) && std::in_range<std::int64_t>(+value);
    }
};

// Strictly positive Redis batch count in signed 64-bit wire range. Checked
// before narrowing so negative or zero inputs cannot wrap into huge counts.
class redis_positive_count final : public checked_integer<redis_positive_count, std::uint64_t, redis_positive_count_policy> {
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
    [[nodiscard]] static redis_set_expiration expires_after(timeout_duration duration) {
        if (duration.value().count() <= 0) {
            throw std::invalid_argument("redis set expiration must be greater than zero");
        }
        return redis_set_expiration(ceil_milliseconds(duration.value()));
    }

    [[nodiscard]] static redis_set_expiration keep_existing() noexcept {
        return redis_set_expiration(keep_existing_type{});
    }

    [[nodiscard]] std::optional<std::chrono::milliseconds> duration() const noexcept {
        if (const auto* ms = std::get_if<std::chrono::milliseconds>(&value_)) {
            return *ms;
        }
        return std::nullopt;
    }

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
template <typename>
class redis_typed_direct_sink;
}  // namespace detail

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
    template <typename>
    friend class detail::redis_typed_direct_sink;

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
    template <typename>
    friend class detail::redis_typed_direct_sink;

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

template <std::floating_point t_type>
[[nodiscard]] constexpr std::optional<t_type> redis_special_float(std::string_view text) noexcept {
    if (text == "inf" || text == "+inf") {
        return std::numeric_limits<t_type>::infinity();
    }
    if (text == "-inf") {
        return -std::numeric_limits<t_type>::infinity();
    }
    if (text == "nan") {
        return std::numeric_limits<t_type>::quiet_NaN();
    }
    return std::nullopt;
}

template <text_scalar t_type, typename number_type>
[[nodiscard]] tl::expected<t_type, conversion_error> try_redis_number(number_type value) {
    using enum conversion_error::code_type;
    if constexpr (std::same_as<number_type, bool>) {
        if constexpr (std::same_as<t_type, bool>) {
            return value;
        } else {
            return tl::unexpected(conversion_error(invalid_format, "redis boolean cannot convert to requested scalar"));
        }
    } else if constexpr (std::same_as<number_type, std::int64_t>) {
        if constexpr (std::same_as<t_type, bool>) {
            if (value != 0 && value != 1) {
                return tl::unexpected(conversion_error(invalid_format, "redis integer is not a boolean"));
            }
            return value != 0;
        } else if constexpr (standard_integer<t_type>) {
            if (!std::in_range<t_type>(value)) {
                return tl::unexpected(conversion_error(out_of_range, "redis integer is out of range"));
            }
            return static_cast<t_type>(value);
        } else if constexpr (std::floating_point<t_type>) {
            return static_cast<t_type>(value);
        } else {
            return tl::unexpected(conversion_error(invalid_format, "redis integer cannot convert to requested scalar"));
        }
    } else if constexpr (std::floating_point<t_type>) {
        if constexpr (std::same_as<t_type, float>) {
            if (std::isfinite(value) && (value < std::numeric_limits<float>::lowest() || value > (std::numeric_limits<float>::max)())) {
                return tl::unexpected(conversion_error(out_of_range, "redis double is out of float range"));
            }
            const auto narrowed = static_cast<float>(value);
            if (narrowed == 0.0F && value != 0.0) {
                return tl::unexpected(conversion_error(out_of_range, "redis double is out of float range"));
            }
            return narrowed;
        } else {
            return static_cast<t_type>(value);
        }
    } else {
        return tl::unexpected(conversion_error(invalid_format, "redis double cannot convert to non-floating scalar"));
    }
}

}  // namespace detail

enum class redis_error_kind : std::uint8_t {
    wrong_type,
    no_script,
    moved,
    ask,
    no_auth,
    oom,
    readonly,
    busy_group,
    no_group,
    timeout,
    connection_lost,
    protocol_mismatch,
    other,
};

struct redis_error_info final {
    redis_error_kind kind_{redis_error_kind::other};
    std::string_view server_prefix_{};
};

class redis_error final : public std::system_error {
public:
    redis_error(backend_error_code code, std::string_view message);
    redis_error(backend_error_code code, std::string_view message, redis_error_info info);

    redis_error(const redis_error&) noexcept = default;
    redis_error(redis_error&&) noexcept = default;
    redis_error& operator=(const redis_error&) noexcept = default;
    redis_error& operator=(redis_error&&) noexcept = default;

    [[nodiscard]] redis_error_kind kind() const noexcept {
        return kind_;
    }

    [[nodiscard]] std::optional<std::string_view> server_prefix() const& noexcept RUVIA_LIFETIMEBOUND {
        if (server_prefix_ == nullptr || server_prefix_->empty()) {
            return std::nullopt;
        }
        return *server_prefix_;
    }
    std::optional<std::string_view> server_prefix() const&& = delete;

private:
    redis_error_kind kind_{redis_error_kind::other};
    std::shared_ptr<const std::string> server_prefix_;
};

class redis_value final {
public:
    enum class kind_type : std::uint8_t {
        null,
        boolean,
        integer,
        double_,
        big_number,
        simple_string,
        bulk_string,
        verbatim_string,
        array,
        map,
        set,
        pushed,
        error_reply,
    };

    redis_value() noexcept;
    redis_value(const redis_value& other);
    redis_value& operator=(const redis_value& other);
    redis_value(redis_value&& other) noexcept;
    redis_value& operator=(redis_value&& other) noexcept;
    ~redis_value();

    [[nodiscard]] kind_type kind() const noexcept;
    [[nodiscard]] bool is_null() const noexcept {
        return kind() == kind_type::null;
    }
    [[nodiscard]] bool is_boolean() const noexcept {
        return kind() == kind_type::boolean;
    }
    [[nodiscard]] bool is_integer() const noexcept {
        return kind() == kind_type::integer;
    }
    [[nodiscard]] bool is_double() const noexcept {
        return kind() == kind_type::double_;
    }
    [[nodiscard]] bool is_big_number() const noexcept {
        return kind() == kind_type::big_number;
    }
    [[nodiscard]] bool is_simple_string() const noexcept {
        return kind() == kind_type::simple_string;
    }
    [[nodiscard]] bool is_bulk_string() const noexcept {
        return kind() == kind_type::bulk_string;
    }
    [[nodiscard]] bool is_verbatim_string() const noexcept {
        return kind() == kind_type::verbatim_string;
    }
    [[nodiscard]] bool is_string() const noexcept {
        const auto current = kind();
        return current == kind_type::simple_string || current == kind_type::bulk_string || current == kind_type::verbatim_string;
    }
    [[nodiscard]] bool is_array() const noexcept {
        return kind() == kind_type::array;
    }
    [[nodiscard]] bool is_map() const noexcept {
        return kind() == kind_type::map;
    }
    [[nodiscard]] bool is_set() const noexcept {
        return kind() == kind_type::set;
    }
    [[nodiscard]] bool is_pushed() const noexcept {
        return kind() == kind_type::pushed;
    }
    [[nodiscard]] bool is_error() const noexcept {
        return kind() == kind_type::error_reply;
    }

    [[nodiscard]] bool boolean() const;
    [[nodiscard]] std::int64_t integer() const;
    [[nodiscard]] double double_value() const;
    [[nodiscard]] std::string_view big_number() const& RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::string_view big_number() const&& = delete;
    [[nodiscard]] std::string take_big_number() &&;
    [[nodiscard]] std::string_view string() const& RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::string_view string() const&& = delete;
    [[nodiscard]] std::string take_string() &&;
    [[nodiscard]] std::optional<byte_view> raw_bytes() const& noexcept RUVIA_LIFETIMEBOUND {
        if (is_big_number()) {
            return as_bytes(big_number());
        }
        if (is_string()) {
            return as_bytes(string());
        }
        return std::nullopt;
    }
    std::optional<byte_view> raw_bytes() const&& = delete;
    [[nodiscard]] std::string_view verbatim_format() const& RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::string_view verbatim_format() const&& = delete;
    [[nodiscard]] std::string_view error() const& RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::string_view error() const&& = delete;
    [[nodiscard]] std::string take_error() &&;
    [[nodiscard]] std::span<const redis_value> array() const& RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::span<const redis_value> array() const&& = delete;
    [[nodiscard]] std::vector<redis_value> take_array() &&;
    [[nodiscard]] std::span<const redis_map_entry> map() const& RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::span<const redis_map_entry> map() const&& = delete;
    [[nodiscard]] std::vector<redis_map_entry> take_map() &&;
    [[nodiscard]] std::span<const redis_value> set() const& RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::span<const redis_value> set() const&& = delete;
    [[nodiscard]] std::vector<redis_value> take_set() &&;
    [[nodiscard]] std::span<const redis_value> pushed() const& RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::span<const redis_value> pushed() const&& = delete;
    [[nodiscard]] std::vector<redis_value> take_pushed() &&;

    template <text_scalar t_type>
        requires(!std::same_as<t_type, std::string_view>)
    [[nodiscard]] tl::expected<std::optional<t_type>, conversion_error> try_as() const& {
        using expected_type = tl::expected<std::optional<t_type>, conversion_error>;
        if (is_null()) {
            return expected_type(tl::in_place, std::nullopt);
        }
        const auto convert = [this]() -> tl::expected<t_type, conversion_error> {
            if (is_boolean()) {
                return detail::try_redis_number<t_type>(boolean());
            }
            if (is_integer()) {
                return detail::try_redis_number<t_type>(integer());
            }
            if (is_double()) {
                return detail::try_redis_number<t_type>(double_value());
            }
            if (is_big_number() || is_string()) {
                const auto text = is_big_number() ? big_number() : string();
                if constexpr (std::floating_point<t_type>) {
                    if (const auto special = detail::redis_special_float<t_type>(text)) {
                        return *special;
                    }
                }
                return detail::try_convert_text<t_type>(text);
            }
            return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "redis reply kind cannot convert to requested scalar"));
        };
        auto parsed = convert();
        if (!parsed) {
            return tl::unexpected(std::move(parsed).error());
        }
        return expected_type(tl::in_place, std::move(*parsed));
    }
    template <std::same_as<std::string_view> t_type>
    [[nodiscard]] tl::expected<std::optional<t_type>, conversion_error> try_as() const& RUVIA_LIFETIMEBOUND {
        using expected_type = tl::expected<std::optional<t_type>, conversion_error>;
        if (is_null()) {
            return expected_type(tl::in_place, std::nullopt);
        }
        if (is_big_number()) {
            return expected_type(tl::in_place, big_number());
        }
        if (is_string()) {
            return expected_type(tl::in_place, string());
        }
        return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "redis reply kind has no string view"));
    }
    template <std::same_as<byte_view> t_type>
    [[nodiscard]] tl::expected<std::optional<t_type>, conversion_error> try_as() const& RUVIA_LIFETIMEBOUND {
        using expected_type = tl::expected<std::optional<t_type>, conversion_error>;
        if (is_null()) {
            return expected_type(tl::in_place, std::nullopt);
        }
        if (const auto bytes = raw_bytes()) {
            return expected_type(tl::in_place, *bytes);
        }
        return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "redis reply kind has no byte view"));
    }
    template <text_scalar t_type>
    [[nodiscard]] tl::expected<std::optional<t_type>, conversion_error> try_as() const&& = delete;
    template <std::same_as<byte_view> t_type>
    [[nodiscard]] tl::expected<std::optional<t_type>, conversion_error> try_as() const&& = delete;

    template <text_scalar t_type>
        requires(!std::same_as<t_type, std::string_view>)
    [[nodiscard]] std::optional<t_type> as() const& {
        auto decoded = try_as<t_type>();
        if (!decoded) {
            throw decoded.error();
        }
        return std::move(*decoded);
    }
    template <std::same_as<std::string_view> t_type>
    [[nodiscard]] std::optional<t_type> as() const& RUVIA_LIFETIMEBOUND {
        auto decoded = try_as<t_type>();
        if (!decoded) {
            throw decoded.error();
        }
        return *decoded;
    }
    template <std::same_as<byte_view> t_type>
    [[nodiscard]] std::optional<t_type> as() const& RUVIA_LIFETIMEBOUND {
        auto decoded = try_as<t_type>();
        if (!decoded) {
            throw decoded.error();
        }
        return *decoded;
    }
    template <text_scalar t_type>
    [[nodiscard]] std::optional<t_type> as() const&& = delete;
    template <std::same_as<byte_view> t_type>
    [[nodiscard]] std::optional<t_type> as() const&& = delete;

    friend bool operator==(const redis_value& left, const redis_value& right);

private:
    friend class detail::redis_pool;
    friend struct detail::redis_types_access;
    friend struct redis_map_entry;

    struct big_number_node final {
        std::string value_;
        [[nodiscard]] friend bool operator==(const big_number_node&, const big_number_node&) = default;
    };
    struct simple_string_node final {
        std::string value_;
        [[nodiscard]] friend bool operator==(const simple_string_node&, const simple_string_node&) = default;
    };
    struct bulk_string_node final {
        std::string value_;
        [[nodiscard]] friend bool operator==(const bulk_string_node&, const bulk_string_node&) = default;
    };
    struct verbatim_string_node final {
        std::array<char, 3> format_{'t', 'x', 't'};
        std::string value_{};
        [[nodiscard]] friend bool operator==(const verbatim_string_node&, const verbatim_string_node&) = default;
    };
    struct error_node final {
        std::string message_;
        [[nodiscard]] friend bool operator==(const error_node&, const error_node&) = default;
    };
    struct array_tag final {};
    struct set_tag final {};
    struct pushed_tag final {};

    struct vector_node_storage {
        std::vector<redis_value> items_;
        vector_node_storage() noexcept = default;
        explicit vector_node_storage(std::size_t capacity);
        vector_node_storage(const vector_node_storage&);
        vector_node_storage(vector_node_storage&&) noexcept;
        vector_node_storage& operator=(const vector_node_storage&);
        vector_node_storage& operator=(vector_node_storage&&) noexcept;
        ~vector_node_storage();
    };

    template <typename tag_type>
    class vector_node final : public vector_node_storage {
    public:
        using vector_node_storage::vector_node_storage;
        vector_node() noexcept = default;
    };
    using array_node = vector_node<array_tag>;
    using set_node = vector_node<set_tag>;
    using pushed_node = vector_node<pushed_tag>;

    struct map_node final {
        std::vector<redis_map_entry> entries_;
        map_node() noexcept = default;
        explicit map_node(std::size_t capacity);
        map_node(const map_node&);
        map_node(map_node&&) noexcept;
        map_node& operator=(const map_node&);
        map_node& operator=(map_node&&) noexcept;
        ~map_node();
    };

    using storage_type = std::variant<
        std::monostate,
        bool,
        std::int64_t,
        double,
        big_number_node,
        simple_string_node,
        bulk_string_node,
        verbatim_string_node,
        error_node,
        array_node,
        set_node,
        pushed_node,
        map_node>;

    [[nodiscard]] static redis_value null_value() noexcept;
    [[nodiscard]] static redis_value boolean_value(bool value) noexcept;
    [[nodiscard]] static redis_value integer_value(std::int64_t value) noexcept;
    [[nodiscard]] static redis_value double_value_of(double value) noexcept;
    [[nodiscard]] static redis_value big_number_value(std::string_view value);
    [[nodiscard]] static redis_value simple_string_value(std::string_view value);
    [[nodiscard]] static redis_value bulk_string_value(std::string_view value);
    [[nodiscard]] static redis_value verbatim_string_value(std::array<char, 3> format, std::string_view value);
    [[nodiscard]] static redis_value error_value(std::string_view value);
    [[nodiscard]] static redis_value array_value(std::size_t capacity);
    [[nodiscard]] static redis_value set_value(std::size_t capacity);
    [[nodiscard]] static redis_value pushed_value(std::size_t capacity);
    [[nodiscard]] static redis_value map_value(std::size_t capacity);

    storage_type storage_;
};

struct redis_map_entry final {
    redis_value key_;
    redis_value value_;

    friend bool operator==(const redis_map_entry& left, const redis_map_entry& right);
};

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

}  // namespace ruvia

#endif  // RUVIA_ENABLE_REDIS
