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
#include "ruvia/http_date.h"
#include "ruvia/json_codec.h"
#include "ruvia/model_value.h"
#include "ruvia/utf8.h"
#include "ruvia/validation_issue.h"

namespace ruvia {

class json_object;
class json_value;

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

template <typename t_type>
concept ruvia_model = requires { typename std::remove_cvref_t<t_type>::ruvia_model_schema_type; };

namespace detail {

inline void validate_model_parse_options(const model_parse_options& options) {
    if (options.max_array_elements_ == 0 || options.max_representation_bytes_ == 0 || options.max_scanned_tokens_ == 0) {
        throw std::invalid_argument("model_parse_options quotas must be positive");
    }
}

template <>
inline constexpr bool model_move_leaf<json_value> = true;
template <>
inline constexpr bool model_move_leaf<json_object> = true;

template <fixed_string discriminator, typename arg_type, typename... cases>
inline constexpr bool adopts_model_argument<tagged_variant<discriminator, cases...>, arg_type> =
    std::same_as<tagged_variant<discriminator, cases...>, arg_type> || (std::same_as<typename cases::type, arg_type> || ...);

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
inline constexpr bool is_model = ruvia_model<t_type>;

template <typename... ancestors>
inline constexpr bool contains_borrowable_json<json_value, ancestors...> = true;
template <typename... ancestors>
inline constexpr bool contains_borrowable_json<json_object, ancestors...> = true;
template <fixed_string tag, typename... cases, typename... ancestors>
inline constexpr bool contains_borrowable_json<tagged_variant<tag, cases...>, ancestors...> = (contains_borrowable_json<typename cases::type, ancestors...> || ...);

template <typename t_type>
inline constexpr bool model_field_value = is_ruvia_string<t_type> || is_ruvia_bytes<t_type> || is_model_scalar<t_type> || is_ruvia_enum<t_type> || is_ruvia_uuid<t_type> || is_ruvia_decimal<t_type> || is_chrono_timestamp<t_type> || is_civil_date<t_type> || is_ruvia_json_value<t_type> || is_ruvia_json_object<t_type> || is_model<t_type> || is_tagged_variant<t_type>;

template <typename value_type>
inline constexpr bool model_field_value<model_array<value_type>> = model_field_value<std::remove_cvref_t<value_type>>;

template <typename value_type>
inline constexpr bool model_field_value<model_boxed_array<value_type>> = model_field_value<std::remove_cvref_t<value_type>>;

template <typename value_type>
inline constexpr bool model_field_value<model_map<value_type>> = model_field_value<std::remove_cvref_t<value_type>>;

template <typename t_type>
inline constexpr bool is_model_field = model_field_value<std::remove_cvref_t<t_type>>;

template <typename t_type>
inline constexpr bool is_schema_json_leaf = is_model<t_type> || is_ruvia_enum<t_type> || is_tagged_variant<t_type>;

template <typename t_type>
inline constexpr bool contains_schema_json_value = is_schema_json_leaf<std::remove_cvref_t<t_type>>;

template <typename value_type>
inline constexpr bool contains_schema_json_value<model_array<value_type>> = contains_schema_json_value<std::remove_cvref_t<value_type>>;

template <typename value_type>
inline constexpr bool contains_schema_json_value<model_boxed_array<value_type>> = contains_schema_json_value<std::remove_cvref_t<value_type>>;

template <typename value_type>
inline constexpr bool contains_schema_json_value<model_map<value_type>> = contains_schema_json_value<std::remove_cvref_t<value_type>>;

template <typename t_type>
inline constexpr bool contains_schema_json_type = contains_schema_json_value<std::remove_cvref_t<t_type>>;

template <typename t_type>
struct json_schema_field_codec;

template <typename t_type>
struct json_schema_validation_codec;

}  // namespace detail

template <typename t_type>
concept ruvia_tagged_variant = detail::is_tagged_variant<t_type>;

template <typename t_type>
concept model_field_type = detail::is_model_field<t_type>;

template <typename t_type>
concept json_object_model = ruvia_tagged_variant<t_type> || ruvia_model<t_type>;

namespace detail {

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

enum class json_text_charge : std::uint8_t { once,
    twice };

struct indexed_json_cursor;

class json_parse_budget final {
public:
    struct remaining_budget_tag final {};

    explicit json_parse_budget(model_parse_options options = {}, std::vector<validation_issue>* issues = nullptr);
    json_parse_budget(remaining_budget_tag, model_parse_options options, std::vector<validation_issue>* issues = nullptr) noexcept;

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

    [[nodiscard]] std::size_t issue_count() const noexcept {
        return issues_ != nullptr ? issues_->size() : 0U;
    }

    void restore_issues(std::size_t count, bool prev_has_recorded_issues) noexcept {
        if (issues_ != nullptr && count < issues_->size()) {
            issues_->erase(issues_->begin() + static_cast<std::ptrdiff_t>(count), issues_->end());
        }
        has_recorded_issues_ = prev_has_recorded_issues;
    }

    void add_issue(const model::model_path& target, std::string_view code, std::string_view message);

    void set_exempt_top_level_jwt_claims(bool value = true) noexcept {
        exempt_top_level_jwt_claims_ = value;
    }

    void record_unknown_field(std::size_t depth, std::string_view key);

    [[nodiscard]] bool has_recorded_issues() const noexcept {
        return has_recorded_issues_;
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
        if constexpr (!contains_borrowable_json<collection_type>) {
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

    [[nodiscard]] model_parse_options effective_options() const noexcept {
        return {
            .max_array_elements_ = elements_,
            .max_representation_bytes_ = bytes_,
            .max_scanned_tokens_ = scanned_tokens_,
            .reject_unknown_fields_ = reject_unknown_fields_,
        };
    }

    [[nodiscard]] bool skip_value(std::string_view& input, std::size_t depth) noexcept;
    // An indexed subtree already passed the depth limit when it was scanned.
    [[nodiscard]] bool skip_value(const indexed_json_cursor& cursor, std::size_t) noexcept;

private:
    std::size_t elements_;
    std::size_t bytes_;
    std::size_t scanned_tokens_;
    bool exhausted_{false};
    bool reject_unknown_fields_;
    bool exempt_top_level_jwt_claims_{false};
    bool has_recorded_issues_{false};
    std::vector<validation_issue>* issues_;
    model::model_path root_path_;
    const model::model_path* path_{&root_path_};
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

struct json_index_node final {
    std::uint32_t offset_{0};
    std::uint32_t length_{0};

    json_index_node() noexcept = default;
    explicit json_index_node(json_node_kind kind, std::uint32_t length = 0) noexcept :
        length_(length),
        shape_(kind == json_node_kind::array ? array_tag : (kind == json_node_kind::object ? object_tag : static_cast<std::uint32_t>(kind))),
        payload_(kind == json_node_kind::array ? 1U : 0U) {}

    [[nodiscard]] json_node_kind kind() const noexcept {
        if (shape_ < object_tag) {
            return static_cast<json_node_kind>(shape_);
        }
        return shape_ >= array_tag ? json_node_kind::array : json_node_kind::object;
    }

    [[nodiscard]] std::uint32_t child_count() const noexcept {
        if (shape_ < object_tag) {
            return 0;
        }
        return shape_ - (shape_ >= array_tag ? array_tag : object_tag);
    }

    void add_member() noexcept {
        ++shape_;
    }

    [[nodiscard]] std::uint32_t add_element() noexcept {
        return shape_++ - array_tag;
    }

    // Direct links are a preorder stride for arrays or a member block for
    // objects. Only indirect links address the auxiliary offset table.
    [[nodiscard]] bool uses_offsets() const noexcept {
        return shape_ >= object_tag && (payload_ & indirect) != 0;
    }

    [[nodiscard]] std::uint32_t child_link() const noexcept {
        return payload_ & ~indirect;
    }

    void set_direct(std::uint32_t link) noexcept {
        payload_ = link;
    }

    void set_offsets(std::uint32_t begin) noexcept {
        payload_ = indirect | begin;
    }

    void set_boolean() noexcept {
        shape_ = static_cast<std::uint32_t>(json_node_kind::boolean);
    }

    void set_number(bool nonzero) noexcept {
        shape_ = static_cast<std::uint32_t>(json_node_kind::number);
        set_nonzero_significand(nonzero);
    }

    [[nodiscard]] bool index_string(const json_string_token& token) noexcept {
        if (token.raw().size() > (std::numeric_limits<std::uint32_t>::max)() - 2U) {
            return false;
        }
        shape_ = static_cast<std::uint32_t>(json_node_kind::string);
        length_ = static_cast<std::uint32_t>(token.raw().size() + 2);
        payload_ = static_cast<std::uint32_t>(token.escape_overhead_);
        return true;
    }

    [[nodiscard]] std::uint32_t escape_overhead() const noexcept {
        return payload_;
    }

    void set_escape_overhead(std::uint32_t bytes) noexcept {
        payload_ = bytes;
    }

    [[nodiscard]] bool nonzero_significand() const noexcept {
        return payload_ != 0;
    }

    void set_nonzero_significand(bool nonzero) noexcept {
        payload_ = static_cast<std::uint32_t>(nonzero);
    }

private:
    // A 32-bit wire length bounds n array elements by 2n+1 and n object
    // members by 5n+1. Scalars need no count and keep all 32 payload bits.
    static constexpr std::uint32_t array_tag = 1U << 31;
    static constexpr std::uint32_t object_tag = 1U << 30;
    // Each offset costs at least one child, except for one extra word per
    // unsorted object, covered by the additional wire bytes of its keys.
    static constexpr std::uint32_t indirect = 1U << 31;
    std::uint32_t shape_{static_cast<std::uint32_t>(json_node_kind::null)};
    std::uint32_t payload_{0};
};

struct json_index_member final {
    std::uint32_t key_offset_{0};
    std::uint32_t key_length_{0};
    // A JSON tree of n nodes needs at least 2n-1 wire bytes (values and
    // separators). A 32-bit token length leaves one bit in every node index.
    std::uint32_t value_node_ : 31 {0};
    std::uint32_t key_escaped_ : 1 {0};

    [[nodiscard]] std::string_view key(const char* wire, const char* decoded) const noexcept {
        return {(key_escaped_ ? decoded : wire) + key_offset_, key_length_};
    }
};

struct json_document final {
    static constexpr std::uint32_t small_object_limit = 8;
    static constexpr std::size_t max_nodes = std::size_t{1} << 31;

    std::string storage_;
    // Index offsets start at the first token, even if a borrowed view includes outer whitespace.
    const char* base_ptr_{nullptr};
    bool owns_storage_{false};
    model_parse_options options_{};
    std::string decoded_keys_;
    std::vector<json_index_node> nodes_;
    std::vector<json_index_member> members_;
    // Irregular arrays store relative node offsets. An indirect object starts
    // with its first wire-order member, then key tags or a lookup permutation.
    std::vector<std::uint32_t> child_offsets_;

    [[nodiscard]] std::uint32_t array_element(std::uint32_t array, std::uint32_t position) const noexcept {
        const auto& node = nodes_[array];
        const auto link = node.child_link();
        const auto offset = node.uses_offsets() ? child_offsets_[link + position] : position * link;
        return array + 1 + offset;
    }

    [[nodiscard]] std::uint32_t member_begin(const json_index_node& node) const noexcept {
        return node.uses_offsets() ? child_offsets_[node.child_link()] : node.child_link();
    }

    [[nodiscard]] std::span<const json_index_member> object_members(const json_index_node& node) const& noexcept RUVIA_LIFETIMEBOUND {
        return std::span(members_).subspan(member_begin(node), node.child_count());
    }
    std::span<const json_index_member> object_members(const json_index_node&) const&& = delete;

    [[nodiscard]] std::string_view node_slice(const json_index_node& node) const noexcept {
        return {base_ptr_ + node.offset_, node.length_};
    }

    [[nodiscard]] std::string_view member_key(const json_index_member& member) const noexcept {
        return member.key(base_ptr_, decoded_keys_.data());
    }
};

struct indexed_json_cursor final {
    const std::shared_ptr<json_document>* doc_owner_{nullptr};
    const json_document* doc_{nullptr};
    std::uint32_t node_index_{0};
    json_node_kind empty_kind_{json_node_kind::null};

    [[nodiscard]] static indexed_json_cursor from_doc(const std::shared_ptr<json_document>& doc, std::uint32_t node_index, json_node_kind default_kind = json_node_kind::null) noexcept {
        if (!doc) {
            return {.empty_kind_ = default_kind};
        }
        return {.doc_owner_ = std::addressof(doc), .doc_ = doc.get(), .node_index_ = node_index, .empty_kind_ = default_kind};
    }

    [[nodiscard]] indexed_json_cursor child(std::uint32_t child_node_index) const noexcept {
        return {.doc_owner_ = doc_owner_, .doc_ = doc_, .node_index_ = child_node_index, .empty_kind_ = json_node_kind::null};
    }

    [[nodiscard]] json_node_kind kind() const noexcept {
        return doc_ != nullptr ? doc_->nodes_[node_index_].kind() : empty_kind_;
    }

    [[nodiscard]] const json_index_node& node() const noexcept {
        return doc_->nodes_[node_index_];
    }

    [[nodiscard]] std::string_view raw_string() const noexcept {
        const auto& n = node();
        return {doc_->base_ptr_ + n.offset_ + 1, n.length_ - 2};
    }

    [[nodiscard]] std::optional<std::string> decode_escaped_string(json_parse_budget& budget, json_text_charge charge) const {
        const auto raw = raw_string();
        // Keep the same wire-byte quota as the incremental decoder.
        if (!budget.consume_owned_text(raw.size(), charge)) {
            return std::nullopt;
        }
        return decode_json_escapes(raw, raw.size() - node().escape_overhead());
    }
};

// Keep a small preorder prefix on the builder's stack. After spilling, the
// document's vector is the sole table, including for bulk subtree insertion.
class json_node_buffer final {
public:
    explicit json_node_buffer(json_document& doc) noexcept :
        table_(doc.nodes_) {}
    json_node_buffer(const json_node_buffer&) = delete;
    json_node_buffer& operator=(const json_node_buffer&) = delete;

    [[nodiscard]] std::size_t size() const noexcept {
        return table_.empty() ? prefix_size_ : table_.size();
    }

    [[nodiscard]] json_index_node& operator[](std::size_t index) & noexcept {
        return table_.empty() ? prefix_[index] : table_[index];
    }

    // The returned slot is valid until the next append or publication.
    [[nodiscard]] json_index_node* append(json_parse_budget* budget, std::size_t remaining_bytes = (std::numeric_limits<std::uint32_t>::max)());
    [[nodiscard]] bool publish(json_parse_budget* budget, std::size_t additional = 0);

private:
    std::vector<json_index_node>& table_;
    std::array<json_index_node, json_document::small_object_limit> prefix_;
    std::size_t prefix_size_{0};
};

// Unfinished siblings stay on the stack until their container closes.
template <typename entry_type>
class json_index_stack final {
public:
    [[nodiscard]] bool push(entry_type entry, json_parse_budget* budget) {
        if (overflow_.capacity() == 0 && inline_size_ < inline_.size()) {
            inline_[inline_size_++] = entry;
            return true;
        }
        return push_overflow(entry, budget);
    }

    [[nodiscard]] bool publish(std::uint32_t count, std::vector<entry_type>& entries, json_parse_budget* budget);

private:
    [[nodiscard]] bool push_overflow(entry_type entry, json_parse_budget* budget);

    std::array<entry_type, json_document::small_object_limit> inline_;
    std::size_t inline_size_{0};
    std::vector<entry_type> overflow_;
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
    void append_indexed_token(std::string_view raw_view, const json_document* source_doc, std::uint32_t source_node_index, json_node_kind empty_kind);

    template <bool stringify_i64, std::integral integer_type>
    void append_integer_value(integer_type value) {
        const std::size_t offset = prepare_value_slot();
        if constexpr (stringify_i64) {
            wire_.push_back('"');
            wire_.append_integer(value);
            wire_.push_back('"');
            record_leaf_node(offset, wire_.size() - offset, json_node_kind::string);
        } else {
            wire_.append_integer(value);
            record_leaf_node(offset, wire_.size() - offset, json_node_kind::number).set_nonzero_significand(value != 0);
        }
    }

    template <std::floating_point float_type>
    void append_floating_value(float_type value, const char* error_message) {
        if (!std::isfinite(value)) {
            append_null();
            return;
        }
        const std::size_t offset = prepare_value_slot();
        wire_.append_floating(value, error_message);
        record_leaf_node(offset, wire_.size() - offset, json_node_kind::number).set_nonzero_significand(value != float_type{0});
    }

    [[nodiscard]] std::shared_ptr<json_document> finish(std::string_view& out_slice) &&;

private:
    struct pending_member final {
        std::uint32_t key_offset_{0};
        std::uint32_t key_length_{0};
        bool key_escaped_{false};
        bool active_{false};
    };

    [[nodiscard]] std::size_t prepare_value_slot();
    [[nodiscard]] std::uint32_t allocate_node(std::size_t offset, json_index_node node);
    void link_child_node(std::uint32_t node_index);
    json_index_node& record_leaf_node(std::size_t offset, std::size_t length, json_node_kind kind);

    json_wire_sink wire_;
    std::shared_ptr<json_document> doc_;
    json_node_buffer nodes_;
    std::size_t depth_{0};
    pending_member pending_member_{};
    std::array<std::uint32_t, max_json_depth + 1> open_nodes_;
    json_index_stack<json_index_member> members_;
    json_index_stack<std::uint32_t> children_;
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
    } else if constexpr (is_ruvia_string<t_type>) {
        if constexpr (indexing) {
            output.append_string_value(value.view());
        } else {
            append_json_string(output, value.view());
        }
    } else {
        static_assert(always_false<t_type>, "unsupported JSON scalar type");
    }
}

[[nodiscard]] std::shared_ptr<json_document> parse_borrowed_json_document(std::string_view body, std::size_t token_struct_size, model_parse_options options, bool require_object, bool strip_whitespace, std::string_view& out_slice);
[[nodiscard]] std::shared_ptr<json_document> parse_owned_json_document(std::string& body, std::size_t token_struct_size, model_parse_options options, bool require_object, bool strip_whitespace, std::string_view& out_slice);
[[nodiscard]] std::shared_ptr<json_document> parse_owning_field_json_document(std::string_view& input, std::size_t depth, std::size_t token_struct_size, bool require_object, json_parse_budget& budget, std::string_view& out_slice);
[[nodiscard]] std::shared_ptr<json_document> clone_json_document_subtree(const json_document& source, std::uint32_t node_index, std::string_view slice, std::string_view& out_slice);
[[nodiscard]] std::shared_ptr<json_document> extract_indexed_json_subtree_with_budget(const indexed_json_cursor& cursor, std::size_t token_struct_size, bool require_object, json_parse_budget& budget, std::string_view& out_slice);
[[nodiscard]] unique_lookup<std::uint32_t> find_json_document_member(const json_document& doc, std::uint32_t object_node, std::string_view field) noexcept;
[[nodiscard]] std::optional<std::uint32_t> find_json_document_pointer(const json_document& doc, std::uint32_t root_node, std::string_view pointer) noexcept;

template <typename value_type, bytes_encoding bin_encoding = bytes_encoding::base64, bool stringify_i64 = false, bool decimal_num = false, typename output_type>
void append_json_value(output_type& output, const value_type& value);

template <typename view_type, typename input_type>
[[nodiscard]] std::optional<view_type> parse_json_view_value(input_type& input, std::size_t depth, json_parse_budget& budget);

}  // namespace detail

template <typename derived_type, fixed_string default_token>
class json_token_base;

template <typename t_type>
class json_field_lookup;

namespace detail {

template <typename t_type>
[[nodiscard]] json_field_lookup<t_type> lookup_indexed_json_field(const std::shared_ptr<json_document>& doc, std::uint32_t object_node, std::string_view field, model_parse_options options);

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
    friend json_token_base<json_field_lookup, "{}">;
    template <typename u_type>
    friend json_field_lookup<u_type> detail::lookup_indexed_json_field(const std::shared_ptr<detail::json_document>& doc, std::uint32_t object_node, std::string_view field, model_parse_options options);

    explicit json_field_lookup(unique_lookup_status status) noexcept :
        status_(status) {}

    explicit json_field_lookup(std::optional<t_type>&& value) noexcept(std::is_nothrow_move_constructible_v<t_type>) :
        status_(unique_lookup_status::found),
        value_(std::move(value)) {}

    unique_lookup_status status_;
    std::optional<t_type> value_;
};

namespace detail {
class json_retention;
struct json_token_options_access;
}  // namespace detail

template <typename derived_type, fixed_string default_token>
class json_token_base {
public:
    json_token_base(const json_token_base&) = delete;
    json_token_base& operator=(const json_token_base&) = delete;

    json_token_base(json_token_base&& other) noexcept :
        doc_(std::move(other.doc_)),
        node_index_(std::exchange(other.node_index_, 0)),
        slice_(std::exchange(other.slice_, default_token.view())) {}

    json_token_base& operator=(json_token_base&& other) {
        if (this != &other) {
            // A separate parse can borrow any slice of our document, not just
            // this node. Escaped member names are owned even by borrowed documents.
            if (doc_ && other.doc_ && !other.doc_->owns_storage_ && doc_ != other.doc_ &&
                (detail::address_within_range(other.slice_.data(), doc_->storage_.data(), doc_->storage_.size()) ||
                    detail::address_within_range(other.slice_.data(), doc_->decoded_keys_.data(), doc_->decoded_keys_.size()))) {
                other.doc_ = detail::clone_json_document_subtree(*other.doc_, other.node_index_, other.slice_, other.slice_);
                other.node_index_ = 0;
            }
            doc_ = std::move(other.doc_);
            node_index_ = std::exchange(other.node_index_, 0);
            slice_ = std::exchange(other.slice_, default_token.view());
        }
        return *this;
    }

    [[nodiscard]] std::string_view view() const& noexcept RUVIA_LIFETIMEBOUND {
        return slice_;
    }
    [[nodiscard]] std::string_view view() const&& = delete;

    [[nodiscard]] derived_type clone() const {
        if (!doc_) {
            return derived_type{};
        }
        std::string_view cloned_slice;
        auto cloned_doc = detail::clone_json_document_subtree(*doc_, node_index_, slice_, cloned_slice);
        return derived_type(std::move(cloned_doc), 0, cloned_slice);
    }

    [[nodiscard]] derived_type take_owned() && {
        if (!doc_) {
            return derived_type{};
        }
        if (doc_->owns_storage_) {
            return derived_type(std::move(static_cast<derived_type&>(*this)));
        }
        auto owned = clone();
        doc_.reset();
        node_index_ = 0;
        slice_ = default_token.view();
        return owned;
    }
    derived_type take_owned() & = delete;

    [[nodiscard]] std::string take_string() && {
        if (doc_ && doc_.use_count() == 1 && doc_->owns_storage_ && node_index_ == 0 && slice_ == std::string_view(doc_->storage_)) {
            std::string taken(std::move(doc_->storage_));
            doc_.reset();
            node_index_ = 0;
            slice_ = default_token.view();
            return taken;
        }
        std::string taken(slice_);
        doc_.reset();
        node_index_ = 0;
        slice_ = default_token.view();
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
    template <typename, fixed_string>
    friend class json_token_base;
    friend struct detail::model_value_factory;
    friend class detail::json_retention;
    friend struct detail::json_token_options_access;
    template <typename t_type>
    friend json_field_lookup<t_type> detail::lookup_indexed_json_field(const std::shared_ptr<detail::json_document>& doc, std::uint32_t object_node, std::string_view field, model_parse_options options);

    json_token_base() noexcept = default;
    ~json_token_base() = default;

    json_token_base(std::shared_ptr<detail::json_document> doc, std::uint32_t node_index, std::string_view slice) noexcept :
        doc_(std::move(doc)),
        node_index_(node_index),
        slice_(slice) {}

    template <json_object_model model_type>
    explicit json_token_base(const model_type& value) {
        detail::json_indexing_wire_sink sink;
        detail::append_json_value(sink, value);
        doc_ = std::move(sink).finish(slice_);
    }

    template <typename body_type>
    [[nodiscard]] static tl::expected<derived_type, model_parse_error> parse_token(body_type&& body, model_parse_options options, bool require_object, const char* error_message, bool strip_whitespace = false) {
        std::string_view slice;
        std::shared_ptr<detail::json_document> doc;
        if constexpr (std::same_as<body_type, std::string>) {
            doc = detail::parse_owned_json_document(body, sizeof(derived_type), options, require_object, strip_whitespace, slice);
        } else {
            doc = detail::parse_borrowed_json_document(std::string_view(body), sizeof(derived_type), options, require_object, strip_whitespace, slice);
        }
        if (!doc) {
            return tl::unexpected(model_parse_error(model_parse_error::code_type::invalid_format, error_message));
        }
        return derived_type(std::move(doc), 0, slice);
    }

    [[nodiscard]] model_parse_options effective_options() const noexcept {
        return doc_ != nullptr ? doc_->options_ : model_parse_options{};
    }

    std::shared_ptr<detail::json_document> doc_;
    std::uint32_t node_index_{0};
    std::string_view slice_{default_token.view()};
};

namespace detail {

struct json_token_options_access final {
    template <typename derived_type, fixed_string default_token>
    [[nodiscard]] static model_parse_options effective_options(const json_token_base<derived_type, default_token>& token) noexcept {
        return token.effective_options();
    }

    template <typename derived_type, fixed_string default_token>
    [[nodiscard]] static const std::shared_ptr<json_document>& document(const json_token_base<derived_type, default_token>& token) noexcept {
        return token.doc_;
    }

    template <typename derived_type, fixed_string default_token>
    [[nodiscard]] static std::uint32_t node_index(const json_token_base<derived_type, default_token>& token) noexcept {
        return token.node_index_;
    }

    template <typename derived_type, fixed_string default_token>
    [[nodiscard]] static indexed_json_cursor cursor(const json_token_base<derived_type, default_token>& token) noexcept {
        constexpr auto default_kind = std::same_as<derived_type, json_object> ? json_node_kind::object : json_node_kind::null;
        return indexed_json_cursor::from_doc(token.doc_, token.node_index_, default_kind);
    }

    [[nodiscard]] static model_parse_options tighten(model_parse_options requested, model_parse_options bound) noexcept {
        return {
            .max_array_elements_ = (std::min)(requested.max_array_elements_, bound.max_array_elements_),
            .max_representation_bytes_ = (std::min)(requested.max_representation_bytes_, bound.max_representation_bytes_),
            .max_scanned_tokens_ = (std::min)(requested.max_scanned_tokens_, bound.max_scanned_tokens_),
            .reject_unknown_fields_ = requested.reject_unknown_fields_ || bound.reject_unknown_fields_,
        };
    }
};

}  // namespace detail

class json_value final : public json_token_base<json_value, "null"> {
    using base_type = json_token_base<json_value, "null">;

public:
    using kind_type = json_node_kind;

    json_value() noexcept = default;

    template <json_object_model model_type>
    explicit json_value(const model_type& value) :
        base_type(value) {}

    [[nodiscard]] static tl::expected<json_value, model_parse_error> parse(borrowed_text body RUVIA_LIFETIMEBOUND, model_parse_options options = {});

    template <std::same_as<std::string> string_type>
    [[nodiscard]] static tl::expected<json_value, model_parse_error> parse(string_type&& body, model_parse_options options = {}) {
        return parse_token(std::move(body), options, false, "invalid JSON value", true);
    }

    json_value(const json_value&) = delete;
    json_value& operator=(const json_value&) = delete;
    json_value(json_value&&) noexcept = default;
    json_value& operator=(json_value&&) = default;

    [[nodiscard]] kind_type kind() const noexcept {
        return doc_ != nullptr ? doc_->nodes_[node_index_].kind() : kind_type::null;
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

    template <model_field_type t_type>
    [[nodiscard]] std::optional<t_type> get() const&;
    template <model_field_type t_type>
    std::optional<t_type> get() const&& = delete;

    template <model_field_type t_type>
    [[nodiscard]] json_field_lookup<t_type> get(std::string_view field) const&;
    template <model_field_type t_type>
    json_field_lookup<t_type> get(std::string_view field) const&& = delete;

    template <typename visitor_type>
    [[nodiscard]] bool for_each_element(visitor_type&& visitor) const&;
    template <typename visitor_type>
    bool for_each_element(visitor_type&&) const&& = delete;

    template <typename visitor_type>
        requires requires(visitor_type&& visitor, const json_value& value) { { std::forward<visitor_type>(visitor)(value) } -> std::same_as<void>; }
    [[nodiscard]] bool visit_pointer(std::string_view pointer, visitor_type&& visitor) const& {
        if (pointer.empty()) {
            std::forward<visitor_type>(visitor)(*this);
            return true;
        }
        if (!doc_) {
            return false;
        }
        const auto target_node = detail::find_json_document_pointer(*doc_, node_index_, pointer);
        if (!target_node) {
            return false;
        }
        const json_value token(doc_, *target_node, doc_->node_slice(doc_->nodes_[*target_node]));
        std::forward<visitor_type>(visitor)(token);
        return true;
    }
    template <typename visitor_type>
    bool visit_pointer(std::string_view, visitor_type&&) const&& = delete;

private:
    friend class json_object;
    friend json_token_base<json_value, "null">;
    friend struct detail::model_value_factory;
    template <typename view_type, typename input_type>
    friend std::optional<view_type> detail::parse_json_view_value(input_type&, std::size_t, detail::json_parse_budget&);

    using base_type::base_type;
};

class json_object final : public json_token_base<json_object, "{}"> {
    using base_type = json_token_base<json_object, "{}">;

public:
    json_object() noexcept = default;

    template <json_object_model model_type>
    explicit json_object(const model_type& value) :
        base_type(value) {}

    [[nodiscard]] static tl::expected<json_object, model_parse_error> parse(borrowed_text body RUVIA_LIFETIMEBOUND, model_parse_options options = {});

    template <std::same_as<std::string> string_type>
    [[nodiscard]] static tl::expected<json_object, model_parse_error> parse(string_type&& body, model_parse_options options = {}) {
        return parse_token(std::move(body), options, true, "invalid JSON object", true);
    }

    json_object(const json_object&) = delete;
    json_object& operator=(const json_object&) = delete;
    json_object(json_object&&) noexcept = default;
    json_object& operator=(json_object&&) = default;

    template <model_field_type t_type>
    [[nodiscard]] json_field_lookup<t_type> get(std::string_view field) const&;
    template <model_field_type t_type>
    json_field_lookup<t_type> get(std::string_view field) const&& = delete;

private:
    friend class json_value;
    friend json_token_base<json_object, "{}">;
    friend struct detail::model_value_factory;
    template <typename view_type, typename input_type>
    friend std::optional<view_type> detail::parse_json_view_value(input_type&, std::size_t, detail::json_parse_budget&);

    using base_type::base_type;
};

template <typename visitor_type>
[[nodiscard]] inline bool json_value::for_each_element(visitor_type&& visitor) const& {
    if (!doc_) {
        return false;
    }
    const auto doc = doc_;
    const auto model_array = node_index_;
    const auto& node = doc->nodes_[model_array];
    if (node.kind() != kind_type::array) {
        return false;
    }
    auto& visitor_ref = visitor;
    const auto count = node.child_count();
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto child_idx = doc->array_element(model_array, i);
        const json_value element(doc, child_idx, doc->node_slice(doc->nodes_[child_idx]));
        if (!static_cast<bool>(visitor_ref(element))) {
            return false;
        }
    }
    return true;
}

namespace detail {

class json_retention final {
public:
    template <typename slot_type>
    void visit_slot(slot_type&& slot) {
        if constexpr (contains_borrowable_json<typename std::remove_cvref_t<slot_type>::value_type>) {
            slot.retain_json(*this);
        }
    }

    template <typename value_type>
    void visit(value_type& value) {
        if constexpr (contains_borrowable_json<value_type>) {
            if constexpr (is_ruvia_json_value<value_type> || is_ruvia_json_object<value_type>) {
                if (value.doc_ && !value.doc_->owns_storage_) {
                    std::string_view slice;
                    auto owned = clone_json_document_subtree(*value.doc_, value.node_index_, value.slice_, slice);
                    replacement change{value.doc_, value.node_index_, value.slice_, std::move(owned), slice};
                    if (value.doc_->decoded_keys_.empty()) {
                        change.apply();
                    } else {
                        // A sibling token can borrow a decoded key from this document.
                        // Keep it intact until every borrowed slice has been copied.
                        deferred_.push_back(std::move(change));
                    }
                }
            } else if constexpr (is_ruvia_map<value_type>) {
                visit_map(value);
            } else if constexpr (is_ruvia_array<value_type> || is_ruvia_boxed_array<value_type>) {
                for (auto& item : value) {
                    visit(item);
                }
            } else if constexpr (is_tagged_variant<value_type>) {
                value.visit([this](auto& alternative) {
                    this->visit(alternative);
                });
            } else {
                visit_model_fields(value, [this](const auto&, auto& slot) {
                    this->visit_slot(slot);
                });
            }
        }
    }

    template <typename mapped_type>
    void visit_map(model_map<mapped_type>& values, const mapped_type* removed = nullptr) {
        for (auto& entry : values) {
            if (std::addressof(entry.value_) != removed) {
                visit(entry.value_);
            }
        }
    }

    void finish() noexcept {
        for (auto& change : deferred_) {
            change.apply();
        }
    }

private:
    struct replacement final {
        std::shared_ptr<json_document>& document_;
        std::uint32_t& node_index_;
        std::string_view& slice_;
        std::shared_ptr<json_document> owned_;
        std::string_view owned_slice_;

        void apply() noexcept {
            document_ = std::move(owned_);
            node_index_ = 0;
            slice_ = owned_slice_;
        }
    };

    std::vector<replacement> deferred_;
};

template <typename value_type>
    requires contains_borrowable_json<value_type>
struct model_text_retention<value_type> final {
    static void own(value_type& value) {
        json_retention retention;
        retention.visit(value);
        retention.finish();
    }

    static void own_prefix(value_type& values, std::size_t count)
        requires(is_ruvia_array<value_type> || is_ruvia_boxed_array<value_type>)
    {
        json_retention retention;
        for (std::size_t i = 0; i < count; ++i) {
            retention.visit(values[i]);
        }
        retention.finish();
    }

    static void own(value_type& values, const auto& removed)
        requires is_ruvia_map<value_type>
    {
        json_retention retention;
        retention.visit_map(values, std::addressof(removed));
        retention.finish();
    }
};

template <typename value_type>
    requires contains_borrowable_json<value_type>
struct model_text_retention<std::vector<value_type>> final {
    static void own(std::vector<value_type>& values) {
        json_retention retention;
        for (auto& value : values) {
            retention.visit(value);
        }
        retention.finish();
    }
};

}  // namespace detail

template <typename derived_type, fixed_string default_token>
template <typename visitor_type>
[[nodiscard]] inline bool json_token_base<derived_type, default_token>::for_each_field(visitor_type&& visitor) const& {
    if (!doc_) {
        return std::is_same_v<derived_type, json_object>;
    }
    const auto doc = doc_;
    const auto& node = doc->nodes_[node_index_];
    if (node.kind() != json_node_kind::object) {
        return false;
    }
    auto& visitor_ref = visitor;
    for (const auto& member : doc->object_members(node)) {
        const json_value val(doc, member.value_node_, doc->node_slice(doc->nodes_[member.value_node_]));
        if (!static_cast<bool>(visitor_ref(doc->member_key(member), val))) {
            return false;
        }
    }
    return true;
}

namespace detail {

template <typename view_type, typename input_type>
[[nodiscard]] std::optional<view_type> parse_json_view_value(input_type& input, std::size_t depth, json_parse_budget& budget) {
    constexpr bool require_object = is_ruvia_json_object<view_type>;
    std::string_view slice;
    std::shared_ptr<json_document> doc;
    if constexpr (std::same_as<input_type, std::string_view>) {
        doc = parse_owning_field_json_document(input, depth, sizeof(view_type), require_object, budget, slice);
    } else {
        doc = extract_indexed_json_subtree_with_budget(input, sizeof(view_type), require_object, budget, slice);
    }
    if (!doc) {
        return std::nullopt;
    }
    return view_type(std::move(doc), 0, slice);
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
        if (input.doc_) {
            for (const auto& member : input.doc_->object_members(input.node())) {
                const auto child = input.child(member.value_node_);
                if (!visit(input.doc_->member_key(member), child)) {
                    return false;
                }
            }
        }
        return true;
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
    constexpr bool charge_per_item = !indexed || contains_borrowable_json<collection_type>;
    collection_type value;
    if constexpr (indexed) {
        constexpr auto kind = is_ruvia_map<collection_type> ? json_node_kind::object : json_node_kind::array;
        if (input.kind() != kind) {
            return std::nullopt;
        }
        if (!input.doc_) {
            return value;
        }
        if (!budget.reserve_indexed_collection(value, input.node().child_count())) {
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
            const model::model_path path(budget.path(), key);
            const json_parse_budget::path_scope scope(budget, path);
            const auto position = model_value_factory::prepare_map_key(value, key);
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
                return recover_invalid_json_element(child, depth + 1, budget, checkpoint, inner_issue, model::expected_type_name<mapped_type>());
            }
            any_issue = any_issue || inner_issue;
            if (!budget.consume_owned_text(key.size())) {
                return false;
            }
            model_value_factory::emplace_parsed_map_new(value, key, std::move(*element), position);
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
            const model::model_path path(budget.path(), index++);
            const json_parse_budget::path_scope scope(budget, path);
            const auto checkpoint = budget.element_checkpoint();
            bool inner_issue = false;
            auto element = parse_json_value<element_type, bin_encoding>(child, depth + 1, budget, &inner_issue);
            if (!element) {
                any_issue = true;
                return recover_invalid_json_element(child, depth + 1, budget, checkpoint, inner_issue, model::expected_type_name<element_type, bin_encoding>());
            }
            any_issue = any_issue || inner_issue;
            model_value_factory::emplace_parsed(value, std::move(*element));
            return true;
        };
        if constexpr (indexed) {
            const auto count = input.node().child_count();
            for (std::uint32_t i = 0; i < count; ++i) {
                const auto child = input.child(input.doc_->array_element(input.node_index_, i));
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
    if (cursor.kind() != json_node_kind::string || cursor.doc_ == nullptr) {
        return std::nullopt;
    }
    if (cursor.node().escape_overhead() == 0) {
        return parse(cursor.raw_string());
    }
    const auto decoded = cursor.decode_escaped_string(budget, charge);
    if (!decoded) {
        return std::nullopt;
    }
    return parse(std::string_view(*decoded));
}

template <typename field_type, bytes_encoding bin_encoding, bool allow_stringified_int64, typename input_type>
[[nodiscard]] std::optional<field_type> decode_json_token(input_type& input, std::size_t depth, json_parse_budget& budget, bool* element_had_issue) {
    constexpr bool text = std::same_as<input_type, std::string_view>;
    if constexpr (is_ruvia_string<field_type> || is_ruvia_bytes<field_type>) {
        // Scratch is needed only for escaped strings. Transfer it to string fields.
        std::optional<std::string> decoded;
        std::string_view raw;
        if constexpr (text) {
            const auto token = parse_json_string_with_budget(input, decoded, [&budget](std::size_t bytes, bool first) noexcept {
                return budget.consume_owned_text(bytes, json_text_charge::twice, first);
            });
            if (!token) {
                return std::nullopt;
            }
            raw = token->raw();
        } else {
            if (input.kind() != json_node_kind::string || !input.doc_) {
                return std::nullopt;
            }
            if (input.node().escape_overhead() == 0) {
                raw = input.raw_string();
            } else {
                decoded = input.decode_escaped_string(budget, json_text_charge::twice);
                if (!decoded) {
                    return std::nullopt;
                }
            }
        }
        if (!decoded && !budget.consume_owned_text(raw.size())) {
            return std::nullopt;
        }
        if constexpr (is_ruvia_string<field_type>) {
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
            return std::nullopt;
        } else {
            if (input.kind() != json_node_kind::boolean || !input.doc_) {
                return std::nullopt;
            }
            return input.doc_->base_ptr_[input.node().offset_] == 't';
        }
    } else if constexpr (is_model_scalar<field_type> || is_ruvia_decimal<field_type>) {
        if constexpr (is_ruvia_decimal<field_type> || allow_stringified_int64) {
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
                } else {
                    return parse_json_string_as(input, budget, json_text_charge::once, parse_integer<field_type>);
                }
            }
        }
        if constexpr (!text) {
            if (input.kind() != json_node_kind::number || !input.doc_) {
                return std::nullopt;
            }
            const auto& node = input.node();
            const auto slice = input.doc_->node_slice(node);
            if constexpr (is_ruvia_decimal<field_type>) {
                return parse_json_fixed_decimal(slice, node.nonzero_significand());
            } else if constexpr (is_model_floating<field_type>) {
                return convert_decimal_number<field_type>(slice, node.nonzero_significand());
            } else {
                return parse_integer<field_type>(slice);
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
        return parse_json_view_value<field_type>(input, depth, budget);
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
[[nodiscard]] std::optional<t_type> decode_indexed_json_from_remaining(const indexed_json_cursor& cursor, model_parse_options options) {
    bool had_issues = false;
    json_parse_budget budget(json_parse_budget::remaining_budget_tag{}, options);
    auto value = parse_complete_json_value<t_type>(cursor, budget, had_issues);
    if (!value || had_issues) {
        return std::nullopt;
    }
    if constexpr (contains_schema_json_type<t_type>) {
        if (!json_schema_validation_codec<std::remove_cvref_t<t_type>>::valid(*value)) {
            return std::nullopt;
        }
    }
    return value;
}

template <typename t_type>
[[nodiscard]] json_field_lookup<t_type> lookup_indexed_json_field(const std::shared_ptr<json_document>& doc, std::uint32_t object_node, std::string_view field, model_parse_options options) {
    if (!doc) {
        return json_field_lookup<t_type>(unique_lookup_status::absent);
    }
    const auto match = find_json_document_member(*doc, object_node, field);
    if (match.status_ != unique_lookup_status::found) {
        return json_field_lookup<t_type>(match.status_);
    }
    const auto& child_node = doc->nodes_[match.value_];
    if constexpr (is_ruvia_json_value<t_type>) {
        return json_field_lookup<t_type>(std::optional<json_value>(json_value(doc, match.value_, doc->node_slice(child_node))));
    } else if constexpr (is_ruvia_json_object<t_type>) {
        if (child_node.kind() != json_node_kind::object) {
            return json_field_lookup<t_type>(unique_lookup_status::found);
        }
        return json_field_lookup<t_type>(std::optional<json_object>(json_object(doc, match.value_, doc->node_slice(child_node))));
    } else {
        return json_field_lookup<t_type>(decode_indexed_json_from_remaining<t_type>(indexed_json_cursor::from_doc(doc, match.value_), options));
    }
}

}  // namespace detail

template <model_field_type t_type>
[[nodiscard]] inline std::optional<t_type> json_value::get() const& {
    if constexpr (detail::is_ruvia_json_value<t_type>) {
        return clone();
    } else if constexpr (detail::is_ruvia_json_object<t_type>) {
        if (!is_object()) {
            return std::nullopt;
        }
        if (!doc_) {
            return json_object();
        }
        return json_object(doc_, node_index_, doc_->node_slice(doc_->nodes_[node_index_]));
    } else {
        return detail::decode_indexed_json_from_remaining<t_type>(detail::indexed_json_cursor::from_doc(doc_, node_index_, kind_type::null), effective_options());
    }
}

template <model_field_type t_type>
[[nodiscard]] inline json_field_lookup<t_type> json_object::get(std::string_view field) const& {
    return detail::lookup_indexed_json_field<t_type>(doc_, node_index_, field, effective_options());
}

template <model_field_type t_type>
[[nodiscard]] inline json_field_lookup<t_type> json_value::get(std::string_view field) const& {
    if (!is_object()) {
        return json_field_lookup<t_type>(unique_lookup_status::absent);
    }
    return detail::lookup_indexed_json_field<t_type>(doc_, node_index_, field, effective_options());
}

void append_json(std::string& output, const json_value& value);
void append_json(std::string& output, const json_object& value);
[[nodiscard]] std::string to_json(const json_value& value);
[[nodiscard]] std::string to_json(const json_object& value);

template <typename t_type, std::same_as<std::string> string_type>
    requires(std::same_as<t_type, json_value> || std::same_as<t_type, json_object>)
[[nodiscard]] tl::expected<t_type, model_parse_error> parse_json(string_type&& body, model_parse_options options = {}) {
    return t_type::parse(std::move(body), options);
}

template <>
struct json_model_codec<json_value> final {
    [[nodiscard]] static std::string serialize(const json_value& value) {
        return to_json(value);
    }
    [[nodiscard]] static tl::expected<json_value, model_parse_error> parse(std::string_view text);
};

template <>
struct json_model_codec<json_object> final {
    [[nodiscard]] static std::string serialize(const json_object& value) {
        return to_json(value);
    }
    [[nodiscard]] static tl::expected<json_object, model_parse_error> parse(std::string_view text);
};

}  // namespace ruvia
