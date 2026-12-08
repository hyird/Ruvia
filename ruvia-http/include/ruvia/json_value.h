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

#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/fixed_string.h"
#include "ruvia/json_codec.h"
#include "ruvia/model_value.h"
#include "ruvia/utf8.h"
#include "ruvia/validation_issue.h"

namespace ruvia {

struct model_parse_options final {
    std::size_t max_array_elements_{64 * 1024};
    std::size_t max_representation_bytes_{16 * 1024 * 1024};
    bool reject_unknown_fields_{false};
};

class model_parse_error final {
public:
    enum class code_type : std::uint8_t {
        invalid_format,
        validation_failed,
    };

    explicit model_parse_error(code_type code, std::string_view message, std::vector<validation_issue> issues = {});
    model_parse_error(const model_parse_error&) = delete;
    model_parse_error& operator=(const model_parse_error&) = delete;
    model_parse_error(model_parse_error&&) noexcept = default;
    model_parse_error& operator=(model_parse_error&&) = delete;

    [[nodiscard]] code_type code() const noexcept {
        return code_;
    }
    [[nodiscard]] std::string_view message() const& noexcept RUVIA_LIFETIMEBOUND {
        return message_;
    }
    std::string_view message() const&& = delete;
    [[nodiscard]] const std::vector<validation_issue>& issues() const& noexcept RUVIA_LIFETIMEBOUND {
        return issues_;
    }
    const std::vector<validation_issue>& issues() const&& = delete;
    [[nodiscard]] std::string take_message() && noexcept;
    std::string take_message() & = delete;
    [[nodiscard]] std::vector<validation_issue> take_issues() && noexcept;

private:
    code_type code_;
    std::string message_;
    std::vector<validation_issue> issues_;
};

template <typename t_type>
class model_parse_result final {
public:
    explicit model_parse_result(t_type&& value) noexcept(std::is_nothrow_move_constructible_v<t_type>) :
        state_(std::in_place_index<0>, std::move(value)) {}
    explicit model_parse_result(model_parse_error&& error) noexcept :
        state_(std::in_place_index<1>, std::move(error)) {}
    model_parse_result(const model_parse_result&) = delete;
    model_parse_result& operator=(const model_parse_result&) = delete;
    model_parse_result(model_parse_result&&) noexcept(std::is_nothrow_move_constructible_v<t_type>) = default;
    model_parse_result& operator=(model_parse_result&&) = delete;

    [[nodiscard]] bool has_value() const noexcept {
        return state_.index() == 0;
    }
    [[nodiscard]] const t_type& value() const& RUVIA_LIFETIMEBOUND {
        if (!has_value()) {
            throw std::logic_error("model parse result has no value");
        }
        return std::get<0>(state_);
    }
    const t_type& value() const&& = delete;
    [[nodiscard]] t_type take_value() && {
        if (!has_value()) {
            throw std::logic_error("model parse result has no value");
        }
        return std::move(std::get<0>(state_));
    }
    [[nodiscard]] const model_parse_error& error() const& RUVIA_LIFETIMEBOUND {
        if (has_value()) {
            throw std::logic_error("model parse result has no error");
        }
        return std::get<1>(state_);
    }
    const model_parse_error& error() const&& = delete;
    [[nodiscard]] model_parse_error take_error() && {
        if (has_value()) {
            throw std::logic_error("model parse result has no error");
        }
        return std::move(std::get<1>(state_));
    }

private:
    std::variant<t_type, model_parse_error> state_;
};

class json_object;
class json_value;

template <fixed_string tag_name, typename model_type>
struct tagged_case final {
    static constexpr auto tag = tag_name;
    using type = model_type;
};

template <fixed_string discriminator_field, typename... case_types>
class tagged_variant;

namespace detail {

enum class model_field_state : std::uint8_t {
    missing,
    parsed,
    null,
    invalid_type,
    duplicate,
    element_invalid,
};

template <typename t_type>
inline constexpr bool is_ruvia_json_value = std::is_same_v<std::remove_cvref_t<t_type>, json_value>;

template <typename t_type>
inline constexpr bool is_ruvia_json_object = std::is_same_v<std::remove_cvref_t<t_type>, json_object>;

template <typename t_type>
struct tagged_variant_traits final : std::false_type {};

template <fixed_string discriminator, typename... case_types>
struct tagged_variant_traits<tagged_variant<discriminator, case_types...>> final : std::true_type {};

template <typename t_type>
inline constexpr bool is_tagged_variant = tagged_variant_traits<std::remove_cvref_t<t_type>>::value;

template <typename t_type>
inline constexpr bool is_model = requires { typename std::remove_cvref_t<t_type>::ruvia_model_schema_type; };

template <typename t_type>
inline constexpr bool model_field_value = is_ruvia_string<t_type> || is_ruvia_bytes<t_type> || is_model_scalar<t_type> || is_ruvia_enum<t_type> || is_ruvia_uuid<t_type> || is_ruvia_decimal<t_type> || is_chrono_timestamp<t_type> || is_civil_date<t_type> || is_ruvia_json_value<t_type> || is_ruvia_json_object<t_type> || is_model<t_type> || is_tagged_variant<t_type>;

template <typename value_type>
inline constexpr bool model_field_value<array<value_type>> = model_field_value<std::remove_cvref_t<value_type>>;

template <typename value_type>
inline constexpr bool model_field_value<boxed_array<value_type>> = model_field_value<std::remove_cvref_t<value_type>>;

template <typename value_type>
inline constexpr bool model_field_value<map<value_type>> = model_field_value<std::remove_cvref_t<value_type>>;

template <typename t_type>
inline constexpr bool is_model_field = model_field_value<std::remove_cvref_t<t_type>>;

template <typename t_type>
inline constexpr bool is_model_json_value = is_model_field<t_type>;

// Customization points specialized for dynamic JSON tokens (below) and
// declarative schema types (in model_json.h), keeping json_value.h self-contained.
template <typename t_type>
struct json_model_codec;

template <typename t_type>
inline constexpr bool is_schema_json_leaf = is_model<t_type> || is_ruvia_enum<t_type> || is_tagged_variant<t_type>;

template <typename t_type>
inline constexpr bool contains_schema_json_value = is_schema_json_leaf<std::remove_cvref_t<t_type>>;

template <typename value_type>
inline constexpr bool contains_schema_json_value<array<value_type>> = contains_schema_json_value<std::remove_cvref_t<value_type>>;

template <typename value_type>
inline constexpr bool contains_schema_json_value<boxed_array<value_type>> = contains_schema_json_value<std::remove_cvref_t<value_type>>;

template <typename value_type>
inline constexpr bool contains_schema_json_value<map<value_type>> = contains_schema_json_value<std::remove_cvref_t<value_type>>;

template <typename t_type>
inline constexpr bool contains_schema_json_type = contains_schema_json_value<std::remove_cvref_t<t_type>>;

template <typename t_type>
struct json_schema_field_codec;

template <typename t_type>
struct json_schema_validation_codec;

namespace model {

template <typename t_type, bytes_encoding bin_encoding = bytes_encoding::base64>
[[nodiscard]] constexpr std::string_view expected_type_name() noexcept {
    using value_type = std::remove_cvref_t<t_type>;
    if constexpr (detail::is_ruvia_bytes<value_type>) {
        if constexpr (bin_encoding == bytes_encoding::base64url) {
            return "must be a base64url string";
        } else if constexpr (bin_encoding == bytes_encoding::hex) {
            return "must be a hex string";
        } else {
            return "must be a padded base64 string";
        }
    } else if constexpr (detail::is_ruvia_string<value_type>) {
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

class model_path final {
public:
    constexpr model_path() noexcept = default;

    constexpr model_path(const model_path& parent, std::string_view field) noexcept :
        parent_(&parent),
        field_(field) {}

    constexpr model_path(const model_path& parent, std::size_t index) noexcept :
        parent_(&parent),
        index_(index),
        indexed_(true) {}

    model_path(const model_path&) = delete;
    model_path& operator=(const model_path&) = delete;

    [[nodiscard]] constexpr std::optional<std::string_view> single_field() const noexcept {
        if (parent_ != nullptr && parent_->parent_ == nullptr && !indexed_) {
            return field_;
        }
        return std::nullopt;
    }

    [[nodiscard]] constexpr std::size_t size_hint() const noexcept {
        if (parent_ == nullptr) {
            return 0;
        }
        const auto parent_size = parent_->size_hint();
        if (indexed_) {
            return parent_size + 2U + decimal_size(index_);
        }
        if (field_.empty()) {
            return parent_size;
        }
        return parent_size + (parent_size == 0 ? 0U : 1U) + field_.size();
    }

    // Renders at most buffer.size() bytes; the last code point may be partial.
    [[nodiscard]] std::string_view render_to(std::span<char> buffer RUVIA_LIFETIMEBOUND) const noexcept;
    void render(std::string& output) const;
    [[nodiscard]] validation_issue make_issue(std::string_view code, std::string_view message) const;

private:
    void append_to_buffer(std::span<char> buffer, std::size_t& length) const noexcept;

    const model_path* parent_{nullptr};
    std::string_view field_{};
    std::size_t index_{0};
    bool indexed_{false};
};

}  // namespace model

class json_parse_budget final {
public:
    explicit json_parse_budget(model_parse_options options = {}, std::vector<validation_issue>* issues = nullptr) noexcept;

    class path_scope final {
    public:
        path_scope(json_parse_budget& budget, const model::model_path& path) noexcept :
            budget_(budget),
            previous_(std::exchange(budget.path_, &path)) {}
        path_scope(const path_scope&) = delete;
        path_scope& operator=(const path_scope&) = delete;
        ~path_scope() {
            budget_.path_ = previous_;
        }

    private:
        json_parse_budget& budget_;
        const model::model_path* previous_;
    };

    [[nodiscard]] const model::model_path& path() const noexcept {
        return *path_;
    }

    [[nodiscard]] bool has_issue_sink() const noexcept {
        return issues_ != nullptr;
    }

    void add_issue(const model::model_path& target, std::string_view code, std::string_view message);

    [[nodiscard]] bool rejects_unknown_fields() const noexcept {
        return reject_unknown_fields_;
    }

    void record_unknown_field();

    [[nodiscard]] bool unknown_rejected() const noexcept {
        return unknown_rejected_;
    }

    [[nodiscard]] bool has_recorded_issues() const noexcept {
        return has_recorded_issues_;
    }

    [[nodiscard]] bool consume_bytes(std::size_t bytes_value) noexcept;
    [[nodiscard]] bool consume_owned_text(std::size_t bytes, std::size_t copies = 1) noexcept;
    [[nodiscard]] bool consume_owned_text_chunk(std::size_t bytes, std::size_t copies, bool first_chunk) noexcept;
    [[nodiscard]] bool consume_element() noexcept;

    [[nodiscard]] bool exhausted() const noexcept {
        return exhausted_;
    }

    [[nodiscard]] std::size_t element_checkpoint() const noexcept {
        return elements_;
    }

    void restore_elements(std::size_t checkpoint) noexcept {
        elements_ = checkpoint;
    }

    [[nodiscard]] bool skip_value(std::string_view& input, std::size_t depth) noexcept;

private:
    std::size_t elements_;
    std::size_t bytes_;
    bool exhausted_{false};
    bool reject_unknown_fields_;
    bool unknown_rejected_{false};
    bool has_recorded_issues_{false};
    std::vector<validation_issue>* issues_;
    model::model_path root_path_;
    const model::model_path* path_{&root_path_};
};

[[nodiscard]] unique_lookup<std::string_view> find_json_member(std::string_view object, std::string_view field);

class json_wire_sink final {
public:
    static constexpr std::size_t inline_capacity = 1024;

    json_wire_sink() noexcept = default;
    json_wire_sink(const json_wire_sink&) = delete;
    json_wire_sink& operator=(const json_wire_sink&) = delete;

    void push_back(char ch) {
        if (!spilled_ && inline_size_ < inline_capacity) {
            inline_[inline_size_++] = ch;
            return;
        }
        push_back_slow(ch);
    }

    void append(const char* data, std::size_t count) {
        if (count == 0) {
            return;
        }
        if (!spilled_ && count <= inline_capacity - inline_size_) {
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
        if (!spilled_ && inline_capacity - inline_size_ >= max_decimal_size) {
            const auto formatted = format_decimal(std::span<char, max_decimal_size>(inline_.data() + inline_size_, max_decimal_size), value);
            inline_size_ += formatted.size();
            return;
        }
        std::array<char, max_decimal_size> digits;
        append(format_decimal(digits, value));
    }

    template <std::floating_point float_type>
    void append_floating(float_type value, const char* error_message) {
        if (!spilled_ && inline_capacity - inline_size_ >= 64) {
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

    [[nodiscard]] std::string finish() &&;

private:
    void spill(std::size_t extra);
    void push_back_slow(char ch);
    void append_slow(const char* data, std::size_t count);

    std::array<char, inline_capacity> inline_;
    std::size_t inline_size_{0};
    std::string overflow_;
    bool spilled_{false};
};

template <bool stringify_i64 = false, bool decimal_num = false, typename output_type, typename value_type>
void append_json_scalar(output_type& output, const value_type& value) {
    using t_type = std::remove_cvref_t<value_type>;
    if constexpr (std::same_as<t_type, bool>) {
        output.append(value ? std::string_view("true") : std::string_view("false"));
    } else if constexpr (is_model_integer<t_type>) {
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
    } else if constexpr (is_model_floating<t_type>) {
        if (!std::isfinite(value)) {
            output.append(std::string_view("null"));
            return;
        }
        constexpr const char* error = "JSON number cannot be formatted";
        if constexpr (requires { output.append_floating(value, error); }) {
            output.append_floating(value, error);
        } else {
            append_number(output, value, error);
        }
    } else if constexpr (is_ruvia_uuid<t_type>) {
        std::array<char, uuid::text_size + 2> token;
        token.front() = '"';
        (void)value.format_to(std::span<char, uuid::text_size>(token.data() + 1, uuid::text_size));
        token.back() = '"';
        output.append(token.data(), token.size());
    } else if constexpr (is_ruvia_decimal<t_type>) {
        constexpr std::size_t quote_width = decimal_num ? 0 : 1;
        constexpr auto max_size = decimal_format_access::text_size;
        std::array<char, max_size + 2 * quote_width> token;
        const auto formatted = decimal_format_access::format_to(value, std::span<char, max_size>(token.data() + quote_width, max_size));
        if constexpr (decimal_num) {
            output.append(formatted);
        } else {
            char* const start = token.data() + max_size - formatted.size();
            *start = '"';
            token.back() = '"';
            output.append(start, formatted.size() + 2);
        }
    } else if constexpr (is_chrono_timestamp<t_type>) {
        std::array<char, rfc3339_utc_max_size + 2> token;
        const auto formatted = format_model_timestamp(value, std::span<char, rfc3339_utc_max_size>(token.data() + 1, rfc3339_utc_max_size));
        token.front() = '"';
        token[formatted.size() + 1] = '"';
        output.append(token.data(), formatted.size() + 2);
    } else if constexpr (is_civil_date<t_type>) {
        std::array<char, civil_date_wire_size + 2> token;
        token.front() = '"';
        format_model_civil_date(value, std::span<char, civil_date_wire_size>(token.data() + 1, civil_date_wire_size));
        token.back() = '"';
        output.append(token.data(), token.size());
    } else if constexpr (is_ruvia_enum<t_type>) {
        append_json_string(output, require_enum_name(value));
    } else if constexpr (is_ruvia_string<t_type>) {
        append_json_string(output, value.view());
    } else {
        static_assert(always_false<t_type>, "unsupported JSON scalar type");
    }
}

[[nodiscard]] inline std::optional<std::string_view> consume_json_view_token(std::string_view& input, std::size_t depth, bool require_object, json_parse_budget& budget) {
    auto remaining = input;
    skip_json_whitespace(remaining);
    if (require_object && (remaining.empty() || remaining.front() != '{')) {
        return std::nullopt;
    }
    const auto start = remaining;
    if (!budget.skip_value(remaining, depth)) {
        return std::nullopt;
    }
    input = remaining;
    return start.substr(0, start.size() - remaining.size());
}

template <typename view_type>
[[nodiscard]] std::optional<view_type> parse_json_view_value(std::string_view& input, std::size_t depth, model_string_storage string_storage, bool require_object, json_parse_budget& budget);

template <typename value_type, bytes_encoding bin_encoding = bytes_encoding::base64, bool stringify_i64 = false, bool decimal_num = false, typename output_type>
void append_json_value(output_type& output, const value_type& value);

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
    friend class json_object;
    friend class json_value;

    explicit json_field_lookup(unique_lookup_status status) noexcept :
        status_(status) {}

    explicit json_field_lookup(std::optional<t_type>&& value) noexcept(std::is_nothrow_move_constructible_v<t_type>) :
        status_(unique_lookup_status::found),
        value_(std::move(value)) {}

    unique_lookup_status status_;
    std::optional<t_type> value_;
};

namespace detail {

template <typename derived_type, fixed_string default_token>
class json_token_base {
public:
    json_token_base(const json_token_base&) = delete;
    json_token_base& operator=(const json_token_base&) = delete;

    json_token_base(json_token_base&& other) noexcept :
        storage_(std::move(other.storage_)) {
        other.storage_.assign_borrowed(default_token.view());
    }

    json_token_base& operator=(json_token_base&& other) {
        if (this != &other) {
            storage_ = std::move(other.storage_);
            other.storage_.assign_borrowed(default_token.view());
        }
        return *this;
    }

    [[nodiscard]] std::string_view view() const& noexcept RUVIA_LIFETIMEBOUND {
        return storage_.view();
    }
    [[nodiscard]] std::string_view view() const&& = delete;

    [[nodiscard]] derived_type clone() const {
        return derived_type(storage_.rebind());
    }

    [[nodiscard]] derived_type take_owned() && {
        storage_.own_borrowed_in_place();
        return std::move(static_cast<derived_type&>(*this));
    }
    derived_type take_owned() & = delete;

    [[nodiscard]] std::string take_string() && {
        auto taken = std::move(storage_).take();
        storage_.assign_borrowed(default_token.view());
        return taken;
    }
    std::string take_string() & = delete;

    template <typename visitor_type>
    [[nodiscard]] bool for_each_field(visitor_type&& visitor) const&;
    template <typename visitor_type>
    bool for_each_field(visitor_type&&) const&& = delete;

    [[nodiscard]] friend bool operator==(const derived_type& left, const derived_type& right) noexcept {
        return left.view() == right.view();
    }

protected:
    friend struct model_value_factory;
    friend struct model_value_rebind_access;
    friend struct owned_json_document_parser;
    template <typename view_type>
    friend std::optional<view_type> parse_json_view_value(std::string_view&, std::size_t, model_string_storage, bool, json_parse_budget&);

    json_token_base(borrowed_model_token_tag, std::string_view body) noexcept :
        storage_(body) {}

    explicit json_token_base(model_text_storage&& storage) noexcept :
        storage_(std::move(storage)) {}

    template <typename model_type>
        requires((is_model<model_type> || is_tagged_variant<model_type>) && requires(json_wire_sink& sink_value, const model_type& v) { json_model_codec<model_type>::append_wire(sink_value, v); })
    explicit json_token_base(const model_type& value) {
        json_wire_sink sink;
        json_model_codec<model_type>::append_wire(sink, value);
        storage_.assign_owned(std::move(sink).finish());
    }

    template <typename body_type>
    [[nodiscard]] static model_parse_result<derived_type> parse_token(body_type&& body, model_parse_options options, bool require_object, const char* error_message, bool strip_whitespace = false) {
        json_parse_budget budget(options);
        const std::string_view full_view(body);
        std::string_view remaining = full_view;
        if (budget.consume_bytes(sizeof(derived_type))) {
            const auto token = consume_json_view_token(remaining, 0, require_object, budget);
            skip_json_whitespace(remaining);
            if (token && remaining.empty()) {
                if constexpr (std::same_as<body_type, std::string>) {
                    const std::size_t charged_bytes = strip_whitespace ? token->size() : body.size();
                    if (budget.consume_owned_text(charged_bytes)) {
                        if (strip_whitespace) {
                            const auto start = static_cast<std::size_t>(token->data() - body.data());
                            body.resize(start + token->size());
                            body.erase(0, start);
                        }
                        derived_type token_value;
                        token_value.storage_.assign_owned(std::move(body));
                        return model_parse_result<derived_type>(std::move(token_value));
                    }
                } else {
                    return model_parse_result<derived_type>(derived_type(borrowed_model_token_tag{}, strip_whitespace ? *token : full_view));
                }
            }
        }
        return model_parse_result<derived_type>(model_parse_error(model_parse_error::code_type::invalid_format, error_message));
    }

    void assign_owned(std::string_view value) {
        storage_.assign_owned(value);
    }

    void own_for_model() {
        storage_.own_borrowed_in_place();
    }

    [[nodiscard]] derived_type rebind_for_model() const& {
        return clone();
    }

    [[nodiscard]] derived_type rebind_for_model() && {
        return std::move(*this).take_owned();
    }

    model_text_storage storage_;
};

}  // namespace detail

class json_value final : public detail::json_token_base<json_value, "null"> {
    using base_type = detail::json_token_base<json_value, "null">;

public:
    enum class kind_type : std::uint8_t { object,
        array,
        string,
        number,
        boolean,
        null };

    json_value() noexcept :
        base_type(detail::borrowed_model_token_tag{}, "null") {}

    template <typename model_type>
        requires((detail::is_model<model_type> || detail::is_tagged_variant<model_type>) && requires(detail::json_wire_sink& sink_value, const model_type& v) { detail::json_model_codec<model_type>::append_wire(sink_value, v); })
    explicit json_value(const model_type& value) :
        base_type(value) {}

    [[nodiscard]] static model_parse_result<json_value> parse(borrowed_text body RUVIA_LIFETIMEBOUND, model_parse_options options = {});

    template <std::same_as<std::string> string_type>
    [[nodiscard]] static model_parse_result<json_value> parse(string_type&& body, model_parse_options options = {}) {
        return parse_token(std::move(body), options, false, "invalid JSON value");
    }

    json_value(const json_value&) = delete;
    json_value& operator=(const json_value&) = delete;
    json_value(json_value&&) noexcept = default;
    json_value& operator=(json_value&&) = default;

    [[nodiscard]] kind_type kind() const noexcept;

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

    template <typename t_type>
        requires detail::is_model_field<t_type>
    [[nodiscard]] std::optional<t_type> get() const& RUVIA_LIFETIMEBOUND;
    template <typename t_type>
        requires detail::is_model_field<t_type>
    std::optional<t_type> get() const&& = delete;

    template <typename t_type>
        requires detail::is_model_field<t_type>
    [[nodiscard]] json_field_lookup<t_type> get(std::string_view field) const& RUVIA_LIFETIMEBOUND;
    template <typename t_type>
        requires detail::is_model_field<t_type>
    json_field_lookup<t_type> get(std::string_view field) const&& = delete;

    template <typename visitor_type>
    [[nodiscard]] bool for_each_element(visitor_type&& visitor) const&;
    template <typename visitor_type>
    bool for_each_element(visitor_type&&) const&& = delete;

    template <typename visitor_type>
        requires requires(visitor_type&& visitor, const json_value& value) { { std::forward<visitor_type>(visitor)(value) } -> std::same_as<void>; }
    [[nodiscard]] bool visit_pointer(std::string_view pointer, visitor_type&& visitor) const& {
        const auto selected = find_pointer(pointer);
        if (!selected) {
            return false;
        }
        const json_value token(detail::borrowed_model_token_tag{}, *selected);
        std::forward<visitor_type>(visitor)(token);
        return true;
    }
    template <typename visitor_type>
    bool visit_pointer(std::string_view, visitor_type&&) const&& = delete;

private:
    [[nodiscard]] std::optional<std::string_view> find_pointer(std::string_view pointer) const&;

    friend class json_object;
    template <typename, fixed_string>
    friend class detail::json_token_base;
    friend struct detail::model_value_factory;
    friend struct detail::model_value_rebind_access;
    template <typename view_type>
    friend std::optional<view_type> detail::parse_json_view_value(std::string_view&, std::size_t, detail::model_string_storage, bool, detail::json_parse_budget&);

    using base_type::base_type;
};

class json_object final : public detail::json_token_base<json_object, "{}"> {
    using base_type = detail::json_token_base<json_object, "{}">;

public:
    json_object() noexcept :
        base_type(detail::borrowed_model_token_tag{}, "{}") {}

    template <typename model_type>
        requires((detail::is_model<model_type> || detail::is_tagged_variant<model_type>) && requires(detail::json_wire_sink& sink_value, const model_type& v) { detail::json_model_codec<model_type>::append_wire(sink_value, v); })
    explicit json_object(const model_type& value) :
        base_type(value) {}

    [[nodiscard]] static model_parse_result<json_object> parse(borrowed_text body RUVIA_LIFETIMEBOUND, model_parse_options options = {});

    template <std::same_as<std::string> string_type>
    [[nodiscard]] static model_parse_result<json_object> parse(string_type&& body, model_parse_options options = {}) {
        return parse_token(std::move(body), options, true, "invalid JSON object");
    }

    json_object(const json_object&) = delete;
    json_object& operator=(const json_object&) = delete;
    json_object(json_object&&) noexcept = default;
    json_object& operator=(json_object&&) = default;

    template <typename t_type>
        requires detail::is_model_field<t_type>
    [[nodiscard]] json_field_lookup<t_type> get(std::string_view field) const& RUVIA_LIFETIMEBOUND;
    template <typename t_type>
        requires detail::is_model_field<t_type>
    json_field_lookup<t_type> get(std::string_view field) const&& = delete;

private:
    friend class json_value;
    template <typename, fixed_string>
    friend class detail::json_token_base;
    friend struct detail::model_value_factory;
    friend struct detail::model_value_rebind_access;
    template <typename view_type>
    friend std::optional<view_type> detail::parse_json_view_value(std::string_view&, std::size_t, detail::model_string_storage, bool, detail::json_parse_budget&);

    using base_type::base_type;
};

template <typename visitor_type>
[[nodiscard]] inline bool json_value::for_each_element(visitor_type&& visitor) const& {
    if (!is_array()) {
        return false;
    }
    auto input = view();
    if (!consume_json_array_elements(input, 0, [&visitor](std::string_view& element_input) {
        const auto start = element_input;
        if (!skip_json_value(element_input, 1)) {
            return false;
        }
        json_value value(detail::borrowed_model_token_tag{}, start.substr(0, start.size() - element_input.size()));
        return static_cast<bool>(visitor(value));
    })) {
        return false;
    }
    skip_json_whitespace(input);
    return input.empty();
}

namespace detail {

template <typename derived_type, fixed_string default_token>
template <typename visitor_type>
[[nodiscard]] inline bool json_token_base<derived_type, default_token>::for_each_field(visitor_type&& visitor) const& {
    if constexpr (std::is_same_v<derived_type, json_value>) {
        if (!static_cast<const json_value*>(this)->is_object()) {
            return false;
        }
    }
    return visit_json_object_fields(view(), [&](std::string_view key, std::string_view value_view) {
        skip_json_whitespace(value_view);
        json_value value(borrowed_model_token_tag{}, value_view);
        return static_cast<bool>(visitor(key, value));
    }) == json_object_visit_result::complete;
}

template <typename view_type>
[[nodiscard]] std::optional<view_type> parse_json_view_value(std::string_view& input, std::size_t depth, model_string_storage string_storage, bool require_object, json_parse_budget& budget) {
    auto remaining = input;
    const auto token = consume_json_view_token(remaining, depth, require_object, budget);
    if (!token) {
        return std::nullopt;
    }
    view_type value;
    if (string_storage == model_string_storage::owned) {
        if (!budget.consume_owned_text(token->size())) {
            return std::nullopt;
        }
        value.assign_owned(*token);
    } else {
        value.storage_.assign_borrowed(*token);
    }
    input = remaining;
    return value;
}

[[nodiscard]] std::optional<decimal> parse_json_fixed_decimal(std::string_view number, bool nonzero_significand) noexcept;

template <typename t_type, bytes_encoding bin_encoding = bytes_encoding::base64, bool allow_stringified_int64 = false>
[[nodiscard]] std::optional<t_type> parse_json_value(std::string_view& input, std::size_t depth, model_string_storage string_storage, json_parse_budget& budget, bool* element_had_issue = nullptr);

template <typename sequence_type>
struct json_sequence_value_traits;

template <typename element_type>
struct json_sequence_value_traits<array<element_type>> final {
    using value_type = element_type;

    static void emplace(array<element_type>& value, element_type&& element) {
        model_value_factory::emplace_parsed(value, std::move(element));
    }
};

template <typename element_type>
struct json_sequence_value_traits<boxed_array<element_type>> final {
    using value_type = element_type;

    static void emplace(boxed_array<element_type>& value, element_type&& element) {
        model_value_factory::emplace_parsed(value, std::move(element));
    }
};

// An element that failed to parse is kept as an issue when it recorded its
// own; otherwise, when the budget collects issues, it is skipped and reported
// as `expected`. False stops the container parse.
[[nodiscard]] inline bool recover_invalid_json_element(json_parse_budget& budget, std::string_view& input, std::size_t depth, std::size_t checkpoint, bool inner_issue, const model::model_path& path, std::string_view expected) {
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
    budget.add_issue(path, "invalid_type", expected);
    return true;
}

template <typename sequence_type, bytes_encoding bin_encoding = bytes_encoding::base64>
[[nodiscard]] std::optional<sequence_type> parse_json_sequence_value(std::string_view& input, std::size_t depth, model_string_storage string_storage, json_parse_budget& budget, bool* element_had_issue) {
    using traits_type = json_sequence_value_traits<std::remove_cvref_t<sequence_type>>;
    using element_type = typename traits_type::value_type;

    sequence_type value;
    std::size_t index = 0;
    bool any_elem_issue = false;
    const bool consumed = consume_json_array_elements(input, depth, [&](std::string_view& element_input) {
        if (!budget.consume_element()) {
            return false;
        }
        constexpr auto element_bytes = 4 * (sizeof(element_type) + sizeof(element_type*));
        if (!budget.consume_bytes(element_bytes)) {
            return false;
        }
        const model::model_path item_path(budget.path(), index++);
        const json_parse_budget::path_scope scope(budget, item_path);
        const auto elem_checkpoint = budget.element_checkpoint();
        bool inner_issue = false;
        auto element = parse_json_value<element_type, bin_encoding>(element_input, depth + 1, string_storage, budget, &inner_issue);
        if (element.has_value()) {
            if (inner_issue) {
                any_elem_issue = true;
            }
            traits_type::emplace(value, std::move(*element));
            return true;
        }
        any_elem_issue = true;
        return recover_invalid_json_element(budget, element_input, depth + 1, elem_checkpoint, inner_issue, item_path, model::expected_type_name<element_type, bin_encoding>());
    });
    if (!consumed || (any_elem_issue && element_had_issue == nullptr)) {
        return std::nullopt;
    }
    if (any_elem_issue) {
        *element_had_issue = true;
    }
    return value;
}

template <typename map_type>
[[nodiscard]] std::optional<map_type> parse_json_map_value(std::string_view& input, std::size_t depth, model_string_storage string_storage, json_parse_budget& budget, bool* element_had_issue) {
    using v_type = typename std::remove_cvref_t<map_type>::mapped_type;
    map_type value;
    bool any_elem_issue = false;
    const auto consume_key_allocation = [&budget](std::size_t bytes_value, bool first_chunk) noexcept {
        return budget.consume_owned_text_chunk(bytes_value, 1, first_chunk);
    };
    const bool consumed = consume_json_object_fields(input, depth, [&](std::string_view key, std::string_view& val_input) -> bool {
        if (!budget.consume_element()) {
            return false;
        }
        constexpr auto entry_bytes = 2 * sizeof(typename map_type::entry_type);
        if (!budget.consume_bytes(entry_bytes)) {
            return false;
        }
        const model::model_path entry_path(budget.path(), key);
        const json_parse_budget::path_scope scope(budget, entry_path);
        if (value.contains(key)) {
            if (!budget.has_issue_sink()) {
                return false;
            }
            if (!budget.skip_value(val_input, depth + 1)) {
                return false;
            }
            budget.add_issue(entry_path, "duplicate", "is duplicated");
            any_elem_issue = true;
            return true;
        }
        const auto elem_checkpoint = budget.element_checkpoint();
        bool inner_issue = false;
        auto parsed_val = parse_json_value<v_type>(val_input, depth + 1, string_storage, budget, &inner_issue);
        if (!parsed_val.has_value()) {
            any_elem_issue = true;
            return recover_invalid_json_element(budget, val_input, depth + 1, elem_checkpoint, inner_issue, entry_path, model::expected_type_name<v_type>());
        }
        if (inner_issue) {
            any_elem_issue = true;
        }
        if (!budget.consume_owned_text(key.size(), 1)) {
            return false;
        }
        (void)model_value_factory::emplace_parsed_map(value, string(key), std::move(*parsed_val));
        return true;
    }, consume_key_allocation);

    if (!consumed || (any_elem_issue && element_had_issue == nullptr)) {
        return std::nullopt;
    }
    if (any_elem_issue) {
        *element_had_issue = true;
    }
    return value;
}

// Decodes one JSON string, charging each owned chunk `copies` times, and
// converts its text with `parse`, which returns a std::optional.
template <typename parse_type>
[[nodiscard]] auto parse_json_string_as(std::string_view& input, json_parse_budget& budget, std::size_t copies, parse_type&& parse) -> decltype(parse(std::string_view{})) {
    std::string decoded;
    bool started = false;
    const auto token = parse_json_string(input, &decoded, [&](std::size_t chunk_bytes) noexcept {
        const bool first = !std::exchange(started, true);
        return budget.consume_owned_text_chunk(chunk_bytes, copies, first);
    });
    if (!token) {
        return std::nullopt;
    }
    return parse(json_string_text(*token, decoded));
}

template <typename t_type, bytes_encoding bin_encoding, bool allow_stringified_int64>
[[nodiscard]] std::optional<t_type> parse_json_value(std::string_view& input, std::size_t depth, model_string_storage string_storage, json_parse_budget& budget, bool* element_had_issue) {
    using field_type = std::remove_cvref_t<t_type>;
    if (depth > max_json_depth || budget.exhausted()) {
        return std::nullopt;
    }
    auto remaining = input;
    if constexpr (is_ruvia_string<field_type>) {
        if (const auto literal = detail::try_consume_json_literal_string(remaining)) {
            if (string_storage == model_string_storage::borrowed) {
                input = remaining;
                return model_value_factory::make_borrowed_string(*literal);
            }
            if (!budget.consume_owned_text(literal->size(), 1)) {
                return std::nullopt;
            }
            input = remaining;
            return field_type(*literal);
        }
        std::string decoded;
        bool started = false;
        const auto token = parse_json_string(remaining, &decoded, [&](std::size_t chunk_bytes) noexcept {
            const bool first = !std::exchange(started, true);
            return budget.consume_owned_text_chunk(chunk_bytes, 2, first);
        });
        if (!token.has_value()) {
            return std::nullopt;
        }
        if (token->encoding() == json_string_encoding::escaped) {
            input = remaining;
            field_type value;
            value.assign(std::move(decoded));
            return value;
        }
        if (string_storage == model_string_storage::borrowed) {
            input = remaining;
            return model_value_factory::make_borrowed_string(token->raw());
        }
        if (!budget.consume_owned_text(token->raw().size(), 1)) {
            return std::nullopt;
        }
        input = remaining;
        return field_type(token->raw());
    } else if constexpr (is_ruvia_bytes<field_type>) {
        std::string decoded;
        bool started = false;
        const auto token = parse_json_string(remaining, &decoded, [&](std::size_t chunk_bytes) noexcept {
            const bool first = !std::exchange(started, true);
            return budget.consume_owned_text_chunk(chunk_bytes, 2, first);
        });
        if (!token || (token->encoding() == json_string_encoding::literal && !budget.consume_owned_text(token->raw().size(), 1))) {
            return std::nullopt;
        }
        auto value = decode_model_binary(json_string_text(*token, decoded), bin_encoding);
        if (!value) {
            return std::nullopt;
        }
        input = remaining;
        return value;
    } else if constexpr (is_ruvia_uuid<field_type>) {
        const auto parsed = parse_json_string_as(remaining, budget, 2, [](std::string_view text) noexcept {
            return uuid::try_parse(text);
        });
        if (!parsed) {
            return std::nullopt;
        }
        input = remaining;
        return *parsed;
    } else if constexpr (is_ruvia_decimal<field_type>) {
        skip_json_whitespace(remaining);
        if (!remaining.empty() && remaining.front() == '"') {
            const auto parsed = parse_json_string_as(remaining, budget, 1, [](std::string_view text) noexcept {
                return decimal::try_parse(text);
            });
            if (!parsed) {
                return std::nullopt;
            }
            input = remaining;
            return *parsed;
        }
        const auto num_token = scan_json_number_token(remaining);
        if (num_token.length_ == 0) {
            return std::nullopt;
        }
        const auto parsed = parse_json_fixed_decimal(remaining.substr(0, num_token.length_), num_token.nonzero_significand_);
        if (!parsed) {
            return std::nullopt;
        }
        remaining.remove_prefix(num_token.length_);
        input = remaining;
        return *parsed;
    } else if constexpr (is_chrono_timestamp<field_type>) {
        const auto parsed = parse_json_string_as(remaining, budget, 2, [](std::string_view text) noexcept {
            return try_parse_rfc3339<typename field_type::duration>(text);
        });
        if (!parsed) {
            return std::nullopt;
        }
        input = remaining;
        return *parsed;
    } else if constexpr (is_civil_date<field_type>) {
        const auto parsed = parse_json_string_as(remaining, budget, 2, [](std::string_view text) noexcept {
            return try_parse_civil_date(text);
        });
        if (!parsed) {
            return std::nullopt;
        }
        input = remaining;
        return *parsed;
    } else if constexpr (is_ruvia_json_value<field_type> || is_ruvia_json_object<field_type>) {
        return parse_json_view_value<field_type>(input, depth, string_storage, is_ruvia_json_object<field_type>, budget);
    } else if constexpr (is_ruvia_array<field_type> || is_ruvia_boxed_array<field_type>) {
        auto parsed_value = parse_json_sequence_value<field_type, bin_encoding>(remaining, depth, string_storage, budget, element_had_issue);
        if (!parsed_value.has_value()) {
            return std::nullopt;
        }
        input = remaining;
        return parsed_value;
    } else if constexpr (is_ruvia_map<field_type>) {
        auto parsed_value = parse_json_map_value<field_type>(remaining, depth, string_storage, budget, element_had_issue);
        if (!parsed_value.has_value()) {
            return std::nullopt;
        }
        input = remaining;
        return parsed_value;
    } else if constexpr (std::is_same_v<field_type, bool>) {
        if (consume_json_literal(remaining, "true")) {
            input = remaining;
            return true;
        }
        if (consume_json_literal(remaining, "false")) {
            input = remaining;
            return false;
        }
        return std::nullopt;
    } else if constexpr (is_model_scalar<field_type>) {
        if constexpr (allow_stringified_int64) {
            skip_json_whitespace(remaining);
            if (!remaining.empty() && remaining.front() == '"') {
                const auto parsed_int = parse_json_string_as(remaining, budget, 1, [](std::string_view text) noexcept {
                    return parse_integer<field_type>(text);
                });
                if (!parsed_int) {
                    return std::nullopt;
                }
                input = remaining;
                return *parsed_int;
            }
        }
        field_type parsed_value{};
        if (!parse_json_number_value(remaining, parsed_value)) {
            return std::nullopt;
        }
        input = remaining;
        return parsed_value;
    } else if constexpr (is_schema_json_leaf<field_type>) {
        auto parsed_value = json_schema_field_codec<field_type>::parse(remaining, depth, string_storage, budget, element_had_issue);
        if (!parsed_value.has_value()) {
            if (element_had_issue != nullptr && *element_had_issue) {
                input = remaining;
            }
            return std::nullopt;
        }
        input = remaining;
        return parsed_value;
    } else {
        static_assert(always_false<field_type>, "RUVIA_MODEL JSON field type is not supported");
    }
}

template <typename t_type>
[[nodiscard]] std::optional<t_type> parse_complete_json_value(std::string_view input, model_string_storage string_storage, model_parse_options options = {}, std::vector<validation_issue>* issues = nullptr, bool* had_recorded_issues = nullptr) {
    json_parse_budget budget(options, issues);
    if (!budget.consume_bytes(sizeof(t_type))) {
        return std::nullopt;
    }
    bool element_had_issue = false;
    auto value = parse_json_value<t_type>(input, 0, string_storage, budget, issues != nullptr ? &element_had_issue : nullptr);
    skip_json_whitespace(input);
    if (!input.empty() || budget.exhausted()) {
        return std::nullopt;
    }
    if (had_recorded_issues != nullptr) {
        *had_recorded_issues = budget.unknown_rejected() || budget.has_recorded_issues() || element_had_issue;
    }
    if (budget.unknown_rejected() && issues == nullptr) {
        return std::nullopt;
    }
    return value;
}

template <typename t_type>
[[nodiscard]] std::optional<t_type> parse_json_document(std::string_view input, model_string_storage string_storage, model_parse_options options = {}) {
    bool had_issues = false;
    auto value = parse_complete_json_value<t_type>(input, string_storage, options, nullptr, &had_issues);
    if (!value || had_issues) {
        return std::nullopt;
    }
    if constexpr (contains_schema_json_type<t_type>) {
        if (!json_schema_validation_codec<std::remove_cvref_t<t_type>>::structure_valid(*value)) {
            return std::nullopt;
        }
    }
    return value;
}

}  // namespace detail

template <typename t_type>
    requires detail::is_model_field<t_type>
[[nodiscard]] inline std::optional<t_type> json_value::get() const& {
    auto parsed_value = detail::parse_json_document<t_type>(view(), detail::model_string_storage::borrowed);
    if (!parsed_value) {
        return std::nullopt;
    }
    if constexpr (detail::contains_schema_json_type<t_type>) {
        if (!detail::json_schema_validation_codec<std::remove_cvref_t<t_type>>::rules_valid(*parsed_value)) {
            return std::nullopt;
        }
    }
    return parsed_value;
}

template <typename t_type>
    requires detail::is_model_field<t_type>
[[nodiscard]] inline json_field_lookup<t_type> json_object::get(std::string_view field) const& {
    const auto match = detail::find_json_member(view(), field);
    if (match.status_ != unique_lookup_status::found) {
        return json_field_lookup<t_type>(match.status_);
    }
    auto parsed_value = detail::parse_json_document<t_type>(match.value_, detail::model_string_storage::borrowed);
    if (parsed_value) {
        if constexpr (detail::contains_schema_json_type<t_type>) {
            if (!detail::json_schema_validation_codec<std::remove_cvref_t<t_type>>::rules_valid(*parsed_value)) {
                parsed_value.reset();
            }
        }
    }
    return json_field_lookup<t_type>(std::move(parsed_value));
}

template <typename t_type>
    requires detail::is_model_field<t_type>
[[nodiscard]] inline json_field_lookup<t_type> json_value::get(std::string_view field) const& {
    if (!is_object()) {
        return json_field_lookup<t_type>(unique_lookup_status::absent);
    }
    const auto match = detail::find_json_member(view(), field);
    if (match.status_ != unique_lookup_status::found) {
        return json_field_lookup<t_type>(match.status_);
    }
    auto parsed_value = detail::parse_json_document<t_type>(match.value_, detail::model_string_storage::borrowed);
    if (parsed_value) {
        if constexpr (detail::contains_schema_json_type<t_type>) {
            if (!detail::json_schema_validation_codec<std::remove_cvref_t<t_type>>::rules_valid(*parsed_value)) {
                parsed_value.reset();
            }
        }
    }
    return json_field_lookup<t_type>(std::move(parsed_value));
}

void append_json(std::string& output, const json_value& value);
void append_json(std::string& output, const json_object& value);
[[nodiscard]] std::string to_json(const json_value& value);
[[nodiscard]] std::string to_json(const json_object& value);

namespace detail {

struct owned_json_document_parser final {
    template <typename token_type>
    [[nodiscard]] static model_parse_result<token_type> parse(std::string&& body, model_parse_options options) {
        return token_type::parse_token(std::move(body), options, is_ruvia_json_object<token_type>, "invalid JSON value", true);
    }
};

}  // namespace detail

template <typename t_type, std::same_as<std::string> string_type>
    requires(detail::is_ruvia_json_value<t_type> || detail::is_ruvia_json_object<t_type>)
[[nodiscard]] model_parse_result<t_type> parse_json(string_type&& body, model_parse_options options = {}) {
    return detail::owned_json_document_parser::parse<t_type>(std::move(body), options);
}

namespace detail {

template <>
struct json_model_codec<json_value> final {
    [[nodiscard]] static std::string serialize(const json_value& value) {
        return to_json(value);
    }
    [[nodiscard]] static model_parse_result<json_value> parse(std::string_view text) {
        return json_value::parse(std::string(text));
    }
};

template <>
struct json_model_codec<json_object> final {
    [[nodiscard]] static std::string serialize(const json_object& value) {
        return to_json(value);
    }
    [[nodiscard]] static model_parse_result<json_object> parse(std::string_view text) {
        auto parsed = json_object::parse(std::string(text));
        if (!parsed.has_value()) {
            return model_parse_result<json_object>(model_parse_error(model_parse_error::code_type::invalid_format, "invalid JSON value"));
        }
        return parsed;
    }
};

}  // namespace detail

}  // namespace ruvia
