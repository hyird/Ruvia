#pragma once

#include <algorithm>
#include <array>
#include <charconv>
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
#include "ruvia/http_header.h"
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
struct tagged_variant_traits : std::false_type {};

template <fixed_string discriminator, typename... case_types>
struct tagged_variant_traits<tagged_variant<discriminator, case_types...>> : std::true_type {};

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

// Customization point specialized for dynamic JSON tokens (below) and
// declarative models (in model_json.h), so web headers can serialize/parse
// JSON without including model.h.
template <typename t_type>
struct json_model_codec;

namespace model {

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

    [[nodiscard]] std::string_view render_to(std::span<char> buffer RUVIA_LIFETIMEBOUND) const noexcept;
    void render(std::string& output) const;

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

[[nodiscard]] bool is_complete_json_value(std::string_view body, model_parse_options options, bool require_object) noexcept;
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
            std::memcpy(inline_ + inline_size_, data, count);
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
            const auto formatted = format_decimal(std::span<char, max_decimal_size>(inline_ + inline_size_, max_decimal_size), value);
            inline_size_ += formatted.size();
            return;
        }
        std::array<char, max_decimal_size> digits;
        append(format_decimal(digits, value));
    }

    template <std::floating_point float_type>
    void append_floating(float_type value, const char* error_message) {
        if (!spilled_ && inline_capacity - inline_size_ >= 64) {
            char* const start = inline_ + inline_size_;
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

    template <typename fn_type>
    void append_via_string(fn_type&& fn) {
        if (spilled_) {
            fn(overflow_);
            return;
        }
        std::string scratch;
        fn(scratch);
        append(scratch);
    }

    [[nodiscard]] std::string finish() &&;

private:
    void spill(std::size_t extra);
    void push_back_slow(char ch);
    void append_slow(const char* data, std::size_t count);

    char inline_[inline_capacity];
    std::size_t inline_size_{0};
    std::string overflow_;
    bool spilled_{false};
};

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
    template <typename view_type>
    friend std::optional<view_type> parse_json_view_value(std::string_view&, std::size_t, model_string_storage, bool, json_parse_budget&);

    json_token_base(borrowed_model_token_tag, std::string_view body) noexcept :
        storage_(body) {}

    explicit json_token_base(model_text_storage&& storage) noexcept :
        storage_(std::move(storage)) {}

    template <typename model_type>
        requires(is_model<model_type> || is_tagged_variant<model_type>)
    explicit json_token_base(const model_type& value) {
        json_wire_sink sink;
        append_json_value(sink, value);
        storage_.assign_owned(std::move(sink).finish());
    }

    template <typename body_type>
    [[nodiscard]] static model_parse_result<derived_type> parse_token(body_type&& body, model_parse_options options, bool require_object, const char* error_message) {
        if (!is_complete_json_value(body, options, require_object)) {
            return model_parse_result<derived_type>(model_parse_error(model_parse_error::code_type::invalid_format, error_message));
        }
        if constexpr (std::same_as<body_type, std::string>) {
            derived_type token;
            token.storage_.assign_owned(std::move(body));
            return model_parse_result<derived_type>(std::move(token));
        } else {
            return model_parse_result<derived_type>(derived_type(borrowed_model_token_tag{}, body));
        }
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
    enum class kind_type : unsigned char {
        object,
        array,
        string,
        number,
        boolean,
        null,
    };

    json_value() noexcept :
        base_type(detail::borrowed_model_token_tag{}, "null") {}

    template <typename model_type>
        requires(detail::is_model<model_type> || detail::is_tagged_variant<model_type>)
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

    // Typed extraction definitions are provided by model_json.h.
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
        requires(detail::is_model<model_type> || detail::is_tagged_variant<model_type>)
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

    // Typed extraction definition is provided by model_json.h.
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
    skip_json_whitespace(remaining);
    if (require_object && (remaining.empty() || remaining.front() != '{')) {
        return std::nullopt;
    }
    const auto start = remaining;
    if (!budget.skip_value(remaining, depth)) {
        return std::nullopt;
    }
    const auto token = start.substr(0, start.size() - remaining.size());
    view_type value;
    if (string_storage == model_string_storage::owned) {
        if (!budget.consume_owned_text(token.size())) {
            return std::nullopt;
        }
        value.assign_owned(token);
    } else {
        value.storage_.assign_borrowed(token);
    }
    input = remaining;
    return value;
}

}  // namespace detail

void append_json(std::string& output, const json_value& value);
void append_json(std::string& output, const json_object& value);
[[nodiscard]] std::string to_json(const json_value& value);
[[nodiscard]] std::string to_json(const json_object& value);

template <typename t_type, std::same_as<std::string> string_type>
    requires(detail::is_ruvia_json_value<t_type> || detail::is_ruvia_json_object<t_type>)
[[nodiscard]] model_parse_result<t_type> parse_json(string_type&& body, model_parse_options options = {}) {
    return t_type::parse(std::move(body), options);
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
