#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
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
#include <vector>

#include <tl/expected.hpp>

#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/decimal_text.h"
#include "ruvia/fixed_string.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_date.h"
#include "ruvia/json_codec.h"
#include "ruvia/model_scalars.h"
#include "ruvia/validation_issue.h"

namespace ruvia {

template <bool object_only, bool borrowed>
class basic_json_token;

using json_value = basic_json_token<false, false>;
using json_object = basic_json_token<true, false>;
using json_value_view = basic_json_token<false, true>;
using json_object_view = basic_json_token<true, true>;

template <fixed_string tag_name, typename model_type>
struct tagged_case final {
    static constexpr auto tag = tag_name;
    using type = model_type;
};

template <fixed_string discriminator_field, typename... case_types>
class tagged_variant;

enum class json_node_kind : std::uint8_t {
    object,
    array,
    string,
    number,
    boolean,
    null,
};

namespace detail {

template <bool object_only>
inline constexpr bool is_model_output_view<basic_json_token<object_only, true>> = true;

template <fixed_string discriminator, typename arg_type, typename... cases>
inline constexpr bool adopts_model_argument<tagged_variant<discriminator, cases...>, arg_type> =
    std::same_as<tagged_variant<discriminator, cases...>, arg_type> || (std::same_as<typename cases::type, arg_type> || ...);

template <bool borrowed>
struct ruvia_json_value_traits<basic_json_token<false, borrowed>> final : std::true_type {};

template <bool borrowed>
struct ruvia_json_object_traits<basic_json_token<true, borrowed>> final : std::true_type {};

template <fixed_string discriminator, typename... case_types>
struct tagged_variant_traits<tagged_variant<discriminator, case_types...>> final : std::true_type {
    using alternatives_type = type_list<typename case_types::type...>;
};

template <model_property kind, fixed_string tag, typename... cases, typename... ancestors>
inline constexpr bool contains_model_property<kind, tagged_variant<tag, cases...>, ancestors...> = (contains_model_property<kind, std::remove_cvref_t<typename cases::type>, ancestors...> || ...);

template <typename t_type>
inline constexpr bool is_schema_json_leaf = is_model<t_type> || is_ruvia_enum<t_type> || is_tagged_variant<t_type>;

template <typename t_type>
[[nodiscard]] consteval bool contains_schema_json_type_fn() noexcept {
    using value_type = std::remove_cvref_t<t_type>;
    if constexpr (is_schema_json_leaf<value_type>) {
        return true;
    } else if constexpr (is_optional_v<value_type>) {
        return contains_schema_json_type_fn<typename is_optional_type<value_type>::value_type>();
    } else if constexpr (is_ruvia_array<value_type> || is_ruvia_boxed_array<value_type>) {
        return contains_schema_json_type_fn<typename value_type::value_type>();
    } else if constexpr (is_ruvia_map<value_type>) {
        return contains_schema_json_type_fn<typename value_type::mapped_type>();
    } else {
        return false;
    }
}

template <typename t_type>
inline constexpr bool contains_schema_json_type = contains_schema_json_type_fn<t_type>();

template <typename t_type>
struct json_schema_field_codec;

template <typename t_type>
struct json_schema_validation_codec;

}  // namespace detail

template <typename t_type>
concept ruvia_tagged_variant = detail::is_tagged_variant<t_type>;

template <typename t_type>
concept json_object_model = ruvia_tagged_variant<t_type> || ruvia_model<t_type>;

namespace detail {

template <typename t_type, bytes_encoding bin_encoding = bytes_encoding::base64>
[[nodiscard]] constexpr std::string_view expected_type_name() noexcept {
    using value_type = std::remove_cvref_t<t_type>;
    if constexpr (is_optional_v<value_type>) {
        return expected_type_name<typename is_optional_type<value_type>::value_type, bin_encoding>();
    } else if constexpr (detail::is_ruvia_bytes<value_type>) {
        if constexpr (bin_encoding == bytes_encoding::base64url) {
            return "must be a base64url string";
        } else if constexpr (bin_encoding == bytes_encoding::hex) {
            return "must be a hex string";
        } else {
            return "must be a padded base64 string";
        }
    } else if constexpr (detail::is_model_text<value_type>) {
        return "must be a string";
    } else if constexpr (detail::is_ruvia_uuid<value_type>) {
        return "must be a UUID string";
    } else if constexpr (detail::is_ruvia_decimal<value_type>) {
        return "must be a decimal";
    } else if constexpr (detail::is_chrono_timestamp<value_type>) {
        return "must be an RFC 3339 timestamp";
    } else if constexpr (detail::is_civil_date<value_type>) {
        return "must be an ISO 8601 date";
    } else if constexpr (detail::is_ruvia_enum<value_type>) {
        return "must be a valid enum value";
    } else if constexpr (detail::is_ruvia_array<value_type> || detail::is_ruvia_boxed_array<value_type>) {
        return "must be an array";
    } else if constexpr (detail::is_ruvia_map<value_type> || detail::is_ruvia_json_object<value_type> || detail::is_model<value_type> || detail::is_tagged_variant<value_type>) {
        return "must be an object";
    } else if constexpr (detail::is_ruvia_json_value<value_type>) {
        return "must be a JSON value";
    } else if constexpr (std::is_same_v<value_type, bool>) {
        return "must be a boolean";
    } else if constexpr (detail::is_model_scalar<value_type>) {
        return "must be a number";
    } else {
        return "has invalid type";
    }
}

enum class json_text_charge : std::uint8_t {
    once,
    twice,
};

struct json_document;
struct json_document_build_block;
class indexed_json_cursor;
class json_token_storage;
struct json_token_options_access;

class json_parse_budget final {
public:
    struct remaining_budget_tag final {};
    using unknown_field_filter_type = bool (*)(std::string_view) noexcept;

    explicit json_parse_budget(model_parse_options options = {}, std::vector<validation_issue>* issues = nullptr);
    json_parse_budget(remaining_budget_tag, model_parse_options options, std::vector<validation_issue>* issues = nullptr) noexcept;

    class path_scope final {
    public:
        path_scope(json_parse_budget& budget, const model_path& path) noexcept :
            budget_(budget),
            previous_(std::exchange(budget.path_, &path)) {}
        path_scope(const path_scope&) = delete;
        path_scope& operator=(const path_scope&) = delete;
        ~path_scope() {
            budget_.path_ = previous_;
        }

    private:
        json_parse_budget& budget_;
        const model_path* previous_;
    };

    [[nodiscard]] const model_path& path() const noexcept {
        return *path_;
    }

    [[nodiscard]] bool has_issue_sink() const noexcept {
        return issues_ != nullptr;
    }

    [[nodiscard]] std::size_t issue_count() const noexcept {
        return issues_ != nullptr ? issues_->size() : 0U;
    }

    void restore_issues(std::size_t count, bool prev_has_recorded_issues) noexcept;
    void add_issue(const model_path& target, std::string_view code, std::string_view message);

    void set_ignore_top_level_unknown(unknown_field_filter_type predicate) noexcept {
        ignore_top_level_unknown_ = predicate;
    }

    void record_unknown_field(std::size_t depth, std::string_view key);

    [[nodiscard]] bool has_recorded_issues() const noexcept {
        return has_recorded_issues_;
    }

    [[nodiscard]] bool reject_duplicate_keys() const noexcept {
        return reject_duplicate_keys_;
    }

    [[nodiscard]] bool coerce_scalars() const noexcept {
        return coerce_scalars_;
    }

    [[nodiscard]] bool consume_bytes(std::size_t bytes_value) noexcept;
    [[nodiscard]] bool consume_owned_text(std::size_t bytes, json_text_charge charge = json_text_charge::once, bool first_chunk = true) noexcept;
    [[nodiscard]] std::optional<json_string_token> parse_string(std::string_view& input, std::string& decoded, json_text_charge charge = json_text_charge::once);
    [[nodiscard]] std::optional<json_string_token> parse_member_prefix(std::string_view& input, std::string& decoded);
    [[nodiscard]] bool consume_element() noexcept;
    [[nodiscard]] bool consume_elements(std::size_t count) noexcept;
    [[nodiscard]] bool consume_scanned_token() noexcept;
    [[nodiscard]] bool consume_scanned_tokens(std::size_t count) noexcept;

    template <typename collection_type>
    [[nodiscard]] bool consume_collection_items(std::size_t count = 1) noexcept {
        using item_type = typename collection_type::value_type;
        constexpr auto item_bytes = is_ruvia_map<collection_type> ? 2 * sizeof(item_type) : 4 * (sizeof(item_type) + sizeof(item_type*));
        if (count > elements_ || count > bytes_ / item_bytes) {
            exhausted_ = true;
            return false;
        }
        if constexpr (is_ruvia_map<collection_type>) {
            if (!consume_scanned_tokens(count)) {
                return false;
            }
        }
        elements_ -= count;
        bytes_ -= count * item_bytes;
        return true;
    }

    // Only a complete index gives an exact count. Dynamic children capture
    // the remaining budget at their own position, before later siblings pay.
    template <typename collection_type>
    [[nodiscard]] bool reserve_indexed_collection(collection_type& output, std::size_t count) {
        if constexpr (!contains_dynamic_json<collection_type>) {
            if (!consume_collection_items<collection_type>(count)) {
                return false;
            }
            // Each value still needs at least its own token after any map keys.
            if (count > scanned_tokens_) {
                exhausted_ = true;
                return false;
            }
            output.reserve(count);
        }
        return true;
    }

    [[nodiscard]] bool exhausted() const noexcept {
        return exhausted_;
    }

    [[nodiscard]] std::size_t element_checkpoint() const noexcept {
        return elements_;
    }

    // Restores only the output element quota; scanned_tokens_ stays strictly monotonic.
    void restore_elements(std::size_t checkpoint) noexcept {
        elements_ = checkpoint;
    }

    [[nodiscard]] model_parse_options effective_options() const noexcept;

    [[nodiscard]] bool skip_value(std::string_view& input, std::size_t depth) noexcept;
    // An indexed subtree already passed the depth limit when it was scanned.
    [[nodiscard]] bool skip_value(const indexed_json_cursor& cursor, std::size_t) noexcept;

private:
    std::size_t elements_;
    std::size_t bytes_;
    std::size_t scanned_tokens_;
    bool exhausted_{false};
    bool reject_unknown_fields_;
    bool reject_duplicate_keys_;
    bool coerce_scalars_;
    bool has_recorded_issues_{false};
    unknown_field_filter_type ignore_top_level_unknown_{nullptr};
    std::vector<validation_issue>* issues_;
    model_path root_path_;
    const model_path* path_{&root_path_};
};

// Charge vector storage before it grows, including unused capacity, without
// charging again as subsequent entries fill that capacity.
template <typename entry_type>
[[nodiscard]] bool reserve_json_entries(std::vector<entry_type>& entries, std::size_t additional, json_parse_budget& budget, std::size_t max_growth = (std::numeric_limits<std::size_t>::max)()) {
    const auto capacity = entries.capacity();
    if (additional <= capacity - entries.size()) {
        return true;
    }
    const auto limit = entries.max_size();
    if (additional > limit - entries.size()) {
        return false;
    }
    const auto growth = (std::min)({capacity, max_growth, limit - capacity});
    const auto next = (std::max)(entries.size() + additional, capacity + growth);
    if (!budget.consume_bytes((next - capacity) * sizeof(entry_type))) {
        return false;
    }
    entries.reserve(next);
    return true;
}

class json_wire_sink final {
public:
    static constexpr std::size_t inline_capacity = 1024;

    json_wire_sink() noexcept = default;
    json_wire_sink(const json_wire_sink&) = delete;
    json_wire_sink& operator=(const json_wire_sink&) = delete;

    void push_back(char ch) {
        if (!overflow_ && inline_size_ < inline_capacity) {
            inline_[inline_size_++] = ch;
            return;
        }
        push_back_slow(ch);
    }

    void append(const char* data, std::size_t count) {
        if (count == 0) {
            return;
        }
        if (!overflow_ && count <= inline_capacity - inline_size_) {
            std::memcpy(inline_.data() + inline_size_, data, count);
            inline_size_ += count;
            return;
        }
        append_slow(data, count);
    }

    void append(std::string_view text) {
        append(text.data(), text.size());
    }

    template <std::integral integer_type>
    void append_integer(integer_type value) {
        if (!overflow_ && inline_capacity - inline_size_ >= max_decimal_size) {
            const auto formatted = format_decimal(std::span<char, max_decimal_size>(inline_.data() + inline_size_, max_decimal_size), value);
            inline_size_ += formatted.size();
            return;
        }
        std::array<char, max_decimal_size> digits;
        append(format_decimal(digits, value));
    }

    template <std::floating_point float_type>
    void append_floating(float_type value, const char* error_message) {
        if (!overflow_ && inline_capacity - inline_size_ >= 64) {
            char* const start = inline_.data() + inline_size_;
            const auto [ptr, ec] = std::to_chars(start, start + 64, value);
            if (ec != std::errc{}) {
                throw std::logic_error(error_message);
            }
            inline_size_ += static_cast<std::size_t>(ptr - start);
            return;
        }
        std::array<char, 64> buffer;
        const auto [ptr, ec] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
        if (ec != std::errc{}) {
            throw std::logic_error(error_message);
        }
        append(buffer.data(), static_cast<std::size_t>(ptr - buffer.data()));
    }

    void append_binary(byte_view value, bytes_encoding encoding);

    [[nodiscard]] std::size_t size() const noexcept {
        return overflow_ ? overflow_->size() : inline_size_;
    }

    [[nodiscard]] const char* data() const noexcept {
        return overflow_ ? overflow_->data() : inline_.data();
    }

    [[nodiscard]] std::string finish() &&;

private:
    void spill(std::size_t extra);
    void push_back_slow(char ch);
    void append_slow(const char* data, std::size_t count);

    std::array<char, inline_capacity> inline_;
    std::size_t inline_size_{0};
    std::optional<std::string> overflow_;
};

struct indexed_json_number final {
    std::string_view slice_{};
    bool nonzero_significand_{false};
};

class indexed_json_cursor final {
public:
    indexed_json_cursor() noexcept = default;

    [[nodiscard]] bool has_document() const noexcept {
        return doc_ != nullptr;
    }

    [[nodiscard]] json_node_kind kind() const noexcept;
    [[nodiscard]] std::string_view view() const noexcept;
    [[nodiscard]] std::uint32_t child_count() const noexcept;
    [[nodiscard]] bool has_duplicate_members() const noexcept;
    [[nodiscard]] indexed_json_cursor array_element(std::uint32_t position) const noexcept;
    [[nodiscard]] bool visit_members(function_ref<bool(std::string_view, indexed_json_cursor)> visitor) const;
    [[nodiscard]] unique_lookup<indexed_json_cursor> find_member(std::string_view field) const noexcept;
    [[nodiscard]] bool read_string(json_parse_budget& budget, json_text_charge charge, std::string_view& raw_out, std::optional<std::string>& decoded_out) const;
    [[nodiscard]] std::optional<bool> read_bool() const noexcept;
    [[nodiscard]] std::optional<indexed_json_number> read_number() const noexcept;
    [[nodiscard]] json_token_storage to_token_storage() const noexcept;

private:
    friend class json_token_storage;
    friend class json_parse_budget;

    indexed_json_cursor(const std::shared_ptr<json_document>* doc_owner, const json_document* doc, std::uint32_t node_index, json_node_kind empty_kind) noexcept :
        doc_owner_(doc_owner),
        doc_(doc),
        node_index_(node_index),
        empty_kind_(empty_kind) {}

    [[nodiscard]] indexed_json_cursor child(std::uint32_t child_node_index) const noexcept {
        return indexed_json_cursor(doc_owner_, doc_, child_node_index, json_node_kind::null);
    }

    const std::shared_ptr<json_document>* doc_owner_{nullptr};
    const json_document* doc_{nullptr};
    std::uint32_t node_index_{0};
    json_node_kind empty_kind_{json_node_kind::null};
};

class json_token_storage final {
public:
    explicit json_token_storage(std::string_view default_token) noexcept :
        slice_(default_token) {}
    json_token_storage(std::shared_ptr<json_document> doc, std::uint32_t node_index, std::string_view slice) noexcept;
    json_token_storage(const json_token_storage&) noexcept = default;
    json_token_storage& operator=(const json_token_storage&) noexcept = default;
    json_token_storage(json_token_storage&& other) noexcept;
    json_token_storage(json_token_storage&& other, std::string_view default_token) noexcept;
    ~json_token_storage() noexcept;

    void move_assign(json_token_storage&& other, std::string_view default_token) noexcept;

    [[nodiscard]] std::string_view view() const noexcept {
        return slice_;
    }

    [[nodiscard]] json_token_storage clone(std::string_view default_token) const;
    [[nodiscard]] std::string take_string(std::string_view default_token);

    [[nodiscard]] json_node_kind kind(json_node_kind empty_kind = json_node_kind::null) const noexcept;
    [[nodiscard]] model_parse_options effective_options() const noexcept;
    [[nodiscard]] indexed_json_cursor cursor(json_node_kind default_kind) const noexcept;
    [[nodiscard]] std::optional<json_token_storage> resolve_pointer(std::string_view pointer) const noexcept;
    [[nodiscard]] bool visit_elements(function_ref<bool(json_token_storage&&)> visitor) const;
    [[nodiscard]] bool visit_fields(bool empty_is_object, function_ref<bool(std::string_view, json_token_storage&&)> visitor) const;

    [[nodiscard]] static tl::expected<json_token_storage, model_parse_error> parse_borrowed(
        std::string_view body, std::size_t token_struct_size, model_parse_options options, bool require_object, const char* error_message, bool strip_whitespace = false);
    [[nodiscard]] static tl::expected<json_token_storage, model_parse_error> parse_owned(
        std::string_view body, std::size_t token_struct_size, model_parse_options options, bool require_object, const char* error_message, std::string* transfer = nullptr);
    [[nodiscard]] static std::optional<json_token_storage> parse_owning_field(
        std::string_view& input, std::size_t depth, std::size_t token_struct_size, bool require_object, json_parse_budget& budget);
    [[nodiscard]] static std::optional<json_token_storage> extract_indexed_subtree(
        const indexed_json_cursor& cursor, std::size_t token_struct_size, bool require_object, json_parse_budget& budget);

private:
    friend class json_indexing_wire_sink;

    std::shared_ptr<json_document> doc_;
    std::uint32_t node_index_{0};
    std::string_view slice_;
};

class json_indexing_wire_sink final {
public:
    json_indexing_wire_sink();
    json_indexing_wire_sink(const json_indexing_wire_sink&) = delete;
    json_indexing_wire_sink& operator=(const json_indexing_wire_sink&) = delete;
    ~json_indexing_wire_sink();

    void begin_object();
    void end_object();
    void begin_array();
    void end_array();

    void append_compiled_member_key(std::string_view encoded_member_key, std::string_view unescaped_name);
    void append_dynamic_member_key(bool comma, std::string_view name);

    void append_null();
    void append_boolean(bool value);
    void append_string_value(std::string_view value);
    void append_literal_quoted_token(const char* data, std::size_t size);
    void append_literal_number_token(std::string_view formatted, bool nonzero_significand);
    void append_binary(byte_view value, bytes_encoding encoding);
    void append_indexed_token(const json_token_storage& token, json_node_kind empty_kind);

    template <bool stringify_i64, std::integral integer_type>
    void append_integer_value(integer_type value) {
        if constexpr (std::is_signed_v<integer_type>) {
            append_signed_integer(static_cast<std::int64_t>(value), stringify_i64);
        } else {
            append_unsigned_integer(static_cast<std::uint64_t>(value), stringify_i64);
        }
    }

    template <std::floating_point float_type>
    void append_floating_value(float_type value, const char* error_message) {
        if constexpr (std::same_as<float_type, float>) {
            append_float(value, error_message);
        } else {
            append_double(value, error_message);
        }
    }

    [[nodiscard]] json_token_storage finish() &&;

private:
    void append_signed_integer(std::int64_t value, bool stringify);
    void append_unsigned_integer(std::uint64_t value, bool stringify);
    void append_float(float value, const char* error_message);
    void append_double(double value, const char* error_message);

    json_wire_sink wire_;
    std::shared_ptr<json_document_build_block> block_;
};

template <bool stringify_i64 = false, bool decimal_num = false, typename output_type, typename value_type>
void append_json_scalar(output_type& output, const value_type& value) {
    using t_type = std::remove_cvref_t<value_type>;
    constexpr bool indexing = std::same_as<output_type, json_indexing_wire_sink>;
    if constexpr (std::same_as<t_type, bool>) {
        if constexpr (indexing) {
            output.append_boolean(value);
        } else {
            output.append(value ? std::string_view("true") : std::string_view("false"));
        }
    } else if constexpr (is_model_integer<t_type>) {
        if constexpr (indexing) {
            output.template append_integer_value<stringify_i64>(value);
        } else {
            if constexpr (stringify_i64) {
                output.push_back('"');
            }
            if constexpr (requires { output.append_integer(value); }) {
                output.append_integer(value);
            } else {
                append_decimal(output, value);
            }
            if constexpr (stringify_i64) {
                output.push_back('"');
            }
        }
    } else if constexpr (is_model_floating<t_type>) {
        constexpr const char* error = "JSON number cannot be formatted";
        if constexpr (indexing) {
            output.append_floating_value(value, error);
        } else {
            if (!std::isfinite(value)) {
                output.append(std::string_view("null"));
                return;
            }
            if constexpr (requires { output.append_floating(value, error); }) {
                output.append_floating(value, error);
            } else {
                append_number(output, value, error);
            }
        }
    } else if constexpr (is_ruvia_uuid<t_type>) {
        std::array<char, uuid::text_size + 2> token;
        token.front() = '"';
        (void)value.format_to(std::span<char, uuid::text_size>(token.data() + 1, uuid::text_size));
        token.back() = '"';
        if constexpr (indexing) {
            output.append_literal_quoted_token(token.data(), token.size());
        } else {
            output.append(token.data(), token.size());
        }
    } else if constexpr (is_ruvia_decimal<t_type>) {
        constexpr std::size_t quote_width = decimal_num ? 0 : 1;
        std::array<char, decimal::max_text_size + 2 * quote_width> token;
        const auto formatted = value.format_to(std::span<char, decimal::max_text_size>(token.data() + quote_width, decimal::max_text_size));
        if constexpr (decimal_num) {
            if constexpr (indexing) {
                output.append_literal_number_token(formatted, !value.is_zero());
            } else {
                output.append(formatted);
            }
        } else {
            token.front() = '"';
            token[formatted.size() + 1] = '"';
            if constexpr (indexing) {
                output.append_literal_quoted_token(token.data(), formatted.size() + 2);
            } else {
                output.append(token.data(), formatted.size() + 2);
            }
        }
    } else if constexpr (is_chrono_timestamp<t_type>) {
        std::array<char, rfc3339_utc_max_size + 2> token;
        const auto formatted = format_model_timestamp(value, std::span<char, rfc3339_utc_max_size>(token.data() + 1, rfc3339_utc_max_size));
        token.front() = '"';
        token[formatted.size() + 1] = '"';
        if constexpr (indexing) {
            output.append_literal_quoted_token(token.data(), formatted.size() + 2);
        } else {
            output.append(token.data(), formatted.size() + 2);
        }
    } else if constexpr (is_civil_date<t_type>) {
        std::array<char, civil_date_wire_size + 2> token;
        token.front() = '"';
        format_model_civil_date(value, std::span<char, civil_date_wire_size>(token.data() + 1, civil_date_wire_size));
        token.back() = '"';
        if constexpr (indexing) {
            output.append_literal_quoted_token(token.data(), token.size());
        } else {
            output.append(token.data(), token.size());
        }
    } else if constexpr (is_ruvia_enum<t_type>) {
        if constexpr (indexing) {
            output.append_string_value(require_enum_name(value));
        } else {
            append_json_string(output, require_enum_name(value));
        }
    } else if constexpr (is_model_text<t_type> || std::same_as<t_type, std::string> || std::same_as<t_type, std::string_view>) {
        if constexpr (indexing) {
            output.append_string_value(std::string_view(value));
        } else {
            append_json_string(output, std::string_view(value));
        }
    } else {
        static_assert(always_false<t_type>, "unsupported JSON scalar type");
    }
}

template <typename value_type, bytes_encoding bin_encoding = bytes_encoding::base64, bool stringify_i64 = false, bool decimal_num = false, typename output_type>
void append_json_value(output_type& output, const value_type& value);

template <model_field_type value_type>
[[nodiscard]] json_token_storage encode_json_token(const value_type& value) {
    json_indexing_wire_sink sink;
    append_json_value(sink, value);
    return std::move(sink).finish();
}

template <typename token_type, typename input_type>
[[nodiscard]] std::optional<token_type> parse_dynamic_json_token(input_type& input, std::size_t depth, json_parse_budget& budget);

}  // namespace detail

template <typename t_type>
class json_field_lookup;

namespace detail {

template <typename t_type>
concept json_read_target = model_input_field<t_type> || std::same_as<t_type, std::string>;

template <typename t_type>
[[nodiscard]] std::optional<t_type> decode_indexed_json_from_remaining(const indexed_json_cursor& cursor, model_parse_options options, bool coerce_scalars);

}  // namespace detail

template <typename t_type>
class json_field_lookup final {
public:
    json_field_lookup(const json_field_lookup&) = delete;
    json_field_lookup(json_field_lookup&&) = default;
    json_field_lookup& operator=(const json_field_lookup&) = delete;
    json_field_lookup& operator=(json_field_lookup&&) = delete;

    [[nodiscard]] unique_lookup_status status() const noexcept {
        return status_;
    }

    [[nodiscard]] const std::optional<t_type>& value() const& noexcept RUVIA_LIFETIMEBOUND {
        return value_;
    }
    const std::optional<t_type>& value() const&& = delete;

    [[nodiscard]] std::optional<t_type> take_value() && noexcept(std::is_nothrow_move_constructible_v<t_type>) {
        return std::move(value_);
    }

private:
    template <bool, bool>
    friend class basic_json_token;

    explicit json_field_lookup(unique_lookup_status status) noexcept :
        status_(status) {}

    explicit json_field_lookup(std::optional<t_type>&& value) noexcept(std::is_nothrow_move_constructible_v<t_type>) :
        status_(unique_lookup_status::found),
        value_(std::move(value)) {}

    unique_lookup_status status_;
    std::optional<t_type> value_;
};

// A view owns its index but not its input. Only owning tokens may share
// subtrees with an owning result; a view must materialize them under budget.
template <bool object_only, bool borrowed>
class basic_json_token final {
    using child_type = basic_json_token<false, borrowed>;
    static constexpr auto default_kind = object_only ? json_node_kind::object : json_node_kind::null;
    static constexpr std::string_view default_token = object_only ? "{}" : "null";
    static constexpr const char* invalid_message = object_only ? "invalid JSON object" : "invalid JSON value";

public:
    using kind_type = json_node_kind;

    basic_json_token() noexcept :
        storage_(default_token) {}

    template <json_object_model model_type>
        requires(!borrowed)
    explicit basic_json_token(const model_type& value) :
        storage_(detail::encode_json_token(value)) {}

    basic_json_token(const basic_json_token&)
        requires borrowed
    = default;
    basic_json_token& operator=(const basic_json_token&)
        requires borrowed
    = default;
    basic_json_token(basic_json_token&& other) noexcept :
        storage_(std::move(other.storage_), default_token) {}
    basic_json_token& operator=(basic_json_token&& other) noexcept {
        storage_.move_assign(std::move(other.storage_), default_token);
        return *this;
    }

    [[nodiscard]] static tl::expected<basic_json_token, model_parse_error> parse(borrowed_text body RUVIA_LIFETIMEBOUND, model_parse_options options = {})
        requires borrowed
    {
        return parsed_token(detail::json_token_storage::parse_borrowed(body.view(), sizeof(basic_json_token), options, object_only, invalid_message));
    }

    [[nodiscard]] static tl::expected<basic_json_token, model_parse_error> parse(std::string_view body, model_parse_options options = {})
        requires(!borrowed)
    {
        return parsed_token(detail::json_token_storage::parse_owned(body, sizeof(basic_json_token), options, object_only, invalid_message));
    }

    template <std::same_as<std::string> string_type>
        requires(!borrowed)
    [[nodiscard]] static tl::expected<basic_json_token, model_parse_error> parse(string_type&& body, model_parse_options options = {}) {
        return parsed_token(detail::json_token_storage::parse_owned(body, sizeof(basic_json_token), options, object_only, invalid_message, &body));
    }

    template <typename value_type>
        requires(!borrowed && !object_only && (model_field_type<value_type> || std::same_as<value_type, std::nullptr_t> || std::convertible_to<const value_type&, borrowed_text>))
    [[nodiscard]] static basic_json_token from(const value_type& value) {
        if constexpr (std::same_as<value_type, std::nullptr_t>) {
            return {};
        } else if constexpr (std::same_as<value_type, basic_json_token>) {
            return value.clone();
        } else if constexpr (model_field_type<value_type>) {
            return basic_json_token(detail::encode_json_token(value));
        } else {
            return from(model_string_view(value));
        }
    }

    template <typename value_type>
        requires requires(const value_type& item) { basic_json_token::from(item); }
    [[nodiscard]] static basic_json_token from(const std::optional<value_type>& value) {
        return value ? from(*value) : basic_json_token{};
    }

    [[nodiscard]] std::string_view view() const& noexcept RUVIA_LIFETIMEBOUND {
        return storage_.view();
    }
    std::string_view view() const&& = delete;

    [[nodiscard]] basic_json_token clone() const
        requires(!borrowed)
    {
        return basic_json_token(storage_.clone(default_token));
    }

    [[nodiscard]] std::string take_string() &&
        requires(!borrowed)
    {
        return storage_.take_string(default_token);
    }

    [[nodiscard]] kind_type kind() const noexcept {
        return storage_.kind(default_kind);
    }

    [[nodiscard]] bool is_object() const noexcept {
        return kind() == kind_type::object;
    }
    [[nodiscard]] bool is_array() const noexcept {
        return kind() == kind_type::array;
    }
    [[nodiscard]] bool is_string() const noexcept {
        return kind() == kind_type::string;
    }
    [[nodiscard]] bool is_number() const noexcept {
        return kind() == kind_type::number;
    }
    [[nodiscard]] bool is_boolean() const noexcept {
        return kind() == kind_type::boolean;
    }
    [[nodiscard]] bool is_null() const noexcept {
        return kind() == kind_type::null;
    }

    template <detail::json_read_target t_type>
    [[nodiscard]] std::optional<t_type> get() const& {
        return read<t_type>(storage_.cursor(default_kind), false);
    }
    template <detail::json_read_target t_type>
    std::optional<t_type> get() const&& = delete;

    template <detail::json_read_target t_type>
    [[nodiscard]] std::optional<t_type> get_coerced() const& {
        return read<t_type>(storage_.cursor(default_kind), true);
    }
    template <detail::json_read_target t_type>
    std::optional<t_type> get_coerced() const&& = delete;

    template <detail::json_read_target t_type>
    [[nodiscard]] json_field_lookup<t_type> get(std::string_view field) const& {
        return lookup<t_type>(field, false);
    }
    template <detail::json_read_target t_type>
    json_field_lookup<t_type> get(std::string_view) const&& = delete;

    template <detail::json_read_target t_type>
    [[nodiscard]] json_field_lookup<t_type> get_coerced(std::string_view field) const& {
        return lookup<t_type>(field, true);
    }
    template <detail::json_read_target t_type>
    json_field_lookup<t_type> get_coerced(std::string_view) const&& = delete;

    template <typename visitor_type>
    [[nodiscard]] bool for_each_field(visitor_type&& visitor) const& {
        auto adapter = [&visitor](std::string_view key, detail::json_token_storage&& storage) {
            const child_type child(std::move(storage));
            return static_cast<bool>(visitor(key, child));
        };
        return storage_.visit_fields(object_only, adapter);
    }
    template <typename visitor_type>
    bool for_each_field(visitor_type&&) const&& = delete;

    template <typename visitor_type>
        requires(!object_only)
    [[nodiscard]] bool for_each_element(visitor_type&& visitor) const& {
        auto adapter = [&visitor](detail::json_token_storage&& storage) {
            const child_type child(std::move(storage));
            return static_cast<bool>(visitor(child));
        };
        return storage_.visit_elements(adapter);
    }
    template <typename visitor_type>
    bool for_each_element(visitor_type&&) const&& = delete;

    template <typename visitor_type>
        requires(!object_only && requires(visitor_type&& visitor, const child_type& value) { { std::forward<visitor_type>(visitor)(value) } -> std::same_as<void>; })
    [[nodiscard]] bool visit_pointer(std::string_view pointer, visitor_type&& visitor) const& {
        if (pointer.empty()) {
            std::forward<visitor_type>(visitor)(*this);
            return true;
        }
        auto resolved = storage_.resolve_pointer(pointer);
        if (!resolved) {
            return false;
        }
        const child_type child(std::move(*resolved));
        std::forward<visitor_type>(visitor)(child);
        return true;
    }
    template <typename visitor_type>
    bool visit_pointer(std::string_view, visitor_type&&) const&& = delete;

    [[nodiscard]] friend bool operator==(const basic_json_token& left, const basic_json_token& right) noexcept {
        return left.view() == right.view();
    }

private:
    template <bool, bool>
    friend class basic_json_token;
    friend struct detail::json_token_options_access;
    template <typename token_type, typename input_type>
    friend std::optional<token_type> detail::parse_dynamic_json_token(input_type&, std::size_t, detail::json_parse_budget&);

    explicit basic_json_token(detail::json_token_storage&& storage) noexcept :
        storage_(std::move(storage)) {}

    [[nodiscard]] static tl::expected<basic_json_token, model_parse_error> parsed_token(tl::expected<detail::json_token_storage, model_parse_error>&& parsed) {
        if (!parsed) {
            return tl::unexpected(std::move(parsed).error());
        }
        return basic_json_token(std::move(*parsed));
    }

    template <typename t_type>
    [[nodiscard]] std::optional<t_type> read(const detail::indexed_json_cursor& cursor, bool coerce_scalars) const {
        if constexpr (!borrowed && (detail::is_ruvia_json_value<t_type> || detail::is_ruvia_json_object<t_type>)) {
            if constexpr (detail::is_ruvia_json_object<t_type>) {
                if (cursor.kind() != json_node_kind::object) {
                    return std::nullopt;
                }
            }
            if (cursor.has_document()) {
                return t_type(cursor.to_token_storage());
            }
            if constexpr (t_type::default_kind == default_kind) {
                return t_type{};
            }
        }
        return detail::decode_indexed_json_from_remaining<t_type>(cursor, storage_.effective_options(), coerce_scalars);
    }

    template <typename t_type>
    [[nodiscard]] json_field_lookup<t_type> lookup(std::string_view field, bool coerce_scalars) const {
        const auto match = storage_.cursor(default_kind).find_member(field);
        if (match.status_ != unique_lookup_status::found) {
            return json_field_lookup<t_type>(match.status_);
        }
        return json_field_lookup<t_type>(read<t_type>(match.value_, coerce_scalars));
    }

    detail::json_token_storage storage_;
};

namespace detail {

struct json_token_options_access final {
    template <typename token_type>
    [[nodiscard]] static model_parse_options effective_options(const token_type& token) noexcept {
        return token.storage_.effective_options();
    }

    template <typename token_type>
    [[nodiscard]] static const json_token_storage& storage(const token_type& token) noexcept {
        return token.storage_;
    }

    template <typename token_type>
    [[nodiscard]] static indexed_json_cursor cursor(const token_type& token) noexcept {
        return token.storage_.cursor(token_type::default_kind);
    }

    [[nodiscard]] static model_parse_options tighten(model_parse_options requested, model_parse_options bound) noexcept {
        return {
            .max_array_elements_ = (std::min)(requested.max_array_elements_, bound.max_array_elements_),
            .max_representation_bytes_ = (std::min)(requested.max_representation_bytes_, bound.max_representation_bytes_),
            .max_scanned_tokens_ = (std::min)(requested.max_scanned_tokens_, bound.max_scanned_tokens_),
            .reject_unknown_fields_ = requested.reject_unknown_fields_ || bound.reject_unknown_fields_,
            .reject_duplicate_keys_ = requested.reject_duplicate_keys_ || bound.reject_duplicate_keys_,
            .coerce_scalars_ = requested.coerce_scalars_,
            .bracket_notation_ = requested.bracket_notation_,
        };
    }
};

struct json_discriminator final {
    std::string_view name_;
    std::string_view tag_;
};

struct model_json_access final {
    template <typename model_type, typename output_type>
    static void append(output_type& output, const model_type& model);

    template <typename model_type, typename output_type>
    static void append_members_only(output_type& output, const model_type& model, std::optional<json_discriminator> discriminator = {});
};

template <typename output_type, typename sequence_type, typename write_type>
void append_json_sequence(output_type& output, const sequence_type& value, const write_type& write_item) {
    if constexpr (std::same_as<output_type, json_indexing_wire_sink>) {
        output.begin_array();
        for (const auto& item : value) {
            write_item(item);
        }
        output.end_array();
    } else {
        output.push_back('[');
        bool first = true;
        for (const auto& item : value) {
            if (!first) {
                output.push_back(',');
            }
            first = false;
            write_item(item);
        }
        output.push_back(']');
    }
}

template <typename map_type, typename output_type>
void append_json_map(output_type& output, const map_type& value) {
    if constexpr (std::same_as<output_type, json_indexing_wire_sink>) {
        output.begin_object();
        bool first = true;
        for (const auto& entry : value) {
            output.append_dynamic_member_key(!first, entry.key_.view());
            first = false;
            append_json_value(output, entry.value_);
        }
        output.end_object();
    } else {
        output.push_back('{');
        bool first = true;
        for (const auto& entry : value) {
            if (!first) {
                output.push_back(',');
            }
            first = false;
            append_json_string(output, entry.key_.view());
            output.push_back(':');
            append_json_value(output, entry.value_);
        }
        output.push_back('}');
    }
}

template <typename value_type, bytes_encoding bin_encoding, bool stringify_i64, bool decimal_num, typename output_type>
void append_json_value(output_type& output, const value_type& value) {
    using t_type = std::remove_cvref_t<value_type>;
    if constexpr (is_optional_v<t_type>) {
        if (value) {
            append_json_value<typename is_optional_type<t_type>::value_type, bin_encoding, stringify_i64, decimal_num>(output, *value);
        } else if constexpr (std::same_as<output_type, json_indexing_wire_sink>) {
            output.append_null();
        } else {
            output.append(std::string_view("null"));
        }
    } else if constexpr (is_ruvia_bytes<t_type>) {
        if constexpr (std::same_as<output_type, std::string>) {
            append_model_binary(output, value.view(), bin_encoding);
        } else {
            output.append_binary(value.view(), bin_encoding);
        }
    } else if constexpr (is_model<t_type>) {
        model_json_access::append(output, value);
    } else if constexpr (is_tagged_variant<t_type>) {
        value.append_json(output);
    } else if constexpr (is_ruvia_json_value<t_type> || is_ruvia_json_object<t_type>) {
        if constexpr (std::same_as<output_type, json_indexing_wire_sink>) {
            output.append_indexed_token(json_token_options_access::storage(value), is_ruvia_json_object<t_type> ? json_node_kind::object : json_node_kind::null);
        } else {
            output.append(value.view());
        }
    } else if constexpr (is_model_sequence<t_type>) {
        append_json_sequence(output, value, [&output](const auto& item) {
            append_json_value<typename t_type::value_type, bin_encoding>(output, item);
        });
    } else if constexpr (model_output_traits<t_type>::value) {
        model_output_traits<t_type>::append(output, value);
    } else if constexpr (is_ruvia_map<t_type>) {
        append_json_map(output, value);
    } else {
        append_json_scalar<stringify_i64, decimal_num>(output, value);
    }
}

template <typename token_type, typename input_type>
[[nodiscard]] std::optional<token_type> parse_dynamic_json_token(input_type& input, std::size_t depth, json_parse_budget& budget) {
    constexpr bool require_object = is_ruvia_json_object<token_type>;
    auto storage = [&]() {
        if constexpr (std::same_as<input_type, std::string_view>) {
            return json_token_storage::parse_owning_field(input, depth, sizeof(token_type), require_object, budget);
        } else {
            return json_token_storage::extract_indexed_subtree(input, sizeof(token_type), require_object, budget);
        }
    }();
    if (!storage) {
        return std::nullopt;
    }
    return token_type(std::move(*storage));
}

[[nodiscard]] std::optional<decimal> parse_json_fixed_decimal(std::string_view number, bool nonzero_significand) noexcept;

template <typename t_type, bytes_encoding bin_encoding = bytes_encoding::base64, bool allow_stringified_int64 = false, typename input_type>
[[nodiscard]] std::optional<t_type> parse_json_value(input_type& input, std::size_t depth, json_parse_budget& budget, bool* element_had_issue);

// The caller charges keys as fields or map entries, or has already scanned them for a tag.
template <typename input_type, typename visitor_type>
[[nodiscard]] bool visit_json_members(input_type& input, std::size_t depth, json_parse_budget& budget, const visitor_type& visit) {
    if constexpr (std::same_as<input_type, std::string_view>) {
        return consume_json_object_fields(input, depth, visit, [&budget](std::size_t bytes, bool first) noexcept {
            return budget.consume_owned_text(bytes, json_text_charge::once, first);
        });
    } else {
        auto adapter = [&visit](std::string_view key, indexed_json_cursor child) {
            return visit(key, child);
        };
        return input.visit_members(adapter);
    }
}

// Recover only after a complete child. Keep its specific diagnostics and never
// refund scanned tokens when retrying a mismatched value as an opaque subtree.
template <typename input_type>
[[nodiscard]] bool recover_invalid_json_element(input_type& input, std::size_t depth, json_parse_budget& budget, std::size_t checkpoint, bool inner_issue, std::string_view expected) {
    if (budget.exhausted()) {
        return false;
    }
    if (inner_issue) {
        return true;
    }
    if (!budget.has_issue_sink()) {
        return false;
    }
    budget.restore_elements(checkpoint);
    if (!budget.skip_value(input, depth)) {
        return false;
    }
    budget.add_issue(budget.path(), "invalid_type", expected);
    return true;
}

template <typename collection_type, bytes_encoding bin_encoding, typename input_type>
[[nodiscard]] std::optional<collection_type> parse_json_collection(input_type& input, std::size_t depth, json_parse_budget& budget, bool* element_had_issue) {
    constexpr bool indexed = !std::same_as<input_type, std::string_view>;
    constexpr bool charge_per_item = !indexed || contains_dynamic_json<collection_type>;
    collection_type value;
    if constexpr (indexed) {
        constexpr auto kind = is_ruvia_map<collection_type> ? json_node_kind::object : json_node_kind::array;
        if (input.kind() != kind) {
            return std::nullopt;
        }
        if (!input.has_document()) {
            return value;
        }
        if (!budget.reserve_indexed_collection(value, input.child_count())) {
            return std::nullopt;
        }
    }

    bool any_issue = false;
    if constexpr (is_ruvia_map<collection_type>) {
        using mapped_type = typename collection_type::mapped_type;
        const auto read_entry = [&](std::string_view key, auto& child) {
            if (charge_per_item && !budget.consume_collection_items<collection_type>()) {
                return false;
            }
            const model_path path(budget.path(), key);
            const json_parse_budget::path_scope scope(budget, path);
            const auto position = model_collection_parse_access<collection_type>::prepare_map_key(value, key);
            if (position.index_ != value.size()) {
                if (!budget.has_issue_sink() || !budget.skip_value(child, depth + 1)) {
                    return false;
                }
                budget.add_issue(path, "duplicate", "is duplicated");
                any_issue = true;
                return true;
            }
            const auto checkpoint = budget.element_checkpoint();
            bool inner_issue = false;
            auto element = parse_json_value<mapped_type>(child, depth + 1, budget, &inner_issue);
            if (!element) {
                any_issue = true;
                return recover_invalid_json_element(child, depth + 1, budget, checkpoint, inner_issue, expected_type_name<mapped_type>());
            }
            any_issue = any_issue || inner_issue;
            if (!budget.consume_owned_text(key.size())) {
                return false;
            }
            model_collection_parse_access<collection_type>::emplace_parsed_map_new(value, key, std::move(*element), position);
            return true;
        };
        if (!visit_json_members(input, depth, budget, read_entry)) {
            return std::nullopt;
        }
    } else {
        using element_type = typename collection_type::value_type;
        std::size_t index = 0;
        const auto read_element = [&](auto& child) {
            if (charge_per_item && !budget.consume_collection_items<collection_type>()) {
                return false;
            }
            const model_path path(budget.path(), index++);
            const json_parse_budget::path_scope scope(budget, path);
            const auto checkpoint = budget.element_checkpoint();
            bool inner_issue = false;
            auto element = parse_json_value<element_type, bin_encoding>(child, depth + 1, budget, &inner_issue);
            if (!element) {
                any_issue = true;
                return recover_invalid_json_element(child, depth + 1, budget, checkpoint, inner_issue, expected_type_name<element_type, bin_encoding>());
            }
            any_issue = any_issue || inner_issue;
            model_collection_parse_access<collection_type>::emplace_parsed(value, std::move(*element));
            return true;
        };
        if constexpr (indexed) {
            const auto count = input.child_count();
            for (std::uint32_t i = 0; i < count; ++i) {
                const auto child = input.array_element(i);
                if (!read_element(child)) {
                    return std::nullopt;
                }
            }
        } else if (!consume_json_array_elements(input, depth, read_element)) {
            return std::nullopt;
        }
    }
    if (any_issue) {
        if (!element_had_issue) {
            return std::nullopt;
        }
        *element_had_issue = true;
    }
    return value;
}

template <typename parse_type>
[[nodiscard]] auto parse_json_string_as(std::string_view& input, json_parse_budget& budget, json_text_charge charge, const parse_type& parse) -> decltype(parse(std::string_view{})) {
    std::string decoded;
    const auto token = budget.parse_string(input, decoded, charge);
    if (!token) {
        return std::nullopt;
    }
    return parse(json_string_text(*token, decoded));
}

template <typename parse_type>
[[nodiscard]] auto parse_json_string_as(const indexed_json_cursor& cursor, json_parse_budget& budget, json_text_charge charge, const parse_type& parse) -> decltype(parse(std::string_view{})) {
    std::string_view raw;
    std::optional<std::string> decoded;
    if (!cursor.read_string(budget, charge, raw, decoded)) {
        return std::nullopt;
    }
    return parse(decoded ? std::string_view(*decoded) : raw);
}

template <typename field_type, bytes_encoding bin_encoding, bool allow_stringified_int64, typename input_type>
[[nodiscard]] std::optional<field_type> decode_json_token(input_type& input, std::size_t depth, json_parse_budget& budget, bool* element_had_issue) {
    constexpr bool text = std::same_as<input_type, std::string_view>;
    if constexpr (is_ruvia_string<field_type> || is_ruvia_bytes<field_type>) {
        // Scratch is needed only for escaped strings. Transfer it to string fields.
        std::optional<std::string> decoded;
        std::string_view raw;
        bool parsed_string = false;
        if constexpr (text) {
            const auto token = parse_json_string_with_budget(input, decoded, [&budget](std::size_t bytes, bool first) noexcept {
                return budget.consume_owned_text(bytes, json_text_charge::twice, first);
            });
            if (token) {
                raw = token->raw();
                parsed_string = true;
            }
        } else if (input.read_string(budget, json_text_charge::twice, raw, decoded)) {
            parsed_string = true;
        }
        if (!parsed_string) {
            if constexpr (is_optional_v<field_type>) {
                using inner_type = typename is_optional_type<field_type>::value_type;
                if constexpr (text) {
                    if (consume_json_literal(input, "null")) {
                        return field_type{std::nullopt};
                    }
                } else if (input.kind() == json_node_kind::null) {
                    return field_type{std::nullopt};
                }
                auto parsed = decode_json_token<inner_type, bin_encoding, allow_stringified_int64>(input, depth, budget, element_had_issue);
                if (!parsed) {
                    return std::nullopt;
                }
                return field_type{std::move(*parsed)};
            } else if constexpr (is_ruvia_string<field_type>) {
                if (budget.coerce_scalars() && !budget.exhausted()) {
                    if constexpr (text) {
                        if (consume_json_literal(input, "true")) {
                            return budget.consume_owned_text(4) ? std::make_optional<field_type>(std::string_view("true")) : std::nullopt;
                        }
                        if (consume_json_literal(input, "false")) {
                            return budget.consume_owned_text(5) ? std::make_optional<field_type>(std::string_view("false")) : std::nullopt;
                        }
                        skip_json_whitespace(input);
                        const auto token = scan_json_number_token(input);
                        if (token.length_ > 0) {
                            const auto slice = input.substr(0, token.length_);
                            if (!budget.consume_owned_text(slice.size())) {
                                return std::nullopt;
                            }
                            input.remove_prefix(token.length_);
                            return std::make_optional<field_type>(slice);
                        }
                    } else {
                        if (const auto boolean_value = input.read_bool()) {
                            const std::string_view literal = *boolean_value ? "true" : "false";
                            return budget.consume_owned_text(literal.size()) ? std::make_optional<field_type>(literal) : std::nullopt;
                        }
                        if (const auto number = input.read_number()) {
                            return budget.consume_owned_text(number->slice_.size()) ? std::make_optional<field_type>(number->slice_) : std::nullopt;
                        }
                    }
                }
            }
            return std::nullopt;
        }
        if (!decoded && !budget.consume_owned_text(raw.size())) {
            return std::nullopt;
        }
        if constexpr (is_optional_v<field_type>) {
            using inner_type = typename is_optional_type<field_type>::value_type;
            if constexpr (text) {
                if (consume_json_literal(input, "null")) {
                    return field_type{std::nullopt};
                }
            } else if (input.kind() == json_node_kind::null) {
                return field_type{std::nullopt};
            }
            auto parsed = decode_json_token<inner_type, bin_encoding, allow_stringified_int64>(input, depth, budget, element_had_issue);
            if (!parsed) {
                return std::nullopt;
            }
            return field_type{std::move(*parsed)};
        } else if constexpr (is_ruvia_string<field_type>) {
            return decoded ? std::make_optional<field_type>(std::move(*decoded)) : std::make_optional<field_type>(raw);
        } else {
            return decode_model_binary(decoded ? std::string_view(*decoded) : raw, bin_encoding);
        }
    } else if constexpr (is_ruvia_uuid<field_type>) {
        return parse_json_string_as(input, budget, json_text_charge::twice, uuid::try_parse);
    } else if constexpr (is_chrono_timestamp<field_type>) {
        return parse_json_string_as(input, budget, json_text_charge::twice, try_parse_rfc3339<typename field_type::duration>);
    } else if constexpr (is_civil_date<field_type>) {
        return parse_json_string_as(input, budget, json_text_charge::twice, try_parse_civil_date);
    } else if constexpr (is_ruvia_array<field_type> || is_ruvia_boxed_array<field_type> || is_ruvia_map<field_type>) {
        return parse_json_collection<field_type, bin_encoding>(input, depth, budget, element_had_issue);
    } else if constexpr (std::same_as<field_type, bool>) {
        if constexpr (text) {
            if (consume_json_literal(input, "true")) {
                return true;
            }
            if (consume_json_literal(input, "false")) {
                return false;
            }
        } else if (const auto boolean_value = input.read_bool()) {
            return boolean_value;
        }
        if (!budget.coerce_scalars()) {
            return std::nullopt;
        }
        [[nodiscard]] extern std::optional<bool> parse_request_bool(std::string_view decoded) noexcept;
        if constexpr (text) {
            skip_json_whitespace(input);
            if (input.starts_with('"')) {
                return parse_json_string_as(input, budget, json_text_charge::once, parse_request_bool);
            }
            const auto token = scan_json_number_token(input);
            if (token.length_ == 1) {
                const char ch = input.front();
                if (ch == '0' || ch == '1') {
                    input.remove_prefix(1);
                    return ch == '1';
                }
            }
            return std::nullopt;
        } else {
            if (input.kind() == json_node_kind::string) {
                return parse_json_string_as(input, budget, json_text_charge::once, parse_request_bool);
            }
            if (const auto number = input.read_number()) {
                if (number->slice_ == "1") {
                    return true;
                }
                if (number->slice_ == "0") {
                    return false;
                }
            }
            return std::nullopt;
        }
    } else if constexpr (is_model_scalar<field_type> || is_ruvia_decimal<field_type>) {
        if (is_ruvia_decimal<field_type> || allow_stringified_int64 || budget.coerce_scalars()) {
            bool quoted = false;
            if constexpr (text) {
                skip_json_whitespace(input);
                quoted = input.starts_with('"');
            } else {
                quoted = input.kind() == json_node_kind::string;
            }
            if (quoted) {
                if constexpr (is_ruvia_decimal<field_type>) {
                    return parse_json_string_as(input, budget, json_text_charge::once, decimal::try_parse);
                } else if constexpr (is_model_floating<field_type>) {
                    return parse_json_string_as(input, budget, json_text_charge::once, [](std::string_view text_value) noexcept -> std::optional<field_type> {
                        const auto parsed = parse_decimal_number<field_type>(text_value);
                        return parsed && std::isfinite(*parsed) ? parsed : std::nullopt;
                    });
                } else {
                    return parse_json_string_as(input, budget, json_text_charge::once, parse_integer<field_type>);
                }
            }
        }
        if constexpr (is_model_integer<field_type>) {
            if (budget.coerce_scalars()) {
                if constexpr (text) {
                    if (consume_json_literal(input, "true")) {
                        return field_type{1};
                    }
                    if (consume_json_literal(input, "false")) {
                        return field_type{0};
                    }
                } else if (const auto boolean_value = input.read_bool()) {
                    return static_cast<field_type>(*boolean_value ? 1 : 0);
                }
            }
        }
        if constexpr (!text) {
            const auto number = input.read_number();
            if (!number) {
                return std::nullopt;
            }
            if constexpr (is_ruvia_decimal<field_type>) {
                return parse_json_fixed_decimal(number->slice_, number->nonzero_significand_);
            } else if constexpr (is_model_floating<field_type>) {
                return convert_decimal_number<field_type>(number->slice_, number->nonzero_significand_);
            } else {
                return parse_integer<field_type>(number->slice_);
            }
        } else if constexpr (is_ruvia_decimal<field_type>) {
            const auto token = scan_json_number_token(input);
            if (token.length_ == 0) {
                return std::nullopt;
            }
            const auto slice = input.substr(0, token.length_);
            input.remove_prefix(token.length_);
            return parse_json_fixed_decimal(slice, token.nonzero_significand_);
        } else {
            field_type value{};
            if (!parse_json_number_value(input, value)) {
                return std::nullopt;
            }
            return value;
        }
    } else if constexpr (is_schema_json_leaf<field_type>) {
        return json_schema_field_codec<field_type>::parse(input, depth, budget, element_had_issue);
    } else {
        static_assert(always_false<field_type>, "RUVIA_MODEL JSON field type is not supported");
    }
}

template <typename t_type, bytes_encoding bin_encoding, bool allow_stringified_int64, typename input_type>
[[nodiscard]] std::optional<t_type> parse_json_value(input_type& input, std::size_t depth, json_parse_budget& budget, bool* element_had_issue) {
    using field_type = std::remove_cvref_t<t_type>;
    if (depth > max_json_depth || budget.exhausted()) {
        return std::nullopt;
    }
    if constexpr (is_ruvia_json_value<field_type> || is_ruvia_json_object<field_type>) {
        return parse_dynamic_json_token<field_type>(input, depth, budget);
    } else {
        if (!budget.consume_scanned_token()) {
            return std::nullopt;
        }
        if constexpr (std::same_as<input_type, std::string_view>) {
            // A type mismatch must leave the entire value available for recovery.
            auto remaining = input;
            auto value = decode_json_token<field_type, bin_encoding, allow_stringified_int64>(remaining, depth, budget, element_had_issue);
            if (value || (element_had_issue && *element_had_issue)) {
                input = remaining;
            }
            return value;
        } else {
            return decode_json_token<field_type, bin_encoding, allow_stringified_int64>(input, depth, budget, element_had_issue);
        }
    }
}

template <typename t_type, typename input_type>
[[nodiscard]] std::optional<t_type> parse_complete_json_value(const input_type& source, json_parse_budget& budget, bool& had_recorded_issues) {
    // Dynamic tokens charge their handle together with the document, before indexing.
    if constexpr (!is_ruvia_json_value<t_type> && !is_ruvia_json_object<t_type>) {
        if (!budget.consume_bytes(sizeof(t_type))) {
            return std::nullopt;
        }
    }
    using cursor_type = std::conditional_t<std::same_as<input_type, indexed_json_cursor>, const indexed_json_cursor&, std::string_view>;
    cursor_type input = source;
    bool element_had_issue = false;
    auto value = parse_json_value<t_type>(input, 0, budget, budget.has_issue_sink() ? &element_had_issue : nullptr);
    if constexpr (std::same_as<cursor_type, std::string_view>) {
        skip_json_whitespace(input);
        if (!input.empty()) {
            return std::nullopt;
        }
    }
    if (budget.exhausted()) {
        return std::nullopt;
    }
    had_recorded_issues = budget.has_recorded_issues() || element_had_issue;
    return value;
}

template <typename t_type>
[[nodiscard]] std::optional<t_type> decode_indexed_json_from_remaining(const indexed_json_cursor& cursor, model_parse_options options, bool coerce_scalars) {
    using decoded_type = std::conditional_t<std::same_as<t_type, std::string>, model_string, t_type>;
    options.coerce_scalars_ = coerce_scalars;
    bool had_issues = false;
    json_parse_budget budget(json_parse_budget::remaining_budget_tag{}, options);
    auto value = parse_complete_json_value<decoded_type>(cursor, budget, had_issues);
    if (!value || had_issues) {
        return std::nullopt;
    }
    if constexpr (contains_schema_json_type<t_type>) {
        if (!json_schema_validation_codec<std::remove_cvref_t<t_type>>::valid(*value)) {
            return std::nullopt;
        }
    }
    if constexpr (std::same_as<t_type, std::string>) {
        return std::move(*value).take_string();
    } else {
        return value;
    }
}

}  // namespace detail

template <bool object_only, bool borrowed>
void append_json(std::string& output, const basic_json_token<object_only, borrowed>& value) {
    output.append(value.view());
}

template <bool object_only, bool borrowed>
[[nodiscard]] std::string to_json(const basic_json_token<object_only, borrowed>& value) {
    return std::string(value.view());
}

template <typename t_type, std::same_as<std::string> string_type>
    requires(std::same_as<t_type, json_value> || std::same_as<t_type, json_object>)
[[nodiscard]] tl::expected<t_type, model_parse_error> parse_json(string_type&& body, model_parse_options options = {}) {
    return t_type::parse(std::move(body), options);
}

template <bool object_only, bool borrowed>
struct json_model_codec<basic_json_token<object_only, borrowed>> final {
    using token_type = basic_json_token<object_only, borrowed>;
    static constexpr bool borrows_storage = borrowed;

    [[nodiscard]] static std::string serialize(const token_type& value) {
        return to_json(value);
    }
    [[nodiscard]] static tl::expected<token_type, model_parse_error> parse(std::string_view text, model_parse_options options = {})
        requires(!borrowed)
    {
        return token_type::parse(text, options);
    }
};

}  // namespace ruvia
