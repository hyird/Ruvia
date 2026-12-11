#pragma once

#ifdef RUVIA_ENABLE_REDIS

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <limits>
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
#include "ruvia/function_ref.h"
#include "ruvia/ip_address.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/model_value.h"
#include "ruvia/operation_interrupt.h"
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
struct redis_map_entry;
class redis_key_value;
class redis_scored_value;
class redis_transaction_queue;
class redis_watched_transaction;

class redis_search_mapping;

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
    friend class redis_search_mapping;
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

}  // namespace detail

class redis_error final : public std::system_error {
public:
    redis_error(backend_error_code code, std::string_view message);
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
        if (is_boolean()) {
            if constexpr (std::is_same_v<t_type, bool>) {
                return expected_type(tl::in_place, boolean());
            } else {
                return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "redis boolean cannot convert to requested scalar"));
            }
        }
        if (is_integer()) {
            const auto value = integer();
            if constexpr (std::is_same_v<t_type, bool>) {
                if (value == 0) {
                    return expected_type(tl::in_place, false);
                }
                if (value == 1) {
                    return expected_type(tl::in_place, true);
                }
                return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "redis integer is not a boolean"));
            } else if constexpr (detail::is_model_integer<t_type>) {
                if (!std::in_range<t_type>(value)) {
                    return tl::unexpected(conversion_error(conversion_error::code_type::out_of_range, "redis integer is out of range"));
                }
                return expected_type(tl::in_place, static_cast<t_type>(value));
            } else if constexpr (std::is_floating_point_v<t_type>) {
                return expected_type(tl::in_place, static_cast<t_type>(value));
            } else {
                return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "redis integer cannot convert to requested scalar"));
            }
        }
        if (is_double()) {
            if constexpr (std::is_floating_point_v<t_type>) {
                const double value = double_value();
                if constexpr (std::is_same_v<t_type, float>) {
                    if (std::isfinite(value) && (value < static_cast<double>(std::numeric_limits<float>::lowest()) || value > static_cast<double>((std::numeric_limits<float>::max)()))) {
                        return tl::unexpected(conversion_error(conversion_error::code_type::out_of_range, "redis double is out of float range"));
                    }
                }
                return expected_type(tl::in_place, static_cast<t_type>(value));
            } else {
                return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "redis double cannot convert to non-floating scalar"));
            }
        }
        if (is_big_number()) {
            auto parsed = detail::try_convert_text<t_type>(big_number());
            if (!parsed) {
                return tl::unexpected(std::move(parsed).error());
            }
            return expected_type(tl::in_place, std::move(*parsed));
        }
        if (is_string()) {
            auto parsed = detail::try_convert_text<t_type>(string());
            if (!parsed) {
                return tl::unexpected(std::move(parsed).error());
            }
            return expected_type(tl::in_place, std::move(*parsed));
        }
        return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "redis reply kind cannot convert to requested scalar"));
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
    template <text_scalar t_type>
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
    template <text_scalar t_type>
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
    struct array_node final {
        std::vector<redis_value> items_;
        array_node() noexcept = default;
        explicit array_node(std::size_t capacity);
        array_node(const array_node&);
        array_node(array_node&&) noexcept;
        array_node& operator=(const array_node&);
        array_node& operator=(array_node&&) noexcept;
        ~array_node();
    };
    struct set_node final {
        std::vector<redis_value> items_;
        set_node() noexcept = default;
        explicit set_node(std::size_t capacity);
        set_node(const set_node&);
        set_node(set_node&&) noexcept;
        set_node& operator=(const set_node&);
        set_node& operator=(set_node&&) noexcept;
        ~set_node();
    };
    struct pushed_node final {
        std::vector<redis_value> items_;
        pushed_node() noexcept = default;
        explicit pushed_node(std::size_t capacity);
        pushed_node(const pushed_node&);
        pushed_node(pushed_node&&) noexcept;
        pushed_node& operator=(const pushed_node&);
        pushed_node& operator=(pushed_node&&) noexcept;
        ~pushed_node();
    };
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

class redis_executor;
class request_io_metrics;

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

namespace detail {
class redis_client_runtime;
class redis_client_state;
class redis_subscription_connection;
class redis_subscription_set;
[[nodiscard]] redis_executor redis_from_services(ruvia::const_worker_services services);
[[nodiscard]] redis_executor redis_from_services(ruvia::const_worker_services services, std::string_view alias);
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
[[nodiscard]] redis_owned_command make_owned_redis_command(std::span<const std::string> args);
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

enum class redis_wire_token_kind : std::uint8_t {
    nil,
    boolean,
    integer,
    double_,
    big_number,
    simple_string,
    bulk_string,
    verbatim_string,
    error_reply,
    array,
    map,
    set,
    pushed,
};

struct redis_direct_token_parent final {
    redis_wire_token_kind kind_{redis_wire_token_kind::nil};
    std::size_t count_{0};
};

// Streaming reply consumer that unpacks RESP2/RESP3 tokens directly into a
// typed destination without allocating an intermediate redis_value tree.
class redis_direct_sink {
public:
    virtual ~redis_direct_sink() = default;
    virtual void reset() noexcept = 0;
    virtual void on_nil(std::size_t depth, std::size_t index, redis_direct_token_parent parent) = 0;
    virtual void on_boolean(bool value, std::size_t depth, std::size_t index, redis_direct_token_parent parent) = 0;
    virtual void on_integer(std::int64_t value, std::size_t depth, std::size_t index, redis_direct_token_parent parent) = 0;
    virtual void on_double(double value, std::string_view raw, std::size_t depth, std::size_t index, redis_direct_token_parent parent) = 0;
    virtual void on_string(redis_wire_token_kind kind, std::string_view text, std::size_t depth, std::size_t index, redis_direct_token_parent parent) = 0;
    virtual void on_container_begin(redis_wire_token_kind kind, std::size_t count, std::size_t depth, std::size_t index, redis_direct_token_parent parent) = 0;
};

template <typename t_type>
struct is_redis_optional : std::false_type {};
template <typename inner_type>
struct is_redis_optional<std::optional<inner_type>> : std::true_type {};
template <typename t_type>
inline constexpr bool is_redis_optional_v = is_redis_optional<t_type>::value;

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
struct is_redis_pair : std::false_type {};
template <typename first_type, typename second_type>
struct is_redis_pair<std::pair<first_type, second_type>> : std::true_type {};
template <>
struct is_redis_pair<redis_key_value> : std::true_type {};
template <typename t_type>
inline constexpr bool is_redis_pair_v = is_redis_pair<t_type>::value;

template <typename t_type>
struct redis_pair_traits;
template <typename first_type, typename second_type>
struct redis_pair_traits<std::pair<first_type, second_type>> final {
    using first_t = first_type;
    using second_t = second_type;
    [[nodiscard]] static std::pair<first_type, second_type> make(first_type&& first, second_type&& second) {
        return {std::move(first), std::move(second)};
    }
};
template <>
struct redis_pair_traits<redis_key_value> final {
    using first_t = std::string;
    using second_t = std::string;
    template <typename sink_access_type = redis_typed_direct_sink<redis_key_value>>
    [[nodiscard]] static redis_key_value make(std::string&& first, std::string&& second) {
        return sink_access_type::make_key_value(std::move(first), std::move(second));
    }
};

template <typename t_type>
concept redis_direct_scalar =
    (!std::is_void_v<t_type>) &&
    (!std::same_as<t_type, redis_value>) &&
    (!std::same_as<t_type, std::string_view>) &&
    (!std::same_as<t_type, borrowed_text>) &&
    (std::same_as<t_type, bool> ||
        is_model_integer<t_type> ||
        std::is_floating_point_v<t_type> ||
        std::same_as<t_type, std::string> ||
        text_scalar<t_type>);

template <typename t_type>
concept redis_direct_element =
    redis_direct_scalar<t_type> ||
    (is_redis_optional_v<t_type> && redis_direct_scalar<unwrap_redis_optional_t<t_type>>);

template <typename t_type>
concept redis_direct_pair_or_scored =
    (is_redis_pair_v<t_type> &&
        redis_direct_element<typename redis_pair_traits<t_type>::first_t> &&
        redis_direct_element<typename redis_pair_traits<t_type>::second_t>) ||
    std::same_as<t_type, redis_scored_value>;

template <typename t_type>
struct is_redis_vector : std::false_type {};
template <typename item_type, typename allocator_type>
struct is_redis_vector<std::vector<item_type, allocator_type>> : std::true_type {};
template <typename t_type>
inline constexpr bool is_redis_vector_v = is_redis_vector<t_type>::value;

template <typename t_type>
concept redis_direct_vector =
    is_redis_vector_v<t_type> &&
    (redis_direct_element<typename t_type::value_type> || redis_direct_pair_or_scored<typename t_type::value_type>);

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
    redis_direct_pair_or_scored<t_type> ||
    redis_direct_vector<t_type> ||
    redis_direct_associative_map<t_type>;

template <typename t_type>
concept redis_direct_unpackable =
    std::is_void_v<t_type> ||
    redis_direct_result_inner<t_type> ||
    (is_redis_optional_v<t_type> && redis_direct_result_inner<unwrap_redis_optional_t<t_type>>);

template <typename t_type>
[[nodiscard]] tl::expected<t_type, text_scalar_parse_error> parse_direct_floating(std::string_view raw) {
    if (raw == "inf" || raw == "+inf") {
        return std::numeric_limits<t_type>::infinity();
    }
    if (raw == "-inf") {
        return -std::numeric_limits<t_type>::infinity();
    }
    if (raw == "nan") {
        return std::numeric_limits<t_type>::quiet_NaN();
    }
    return parse_text_scalar<t_type>(raw);
}

[[nodiscard]] inline bool is_direct_string_kind(redis_wire_token_kind kind) noexcept {
    return kind == redis_wire_token_kind::simple_string || kind == redis_wire_token_kind::bulk_string || kind == redis_wire_token_kind::verbatim_string;
}

template <typename element_type>
auto decode_direct_nil_element() {
    if constexpr (is_redis_optional_v<element_type>) {
        return element_type(std::nullopt);
    } else {
        throw redis_error(backend_error_code::protocol_error, "unexpected nil redis reply");
    }
}

template <typename element_type>
auto decode_direct_boolean_element(bool value) {
    using scalar_type = unwrap_redis_optional_t<element_type>;
    if constexpr (std::is_same_v<scalar_type, bool>) {
        return element_type(value);
    } else {
        throw conversion_error(conversion_error::code_type::invalid_format, "redis boolean cannot convert to requested scalar");
    }
}

template <typename element_type>
auto decode_direct_integer_element(std::int64_t value) {
    using scalar_type = unwrap_redis_optional_t<element_type>;
    if constexpr (std::is_same_v<scalar_type, bool>) {
        if (value == 0) {
            return element_type(false);
        }
        if (value == 1) {
            return element_type(true);
        }
        throw conversion_error(conversion_error::code_type::invalid_format, "redis integer is not a boolean");
    } else if constexpr (is_model_integer<scalar_type>) {
        if (!std::in_range<scalar_type>(value)) {
            throw conversion_error(conversion_error::code_type::out_of_range, "redis integer is out of range");
        }
        return element_type(static_cast<scalar_type>(value));
    } else if constexpr (std::is_floating_point_v<scalar_type>) {
        return element_type(static_cast<scalar_type>(value));
    } else {
        throw redis_error(backend_error_code::protocol_error, "unexpected integer redis reply");
    }
}

template <typename element_type>
auto decode_direct_double_element(double value, std::string_view raw) {
    using scalar_type = unwrap_redis_optional_t<element_type>;
    if constexpr (std::is_floating_point_v<scalar_type>) {
        if (!raw.empty() && !std::isfinite(value)) {
            const auto parsed = parse_direct_floating<scalar_type>(raw);
            if (!parsed) {
                throw redis_error(backend_error_code::protocol_error, "invalid redis floating-point reply");
            }
            return element_type(*parsed);
        }
        if constexpr (std::is_same_v<scalar_type, float>) {
            if (std::isfinite(value) && (value < static_cast<double>(std::numeric_limits<float>::lowest()) || value > static_cast<double>((std::numeric_limits<float>::max)()))) {
                throw conversion_error(conversion_error::code_type::out_of_range, "redis double is out of float range");
            }
        }
        return element_type(static_cast<scalar_type>(value));
    } else {
        throw conversion_error(conversion_error::code_type::invalid_format, "redis double cannot convert to non-floating scalar");
    }
}

template <typename element_type>
[[nodiscard]] element_type decode_direct_string_element(redis_wire_token_kind kind, std::string_view text) {
    if (kind == redis_wire_token_kind::error_reply) {
        throw redis_error(backend_error_code::command_failed, text);
    }
    using scalar_type = unwrap_redis_optional_t<element_type>;
    if constexpr (std::is_same_v<scalar_type, std::string>) {
        if (is_direct_string_kind(kind) || kind == redis_wire_token_kind::big_number) {
            return element_type(std::string(text.data(), text.size()));
        }
        throw redis_error(backend_error_code::protocol_error, "redis reply is not a string");
    } else if constexpr (std::is_floating_point_v<scalar_type>) {
        if (is_direct_string_kind(kind) || kind == redis_wire_token_kind::big_number) {
            const auto parsed = parse_direct_floating<scalar_type>(text);
            if (!parsed) {
                throw make_text_scalar_conversion_error<scalar_type>(parsed.error());
            }
            return element_type(*parsed);
        }
        throw redis_error(backend_error_code::protocol_error, "redis reply is not numeric");
    } else {
        if (is_direct_string_kind(kind) || kind == redis_wire_token_kind::big_number) {
            return element_type(convert_text<scalar_type>(text));
        }
        throw redis_error(backend_error_code::protocol_error, "redis reply is not convertible to requested scalar");
    }
}

template <typename result_type>
class redis_typed_direct_sink final : public redis_direct_sink {
public:
    using unwrapped_type = unwrap_redis_optional_t<result_type>;
    static constexpr bool is_optional_result = is_redis_optional_v<result_type>;
    static constexpr std::size_t safe_reserve_limit = 4096;

    [[nodiscard]] static redis_key_value make_key_value(std::string&& key, std::string&& value) noexcept {
        return redis_key_value(std::move(key), std::move(value));
    }
    [[nodiscard]] static redis_scored_value make_scored_value(std::string&& value, double score) noexcept {
        return redis_scored_value(std::move(value), score);
    }

    void reset() noexcept override {
        if constexpr (!std::is_void_v<result_type>) {
            value_.reset();
        }
        received_root_ = false;
        completed_ = false;
        expected_top_count_ = 0;
        seen_top_count_ = 0;
        if constexpr (is_redis_vector_v<unwrapped_type>) {
            if constexpr (redis_direct_pair_or_scored<typename unwrapped_type::value_type>) {
                nested_pair_mode_ = false;
                pending_key_.reset();
            }
        } else if constexpr (redis_direct_pair_or_scored<unwrapped_type> || redis_direct_associative_map<unwrapped_type>) {
            pending_key_.reset();
        }
    }

    void on_nil(std::size_t depth, std::size_t index, redis_direct_token_parent) override {
        if (depth == 0) {
            received_root_ = true;
            if constexpr (is_optional_result) {
                value_.emplace(std::nullopt);
                completed_ = true;
                return;
            } else if constexpr (std::is_void_v<result_type>) {
                completed_ = true;
                return;
            } else {
                throw redis_error(backend_error_code::protocol_error, "unexpected nil redis reply");
            }
        }
        if constexpr (!std::is_void_v<result_type>) {
            accept_vector_element_or_pair(depth, index, []<typename element_type> {
                return decode_direct_nil_element<element_type>();
            });
        }
    }

    void on_boolean(bool value, std::size_t depth, std::size_t index, redis_direct_token_parent) override {
        const auto decode = [value]<typename element_type> {
            return decode_direct_boolean_element<element_type>(value);
        };
        if (depth == 0) {
            received_root_ = true;
            if constexpr (std::is_void_v<result_type>) {
                completed_ = true;
                return;
            } else if constexpr (redis_direct_scalar<unwrapped_type>) {
                accept_root_element(decode);
                return;
            } else {
                throw redis_error(backend_error_code::protocol_error, "unexpected boolean redis reply");
            }
        }
        if constexpr (!std::is_void_v<result_type>) {
            accept_vector_element_or_pair(depth, index, decode);
        }
    }

    void on_integer(std::int64_t value, std::size_t depth, std::size_t index, redis_direct_token_parent) override {
        const auto decode = [value]<typename element_type> {
            return decode_direct_integer_element<element_type>(value);
        };
        if (depth == 0) {
            received_root_ = true;
            if constexpr (std::is_void_v<result_type>) {
                completed_ = true;
                return;
            } else if constexpr (redis_direct_scalar<unwrapped_type>) {
                accept_root_element(decode);
                return;
            } else {
                throw redis_error(backend_error_code::protocol_error, "unexpected integer redis reply");
            }
        }
        if constexpr (!std::is_void_v<result_type>) {
            accept_vector_element_or_pair(depth, index, decode);
        }
    }

    void on_double(double value, std::string_view raw, std::size_t depth, std::size_t index, redis_direct_token_parent) override {
        const auto decode = [value, raw]<typename element_type> {
            return decode_direct_double_element<element_type>(value, raw);
        };
        if (depth == 0) {
            received_root_ = true;
            if constexpr (std::is_void_v<result_type>) {
                completed_ = true;
                return;
            } else if constexpr (redis_direct_scalar<unwrapped_type>) {
                accept_root_element(decode);
                return;
            } else {
                throw redis_error(backend_error_code::protocol_error, "unexpected double redis reply");
            }
        }
        if constexpr (!std::is_void_v<result_type>) {
            accept_vector_element_or_pair(depth, index, decode);
        }
    }

    void on_string(redis_wire_token_kind kind, std::string_view text, std::size_t depth, std::size_t index, redis_direct_token_parent) override {
        if (kind == redis_wire_token_kind::error_reply) {
            throw redis_error(backend_error_code::command_failed, text);
        }
        const auto decode = [kind, text]<typename element_type> {
            return decode_direct_string_element<element_type>(kind, text);
        };
        if (depth == 0) {
            received_root_ = true;
            if constexpr (std::is_void_v<result_type>) {
                completed_ = true;
                return;
            } else if constexpr (redis_direct_scalar<unwrapped_type>) {
                accept_root_element(decode);
                return;
            } else {
                throw redis_error(backend_error_code::protocol_error, "unexpected string redis reply");
            }
        }
        if constexpr (!std::is_void_v<result_type>) {
            accept_vector_element_or_pair(depth, index, decode);
        }
    }

    void on_container_begin(redis_wire_token_kind kind, std::size_t count, std::size_t depth, std::size_t, redis_direct_token_parent) override {
        if (depth == 0) {
            received_root_ = true;
            if constexpr (std::is_void_v<result_type>) {
                completed_ = true;
                return;
            } else if constexpr (redis_direct_scalar<unwrapped_type>) {
                throw redis_error(backend_error_code::protocol_error, "unexpected container for scalar redis reply");
            } else if constexpr (is_redis_vector_v<unwrapped_type>) {
                using item_type = typename unwrapped_type::value_type;
                if constexpr (redis_direct_pair_or_scored<item_type>) {
                    if (kind != redis_wire_token_kind::array && kind != redis_wire_token_kind::map && kind != redis_wire_token_kind::set && kind != redis_wire_token_kind::pushed) {
                        throw redis_error(backend_error_code::protocol_error, "unexpected redis reply container");
                    }
                    if (kind == redis_wire_token_kind::map && (count % 2) != 0) {
                        throw redis_error(backend_error_code::protocol_error, "unexpected redis map entry count");
                    }
                } else {
                    if (kind != redis_wire_token_kind::array && kind != redis_wire_token_kind::set && kind != redis_wire_token_kind::pushed) {
                        throw redis_error(backend_error_code::protocol_error, "unexpected redis array reply");
                    }
                }
                value_.emplace(unwrapped_type{});
                unwrap_storage().reserve((std::min)(count, safe_reserve_limit));
                expected_top_count_ = count;
                seen_top_count_ = 0;
                completed_ = (count == 0);
                return;
            } else if constexpr (redis_direct_pair_or_scored<unwrapped_type>) {
                if (count != 2 || (kind != redis_wire_token_kind::array && kind != redis_wire_token_kind::map && kind != redis_wire_token_kind::set && kind != redis_wire_token_kind::pushed)) {
                    throw redis_error(backend_error_code::protocol_error, "unexpected redis pair reply");
                }
                expected_top_count_ = 2;
                seen_top_count_ = 0;
                return;
            } else if constexpr (redis_direct_associative_map<unwrapped_type>) {
                if ((count % 2) != 0 || (kind != redis_wire_token_kind::map && kind != redis_wire_token_kind::array && kind != redis_wire_token_kind::pushed && kind != redis_wire_token_kind::set)) {
                    throw redis_error(backend_error_code::protocol_error, "unexpected redis map reply");
                }
                value_.emplace(unwrapped_type{});
                expected_top_count_ = count;
                seen_top_count_ = 0;
                completed_ = (count == 0);
                return;
            }
        }
        if constexpr (!std::is_void_v<result_type>) {
            if constexpr (is_redis_vector_v<unwrapped_type>) {
                using item_type = typename unwrapped_type::value_type;
                if constexpr (redis_direct_pair_or_scored<item_type>) {
                    if (depth == 1 && count == 2 && (kind == redis_wire_token_kind::array || kind == redis_wire_token_kind::set || kind == redis_wire_token_kind::pushed)) {
                        if (seen_top_count_ == 0) {
                            nested_pair_mode_ = true;
                        }
                        if (!nested_pair_mode_) {
                            throw redis_error(backend_error_code::protocol_error, "unexpected nested pair inside flat redis reply");
                        }
                        ++seen_top_count_;
                        return;
                    }
                }
            }
            throw redis_error(backend_error_code::protocol_error, "unexpected nested container in redis reply");
        }
    }

    [[nodiscard]] result_type take_result() {
        if (!received_root_ || !completed_) {
            throw redis_error(backend_error_code::protocol_error, "incomplete redis reply for typed command");
        }
        if constexpr (!std::is_void_v<result_type>) {
            if (!value_.has_value()) {
                throw redis_error(backend_error_code::protocol_error, "missing decoded redis reply");
            }
            return std::move(*value_);
        }
    }

private:
    struct empty_slot final {};
    struct empty_pair_key final {};

    [[nodiscard]] auto& unwrap_storage() noexcept {
        if constexpr (is_optional_result) {
            return **value_;
        } else {
            return *value_;
        }
    }

    static auto make_pending_key_slot() {
        if constexpr (is_redis_vector_v<unwrapped_type>) {
            using item_type = typename unwrapped_type::value_type;
            if constexpr (std::same_as<item_type, redis_scored_value>) {
                return std::optional<std::string>{};
            } else if constexpr (redis_direct_pair_or_scored<item_type>) {
                return std::optional<typename redis_pair_traits<item_type>::first_t>{};
            } else {
                return empty_pair_key{};
            }
        } else if constexpr (std::same_as<unwrapped_type, redis_scored_value>) {
            return std::optional<std::string>{};
        } else if constexpr (redis_direct_pair_or_scored<unwrapped_type>) {
            return std::optional<typename redis_pair_traits<unwrapped_type>::first_t>{};
        } else if constexpr (redis_direct_associative_map<unwrapped_type>) {
            return std::optional<typename unwrapped_type::key_type>{};
        } else {
            return empty_pair_key{};
        }
    }

    template <typename element_type>
    static void accept_decoded_element(const auto& decode, auto&& accept) {
        // Unsupported token/type combinations only throw and deduce void.
        if constexpr (std::is_void_v<decltype(decode.template operator()<element_type>())>) {
            decode.template operator()<element_type>();
        } else {
            accept(decode.template operator()<element_type>());
        }
    }

    void accept_root_element(const auto& decode) {
        accept_decoded_element<unwrapped_type>(decode, [this](auto&& element) {
            value_.emplace(std::move(element));
            completed_ = true;
        });
    }

    void advance_top_element() noexcept {
        ++seen_top_count_;
        if (seen_top_count_ == expected_top_count_) {
            completed_ = true;
        }
    }

    void accept_vector_element_or_pair(std::size_t depth, std::size_t index, const auto& decode) {
        if constexpr (is_redis_vector_v<unwrapped_type>) {
            using item_type = typename unwrapped_type::value_type;
            if constexpr (redis_direct_element<item_type>) {
                if (depth != 1) {
                    throw redis_error(backend_error_code::protocol_error, "unexpected nesting in redis vector reply");
                }
                accept_decoded_element<item_type>(decode, [this](item_type&& element) {
                    unwrap_storage().push_back(std::move(element));
                    advance_top_element();
                });
                return;
            } else if constexpr (std::same_as<item_type, redis_scored_value>) {
                if (depth == 1) {
                    if (nested_pair_mode_) {
                        throw redis_error(backend_error_code::protocol_error, "unexpected scalar inside nested scored pair reply");
                    }
                    if ((expected_top_count_ % 2) != 0) {
                        throw redis_error(backend_error_code::protocol_error, "unexpected odd element count in redis scored reply");
                    }
                    if ((index % 2) == 0) {
                        accept_decoded_element<std::string>(decode, [this](std::string&& key) {
                            pending_key_.emplace(std::move(key));
                            advance_top_element();
                        });
                    } else {
                        accept_decoded_element<double>(decode, [this](double score) {
                            unwrap_storage().push_back(make_scored_value(std::move(*pending_key_), score));
                            pending_key_.reset();
                            advance_top_element();
                        });
                    }
                } else if (depth == 2 && nested_pair_mode_) {
                    if (index == 0) {
                        accept_decoded_element<std::string>(decode, [this](std::string&& key) {
                            pending_key_.emplace(std::move(key));
                        });
                    } else if (index == 1) {
                        accept_decoded_element<double>(decode, [this](double score) {
                            unwrap_storage().push_back(make_scored_value(std::move(*pending_key_), score));
                            pending_key_.reset();
                            if (seen_top_count_ == expected_top_count_) {
                                completed_ = true;
                            }
                        });
                    } else {
                        throw redis_error(backend_error_code::protocol_error, "unexpected extra field in scored pair");
                    }
                } else {
                    throw redis_error(backend_error_code::protocol_error, "unexpected nesting in scored redis reply");
                }
                return;
            } else if constexpr (redis_direct_pair_or_scored<item_type>) {
                using key_t = typename redis_pair_traits<item_type>::first_t;
                using val_t = typename redis_pair_traits<item_type>::second_t;
                if (depth == 1) {
                    if (nested_pair_mode_) {
                        throw redis_error(backend_error_code::protocol_error, "unexpected scalar inside nested pair reply");
                    }
                    if ((expected_top_count_ % 2) != 0) {
                        throw redis_error(backend_error_code::protocol_error, "unexpected odd element count in redis key-value reply");
                    }
                    if ((index % 2) == 0) {
                        accept_decoded_element<key_t>(decode, [this](key_t&& key) {
                            pending_key_.emplace(std::move(key));
                            advance_top_element();
                        });
                    } else {
                        accept_decoded_element<val_t>(decode, [this](val_t&& val) {
                            unwrap_storage().push_back(redis_pair_traits<item_type>::make(std::move(*pending_key_), std::move(val)));
                            pending_key_.reset();
                            advance_top_element();
                        });
                    }
                } else if (depth == 2 && nested_pair_mode_) {
                    if (index == 0) {
                        accept_decoded_element<key_t>(decode, [this](key_t&& key) {
                            pending_key_.emplace(std::move(key));
                        });
                    } else if (index == 1) {
                        accept_decoded_element<val_t>(decode, [this](val_t&& val) {
                            unwrap_storage().push_back(redis_pair_traits<item_type>::make(std::move(*pending_key_), std::move(val)));
                            pending_key_.reset();
                            if (seen_top_count_ == expected_top_count_) {
                                completed_ = true;
                            }
                        });
                    } else {
                        throw redis_error(backend_error_code::protocol_error, "unexpected extra field in pair");
                    }
                } else {
                    throw redis_error(backend_error_code::protocol_error, "unexpected nesting in pair redis reply");
                }
                return;
            }
        } else if constexpr (std::same_as<unwrapped_type, redis_scored_value>) {
            if (depth != 1 || index > 1) {
                throw redis_error(backend_error_code::protocol_error, "unexpected scored reply layout");
            }
            if (index == 0) {
                accept_decoded_element<std::string>(decode, [this](std::string&& key) {
                    pending_key_.emplace(std::move(key));
                    ++seen_top_count_;
                });
            } else {
                accept_decoded_element<double>(decode, [this](double score) {
                    value_.emplace(make_scored_value(std::move(*pending_key_), score));
                    pending_key_.reset();
                    ++seen_top_count_;
                    completed_ = true;
                });
            }
        } else if constexpr (redis_direct_pair_or_scored<unwrapped_type>) {
            using key_t = typename redis_pair_traits<unwrapped_type>::first_t;
            using val_t = typename redis_pair_traits<unwrapped_type>::second_t;
            if (depth != 1 || index > 1) {
                throw redis_error(backend_error_code::protocol_error, "unexpected pair reply layout");
            }
            if (index == 0) {
                accept_decoded_element<key_t>(decode, [this](key_t&& key) {
                    pending_key_.emplace(std::move(key));
                    ++seen_top_count_;
                });
            } else {
                accept_decoded_element<val_t>(decode, [this](val_t&& val) {
                    value_.emplace(redis_pair_traits<unwrapped_type>::make(std::move(*pending_key_), std::move(val)));
                    pending_key_.reset();
                    ++seen_top_count_;
                    completed_ = true;
                });
            }
        } else if constexpr (redis_direct_associative_map<unwrapped_type>) {
            using key_t = typename unwrapped_type::key_type;
            using val_t = typename unwrapped_type::mapped_type;
            if (depth != 1) {
                throw redis_error(backend_error_code::protocol_error, "unexpected nesting in redis map reply");
            }
            if ((index % 2) == 0) {
                accept_decoded_element<key_t>(decode, [this](key_t&& key) {
                    pending_key_.emplace(std::move(key));
                    advance_top_element();
                });
            } else {
                accept_decoded_element<val_t>(decode, [this](val_t&& val) {
                    unwrap_storage().emplace(std::move(*pending_key_), std::move(val));
                    pending_key_.reset();
                    advance_top_element();
                });
            }
        } else {
            throw redis_error(backend_error_code::protocol_error, "unexpected item in redis reply");
        }
    }

    using slot_storage_type = std::conditional_t<std::is_void_v<result_type>, empty_slot, std::optional<result_type>>;
    slot_storage_type value_{};
    bool received_root_{false};
    bool completed_{false};
    std::size_t expected_top_count_{0};
    std::size_t seen_top_count_{0};
    bool nested_pair_mode_{false};
    decltype(make_pending_key_slot()) pending_key_{};
};

class redis_watched_session;

enum class redis_pooled_admission_kind : std::uint8_t {
    ordinary,
    blocking_pool,
};

[[nodiscard]] redis_pooled_admission_kind classify_redis_pooled_command(std::span<const std::string_view> args);
void require_bounded_redis_wait(const operation_options& options, const char* message);
void validate_redis_watched_command(std::span<const std::string_view> args);
[[nodiscard]] redis_owned_command make_redis_watch_command(std::span<const std::string_view> keys);
[[nodiscard]] redis_owned_command make_redis_watch_command(std::span<const std::string> keys);

[[nodiscard]] task<void> run_redis_direct_pool_command(
    redis_pool& pool,
    redis_owned_command command,
    redis_direct_sink& sink,
    operation_options options,
    stop_token request_stop,
    request_io_metrics* io_metrics);

[[nodiscard]] operation_scope& watched_session_scope(redis_watched_session& session) noexcept;
[[nodiscard]] task<redis_value> run_redis_watched_session_raw(redis_watched_session& session, redis_owned_command command);
[[nodiscard]] task<void> run_redis_watched_session_direct(redis_watched_session& session, redis_owned_command command, redis_direct_sink& sink);

[[nodiscard]] task<bool> execute_pool_watched_transaction(
    redis_pool& pool,
    redis_owned_command watch_command,
    function_ref<task<void>(redis_watched_transaction&)> callback,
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
    redis_typed_direct_sink<result_type> sink;
    co_await run_redis_direct_pool_command(pool, std::move(command), sink, std::move(options), std::move(request_stop), io_metrics);
    if constexpr (!std::is_void_v<result_type>) {
        co_return sink.take_result();
    }
}

template <typename result_type>
[[nodiscard]] task<result_type> run_direct_watched_command(redis_watched_session& session, redis_owned_command command) {
    redis_typed_direct_sink<result_type> sink;
    co_await run_redis_watched_session_direct(session, std::move(command), sink);
    if constexpr (!std::is_void_v<result_type>) {
        co_return sink.take_result();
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
[[nodiscard]] task<void> invoke_watched_transaction_callback(fn_type& fn, slot_type& inner_result, redis_watched_transaction& tx) {
    using inner_result_t = typename redis_watched_task_traits<std::invoke_result_t<fn_type&, redis_watched_transaction&>>::inner_result_type;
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

    [[nodiscard]] task<void> operator()(redis_watched_transaction& tx) const {
        return invoke_watched_transaction_callback(fn_, inner_result_, tx);
    }
};

template <typename fn_type>
[[nodiscard]] task<typename redis_watched_task_traits<std::invoke_result_t<fn_type&, redis_watched_transaction&>>::outer_result_type> run_watched_transaction(
    redis_pool& pool,
    operation_options options,
    stop_token request_stop,
    request_io_metrics* io_metrics,
    redis_owned_command watch_command,
    fn_type fn) {
    using inner_result_t = typename redis_watched_task_traits<std::invoke_result_t<fn_type&, redis_watched_transaction&>>::inner_result_type;
    using slot_type = std::optional<std::conditional_t<std::is_void_v<inner_result_t>, std::monostate, inner_result_t>>;
    slot_type inner_result;
    watched_transaction_invoker<fn_type, slot_type> invoker{.fn_ = fn, .inner_result_ = inner_result};
    const bool committed = co_await execute_pool_watched_transaction(
        pool,
        std::move(watch_command),
        function_ref<task<void>(redis_watched_transaction&)>(invoker),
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
    std::invocable<fn_type&, redis_watched_transaction&> &&
    requires {
        typename detail::redis_watched_task_traits<std::invoke_result_t<fn_type&, redis_watched_transaction&>>::outer_result_type;
    };

template <redis_watched_callback fn_type>
using redis_watched_result_t = typename detail::redis_watched_task_traits<std::invoke_result_t<fn_type&, redis_watched_transaction&>>::outer_result_type;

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

template <>
struct redis_command_reply<redis_watched_transaction> final {
    template <typename result_type>
    using type = task<result_type>;
};

template <>
struct redis_command_reply<redis_transaction_queue> final {
    template <typename result_type>
    using type = redis_transaction_queue&;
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
    static constexpr bool is_watched_tx_surface = std::same_as<surface_type, redis_watched_transaction>;
    static constexpr bool is_queue_surface = std::same_as<surface_type, redis_transaction_queue>;
    static constexpr bool is_lvalue_only_surface = is_watched_tx_surface || is_queue_surface;
    static constexpr bool is_batch_surface = !is_executor_surface && !is_lvalue_only_surface;

#define RUVIA_DETAIL_REDIS_COMMAND(result, name, parameters, bare_parameters, arguments)                     \
public:                                                                                                      \
    [[nodiscard]] reply<result> name parameters const                                                        \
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
    reply<result> name parameters&&                                                                          \
        requires is_lvalue_only_surface                                                                      \
    = delete;                                                                                                \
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
    RUVIA_DETAIL_REDIS_COMMAND(bool, hexists, (std::string_view key, std::string_view field), (std::string_view key, std::string_view field), (key, field))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, hlen, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::vector<std::string>, hkeys, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::vector<std::string>, hvals, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, hincr_by, (std::string_view key, std::string_view field, std::int64_t value), (std::string_view key, std::string_view field, std::int64_t value), (key, field, value))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, lpush, (std::string_view key, std::string_view value), (std::string_view key, std::string_view value), (key, value))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, rpush, (std::string_view key, std::string_view value), (std::string_view key, std::string_view value), (key, value))
    RUVIA_DETAIL_REDIS_COMMAND(std::optional<std::string>, lpop, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::optional<std::string>, rpop, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, llen, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::vector<std::string>, lrange, (std::string_view key, std::int64_t start, std::int64_t stop), (std::string_view key, std::int64_t start, std::int64_t stop), (key, start, stop))
    RUVIA_DETAIL_REDIS_COMMAND(std::optional<std::string>, lindex, (std::string_view key, std::int64_t index), (std::string_view key, std::int64_t index), (key, index))
    RUVIA_DETAIL_REDIS_COMMAND(void, lset, (std::string_view key, std::int64_t index, std::string_view value), (std::string_view key, std::int64_t index, std::string_view value), (key, index, value))
    RUVIA_DETAIL_REDIS_COMMAND(void, ltrim, (std::string_view key, std::int64_t start, std::int64_t stop), (std::string_view key, std::int64_t start, std::int64_t stop), (key, start, stop))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, lrem, (std::string_view key, std::int64_t count, std::string_view value), (std::string_view key, std::int64_t count, std::string_view value), (key, count, value))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, sadd, (std::string_view key, std::string_view member), (std::string_view key, std::string_view member), (key, member))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, srem, (std::string_view key, std::string_view member), (std::string_view key, std::string_view member), (key, member))
    RUVIA_DETAIL_REDIS_COMMAND(std::vector<std::string>, smembers, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, scard, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(bool, sis_member, (std::string_view key, std::string_view member), (std::string_view key, std::string_view member), (key, member))
    RUVIA_DETAIL_REDIS_COMMAND(std::optional<std::string>, spop, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::optional<std::string>, srand_member, (std::string_view key), (std::string_view key), (key))
    RUVIA_DETAIL_REDIS_COMMAND(std::vector<std::string>, sinter, (std::span<const std::string_view> keys), (std::span<const std::string_view> keys), (keys))
    RUVIA_DETAIL_REDIS_COMMAND(std::vector<std::string>, sunion, (std::span<const std::string_view> keys), (std::span<const std::string_view> keys), (keys))
    RUVIA_DETAIL_REDIS_COMMAND(std::vector<std::string>, sdiff, (std::span<const std::string_view> keys), (std::span<const std::string_view> keys), (keys))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, zadd, (std::string_view key, double score, std::string_view member), (std::string_view key, double score, std::string_view member), (key, score, member))
    RUVIA_DETAIL_REDIS_COMMAND(std::int64_t, zrem, (std::string_view key, std::string_view member), (std::string_view key, std::string_view member), (key, member))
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
    reply<std::vector<std::string>> sinter(std::initializer_list<std::string_view> keys) const = delete;
    reply<std::vector<std::string>> sunion(std::initializer_list<std::string_view> keys) const = delete;
    reply<std::vector<std::string>> sdiff(std::initializer_list<std::string_view> keys) const = delete;
    reply<std::vector<bool>> script_exists(std::initializer_list<std::string_view> sha1s) const = delete;

    // Multi-argument commands as ordinary arguments: mget(a, b, c) instead of a
    // hand-built array plus a span. A span argument is not convertible to
    // string_view and therefore never selects one of these.
#define RUVIA_DETAIL_REDIS_EXPAND(...) __VA_ARGS__
#define RUVIA_DETAIL_REDIS_VARIADIC(result, name, pack, condition, parameters, arguments)                      \
public:                                                                                                        \
    template <typename... pack>                                                                                \
        requires(is_executor_surface && (RUVIA_DETAIL_REDIS_EXPAND condition))                                 \
    [[nodiscard]] reply<result> name parameters const {                                                        \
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
    template <typename... pack>                                                                                \
        requires(is_lvalue_only_surface && (RUVIA_DETAIL_REDIS_EXPAND condition))                              \
    reply<result> name parameters&& = delete;                                                                  \
                                                                                                               \
private:
    RUVIA_DETAIL_REDIS_VARIADIC(std::vector<std::optional<std::string>>, mget, keys_type, (redis_argument_pack<keys_type...>), (keys_type && ... keys), (std::forward<keys_type>(keys)...))
    template <typename... keys_type>
        requires redis_argument_pack<keys_type...>
    static reply<std::vector<std::optional<std::string>>> mget_arguments(command_surface& self, keys_type&&... keys) {
        const std::string_view views[]{std::string_view(keys)...};
        return self.mget(std::span<const std::string_view>(views));
    }

    RUVIA_DETAIL_REDIS_VARIADIC(std::int64_t, del, keys_type, ((redis_argument_pack<keys_type...> && sizeof...(keys_type) >= 2)), (keys_type && ... keys), (std::forward<keys_type>(keys)...))
    template <typename... keys_type>
        requires(redis_argument_pack<keys_type...> && sizeof...(keys_type) >= 2)
    static reply<std::int64_t> del_arguments(command_surface& self, keys_type&&... keys) {
        const std::string_view views[]{std::string_view(keys)...};
        return self.del(std::span<const std::string_view>(views));
    }

    RUVIA_DETAIL_REDIS_VARIADIC(std::int64_t, unlink, keys_type, ((redis_argument_pack<keys_type...> && sizeof...(keys_type) >= 2)), (keys_type && ... keys), (std::forward<keys_type>(keys)...))
    template <typename... keys_type>
        requires(redis_argument_pack<keys_type...> && sizeof...(keys_type) >= 2)
    static reply<std::int64_t> unlink_arguments(command_surface& self, keys_type&&... keys) {
        const std::string_view views[]{std::string_view(keys)...};
        return self.unlink(std::span<const std::string_view>(views));
    }

    RUVIA_DETAIL_REDIS_VARIADIC(void, mset, args_type, (redis_pair_argument_pack<args_type...>), (args_type && ... args), (std::forward<args_type>(args)...))
    template <typename... args_type>
        requires redis_pair_argument_pack<args_type...>
    static reply<void> mset_arguments(command_surface& self, args_type&&... args) {
        const auto items = pair_arguments(std::string_view(args)...);
        return self.mset(std::span<const std::pair<std::string_view, std::string_view>>(items));
    }

    RUVIA_DETAIL_REDIS_VARIADIC(std::int64_t, hset, args_type, ((redis_pair_argument_pack<args_type...> && sizeof...(args_type) >= 4)), (std::string_view key, args_type&&... args), (key, std::forward<args_type>(args)...))
    template <typename... args_type>
        requires(redis_pair_argument_pack<args_type...> && sizeof...(args_type) >= 4)
    static reply<std::int64_t> hset_arguments(command_surface& self, std::string_view key, args_type&&... args) {
        const auto fields = pair_arguments(std::string_view(args)...);
        return self.hset(key, std::span<const std::pair<std::string_view, std::string_view>>(fields));
    }

    RUVIA_DETAIL_REDIS_VARIADIC(std::vector<std::optional<std::string>>, hmget, fields_type, (redis_argument_pack<fields_type...>), (std::string_view key, fields_type&&... fields), (key, std::forward<fields_type>(fields)...))
    template <typename... fields_type>
        requires redis_argument_pack<fields_type...>
    static reply<std::vector<std::optional<std::string>>> hmget_arguments(command_surface& self, std::string_view key, fields_type&&... fields) {
        const std::string_view views[]{std::string_view(fields)...};
        return self.hmget(key, std::span<const std::string_view>(views));
    }

    RUVIA_DETAIL_REDIS_VARIADIC(std::vector<std::string>, sinter, keys_type, (redis_argument_pack<keys_type...>), (keys_type && ... keys), (std::forward<keys_type>(keys)...))
    template <typename... keys_type>
        requires redis_argument_pack<keys_type...>
    static reply<std::vector<std::string>> sinter_arguments(command_surface& self, keys_type&&... keys) {
        const std::string_view views[]{std::string_view(keys)...};
        return self.sinter(std::span<const std::string_view>(views));
    }

    RUVIA_DETAIL_REDIS_VARIADIC(std::vector<std::string>, sunion, keys_type, (redis_argument_pack<keys_type...>), (keys_type && ... keys), (std::forward<keys_type>(keys)...))
    template <typename... keys_type>
        requires redis_argument_pack<keys_type...>
    static reply<std::vector<std::string>> sunion_arguments(command_surface& self, keys_type&&... keys) {
        const std::string_view views[]{std::string_view(keys)...};
        return self.sunion(std::span<const std::string_view>(views));
    }

    RUVIA_DETAIL_REDIS_VARIADIC(std::vector<std::string>, sdiff, keys_type, (redis_argument_pack<keys_type...>), (keys_type && ... keys), (std::forward<keys_type>(keys)...))
    template <typename... keys_type>
        requires redis_argument_pack<keys_type...>
    static reply<std::vector<std::string>> sdiff_arguments(command_surface& self, keys_type&&... keys) {
        const std::string_view views[]{std::string_view(keys)...};
        return self.sdiff(std::span<const std::string_view>(views));
    }

    RUVIA_DETAIL_REDIS_VARIADIC(std::vector<bool>, script_exists, sha1s_type, (redis_argument_pack<sha1s_type...>), (sha1s_type && ... sha1s), (std::forward<sha1s_type>(sha1s)...))
    template <typename... sha1s_type>
        requires redis_argument_pack<sha1s_type...>
    static reply<std::vector<bool>> script_exists_arguments(command_surface& self, sha1s_type&&... sha1s) {
        const std::string_view views[]{std::string_view(sha1s)...};
        return self.script_exists(std::span<const std::string_view>(views));
    }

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

template <typename result_type>
using redis_batch_slot_t = std::conditional_t<std::is_void_v<result_type>, std::monostate, result_type>;

namespace detail {
using ::ruvia::redis_batch_slot_t;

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

    // Consumes the batch before returning the lazy task, so the coroutine frame
    // owns every command and never borrows this builder through `this`.
    [[nodiscard]] task<std::vector<redis_value>> exec() &&;

    // Executes the batch and decodes each reply into a heterogeneous tuple.
    // `void` commands map to `std::monostate` (pass `void` or `std::monostate`
    // in `results_type...`); `redis_value` preserves any slot undecoded.
    template <typename... results_type>
    [[nodiscard]] task<std::tuple<redis_batch_slot_t<results_type>...>> exec_as() && {
        require_ready();
        if (commands_.size() != sizeof...(results_type)) {
            throw std::invalid_argument("redis batch command count does not match exec_as arity");
        }
        bool matched = true;
        [&]<std::size_t... indices>(std::index_sequence<indices...>) {
            ((matched = matched && (std::is_same_v<redis_batch_slot_t<results_type>, redis_value> || decoders_[indices].result_type_key_ == type_key<redis_batch_slot_t<results_type>>())), ...);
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
    [[nodiscard]] task<std::vector<redis_batch_slot_t<result_type>>> exec_each() && {
        using slot_type = redis_batch_slot_t<result_type>;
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

// Queued write buffer for an optimistic WATCH transaction. Every command is
// flushed inside MULTI ... EXEC after the user callback completes.
class redis_transaction_queue final : public redis_command_set<redis_transaction_queue> {
public:
    redis_transaction_queue(const redis_transaction_queue&) = delete;
    redis_transaction_queue& operator=(const redis_transaction_queue&) = delete;
    redis_transaction_queue(redis_transaction_queue&&) = delete;
    redis_transaction_queue& operator=(redis_transaction_queue&&) = delete;

    redis_transaction_queue& command(std::span<const std::string_view> args) & RUVIA_LIFETIMEBOUND;
    redis_transaction_queue&& command(std::span<const std::string_view> args) && = delete;
    redis_transaction_queue& command(std::initializer_list<std::string_view> args) & = delete;
    redis_transaction_queue&& command(std::initializer_list<std::string_view> args) && = delete;

    template <typename... args_type>
        requires redis_argument_pack<args_type...>
    redis_transaction_queue& command(args_type&&... args) & RUVIA_LIFETIMEBOUND {
        const std::string_view views[]{std::string_view(args)...};
        return command(std::span<const std::string_view>(views));
    }
    template <typename... args_type>
        requires redis_argument_pack<args_type...>
    redis_transaction_queue&& command(args_type&&...) && = delete;

    [[nodiscard]] bool empty() const noexcept {
        return commands_.empty();
    }
    [[nodiscard]] std::size_t size() const noexcept {
        return commands_.size();
    }

private:
    friend class redis_watched_transaction;
    friend class redis_command_set<redis_transaction_queue>;
    friend class detail::redis_pool;

    redis_transaction_queue() noexcept = default;
    void require_ready() const;
    void invalidate() noexcept {
        active_ = false;
    }

    template <typename result_type, typename decoder_type>
    redis_transaction_queue& issue(detail::redis_owned_command&& command, decoder_type) {
        require_ready();
        commands_.push_back(std::move(command));
        return *this;
    }

    [[nodiscard]] std::vector<detail::redis_owned_command> take_commands() noexcept {
        return std::exchange(commands_, {});
    }

    std::vector<detail::redis_owned_command> commands_;
    bool active_{true};
};

// Connection-pinned optimistic WATCH transaction handle passed to
// `redis_executor::in_watched_transaction()`. Commands invoked directly on `*this`
// execute immediately on the WATCH-bound physical connection; commands queued
// via `queue()` execute atomically inside `MULTI ... EXEC` upon return.
class redis_watched_transaction final : public redis_command_set<redis_watched_transaction> {
public:
    redis_watched_transaction(const redis_watched_transaction&) = delete;
    redis_watched_transaction& operator=(const redis_watched_transaction&) = delete;
    redis_watched_transaction(redis_watched_transaction&&) = delete;
    redis_watched_transaction& operator=(redis_watched_transaction&&) = delete;

    [[nodiscard]] redis_transaction_queue& queue() & noexcept RUVIA_LIFETIMEBOUND {
        return queue_;
    }
    redis_transaction_queue& queue() && = delete;

    template <typename result_type = redis_value>
        requires(std::same_as<result_type, redis_value> || redis_direct_unpackable<result_type>)
    [[nodiscard]] task<result_type> command(std::span<const std::string_view> args) & RUVIA_LIFETIMEBOUND {
        auto& session = require_session();
        detail::validate_redis_watched_command(args);
        auto owned = detail::make_owned_redis_command(args);
        if constexpr (std::same_as<result_type, redis_value>) {
            return detail::watched_session_scope(session).attach(detail::run_redis_watched_session_raw(session, std::move(owned)));
        } else {
            return detail::watched_session_scope(session).attach(detail::run_direct_watched_command<result_type>(session, std::move(owned)));
        }
    }
    template <typename result_type = redis_value>
        requires(std::same_as<result_type, redis_value> || redis_direct_unpackable<result_type>)
    task<result_type> command(std::span<const std::string_view>) && = delete;
    template <typename result_type = redis_value>
    task<result_type> command(std::initializer_list<std::string_view> args) & = delete;
    template <typename result_type = redis_value>
    task<result_type> command(std::initializer_list<std::string_view> args) && = delete;

    template <typename result_type = redis_value, typename... args_type>
        requires((std::same_as<result_type, redis_value> || redis_direct_unpackable<result_type>) && redis_argument_pack<args_type...>)
    [[nodiscard]] task<result_type> command(args_type&&... args) & RUVIA_LIFETIMEBOUND {
        const std::string_view views[]{std::string_view(args)...};
        return command<result_type>(std::span<const std::string_view>(views));
    }
    template <typename result_type = redis_value, typename... args_type>
        requires((std::same_as<result_type, redis_value> || redis_direct_unpackable<result_type>) && redis_argument_pack<args_type...>)
    task<result_type> command(args_type&&...) && = delete;

private:
    friend class detail::redis_pool;
    friend class redis_command_set<redis_watched_transaction>;

    explicit redis_watched_transaction(detail::redis_watched_session& session) noexcept :
        session_(&session) {}

    [[nodiscard]] detail::redis_watched_session& require_session() const;
    void invalidate() noexcept {
        session_ = nullptr;
        queue_.invalidate();
    }

    template <typename result_type, typename decoder_type>
    [[nodiscard]] task<result_type> issue(detail::redis_owned_command&& command, decoder_type decoder) {
        auto& session = require_session();
        return detail::watched_session_scope(session).attach(detail::map_redis_command<result_type>(detail::run_redis_watched_session_raw(session, std::move(command)), std::move(decoder)));
    }

    detail::redis_watched_session* session_{nullptr};
    redis_transaction_queue queue_{};
};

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
// handle's pools. The connection is opened by the first control command and lives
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
    [[nodiscard]] task<void> subscribe(std::span<const std::string_view> channels) & RUVIA_LIFETIMEBOUND;
    task<void> subscribe(std::span<const std::string_view>) && = delete;
    [[nodiscard]] task<void> psubscribe(std::span<const std::string_view> patterns) & RUVIA_LIFETIMEBOUND;
    task<void> psubscribe(std::span<const std::string_view>) && = delete;
    // An empty list unsubscribes from every channel (pattern) of this connection.
    [[nodiscard]] task<void> unsubscribe(std::span<const std::string_view> channels = {}) & RUVIA_LIFETIMEBOUND;
    task<void> unsubscribe(std::span<const std::string_view> = {}) && = delete;
    [[nodiscard]] task<void> punsubscribe(std::span<const std::string_view> patterns = {}) & RUVIA_LIFETIMEBOUND;
    task<void> punsubscribe(std::span<const std::string_view> = {}) && = delete;

    template <typename... channels_type>
        requires redis_argument_pack<channels_type...>
    [[nodiscard]] task<void> subscribe(channels_type&&... channels) & RUVIA_LIFETIMEBOUND {
        const std::string_view views[]{std::string_view(channels)...};
        return subscribe(std::span<const std::string_view>(views));
    }
    template <typename... channels_type>
        requires redis_argument_pack<channels_type...>
    task<void> subscribe(channels_type&&...) && = delete;

    template <typename... patterns_type>
        requires redis_argument_pack<patterns_type...>
    [[nodiscard]] task<void> psubscribe(patterns_type&&... patterns) & RUVIA_LIFETIMEBOUND {
        const std::string_view views[]{std::string_view(patterns)...};
        return psubscribe(std::span<const std::string_view>(views));
    }
    template <typename... patterns_type>
        requires redis_argument_pack<patterns_type...>
    task<void> psubscribe(patterns_type&&...) && = delete;

    template <typename... channels_type>
        requires redis_argument_pack<channels_type...>
    [[nodiscard]] task<void> unsubscribe(channels_type&&... channels) & RUVIA_LIFETIMEBOUND {
        const std::string_view views[]{std::string_view(channels)...};
        return unsubscribe(std::span<const std::string_view>(views));
    }
    template <typename... channels_type>
        requires redis_argument_pack<channels_type...>
    task<void> unsubscribe(channels_type&&...) && = delete;

    template <typename... patterns_type>
        requires redis_argument_pack<patterns_type...>
    [[nodiscard]] task<void> punsubscribe(patterns_type&&... patterns) & RUVIA_LIFETIMEBOUND {
        const std::string_view views[]{std::string_view(patterns)...};
        return punsubscribe(std::span<const std::string_view>(views));
    }
    template <typename... patterns_type>
        requires redis_argument_pack<patterns_type...>
    task<void> punsubscribe(patterns_type&&...) && = delete;
    // The next confirmation or message. std::nullopt once the subscription is
    // closed by abort(), its stop token or worker shutdown. The server ending
    // the connection throws redis_error(io_error); an error reply (for example
    // a denied channel) throws redis_error(command_failed) and leaves the
    // connection open; a malformed push closes it with protocol_error; an
    // unanswered idle probe closes it with timeout.
    // Requires a completed subscribe() or psubscribe() write first:
    // std::logic_error otherwise. The confirmation itself arrives through read().
    // `operation` bounds this read only: its timeout may only tighten the
    // subscription's, and its token cancels the read while the subscription's
    // own token still ends the stream with std::nullopt. A non-positive
    // timeout throws std::invalid_argument at the call; an already-stopped
    // token throws redis_error(cancelled) and leaves the subscription open.
    // Once started, its timeout or stop request closes the connection -- a
    // Redis connection interrupted mid-reply is never reused -- and throws
    // redis_error(timeout / cancelled).
    [[nodiscard]] task<std::optional<redis_pubsub_event>> read(operation_options operation = {}) & RUVIA_LIFETIMEBOUND;
    task<std::optional<redis_pubsub_event>> read(operation_options = {}) && = delete;

    // Closes the connection now; a pending read() completes with std::nullopt.
    void abort() noexcept;

private:
    friend class redis_executor;

    redis_subscription(detail::redis_subscription_set& subscriptions, ::ruvia::operation_scope& scope, const operation_options& options, const stop_token& request_stop);

    void expire_capability() noexcept;
    task<void> send(std::string_view command, std::span<const std::string_view> names, bool subscribes);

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
    // 当显式指定非 redis_value 的结果类型时，直接流式解包，不构造中间 redis_value 树。
    template <typename result_type = redis_value>
        requires(std::same_as<result_type, redis_value> || redis_direct_unpackable<result_type>)
    [[nodiscard]] task<result_type> command(std::span<const std::string_view> args) const {
        if constexpr (std::same_as<result_type, redis_value>) {
            return command_raw(args);
        } else {
            registration_.require_active();
            const auto admission = detail::classify_redis_pooled_command(args);
            if (admission == detail::redis_pooled_admission_kind::blocking_pool) {
                detail::require_bounded_redis_wait(bound_operation_options(operation_options_, request_stop_), "raw blocking redis command requires a stop_token or finite operation timeout");
            }
            return registration_.attach(detail::run_direct_redis_command<result_type>(
                admission == detail::redis_pooled_admission_kind::blocking_pool ? blocking_pool() : pool(),
                detail::make_owned_redis_command(args),
                operation_options_,
                request_stop_,
                io_metrics_));
        }
    }
    template <typename result_type = redis_value>
    task<result_type> command(std::initializer_list<std::string_view> args) const = delete;

    // Encodes synchronously before the returned cold task can suspend.
    template <typename result_type = redis_value>
        requires(std::same_as<result_type, redis_value> || redis_direct_unpackable<result_type>)
    [[nodiscard]] task<result_type> command(const redis_compiled_command& compiled) const {
        registration_.require_active();
        const auto args = compiled.arguments();
        if (args.empty()) {
            throw std::invalid_argument("Redis compiled command has been consumed");
        }
        auto owned = detail::make_owned_redis_command(args);
        if constexpr (std::same_as<result_type, redis_value>) {
            return registration_.attach(command_owned(std::move(owned)));
        } else {
            return registration_.attach(detail::run_direct_redis_command<result_type>(
                pool(),
                std::move(owned),
                operation_options_,
                request_stop_,
                io_metrics_));
        }
    }

    // EVALSHA, falling back to EVAL only for NOSCRIPT, under one deadline.
    // Owns the script and all keys/arguments before returning the cold task.
    [[nodiscard]] task<redis_value> eval_script(const redis_script& script, std::span<const std::string_view> keys = {}, std::span<const std::string_view> args = {}) const;
    task<redis_value> eval_script(const redis_script&, std::initializer_list<std::string_view>, std::span<const std::string_view> = {}) const = delete;
    task<redis_value> eval_script(const redis_script&, std::span<const std::string_view>, std::initializer_list<std::string_view>) const = delete;
    task<redis_value> eval_script(const redis_script&, std::initializer_list<std::string_view>, std::initializer_list<std::string_view>) const = delete;

    // Every command owns its arguments before this call returns.
    template <typename result_type = redis_value, typename... args_type>
        requires((std::same_as<result_type, redis_value> || redis_direct_unpackable<result_type>) && redis_argument_pack<args_type...>)
    [[nodiscard]] task<result_type> command(args_type&&... args) const {
        const std::string_view views[]{std::string_view(args)...};
        return command<result_type>(std::span<const std::string_view>(views));
    }

    // Runs an optimistic lock transaction on one exclusive pooled connection:
    // executes WATCH <keys...>, runs `fn(tx)`, then automatically sends MULTI
    // ... EXEC. Returns std::nullopt (or false for void callbacks) if EXEC was
    // aborted due to concurrent key modification so callers can retry; returns
    // UNWATCHed connections to the pool cleanly or evicts unhealthy ones.
    template <redis_watched_callback fn_type>
    [[nodiscard]] task<redis_watched_result_t<fn_type>> in_watched_transaction(std::string_view key, fn_type fn) const {
        registration_.require_active();
        const std::string_view keys[]{key};
        return registration_.attach(detail::run_watched_transaction(
            pool(),
            operation_options_,
            request_stop_,
            io_metrics_,
            detail::make_redis_watch_command(std::span<const std::string_view>(keys)),
            std::move(fn)));
    }

    template <redis_watched_callback fn_type>
    [[nodiscard]] task<redis_watched_result_t<fn_type>> in_watched_transaction(argument_list<std::string_view> keys, fn_type fn) const {
        registration_.require_active();
        return registration_.attach(detail::run_watched_transaction(
            pool(),
            operation_options_,
            request_stop_,
            io_metrics_,
            detail::make_redis_watch_command(keys.span()),
            std::move(fn)));
    }

    template <redis_watched_callback fn_type>
    [[nodiscard]] task<redis_watched_result_t<fn_type>> in_watched_transaction(std::span<const std::string> keys, fn_type fn) const {
        registration_.require_active();
        return registration_.attach(detail::run_watched_transaction(
            pool(),
            operation_options_,
            request_stop_,
            io_metrics_,
            detail::make_redis_watch_command(keys),
            std::move(fn)));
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
    [[nodiscard]] redis_transaction multi() const;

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
    [[nodiscard]] task<redis_value> command_raw(std::span<const std::string_view> args) const;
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

    friend redis_executor detail::redis_from_services(ruvia::const_worker_services);
    friend redis_executor detail::redis_from_services(ruvia::const_worker_services, std::string_view);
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
    // instead of calling executor() per command. Like ruvia::redis(host), the
    // handle carries no operation options; derive them with with_options().
    [[nodiscard]] redis_executor executor() const& RUVIA_LIFETIMEBOUND;
    redis_executor executor() const&& = delete;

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

// Immediate host installer for `host.install(use_redis(...))`. Pass nullptr to
// `use_redis(nullptr)` to clear all registered Redis aliases before start.
class redis_installer final {
public:
    void operator()(application& app) &&;
    void operator()(test_app& app) &&;
    void operator()(application&) & = delete;
    void operator()(test_app&) & = delete;
    void operator&() const = delete;

private:
    friend redis_installer use_redis(redis_registration_config config) noexcept;
    friend redis_installer use_redis(redis_config config) noexcept;
    friend redis_installer use_redis(std::nullptr_t) noexcept;

    explicit redis_installer(std::optional<redis_registration_config> config) noexcept :
        config_(std::move(config)) {}

    std::optional<redis_registration_config> config_;
};

// Immediate host installer for `host.install(bind_redis(alias, client))`.
class borrowed_redis_installer final {
public:
    void operator()(::ruvia::router& target) &&;
    void operator()(test_app& target) &&;
    void operator()(::ruvia::router&) & = delete;
    void operator()(test_app&) & = delete;
    void operator&() const = delete;

private:
    friend borrowed_redis_installer bind_redis(borrowed_text alias, const redis_client& client) noexcept;

    borrowed_redis_installer(borrowed_text alias, const redis_client& client) noexcept :
        alias_(alias),
        client_(&client) {}

    borrowed_text alias_;
    const redis_client* client_;
};

[[nodiscard]] inline redis_installer use_redis(redis_registration_config config) noexcept {
    return redis_installer(std::move(config));
}
[[nodiscard]] inline redis_installer use_redis(redis_config config) noexcept {
    return redis_installer(redis_registration_config{.config_ = std::move(config)});
}
[[nodiscard]] inline redis_installer use_redis(std::nullptr_t) noexcept {
    return redis_installer(std::nullopt);
}
[[nodiscard]] inline borrowed_redis_installer bind_redis(borrowed_text alias, const redis_client& client RUVIA_LIFETIMEBOUND) noexcept {
    return borrowed_redis_installer(alias, client);
}
borrowed_redis_installer bind_redis(borrowed_text, const redis_client&&) = delete;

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

}  // namespace ruvia

#endif  // RUVIA_ENABLE_REDIS
