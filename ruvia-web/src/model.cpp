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

#include "form_url_encoding.h"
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

std::optional<bool> parse_request_bool(std::string_view decoded) noexcept {
    if (decoded == "true" || decoded == "1") {
        return true;
    }
    if (decoded == "false" || decoded == "0") {
        return false;
    }
    return std::nullopt;
}

std::optional<std::string_view> form_parse_budget::decode(std::string_view input, form_decode_buffer& buffer) {
    constexpr auto mode = url_decode_mode::form;
    const auto first = form_literal_prefix(input, mode);
    if (first == input.size()) {
        return input;
    }

    auto prefix = input.substr(0, first);
    input.remove_prefix(first);
    auto& bytes = buffer.bytes_;
    if (first < bytes.size()) {
        // Form mode never rejects a malformed escape. Size scratch by the
        // decoded bytes even when the wire representation is much larger.
        const auto size = *decode_url_chunk(input, std::span(bytes).subspan(first), mode);
        prefix.copy(bytes.data(), first);
        prefix = std::string_view(bytes.data(), first + size);
        if (input.empty()) {
            if (!can_afford_bytes(prefix.size())) {
                return std::nullopt;
            }
            return prefix;
        }
    }

    // Count markers for sizing only. Malformed escapes stay literal, so
    // enforce the actual quota on each append as well.
    const auto percents = static_cast<std::size_t>(std::ranges::count(input, '%'));
    const auto minimum = prefix.size() + input.size() - 2 * (std::min)(percents, input.size() / 3);
    if (!can_afford_bytes(minimum)) {
        return std::nullopt;
    }
    auto& text = buffer.overflow_;
    text.clear();
    text.reserve(minimum);
    text.append(prefix);
    while (!input.empty()) {
        const auto size = *decode_url_chunk(input, bytes, mode);
        if (size > bytes_ - text.size()) {
            exhausted_ = true;
            return std::nullopt;
        }
        text.append(bytes.data(), size);
    }
    return text;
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
    return consume_elements(1);
}

bool json_parse_budget::consume_elements(std::size_t count) noexcept {
    if (count > elements_) {
        exhausted_ = true;
        return false;
    }
    elements_ -= count;
    return true;
}

bool json_parse_budget::consume_scanned_token() noexcept {
    return consume_scanned_tokens(1);
}

bool json_parse_budget::consume_scanned_tokens(std::size_t count) noexcept {
    if (count > scanned_tokens_) {
        exhausted_ = true;
        return false;
    }
    scanned_tokens_ -= count;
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

// A container keeps its unfinished siblings on the stack while a child is
// indexed. Closing it publishes one contiguous block and frees just its suffix.
template <typename entry_type>
class json_index_stack final {
public:
    [[nodiscard]] std::size_t size() const noexcept {
        return inline_size_ + overflow_.size();
    }

    [[nodiscard]] bool push(entry_type entry, json_parse_budget* budget) {
        if (inline_size_ < inline_.size()) {
            inline_[inline_size_++] = entry;
        } else {
            if (budget && !reserve_json_entries(overflow_, 1, *budget)) {
                return false;
            }
            overflow_.push_back(entry);
        }
        return true;
    }

    [[nodiscard]] bool publish(std::size_t first, std::vector<entry_type>& entries, json_index_node& node, json_parse_budget* budget) {
        const auto count = size() - first;
        if (count == 0) {
            return true;
        }
        if (!to_u32_checked(entries.size(), node.child_begin_) || count > (std::numeric_limits<std::uint32_t>::max)() - node.child_begin_ ||
            (budget && !reserve_json_entries(entries, count, *budget))) {
            return false;
        }
        node.child_count_ = static_cast<std::uint32_t>(count);
        const auto local = (std::min)(first, inline_size_);
        const auto spill = first - local;
        if (local != inline_size_) {
            entries.insert(entries.end(), inline_.data() + local, inline_.data() + inline_size_);
            inline_size_ = local;
        }
        if (spill != overflow_.size()) {
            entries.insert(entries.end(), overflow_.data() + spill, overflow_.data() + overflow_.size());
            overflow_.resize(spill);
        }
        return true;
    }

private:
    std::array<entry_type, json_document::small_object_limit> inline_;
    std::size_t inline_size_{0};
    std::vector<entry_type> overflow_;
};

class json_index_builder final {
public:
    json_index_builder(json_document& doc, json_parse_budget* budget) :
        doc_(doc),
        budget_(budget) {}

    // The caller has already skipped whitespace before this value.
    [[nodiscard]] std::optional<std::uint32_t> index_node(std::string_view& input, std::size_t depth) {
        if (depth > max_json_depth || input.empty() || (budget_ && !budget_->consume_scanned_token())) {
            return std::nullopt;
        }
        std::uint32_t index = 0;
        std::uint32_t offset = 0;
        if (!to_u32_checked(doc_.nodes_.size(), index) || !to_u32_checked(static_cast<std::size_t>(input.data() - doc_.base_ptr_), offset) ||
            (budget_ && !reserve_json_entries(doc_.nodes_, 1, *budget_))) {
            return std::nullopt;
        }
        const auto before = input.size();
        doc_.nodes_.emplace_back();
        auto kind = json_node_kind::null;
        bool escaped = false;
        bool nonzero_significand = false;
        bool consumed = false;
        switch (input.front()) {
            case '{':
                kind = json_node_kind::object;
                consumed = index_object(input, depth, index);
                break;
            case '[':
                kind = json_node_kind::array;
                consumed = index_array(input, depth, index);
                break;
            case '"':
                kind = json_node_kind::string;
                if (const auto str_tok = parse_json_string(input)) {
                    consumed = true;
                    escaped = str_tok->encoding() == json_string_encoding::escaped;
                }
                break;
            case 't':
                kind = json_node_kind::boolean;
                consumed = consume_json_literal(input, "true");
                break;
            case 'f':
                kind = json_node_kind::boolean;
                consumed = consume_json_literal(input, "false");
                break;
            case 'n':
                consumed = consume_json_literal(input, "null");
                break;
            default:
                kind = json_node_kind::number;
                if (const auto num_tok = scan_json_number_token(input); num_tok.length_ != 0) {
                    input.remove_prefix(num_tok.length_);
                    consumed = true;
                    nonzero_significand = num_tok.nonzero_significand_;
                }
                break;
        }
        // Recursion can relocate the node table.
        auto& node = doc_.nodes_[index];
        if (!consumed || !to_u32_checked(before - input.size(), node.length_)) {
            return std::nullopt;
        }
        node.offset_ = offset;
        node.kind_ = kind;
        node.escaped_ = escaped;
        node.nonzero_significand_ = nonzero_significand;
        return index;
    }

private:
    [[nodiscard]] bool index_array(std::string_view& input, std::size_t depth, std::uint32_t index) {
        const auto first = children_.size();
        const bool complete = consume_json_array_elements(input, depth, [&](std::string_view& element) {
            if (budget_ && !budget_->consume_element()) {
                return false;
            }
            const auto child = index_node(element, depth + 1);
            return child && children_.push(*child, budget_);
        });
        return complete && children_.publish(first, doc_.array_children_, doc_.nodes_[index], budget_);
    }

    [[nodiscard]] std::optional<json_string_token> parse_key(std::string_view& input) {
        if (budget_ && !budget_->consume_scanned_token()) {
            return std::nullopt;
        }
        bool started = false;
        return parse_json_string_with_budget(input, nullptr, [&](std::size_t bytes) noexcept {
            // Both the decoding scratch and the retained key need space.
            return !budget_ || budget_->consume_owned_text_chunk(bytes, 2, !std::exchange(started, true));
        }, &decoded_key_);
    }

    [[nodiscard]] bool index_object(std::string_view& input, std::size_t depth, std::uint32_t index) {
        const auto first = members_.size();
        const bool complete = consume_json_members(input, depth, [&](const json_string_token& key, std::string_view& value) {
            json_index_member member;
            member.key_escaped_ = key.encoding() == json_string_encoding::escaped;
            if (member.key_escaped_) {
                // A nested object reuses decoded_key_ as soon as we descend.
                if (!to_u32_checked(doc_.decoded_keys_.size(), member.key_offset_) || !to_u32_checked(decoded_key_->size(), member.key_length_)) {
                    return false;
                }
                doc_.decoded_keys_.append(*decoded_key_);
            } else if (!to_u32_checked(static_cast<std::size_t>(key.raw().data() - doc_.base_ptr_), member.key_offset_) || !to_u32_checked(key.raw().size(), member.key_length_)) {
                return false;
            }
            skip_json_whitespace(value);
            const auto child = index_node(value, depth + 1);
            if (!child) {
                return false;
            }
            member.value_node_ = *child;
            return members_.push(member, budget_);
        }, [this](std::string_view& key_input) {
            return parse_key(key_input);
        });
        auto& node = doc_.nodes_[index];
        if (!complete || !members_.publish(first, doc_.members_, node, budget_)) {
            return false;
        }
        if (node.child_count_ <= json_document::small_object_limit) {
            return true;
        }
        if (!to_u32_checked(doc_.sorted_members_.size(), node.sorted_begin_) ||
            (budget_ && !reserve_json_entries(doc_.sorted_members_, node.child_count_, *budget_))) {
            return false;
        }
        for (std::uint32_t i = 0; i < node.child_count_; ++i) {
            doc_.sorted_members_.push_back(node.child_begin_ + i);
        }
        std::ranges::sort(std::span(doc_.sorted_members_).last(node.child_count_), [this](std::uint32_t left, std::uint32_t right) noexcept {
            const auto order = doc_.member_key(doc_.members_[left]) <=> doc_.member_key(doc_.members_[right]);
            return order < 0 || (order == 0 && left < right);
        });
        return true;
    }

    json_document& doc_;
    json_parse_budget* budget_;
    json_index_stack<json_index_member> members_;
    json_index_stack<std::uint32_t> children_;
    std::optional<std::string> decoded_key_;
};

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
        target.nodes_.push_back({
            .length_ = root.length_,
            .kind_ = root.kind_,
            .escaped_ = root.escaped_,
            .nonzero_significand_ = root.nonzero_significand_,
        });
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

[[nodiscard]] std::shared_ptr<json_document> index_json_document(std::string_view& input, std::size_t depth, std::size_t token_struct_size, bool require_object, json_parse_budget& budget) {
    skip_json_whitespace(input);
    if (input.empty() || (require_object && input.front() != '{')) {
        return nullptr;
    }
    const auto options = budget.effective_options();
    if (!budget.consume_bytes(token_struct_size + sizeof(json_document))) {
        return nullptr;
    }
    auto doc = std::make_shared<json_document>();
    doc->options_ = options;
    doc->base_ptr_ = input.data();
    if (!json_index_builder(*doc, &budget).index_node(input, depth)) {
        return nullptr;
    }
    return doc;
}

[[nodiscard]] std::shared_ptr<json_document> index_complete_json_document(std::string_view body, std::size_t token_struct_size, bool require_object, json_parse_budget& budget) {
    auto doc = index_json_document(body, 0, token_struct_size, require_object, budget);
    if (!doc) {
        return nullptr;
    }
    skip_json_whitespace(body);
    if (!body.empty()) {
        return nullptr;
    }
    return doc;
}

}  // namespace

std::shared_ptr<json_document> parse_borrowed_json_document(std::string_view body, std::size_t token_struct_size, model_parse_options options, bool require_object, bool strip_whitespace, std::string_view& out_slice) {
    json_parse_budget budget(options);
    auto doc = index_complete_json_document(body, token_struct_size, require_object, budget);
    if (doc) {
        out_slice = strip_whitespace ? doc->node_slice(doc->nodes_.front()) : body;
    }
    return doc;
}

std::shared_ptr<json_document> parse_owned_json_document(std::string& body, std::size_t token_struct_size, model_parse_options options, bool require_object, bool strip_whitespace, std::string_view& out_slice) {
    json_parse_budget budget(options);
    auto doc = index_complete_json_document(body, token_struct_size, require_object, budget);
    if (!doc) {
        return nullptr;
    }
    const auto slice = strip_whitespace ? doc->node_slice(doc->nodes_.front()) : std::string_view(body);
    if (!budget.consume_owned_text(slice.size())) {
        return nullptr;
    }
    const auto prefix = static_cast<std::size_t>(doc->base_ptr_ - slice.data());
    // Trimming the size alone retains the entire input allocation. Only take
    // the original buffer when its spare capacity fits the remaining budget.
    if (body.capacity() - slice.size() > budget.effective_options().max_representation_bytes_) {
        doc->storage_ = std::string(slice);
        std::string{}.swap(body);
    } else {
        const auto start = static_cast<std::size_t>(slice.data() - body.data());
        body.resize(start + slice.size());
        if (start != 0) {
            body.erase(0, start);
        }
        doc->storage_ = std::move(body);
    }
    doc->base_ptr_ = doc->storage_.data() + prefix;
    doc->owns_storage_ = true;
    out_slice = doc->storage_;
    return doc;
}

std::shared_ptr<json_document> parse_owning_field_json_document(std::string_view& input, std::size_t depth, std::size_t token_struct_size, bool require_object, json_parse_budget& budget, std::string_view& out_slice) {
    auto remaining = input;
    auto doc = index_json_document(remaining, depth, token_struct_size, require_object, budget);
    if (!doc || !budget.consume_owned_text(doc->nodes_.front().length_)) {
        return nullptr;
    }
    doc->storage_.assign(doc->node_slice(doc->nodes_.front()));
    doc->base_ptr_ = doc->storage_.data();
    doc->owns_storage_ = true;
    input = remaining;
    out_slice = doc->storage_;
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
        // A root slice either includes the original leading whitespace or
        // starts at the first token. Both pointers belong to the same input.
        doc->base_ptr_ += source.base_ptr_ - slice.data();
    } else {
        copy_json_subtree_index(source, node_index, *doc);
    }
    out_slice = std::string_view(doc->storage_);
    return doc;
}

std::shared_ptr<json_document> extract_indexed_json_subtree_with_budget(const indexed_json_cursor& cursor, std::size_t token_struct_size, bool require_object, json_parse_budget& budget, std::string_view& out_slice) {
    if (require_object && cursor.kind() != json_node_kind::object) {
        return nullptr;
    }
    const auto options = budget.effective_options();
    if (!budget.consume_bytes(token_struct_size + sizeof(json_document))) {
        return nullptr;
    }
    if (!cursor.doc_) {
        const std::string_view text = cursor.empty_kind_ == json_node_kind::object ? "{}" : "null";
        if (!budget.consume_scanned_token() || !budget.consume_bytes(sizeof(json_index_node)) || !budget.consume_owned_text(text.size())) {
            return nullptr;
        }
        auto doc = std::make_shared<json_document>();
        doc->owns_storage_ = true;
        doc->options_ = options;
        doc->storage_.assign(text);
        doc->base_ptr_ = doc->storage_.data();
        doc->nodes_.push_back({.length_ = static_cast<std::uint32_t>(text.size()), .kind_ = cursor.empty_kind_});
        out_slice = std::string_view(doc->storage_);
        return doc;
    }

    const auto& source = *cursor.doc_;
    const auto tail = std::span(source.nodes_).subspan(cursor.node_index_);
    const auto& root = tail.front();
    if (root.child_count_ == 0) {
        if (!budget.consume_scanned_token() || !budget.consume_bytes(sizeof(json_index_node)) || !budget.consume_owned_text(root.length_)) {
            return nullptr;
        }
        auto doc = std::make_shared<json_document>();
        doc->owns_storage_ = true;
        doc->options_ = options;
        doc->storage_.assign(source.node_slice(root));
        doc->base_ptr_ = doc->storage_.data();
        doc->nodes_.push_back({
            .length_ = root.length_,
            .kind_ = root.kind_,
            .escaped_ = root.escaped_,
            .nonzero_significand_ = root.nonzero_significand_,
        });
        out_slice = std::string_view(doc->storage_);
        return doc;
    }

    const auto end_offset = static_cast<std::size_t>(root.offset_) + root.length_;
    const auto end = std::ranges::lower_bound(tail, end_offset, {}, &json_index_node::offset_);
    const auto subtree_nodes = std::span(tail.begin(), end);
    json_index_range members, sorted, children;
    for (const auto& node : subtree_nodes) {
        if (node.kind_ == json_node_kind::array) {
            children.include(node.child_begin_, node.child_count_);
        } else if (node.kind_ == json_node_kind::object) {
            members.include(node.child_begin_, node.child_count_);
            if (node.child_count_ > json_document::small_object_limit) {
                sorted.include(node.sorted_begin_, node.child_count_);
            }
        }
    }
    if (!budget.consume_scanned_tokens(subtree_nodes.size() + members.count_) || !budget.consume_elements(children.count_)) {
        return nullptr;
    }
    json_index_range keys;
    for (const auto& member : std::span(source.members_).subspan(members.first_, members.count_)) {
        if (member.key_escaped_) {
            keys.include(member.key_offset_, member.key_length_);
        }
    }
    const std::size_t table_bytes = subtree_nodes.size() * sizeof(json_index_node) + members.count_ * sizeof(json_index_member) + sorted.count_ * sizeof(std::uint32_t) + children.count_ * sizeof(std::uint32_t);
    if (!budget.consume_bytes(table_bytes) ||
        (keys.count_ != 0 && !budget.consume_owned_text(keys.count_, 2)) ||
        !budget.consume_owned_text(root.length_)) {
        return nullptr;
    }

    auto doc = std::make_shared<json_document>();
    doc->owns_storage_ = true;
    doc->options_ = options;
    doc->storage_.assign(source.node_slice(root));
    doc->base_ptr_ = doc->storage_.data();
    doc->nodes_.assign(subtree_nodes.begin(), subtree_nodes.end());
    members.copy(source.members_, doc->members_);
    sorted.copy(source.sorted_members_, doc->sorted_members_);
    children.copy(source.array_children_, doc->array_children_);
    doc->decoded_keys_.assign(source.decoded_keys_, keys.first_, keys.count_);
    for (auto& member : doc->members_) {
        member.value_node_ -= cursor.node_index_;
        member.key_offset_ -= member.key_escaped_ ? keys.first_ : root.offset_;
    }
    for (auto& index : doc->sorted_members_) {
        index -= members.first_;
    }
    for (auto& index : doc->array_children_) {
        index -= cursor.node_index_;
    }
    for (auto& node : doc->nodes_) {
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
    out_slice = std::string_view(doc->storage_);
    return doc;
}

bool skip_indexed_json_subtree_with_budget(const indexed_json_cursor& cursor, json_parse_budget& budget) noexcept {
    if (!cursor.doc_) {
        return budget.consume_scanned_token();
    }
    const auto& doc = *cursor.doc_;
    const auto tail = std::span(doc.nodes_).subspan(cursor.node_index_);
    const auto& root = tail.front();
    if (root.child_count_ == 0) {
        return budget.consume_scanned_token();
    }
    const auto end_offset = static_cast<std::size_t>(root.offset_) + root.length_;
    const auto end = std::ranges::lower_bound(tail, end_offset, {}, &json_index_node::offset_);
    const auto subtree_nodes = std::span(tail.begin(), end);
    std::size_t tokens = subtree_nodes.size();
    std::size_t elements = 0;
    for (const auto& node : subtree_nodes) {
        if (node.kind_ == json_node_kind::object) {
            tokens += node.child_count_;
        } else if (node.kind_ == json_node_kind::array) {
            elements += node.child_count_;
        }
    }
    return budget.consume_scanned_tokens(tokens) && budget.consume_elements(elements);
}

namespace {

[[noreturn]] void throw_json_index_limit() {
    throw std::length_error("serialized Model exceeds JSON index limits");
}

[[nodiscard]] std::uint32_t require_u32_index(std::size_t value) {
    std::uint32_t out = 0;
    if (!to_u32_checked(value, out)) {
        throw_json_index_limit();
    }
    return out;
}

template <typename entry_type>
void publish_indexing_stack(std::size_t first, std::span<entry_type> inline_entries, std::size_t& inline_size, std::vector<entry_type>& overflow, std::vector<entry_type>& destination, json_index_node& node) {
    const std::size_t total = inline_size + overflow.size();
    const std::size_t count = total - first;
    if (count == 0) {
        return;
    }
    node.child_begin_ = require_u32_index(destination.size());
    if (count > (std::numeric_limits<std::uint32_t>::max)() - node.child_begin_) {
        throw_json_index_limit();
    }
    node.child_count_ = static_cast<std::uint32_t>(count);
    const std::size_t local = (std::min)(first, inline_size);
    const std::size_t spill = first - local;
    if (local != inline_size) {
        destination.insert(destination.end(), inline_entries.data() + local, inline_entries.data() + inline_size);
        inline_size = local;
    }
    if (spill != overflow.size()) {
        destination.insert(destination.end(), overflow.data() + spill, overflow.data() + overflow.size());
        overflow.resize(spill);
    }
}

}  // namespace

json_indexing_wire_sink::json_indexing_wire_sink() :
    doc_(std::make_shared<json_document>()) {
    doc_->owns_storage_ = true;
}

json_indexing_wire_sink::~json_indexing_wire_sink() = default;

std::size_t json_indexing_wire_sink::prepare_value_slot() {
    if (depth_ > 0 && !pending_member_.active_) {
        const auto& frame = frames_[depth_ - 1];
        if (children_stack_size() > frame.stack_first_) {
            wire_.push_back(',');
        }
    }
    return wire_.size();
}

void json_indexing_wire_sink::push_member(json_index_member member) {
    if (inline_members_size_ < inline_members_.size()) {
        inline_members_[inline_members_size_++] = member;
    } else {
        overflow_members_.push_back(member);
    }
}

void json_indexing_wire_sink::push_child(std::uint32_t child_node) {
    if (inline_children_size_ < inline_children_.size()) {
        inline_children_[inline_children_size_++] = child_node;
    } else {
        overflow_children_.push_back(child_node);
    }
}

std::uint32_t json_indexing_wire_sink::allocate_node(std::size_t offset, json_node_kind kind) {
    if (depth_ > max_json_depth) {
        throw_json_index_limit();
    }
    const std::uint32_t node_index = require_u32_index(doc_->nodes_.size());
    const std::uint32_t offset_u32 = require_u32_index(offset);
    doc_->nodes_.push_back({.offset_ = offset_u32, .kind_ = kind});
    link_child_node(node_index);
    return node_index;
}

void json_indexing_wire_sink::link_child_node(std::uint32_t node_index) {
    if (depth_ == 0) {
        return;
    }
    if (pending_member_.active_) {
        pending_member_.active_ = false;
        push_member({
            .key_offset_ = pending_member_.key_offset_,
            .key_length_ = pending_member_.key_length_,
            .value_node_ = node_index,
            .key_escaped_ = pending_member_.key_escaped_,
        });
    } else {
        push_child(node_index);
    }
}

void json_indexing_wire_sink::record_leaf_node(std::size_t offset, std::size_t length, json_node_kind kind, bool escaped, bool nonzero_significand) {
    const std::uint32_t node_index = allocate_node(offset, kind);
    auto& node = doc_->nodes_[node_index];
    node.length_ = require_u32_index(length);
    node.escaped_ = escaped;
    node.nonzero_significand_ = nonzero_significand;
}

void json_indexing_wire_sink::begin_object() {
    const std::size_t offset = prepare_value_slot();
    const std::uint32_t node_index = allocate_node(offset, json_node_kind::object);
    frames_[depth_++] = {
        .node_index_ = node_index,
        .offset_ = static_cast<std::uint32_t>(offset),
        .stack_first_ = members_stack_size(),
    };
    wire_.push_back('{');
}

void json_indexing_wire_sink::end_object() {
    wire_.push_back('}');
    const auto frame = frames_[--depth_];
    auto& node = doc_->nodes_[frame.node_index_];
    node.length_ = require_u32_index(wire_.size() - frame.offset_);
    publish_indexing_stack<json_index_member>(frame.stack_first_, inline_members_, inline_members_size_, overflow_members_, doc_->members_, node);
    if (node.child_count_ <= json_document::small_object_limit) {
        return;
    }
    node.sorted_begin_ = require_u32_index(doc_->sorted_members_.size());
    if (node.child_count_ > (std::numeric_limits<std::uint32_t>::max)() - node.sorted_begin_) {
        throw_json_index_limit();
    }
    doc_->sorted_members_.reserve(doc_->sorted_members_.size() + node.child_count_);
    for (std::uint32_t i = 0; i < node.child_count_; ++i) {
        doc_->sorted_members_.push_back(node.child_begin_ + i);
    }
    const char* const wire_base = wire_.data();
    const char* const decoded_base = doc_->decoded_keys_.data();
    const auto member_key_view = [this, wire_base, decoded_base](std::uint32_t member_idx) noexcept -> std::string_view {
        const auto& m = doc_->members_[member_idx];
        return m.key_escaped_ ? std::string_view(decoded_base + m.key_offset_, m.key_length_) : std::string_view(wire_base + m.key_offset_, m.key_length_);
    };
    std::ranges::sort(std::span(doc_->sorted_members_).last(node.child_count_), [&](std::uint32_t left, std::uint32_t right) noexcept {
        const auto order = member_key_view(left) <=> member_key_view(right);
        return order < 0 || (order == 0 && left < right);
    });
}

void json_indexing_wire_sink::begin_array() {
    const std::size_t offset = prepare_value_slot();
    const std::uint32_t node_index = allocate_node(offset, json_node_kind::array);
    frames_[depth_++] = {
        .node_index_ = node_index,
        .offset_ = static_cast<std::uint32_t>(offset),
        .stack_first_ = children_stack_size(),
    };
    wire_.push_back('[');
}

void json_indexing_wire_sink::end_array() {
    wire_.push_back(']');
    const auto frame = frames_[--depth_];
    auto& node = doc_->nodes_[frame.node_index_];
    node.length_ = require_u32_index(wire_.size() - frame.offset_);
    publish_indexing_stack<std::uint32_t>(frame.stack_first_, inline_children_, inline_children_size_, overflow_children_, doc_->array_children_, node);
}

void json_indexing_wire_sink::append_compiled_member_key(std::string_view encoded_member_key, std::string_view unescaped_name) {
    const bool leading_comma = !encoded_member_key.empty() && encoded_member_key.front() == ',';
    const std::size_t quote_delta = leading_comma ? 2U : 1U;
    const std::size_t punctuation_width = leading_comma ? 4U : 3U;
    const std::size_t key_raw_offset = wire_.size() + quote_delta;
    const std::size_t encoded_key_len = encoded_member_key.size() - punctuation_width;
    wire_.append(encoded_member_key);
    const bool escaped = encoded_key_len != unescaped_name.size();
    if (escaped) {
        const std::uint32_t decoded_offset = require_u32_index(doc_->decoded_keys_.size());
        const std::uint32_t decoded_len = require_u32_index(unescaped_name.size());
        doc_->decoded_keys_.append(unescaped_name);
        pending_member_ = {.key_offset_ = decoded_offset, .key_length_ = decoded_len, .key_escaped_ = true, .active_ = true};
    } else {
        pending_member_ = {
            .key_offset_ = require_u32_index(key_raw_offset),
            .key_length_ = require_u32_index(unescaped_name.size()),
            .key_escaped_ = false,
            .active_ = true,
        };
    }
}

void json_indexing_wire_sink::append_dynamic_member_key(bool comma, std::string_view name) {
    if (comma) {
        wire_.push_back(',');
    }
    wire_.push_back('"');
    const std::size_t key_raw_offset = wire_.size();
    std::size_t chunk_begin = 0;
    bool saw_escape = false;
    bool saw_malformed = false;
    const auto append_unchanged = [&](std::size_t i) {
        if (i > chunk_begin) {
            wire_.append(name.data() + chunk_begin, i - chunk_begin);
        }
    };
    (void)visit_json_string_escapes(name, [&](std::size_t i, unsigned char byte) {
        saw_escape = true;
        append_unchanged(i);
        append_json_escape(wire_, byte);
        chunk_begin = i + 1;
    }, [&](std::size_t i, std::size_t width) {
        saw_malformed = true;
        append_unchanged(i);
        wire_.append(std::string_view("\xEF\xBF\xBD"));
        chunk_begin = i + width;
        return true;
    });
    append_unchanged(name.size());
    const std::size_t wire_key_len = wire_.size() - key_raw_offset;
    wire_.append(std::string_view("\":"));
    if (!saw_escape) {
        pending_member_ = {
            .key_offset_ = require_u32_index(key_raw_offset),
            .key_length_ = require_u32_index(wire_key_len),
            .key_escaped_ = false,
            .active_ = true,
        };
        return;
    }
    const std::uint32_t decoded_offset = require_u32_index(doc_->decoded_keys_.size());
    if (!saw_malformed) {
        doc_->decoded_keys_.append(name);
    } else {
        std::size_t dec_begin = 0;
        (void)visit_json_string_escapes(name, [](std::size_t, unsigned char) noexcept {}, [&](std::size_t i, std::size_t width) {
            if (i > dec_begin) {
                doc_->decoded_keys_.append(name.data() + dec_begin, i - dec_begin);
            }
            doc_->decoded_keys_.append(std::string_view("\xEF\xBF\xBD"));
            dec_begin = i + width;
            return true;
        });
        if (name.size() > dec_begin) {
            doc_->decoded_keys_.append(name.data() + dec_begin, name.size() - dec_begin);
        }
    }
    const std::uint32_t decoded_len = require_u32_index(doc_->decoded_keys_.size() - decoded_offset);
    pending_member_ = {
        .key_offset_ = decoded_offset,
        .key_length_ = decoded_len,
        .key_escaped_ = true,
        .active_ = true,
    };
}

void json_indexing_wire_sink::append_null() {
    const std::size_t offset = prepare_value_slot();
    wire_.append(std::string_view("null"));
    record_leaf_node(offset, 4, json_node_kind::null, false, false);
}

void json_indexing_wire_sink::append_boolean(bool value) {
    const std::size_t offset = prepare_value_slot();
    const std::string_view literal = value ? std::string_view("true") : std::string_view("false");
    wire_.append(literal);
    record_leaf_node(offset, literal.size(), json_node_kind::boolean, false, false);
}

void json_indexing_wire_sink::append_string_value(std::string_view value) {
    const std::size_t offset = prepare_value_slot();
    wire_.push_back('"');
    std::size_t chunk_begin = 0;
    bool saw_escape = false;
    const auto append_unchanged = [&](std::size_t i) {
        if (i > chunk_begin) {
            wire_.append(value.data() + chunk_begin, i - chunk_begin);
        }
    };
    (void)visit_json_string_escapes(value, [&](std::size_t i, unsigned char byte) {
        saw_escape = true;
        append_unchanged(i);
        append_json_escape(wire_, byte);
        chunk_begin = i + 1;
    }, [&](std::size_t i, std::size_t width) {
        append_unchanged(i);
        wire_.append(std::string_view("\xEF\xBF\xBD"));
        chunk_begin = i + width;
        return true;
    });
    append_unchanged(value.size());
    wire_.push_back('"');
    record_leaf_node(offset, wire_.size() - offset, json_node_kind::string, saw_escape, false);
}

void json_indexing_wire_sink::append_literal_quoted_token(const char* data, std::size_t size) {
    const std::size_t offset = prepare_value_slot();
    wire_.append(data, size);
    record_leaf_node(offset, size, json_node_kind::string, false, false);
}

void json_indexing_wire_sink::append_literal_number_token(std::string_view formatted, bool nonzero_significand) {
    const std::size_t offset = prepare_value_slot();
    wire_.append(formatted);
    record_leaf_node(offset, formatted.size(), json_node_kind::number, false, nonzero_significand);
}

void json_indexing_wire_sink::append_binary(byte_view value, bytes_encoding encoding) {
    const std::size_t offset = prepare_value_slot();
    wire_.append_binary(value, encoding);
    record_leaf_node(offset, wire_.size() - offset, json_node_kind::string, false, false);
}

void json_indexing_wire_sink::append_indexed_token(std::string_view raw_view, const json_document* source_doc, std::uint32_t source_node_index, json_node_kind empty_kind) {
    const std::size_t wire_start = prepare_value_slot();
    wire_.append(raw_view);
    if (source_doc == nullptr) {
        record_leaf_node(wire_start, raw_view.size(), empty_kind, false, false);
        return;
    }
    const auto tail = std::span(source_doc->nodes_).subspan(source_node_index);
    const auto& root = tail.front();
    const char* const token_ptr = source_doc->base_ptr_ + root.offset_;
    const std::size_t leading_ws = static_cast<std::size_t>(token_ptr - raw_view.data());
    const std::size_t new_root_offset = wire_start + leading_ws;
    if (root.child_count_ == 0) {
        record_leaf_node(new_root_offset, root.length_, root.kind_, root.escaped_, root.nonzero_significand_);
        return;
    }

    const auto end_offset = static_cast<std::size_t>(root.offset_) + root.length_;
    const auto end = std::ranges::lower_bound(tail, end_offset, {}, &json_index_node::offset_);
    const auto subtree_nodes = std::span(tail.begin(), end);

    std::array<std::size_t, max_json_depth + 2> open_ends{};
    std::size_t open_depth = 0;
    json_index_range members, sorted, children;
    for (const auto& node : subtree_nodes) {
        while (open_depth > 0 && node.offset_ >= open_ends[open_depth - 1]) {
            --open_depth;
        }
        if (depth_ + open_depth > max_json_depth) {
            throw_json_index_limit();
        }
        if (node.child_count_ != 0) {
            open_ends[open_depth++] = static_cast<std::size_t>(node.offset_) + node.length_;
        }
        if (node.kind_ == json_node_kind::array) {
            children.include(node.child_begin_, node.child_count_);
        } else if (node.kind_ == json_node_kind::object) {
            members.include(node.child_begin_, node.child_count_);
            if (node.child_count_ > json_document::small_object_limit) {
                sorted.include(node.sorted_begin_, node.child_count_);
            }
        }
    }

    const std::uint32_t new_node_base = require_u32_index(doc_->nodes_.size());
    if (subtree_nodes.size() > (std::numeric_limits<std::uint32_t>::max)() - new_node_base) {
        throw_json_index_limit();
    }
    const std::uint32_t new_root_offset_u32 = require_u32_index(new_root_offset);
    if (root.length_ > (std::numeric_limits<std::uint32_t>::max)() - new_root_offset_u32) {
        throw_json_index_limit();
    }
    const std::uint32_t new_members_base = require_u32_index(doc_->members_.size());
    if (members.count_ > (std::numeric_limits<std::uint32_t>::max)() - new_members_base) {
        throw_json_index_limit();
    }
    const std::uint32_t new_sorted_base = require_u32_index(doc_->sorted_members_.size());
    if (sorted.count_ > (std::numeric_limits<std::uint32_t>::max)() - new_sorted_base) {
        throw_json_index_limit();
    }
    const std::uint32_t new_children_base = require_u32_index(doc_->array_children_.size());
    if (children.count_ > (std::numeric_limits<std::uint32_t>::max)() - new_children_base) {
        throw_json_index_limit();
    }

    json_index_range keys;
    for (const auto& member : std::span(source_doc->members_).subspan(members.first_, members.count_)) {
        if (member.key_escaped_) {
            keys.include(member.key_offset_, member.key_length_);
        }
    }
    const std::uint32_t new_keys_base = require_u32_index(doc_->decoded_keys_.size());
    if (keys.count_ > (std::numeric_limits<std::uint32_t>::max)() - new_keys_base) {
        throw_json_index_limit();
    }

    link_child_node(new_node_base);

    doc_->nodes_.insert(doc_->nodes_.end(), subtree_nodes.begin(), subtree_nodes.end());
    for (auto& node : std::span(doc_->nodes_).subspan(new_node_base, subtree_nodes.size())) {
        node.offset_ = node.offset_ - root.offset_ + new_root_offset_u32;
        if (node.child_count_ == 0) {
            node.child_begin_ = 0;
        } else if (node.kind_ == json_node_kind::array) {
            node.child_begin_ = node.child_begin_ - children.first_ + new_children_base;
        } else if (node.kind_ == json_node_kind::object) {
            node.child_begin_ = node.child_begin_ - members.first_ + new_members_base;
            if (node.child_count_ > json_document::small_object_limit) {
                node.sorted_begin_ = node.sorted_begin_ - sorted.first_ + new_sorted_base;
            }
        }
    }

    const auto src_members = std::span(source_doc->members_).subspan(members.first_, members.count_);
    doc_->members_.insert(doc_->members_.end(), src_members.begin(), src_members.end());
    for (auto& member : std::span(doc_->members_).subspan(new_members_base, members.count_)) {
        member.value_node_ = member.value_node_ - source_node_index + new_node_base;
        if (member.key_escaped_) {
            member.key_offset_ = member.key_offset_ - keys.first_ + new_keys_base;
        } else {
            member.key_offset_ = member.key_offset_ - root.offset_ + new_root_offset_u32;
        }
    }

    if (keys.count_ != 0) {
        doc_->decoded_keys_.append(source_doc->decoded_keys_, keys.first_, keys.count_);
    }

    const auto src_sorted = std::span(source_doc->sorted_members_).subspan(sorted.first_, sorted.count_);
    doc_->sorted_members_.insert(doc_->sorted_members_.end(), src_sorted.begin(), src_sorted.end());
    for (auto& idx : std::span(doc_->sorted_members_).subspan(new_sorted_base, sorted.count_)) {
        idx = idx - members.first_ + new_members_base;
    }

    const auto src_children = std::span(source_doc->array_children_).subspan(children.first_, children.count_);
    doc_->array_children_.insert(doc_->array_children_.end(), src_children.begin(), src_children.end());
    for (auto& idx : std::span(doc_->array_children_).subspan(new_children_base, children.count_)) {
        idx = idx - source_node_index + new_node_base;
    }
}

std::shared_ptr<json_document> json_indexing_wire_sink::finish(std::string_view& out_slice) && {
    doc_->storage_ = std::move(wire_).finish();
    doc_->base_ptr_ = doc_->storage_.data();
    out_slice = std::string_view(doc_->storage_);
    return std::move(doc_);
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

tl::expected<json_value, model_parse_error> json_model_codec<json_value>::parse(std::string_view text) {
    return parse_json<json_value>(text);
}

tl::expected<json_object, model_parse_error> json_model_codec<json_object>::parse(std::string_view text) {
    return parse_json<json_object>(text);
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
