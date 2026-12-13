#include <algorithm>
#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <tl/expected.hpp>

#include "ruvia/binary_text_encoding.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/json_codec.h"
#include "ruvia/json_value.h"
#include "ruvia/model_form.h"
#include "ruvia/model_json.h"
#include "ruvia/model_schema.h"
#include "ruvia/url_encoding.h"
#include "ruvia/validation_issue.h"

namespace ruvia {

model_parse_error::model_parse_error(code_type code, std::string_view message, std::vector<validation_issue> issues) :
    code_(code),
    message_(message),
    issues_(std::move(issues)) {}

std::string model_parse_error::take_message() && noexcept {
    return std::exchange(message_, {});
}

std::vector<validation_issue> model_parse_error::take_issues() && noexcept {
    auto issues = std::move(issues_);
    issues_.clear();
    return issues;
}

namespace detail::model {

namespace {

[[nodiscard]] bool match_pattern_atoms_from(std::span<const pattern_atom> atoms, std::string_view value, std::size_t atom_index, std::size_t value_index, std::size_t& budget) noexcept {
    if (budget == 0) {
        return false;
    }
    --budget;
    if (atom_index == atoms.size()) {
        return value_index == value.size();
    }

    const auto& atom = atoms[atom_index];
    const std::size_t min_count = atom.quantifier_ == pattern_quantifier::one || atom.quantifier_ == pattern_quantifier::one_or_more ? 1 : 0;
    const std::size_t scan_limit = atom.quantifier_ == pattern_quantifier::one || atom.quantifier_ == pattern_quantifier::zero_or_one ? std::size_t{1} : value.size();
    std::size_t max_count = 0;
    while (max_count < scan_limit && value_index + max_count < value.size()) {
        if (budget == 0) {
            return false;
        }
        --budget;
        if (!atom.bytes_.contains(value[value_index + max_count])) {
            break;
        }
        ++max_count;
    }

    if (max_count < min_count) {
        return false;
    }

    for (std::size_t count = max_count + 1; count-- > min_count;) {
        if (match_pattern_atoms_from(atoms, value, atom_index + 1, value_index + count, budget)) {
            return true;
        }
        if (count == 0) {
            break;
        }
    }
    return false;
}

}  // namespace

bool match_pattern_atoms(std::span<const pattern_atom> atoms, std::string_view value) noexcept {
    std::size_t budget = max_pattern_match_steps;
    return match_pattern_atoms_from(atoms, value, 0, 0, budget);
}

std::string_view model_path::render_to(std::span<char> buffer) const noexcept {
    std::size_t length = 0;
    append_to_buffer(buffer, length);
    return std::string_view(buffer.data(), length);
}

void model_path::render(std::string& output) const {
    output.resize(size_hint());
    output.resize(render_to(output).size());
}

validation_issue model_path::make_issue(std::string_view code, std::string_view message) const {
    if (const auto field = single_field()) {
        return validation_issue({.field_ = *field, .code_ = code, .message_ = message});
    }
    // validation_issue stores only a UTF-8 prefix, so do not materialize bytes
    // beyond its limit. The constructor discards a partial final code point.
    std::array<char, max_validation_text_bytes> buffer;
    return validation_issue({.field_ = render_to(buffer), .code_ = code, .message_ = message});
}

void model_path::append_to_buffer(std::span<char> buffer, std::size_t& length) const noexcept {
    if (parent_ == nullptr) {
        return;
    }
    parent_->append_to_buffer(buffer, length);
    if (length == buffer.size()) {
        return;
    }
    const auto append = [&](std::string_view text) noexcept {
        const auto count = (std::min)(text.size(), buffer.size() - length);
        if (count != 0) {
            std::memcpy(buffer.data() + length, text.data(), count);
            length += count;
        }
    };
    if (indexed_) {
        append("[");
        std::array<char, max_decimal_size> digits;
        append(format_decimal(digits, index_));
        append("]");
    } else if (!field_.empty()) {
        if (length != 0) {
            append(".");
        }
        append(field_);
    }
}

}  // namespace detail::model

bool is_email_like(std::string_view value) noexcept {
    const auto at = value.find('@');
    if (at == std::string_view::npos || at == 0 || at + 1 >= value.size() || value.find('@', at + 1) != std::string_view::npos) {
        return false;
    }
    const auto domain = value.substr(at + 1);
    if (domain.front() == '.' || domain.back() == '.' || domain.find('.') == std::string_view::npos || domain.find("..") != std::string_view::npos) {
        return false;
    }
    for (const char c : value) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte <= 0x20 || byte == 0x7F) {
            return false;
        }
    }
    return true;
}

namespace detail {

void throw_model_move_source_owns_destination() {
    throw std::invalid_argument("model move source owns its destination");
}

std::optional<bool> parse_form_bool(std::string_view decoded) noexcept {
    if (decoded == "true" || decoded == "1") {
        return true;
    }
    if (decoded == "false" || decoded == "0") {
        return false;
    }
    return std::nullopt;
}

std::string_view decode_form_value(std::string_view input, form_value_encoding encoding, std::string& storage) {
    if (encoding == form_value_encoding::decoded) {
        return input;
    }
    return *ruvia::decode_url_component(input, storage, url_decode_mode::form);
}

json_parse_budget::json_parse_budget(model_parse_options options, std::vector<validation_issue>* issues) :
    json_parse_budget(remaining_budget_tag{}, (validate_model_parse_options(options), options), issues) {}

json_parse_budget::json_parse_budget(remaining_budget_tag, model_parse_options options, std::vector<validation_issue>* issues) noexcept :
    elements_(options.max_array_elements_),
    bytes_(options.max_representation_bytes_),
    scanned_tokens_(options.max_scanned_tokens_),
    reject_unknown_fields_(options.reject_unknown_fields_),
    issues_(issues) {}

void json_parse_budget::add_issue(const model::model_path& target, std::string_view code, std::string_view message) {
    has_recorded_issues_ = true;
    if (issues_ != nullptr) {
        issues_->push_back(target.make_issue(code, message));
    }
}

void json_parse_budget::record_unknown_field() {
    if (!reject_unknown_fields_) {
        return;
    }
    unknown_rejected_ = true;
    add_issue(path(), "unknown_field", "is not declared");
}

bool json_parse_budget::consume_bytes(std::size_t bytes_value) noexcept {
    if (bytes_value > bytes_) {
        exhausted_ = true;
        return false;
    }
    bytes_ -= bytes_value;
    return true;
}

bool json_parse_budget::consume_owned_text(std::size_t bytes, std::size_t copies) noexcept {
    return consume_owned_text_chunk(bytes, copies, true);
}

bool json_parse_budget::consume_owned_text_chunk(std::size_t bytes, std::size_t copies, bool first_chunk) noexcept {
    const auto string_bytes = first_chunk ? sizeof(std::string) : std::size_t{0};
    if (bytes > ((std::numeric_limits<std::size_t>::max)() - string_bytes) / copies) {
        exhausted_ = true;
        return false;
    }
    return consume_bytes(bytes * copies + string_bytes);
}

bool json_parse_budget::consume_element() noexcept {
    if (elements_ == 0) {
        exhausted_ = true;
        return false;
    }
    --elements_;
    return true;
}

bool json_parse_budget::consume_scanned_token() noexcept {
    if (scanned_tokens_ == 0) {
        exhausted_ = true;
        return false;
    }
    --scanned_tokens_;
    return true;
}

bool json_parse_budget::skip_value(std::string_view& input, std::size_t depth) noexcept {
    return skip_json_value_with_budget(input, depth, *this);
}

namespace {

[[nodiscard]] bool to_u32_checked(std::size_t value, std::uint32_t& out) noexcept {
    if (value > (std::numeric_limits<std::uint32_t>::max)()) {
        return false;
    }
    out = static_cast<std::uint32_t>(value);
    return true;
}

[[nodiscard]] std::optional<std::uint32_t> index_json_node(json_document& doc, std::string_view& input, std::size_t depth, json_parse_budget* budget) {
    if (depth > max_json_depth) {
        return std::nullopt;
    }
    skip_json_whitespace(input);
    if (input.empty()) {
        return std::nullopt;
    }
    if (budget != nullptr && !budget->consume_scanned_token()) {
        return std::nullopt;
    }

    const std::size_t start_offset = static_cast<std::size_t>(input.data() - doc.base_ptr_);
    std::uint32_t node_offset = 0;
    if (!to_u32_checked(start_offset, node_offset)) {
        return std::nullopt;
    }

    const auto node_index_size = doc.nodes_.size();
    std::uint32_t node_index = 0;
    if (!to_u32_checked(node_index_size, node_index) || (budget && !reserve_json_entries(doc.nodes_, 1, *budget))) {
        return std::nullopt;
    }
    doc.nodes_.emplace_back();

    const char lead = input.front();
    const auto input_before_value = input;
    json_node_kind kind = json_node_kind::null;

    if (lead == '{') {
        kind = json_node_kind::object;
        if (!consume_json_char(input, '{')) {
            return std::nullopt;
        }
        std::vector<json_index_member> local_members;
        skip_json_whitespace(input);
        if (!input.empty() && input.front() == '}') {
            input.remove_prefix(1);
        } else {
            std::string decoded_key;
            bool key_started = false;
            while (true) {
                key_started = false;
                if (budget && (!budget->consume_scanned_token() || !reserve_json_entries(local_members, 1, *budget))) {
                    return std::nullopt;
                }
                const auto key_token = parse_json_string(input, &decoded_key, [&](std::size_t bytes_value) noexcept {
                    if (budget == nullptr) {
                        return true;
                    }
                    const bool first = !std::exchange(key_started, true);
                    // The decoded scratch key is also copied into the document.
                    return budget->consume_owned_text_chunk(bytes_value, 2, first);
                });
                if (!key_token.has_value() || !consume_json_char(input, ':')) {
                    return std::nullopt;
                }
                const auto child = index_json_node(doc, input, depth + 1, budget);
                if (!child.has_value()) {
                    return std::nullopt;
                }

                json_index_member member{};
                member.value_node_ = *child;
                if (key_token->encoding() == json_string_encoding::escaped) {
                    member.key_escaped_ = true;
                    if (!to_u32_checked(doc.decoded_keys_.size(), member.key_offset_) || !to_u32_checked(decoded_key.size(), member.key_length_)) {
                        return std::nullopt;
                    }
                    doc.decoded_keys_.append(decoded_key);
                } else {
                    member.key_escaped_ = false;
                    const std::size_t raw_off = static_cast<std::size_t>(key_token->raw().data() - doc.base_ptr_);
                    if (!to_u32_checked(raw_off, member.key_offset_) || !to_u32_checked(key_token->raw().size(), member.key_length_)) {
                        return std::nullopt;
                    }
                }
                local_members.push_back(member);

                skip_json_whitespace(input);
                if (input.empty()) {
                    return std::nullopt;
                }
                if (input.front() == '}') {
                    input.remove_prefix(1);
                    break;
                }
                if (input.front() != ',') {
                    return std::nullopt;
                }
                input.remove_prefix(1);
            }
        }

        std::uint32_t begin_u32 = 0;
        std::uint32_t count_u32 = 0;
        if (!to_u32_checked(doc.members_.size(), begin_u32) || !to_u32_checked(local_members.size(), count_u32) ||
            (budget && !reserve_json_entries(doc.members_, local_members.size(), *budget))) {
            return std::nullopt;
        }
        doc.members_.insert(doc.members_.end(), local_members.begin(), local_members.end());
        doc.nodes_[node_index].child_begin_ = begin_u32;
        doc.nodes_[node_index].child_count_ = count_u32;

        if (count_u32 > json_document::small_object_limit) {
            std::uint32_t sorted_begin_u32 = 0;
            if (!to_u32_checked(doc.sorted_members_.size(), sorted_begin_u32) ||
                (budget && !reserve_json_entries(doc.sorted_members_, count_u32, *budget))) {
                return std::nullopt;
            }
            doc.nodes_[node_index].sorted_begin_ = sorted_begin_u32;
            for (std::uint32_t i = 0; i < count_u32; ++i) {
                doc.sorted_members_.push_back(begin_u32 + i);
            }
            std::sort(doc.sorted_members_.begin() + static_cast<std::ptrdiff_t>(sorted_begin_u32),
                doc.sorted_members_.end(),
                [&doc](std::uint32_t left, std::uint32_t right) noexcept {
                const auto order = doc.member_key(doc.members_[left]) <=> doc.member_key(doc.members_[right]);
                return order < 0 || (order == 0 && left < right);
            });
        }
    } else if (lead == '[') {
        kind = json_node_kind::array;
        if (!consume_json_char(input, '[')) {
            return std::nullopt;
        }
        std::vector<std::uint32_t> local_children;
        skip_json_whitespace(input);
        if (!input.empty() && input.front() == ']') {
            input.remove_prefix(1);
        } else {
            while (true) {
                if (budget && (!budget->consume_element() || !reserve_json_entries(local_children, 1, *budget))) {
                    return std::nullopt;
                }
                const auto child = index_json_node(doc, input, depth + 1, budget);
                if (!child.has_value()) {
                    return std::nullopt;
                }
                local_children.push_back(*child);

                skip_json_whitespace(input);
                if (input.empty()) {
                    return std::nullopt;
                }
                if (input.front() == ']') {
                    input.remove_prefix(1);
                    break;
                }
                if (input.front() != ',') {
                    return std::nullopt;
                }
                input.remove_prefix(1);
            }
        }
        std::uint32_t begin_u32 = 0;
        std::uint32_t count_u32 = 0;
        if (!to_u32_checked(doc.array_children_.size(), begin_u32) || !to_u32_checked(local_children.size(), count_u32) ||
            (budget && !reserve_json_entries(doc.array_children_, local_children.size(), *budget))) {
            return std::nullopt;
        }
        doc.array_children_.insert(doc.array_children_.end(), local_children.begin(), local_children.end());
        doc.nodes_[node_index].child_begin_ = begin_u32;
        doc.nodes_[node_index].child_count_ = count_u32;
    } else if (lead == '"') {
        kind = json_node_kind::string;
        if (!parse_json_string(input, nullptr).has_value()) {
            return std::nullopt;
        }
    } else if (lead == 't') {
        kind = json_node_kind::boolean;
        if (!consume_json_literal(input, "true")) {
            return std::nullopt;
        }
    } else if (lead == 'f') {
        kind = json_node_kind::boolean;
        if (!consume_json_literal(input, "false")) {
            return std::nullopt;
        }
    } else if (lead == 'n') {
        kind = json_node_kind::null;
        if (!consume_json_literal(input, "null")) {
            return std::nullopt;
        }
    } else {
        kind = json_node_kind::number;
        if (!skip_json_number_token(input)) {
            return std::nullopt;
        }
    }

    const std::size_t length = input_before_value.size() - input.size();
    std::uint32_t length_u32 = 0;
    if (!to_u32_checked(length, length_u32)) {
        return std::nullopt;
    }
    doc.nodes_[node_index].offset_ = node_offset;
    doc.nodes_[node_index].length_ = length_u32;
    doc.nodes_[node_index].kind_ = kind;
    return node_index;
}

void shift_document_offsets(json_document& doc, std::uint32_t delta) noexcept {
    if (delta == 0) {
        return;
    }
    for (auto& node : doc.nodes_) {
        node.offset_ -= delta;
    }
    for (auto& member : doc.members_) {
        if (!member.key_escaped_) {
            member.key_offset_ -= delta;
        }
    }
}

// Depth-first indexing appends each subtree's records contiguously in each
// table. Member blocks are emitted after their children, not in node order.
struct json_index_range final {
    std::uint32_t first_{0};
    std::size_t count_{0};

    void include(std::uint32_t first, std::uint32_t count) noexcept {
        if (count == 0) {
            return;
        }
        if (count_ == 0 || first < first_) {
            first_ = first;
        }
        count_ += count;
    }

    template <typename entry_type>
    void copy(const std::vector<entry_type>& source, std::vector<entry_type>& target) const {
        const auto entries = std::span(source).subspan(first_, count_);
        target.assign(entries.begin(), entries.end());
    }
};

void copy_json_subtree_index(const json_document& source, std::uint32_t root_index, json_document& target) {
    const auto tail = std::span(source.nodes_).subspan(root_index);
    const auto& root = tail.front();
    if (root.child_count_ == 0) {
        target.nodes_.push_back({.length_ = root.length_, .kind_ = root.kind_});
        return;
    }
    // Node offsets increase in wire order. Stop before the first sibling.
    const auto end_offset = static_cast<std::size_t>(root.offset_) + root.length_;
    const auto end = std::ranges::lower_bound(tail, end_offset, {}, &json_index_node::offset_);
    target.nodes_.assign(tail.begin(), end);
    json_index_range members, sorted, children;
    for (const auto& node : target.nodes_) {
        if (node.kind_ == json_node_kind::array) {
            children.include(node.child_begin_, node.child_count_);
        } else if (node.kind_ == json_node_kind::object) {
            members.include(node.child_begin_, node.child_count_);
            if (node.child_count_ > json_document::small_object_limit) {
                sorted.include(node.sorted_begin_, node.child_count_);
            }
        }
    }
    members.copy(source.members_, target.members_);
    sorted.copy(source.sorted_members_, target.sorted_members_);
    children.copy(source.array_children_, target.array_children_);

    json_index_range keys;
    for (auto& member : target.members_) {
        member.value_node_ -= root_index;
        if (member.key_escaped_) {
            keys.include(member.key_offset_, member.key_length_);
        }
    }
    target.decoded_keys_.assign(source.decoded_keys_, keys.first_, keys.count_);
    for (auto& member : target.members_) {
        member.key_offset_ -= member.key_escaped_ ? keys.first_ : root.offset_;
    }
    for (auto& index : target.sorted_members_) {
        index -= members.first_;
    }
    for (auto& index : target.array_children_) {
        index -= root_index;
    }
    for (auto& node : target.nodes_) {
        node.offset_ -= root.offset_;
        if (node.child_count_ == 0) {
            node.child_begin_ = 0;
        } else if (node.kind_ == json_node_kind::array) {
            node.child_begin_ -= children.first_;
        } else if (node.kind_ == json_node_kind::object) {
            node.child_begin_ -= members.first_;
            if (node.child_count_ > json_document::small_object_limit) {
                node.sorted_begin_ -= sorted.first_;
            }
        }
    }
}

[[nodiscard]] bool validate_pointer_segment(std::string_view segment, std::size_t& first_escape) noexcept {
    first_escape = segment.find('~');
    for (auto escape = first_escape; escape != std::string_view::npos; escape = segment.find('~', escape + 2)) {
        if (escape + 1 == segment.size() || (segment[escape + 1] != '0' && segment[escape + 1] != '1')) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::strong_ordering compare_pointer_segment_to_key(std::string_view key, std::string_view segment, std::size_t first_escape) noexcept {
    if (first_escape == std::string_view::npos) {
        return key <=> segment;
    }
    std::size_t key_idx = 0;
    std::size_t seg_idx = 0;
    while (seg_idx < segment.size()) {
        char seg_ch = segment[seg_idx++];
        if (seg_ch == '~') {
            seg_ch = segment[seg_idx++] == '0' ? '~' : '/';
        }
        if (key_idx == key.size()) {
            return std::strong_ordering::less;
        }
        const auto k = static_cast<unsigned char>(key[key_idx++]);
        const auto s = static_cast<unsigned char>(seg_ch);
        if (k != s) {
            return k <=> s;
        }
    }
    return key_idx == key.size() ? std::strong_ordering::equal : std::strong_ordering::greater;
}

[[nodiscard]] unique_lookup<std::uint32_t> lookup_json_member(const json_document& doc, const json_index_node& node, std::string_view segment, std::size_t first_escape) noexcept {
    const auto compare = [&](const json_index_member& member) noexcept {
        return compare_pointer_segment_to_key(doc.member_key(member), segment, first_escape);
    };
    unique_lookup<std::uint32_t> match;
    if (node.child_count_ <= json_document::small_object_limit) {
        for (std::uint32_t i = 0; i < node.child_count_; ++i) {
            const auto& member = doc.members_[node.child_begin_ + i];
            if (compare(member) == 0) {
                match.add_occurrence(member.value_node_);
                if (match.status_ == unique_lookup_status::repeated) {
                    return match;
                }
            }
        }
        return match;
    }

    const auto sorted = std::span(doc.sorted_members_).subspan(node.sorted_begin_, node.child_count_);
    const auto it = std::ranges::partition_point(sorted, [&](std::uint32_t index) noexcept {
        return compare(doc.members_[index]) < 0;
    });
    if (it == sorted.end() || compare(doc.members_[*it]) != 0) {
        return match;
    }
    const auto next_it = it + 1;
    if (next_it != sorted.end() && compare(doc.members_[*next_it]) == 0) {
        return unique_lookup<std::uint32_t>{.status_ = unique_lookup_status::repeated, .value_ = 0};
    }
    return unique_lookup<std::uint32_t>{.status_ = unique_lookup_status::found, .value_ = doc.members_[*it].value_node_};
}

[[nodiscard]] std::shared_ptr<json_document> index_json_document(std::string_view body, std::size_t token_struct_size, bool require_object, json_parse_budget& budget) {
    const auto options = budget.effective_options();
    if (!budget.consume_bytes(token_struct_size + sizeof(json_document))) {
        return nullptr;
    }
    std::string_view remaining = body;
    skip_json_whitespace(remaining);
    if (require_object && (remaining.empty() || remaining.front() != '{')) {
        return nullptr;
    }
    auto doc = std::make_shared<json_document>();
    doc->options_ = options;
    doc->base_ptr_ = body.data();
    if (!index_json_node(*doc, remaining, 0, &budget)) {
        return nullptr;
    }
    skip_json_whitespace(remaining);
    if (!remaining.empty() || budget.exhausted()) {
        return nullptr;
    }
    return doc;
}

}  // namespace

std::shared_ptr<json_document> parse_borrowed_json_document(std::string_view body, std::size_t token_struct_size, model_parse_options options, bool require_object, bool strip_whitespace, std::string_view& out_slice) {
    json_parse_budget budget(options);
    auto doc = index_json_document(body, token_struct_size, require_object, budget);
    if (doc) {
        out_slice = strip_whitespace ? doc->node_slice(doc->nodes_.front()) : body;
    }
    return doc;
}

std::shared_ptr<json_document> parse_owned_json_document(std::string& body, std::size_t token_struct_size, model_parse_options options, bool require_object, bool strip_whitespace, std::string_view& out_slice) {
    json_parse_budget budget(options);
    auto doc = index_json_document(body, token_struct_size, require_object, budget);
    if (!doc) {
        return nullptr;
    }
    const auto& root_node = doc->nodes_.front();
    const std::size_t charged_bytes = strip_whitespace ? static_cast<std::size_t>(root_node.length_) : body.size();
    if (!budget.consume_owned_text(charged_bytes)) {
        return nullptr;
    }
    if (strip_whitespace) {
        body.resize(static_cast<std::size_t>(root_node.offset_) + static_cast<std::size_t>(root_node.length_));
        if (root_node.offset_ != 0) {
            body.erase(0, root_node.offset_);
            shift_document_offsets(*doc, root_node.offset_);
        }
    }
    doc->storage_ = std::move(body);
    doc->base_ptr_ = doc->storage_.data();
    doc->owns_storage_ = true;
    out_slice = std::string_view(doc->storage_);
    return doc;
}

std::shared_ptr<json_document> parse_owning_field_json_document(std::string_view& input, std::size_t depth, std::size_t token_struct_size, bool require_object, json_parse_budget& budget, std::string_view& out_slice) {
    if (depth > max_json_depth || budget.exhausted()) {
        return nullptr;
    }
    std::string_view remaining = input;
    skip_json_whitespace(remaining);
    if (require_object && (remaining.empty() || remaining.front() != '{')) {
        return nullptr;
    }
    const model_parse_options sub_options = budget.effective_options();
    if (!budget.consume_bytes(token_struct_size + sizeof(json_document))) {
        return nullptr;
    }
    const std::string_view token_start = remaining;
    auto doc = std::make_shared<json_document>();
    doc->owns_storage_ = true;
    doc->options_ = sub_options;
    doc->base_ptr_ = token_start.data();
    if (!index_json_node(*doc, remaining, depth, &budget) || budget.exhausted()) {
        return nullptr;
    }
    const auto slice = token_start.substr(0, token_start.size() - remaining.size());
    if (!budget.consume_owned_text(slice.size(), 1)) {
        return nullptr;
    }
    doc->storage_.assign(slice);
    doc->base_ptr_ = doc->storage_.data();
    input = remaining;
    out_slice = std::string_view(doc->storage_);
    return doc;
}

std::shared_ptr<json_document> clone_json_document_subtree(const json_document& source, std::uint32_t node_index, std::string_view slice, std::string_view& out_slice) {
    auto doc = std::make_shared<json_document>();
    doc->owns_storage_ = true;
    doc->options_ = source.options_;
    doc->storage_.assign(slice);
    doc->base_ptr_ = doc->storage_.data();
    if (node_index == 0) {
        doc->decoded_keys_ = source.decoded_keys_;
        doc->nodes_ = source.nodes_;
        doc->members_ = source.members_;
        doc->sorted_members_ = source.sorted_members_;
        doc->array_children_ = source.array_children_;
        if (slice.data() != source.base_ptr_) {
            shift_document_offsets(*doc, source.nodes_.front().offset_);
        }
    } else {
        copy_json_subtree_index(source, node_index, *doc);
    }
    out_slice = std::string_view(doc->storage_);
    return doc;
}

std::shared_ptr<json_document> build_serialized_json_document(std::string&& body, std::string_view& out_slice) {
    auto doc = std::make_shared<json_document>();
    doc->owns_storage_ = true;
    doc->storage_ = std::move(body);
    doc->base_ptr_ = doc->storage_.data();
    std::string_view cursor(doc->storage_);
    if (!index_json_node(*doc, cursor, 0, nullptr)) {
        throw std::length_error("serialized Model exceeds JSON index limits");
    }
    out_slice = std::string_view(doc->storage_);
    return doc;
}

unique_lookup<std::uint32_t> find_json_document_member(const json_document& doc, std::uint32_t object_node, std::string_view field) noexcept {
    if (object_node >= doc.nodes_.size() || doc.nodes_[object_node].kind_ != json_node_kind::object) {
        return {};
    }
    return lookup_json_member(doc, doc.nodes_[object_node], field, std::string_view::npos);
}

std::optional<std::uint32_t> find_json_document_pointer(const json_document& doc, std::uint32_t root_node, std::string_view pointer) noexcept {
    if (root_node >= doc.nodes_.size()) {
        return std::nullopt;
    }
    std::uint32_t current = root_node;
    while (!pointer.empty()) {
        if (pointer.front() != '/') {
            return std::nullopt;
        }
        pointer.remove_prefix(1);
        const auto separator = pointer.find('/');
        const auto key = pointer.substr(0, separator);
        pointer = separator == std::string_view::npos ? std::string_view{} : pointer.substr(separator);

        const auto& node = doc.nodes_[current];
        if (node.kind_ == json_node_kind::object) {
            std::size_t first_escape = 0;
            if (!validate_pointer_segment(key, first_escape)) {
                return std::nullopt;
            }
            const auto match = lookup_json_member(doc, node, key, first_escape);
            if (match.status_ != unique_lookup_status::found) {
                return std::nullopt;
            }
            current = match.value_;
        } else if (node.kind_ == json_node_kind::array) {
            if (key.empty() || (key.size() > 1 && key.front() == '0')) {
                return std::nullopt;
            }
            const auto index = parse_integer<std::size_t>(key);
            if (!index || *index >= node.child_count_) {
                return std::nullopt;
            }
            current = doc.array_children_[node.child_begin_ + static_cast<std::uint32_t>(*index)];
        } else {
            return std::nullopt;
        }
    }
    return current;
}

std::optional<decimal> parse_json_fixed_decimal(std::string_view number, bool nonzero_significand) noexcept {
    if (const auto plain = decimal::try_parse(number)) {
        return plain;
    }
    const auto marker = number.find_first_of("eE");
    if (marker == std::string_view::npos) {
        return std::nullopt;
    }
    if (!nonzero_significand) {
        return decimal{};
    }

    auto exponent_text = number.substr(marker + 1);
    if (exponent_text.starts_with('+')) {
        exponent_text.remove_prefix(1);
    }
    const auto exponent = parse_integer<std::ptrdiff_t>(exponent_text);
    if (!exponent) {
        return std::nullopt;
    }
    const bool negative = number.starts_with('-');
    const auto mantissa = number.substr(negative, marker - negative);
    const auto first = mantissa.find_first_not_of("0.");
    const auto last = mantissa.find_last_not_of("0.");
    const auto dot = (std::min)(mantissa.find('.'), mantissa.size());
    const auto digits = static_cast<std::ptrdiff_t>(last - first + 1) - (first < dot && dot < last);

    // The point's position is relative to the first significant digit. Count
    // digits after the shifted point, not after the point in the input.
    const auto unshifted = static_cast<std::ptrdiff_t>(dot + (dot < first)) - static_cast<std::ptrdiff_t>(first);
    if ((unshifted > 0 && *exponent > (std::numeric_limits<std::ptrdiff_t>::max)() - unshifted) ||
        (unshifted < 0 && *exponent < (std::numeric_limits<std::ptrdiff_t>::min)() - unshifted)) {
        return std::nullopt;
    }
    const auto point = unshifted + *exponent;
    constexpr std::ptrdiff_t max_digits = decimal::max_digits;
    if (digits > max_digits || point > max_digits || point < digits - max_digits) {
        return std::nullopt;
    }

    std::uint64_t hi = 0;
    std::uint64_t lo = 0;
    for (const char ch : mantissa.substr(first, last - first + 1)) {
        if (ch != '.') {
            decimal_parse_access::multiply_add_10(hi, lo, static_cast<std::uint32_t>(ch - '0'));
        }
    }
    for (std::ptrdiff_t i = digits; i < point; ++i) {
        decimal_parse_access::multiply_add_10(hi, lo, 0);
    }
    const auto scale = static_cast<std::uint8_t>(point >= digits ? 0 : digits - point);
    return decimal_parse_access::from_parts(hi, lo, scale, negative);
}

namespace {

[[nodiscard]] std::span<char> extend_json_string(std::string& output, std::size_t count) {
    const auto start = output.size();
    if (count > output.max_size() - start) {
        throw std::length_error("Model binary value exceeds JSON output capacity");
    }
    output.resize(start + count);
    return {output.data() + start, count};
}

template <typename prepare_type>
void append_binary_token(byte_view value, bytes_encoding encoding, const prepare_type& prepare) {
    constexpr auto max_payload_size = (std::numeric_limits<std::size_t>::max)() - 2;
    const auto prepare_payload = [&prepare](std::size_t size) {
        if (size > max_payload_size) {
            throw std::length_error("Model binary value exceeds JSON output capacity");
        }
        auto token = prepare(size + 2);
        token.front() = '"';
        token.back() = '"';
        return token.subspan(1, size);
    };
    switch (encoding) {
        case bytes_encoding::base64:
        case bytes_encoding::base64url: {
            const bool url_safe = encoding == bytes_encoding::base64url;
            const auto padding = url_safe ? base64_padding::forbidden : base64_padding::required;
            const auto charset = url_safe ? base64_charset::url_safe : base64_charset::standard;
            (void)base64_encode(prepare_payload(base64_encoded_size(value.size(), padding)), value, charset, padding);
            return;
        }
        case bytes_encoding::hex:
            if (value.size() > max_payload_size / 2) {
                throw std::length_error("Model binary value exceeds JSON output capacity");
            }
            (void)encode_lower_hex(prepare_payload(value.size() * 2), value);
            return;
    }
    throw std::invalid_argument("invalid Model binary encoding");
}

}  // namespace

void append_model_binary(std::string& output, byte_view value, bytes_encoding encoding) {
    append_binary_token(value, encoding, [&output](std::size_t count) {
        return extend_json_string(output, count);
    });
}

void json_wire_sink::append_binary(byte_view value, bytes_encoding encoding) {
    append_binary_token(value, encoding, [this](std::size_t count) -> std::span<char> {
        if (!overflow_) {
            if (count <= inline_capacity - inline_size_) {
                char* const start = inline_.data() + inline_size_;
                inline_size_ += count;
                return {start, count};
            }
            spill(count);
        }
        return extend_json_string(*overflow_, count);
    });
}

std::string json_wire_sink::finish() && {
    if (overflow_) {
        return std::move(*overflow_);
    }
    return std::string(inline_.data(), inline_size_);
}

void json_wire_sink::spill(std::size_t extra) {
    auto& output = overflow_.emplace(std::string_view{});
    try {
        if (extra > output.max_size() - inline_size_) {
            throw std::length_error("JSON output capacity exceeded");
        }
        output.reserve((std::max)(inline_capacity * 2, inline_size_ + extra));
        output.assign(inline_.data(), inline_size_);
    } catch (...) {
        overflow_.reset();
        throw;
    }
}

void json_wire_sink::push_back_slow(char ch) {
    if (!overflow_) {
        spill(1);
    }
    overflow_->push_back(ch);
}

void json_wire_sink::append_slow(const char* data, std::size_t count) {
    if (!overflow_) {
        spill(count);
    }
    overflow_->append(data, count);
}

model_parse_error make_model_validation_error(bool structure_valid, std::vector<validation_issue>&& issues) {
    const auto code = structure_valid ? model_parse_error::code_type::validation_failed : model_parse_error::code_type::invalid_format;
    const std::string_view message = code == model_parse_error::code_type::validation_failed ? "model validation failed" : "invalid model structure";
    return model_parse_error(code, message, std::move(issues));
}

}  // namespace detail

tl::expected<json_value, model_parse_error> json_value::parse(borrowed_text body, model_parse_options options) {
    return parse_token(body.view(), options, false, "invalid JSON value");
}

tl::expected<json_object, model_parse_error> json_object::parse(borrowed_text body, model_parse_options options) {
    return parse_token(body.view(), options, true, "invalid JSON object");
}

void append_json(std::string& output, const json_value& value) {
    output.append(value.view());
}

void append_json(std::string& output, const json_object& value) {
    output.append(value.view());
}

std::string to_json(const json_value& value) {
    return std::string(value.view());
}

std::string to_json(const json_object& value) {
    return std::string(value.view());
}

validator& validator::operator=(const validator& other) {
    if (this != &other) {
        auto copied = other.issues_;
        issues_.swap(copied);
    }
    return *this;
}

validator::validator(validator&& other) noexcept :
    issues_(std::move(other.issues_)) {
    other.issues_.clear();
}

validator& validator::operator=(validator&& other) noexcept {
    if (this != &other) {
        issues_ = std::move(other.issues_);
        other.issues_.clear();
    }
    return *this;
}

validator& validator::add(std::string_view field, std::string_view code, std::string_view message) & {
    issues_.push_back(validation_issue({.field_ = field, .code_ = code, .message_ = message}));
    return *this;
}

validator::issue_list_type validator::take_issues() && noexcept {
    auto issues = std::move(issues_);
    issues_.clear();
    return issues;
}

void validator::prepend_issues(std::vector<validation_issue>&& earlier) {
    if (earlier.empty()) {
        return;
    }
    earlier.insert(earlier.end(), std::make_move_iterator(issues_.begin()), std::make_move_iterator(issues_.end()));
    issues_ = std::move(earlier);
}

}  // namespace ruvia
