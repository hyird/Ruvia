#include <algorithm>
#include <array>
#include <cmath>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <tl/expected.hpp>

#include "json/json_document_internal.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/decimal_text.h"
#include "ruvia/function_ref.h"
#include "ruvia/json_codec.h"
#include "ruvia/json_value.h"
#include "ruvia/validation_issue.h"

namespace ruvia {
namespace detail {

json_parse_budget::json_parse_budget(model_parse_options options, std::vector<validation_issue>* issues) :
    json_parse_budget(remaining_budget_tag{}, (validate_model_parse_options(options), options), issues) {}

json_parse_budget::json_parse_budget(remaining_budget_tag, model_parse_options options, std::vector<validation_issue>* issues) noexcept :
    elements_(options.max_array_elements_),
    bytes_(options.max_representation_bytes_),
    scanned_tokens_(options.max_scanned_tokens_),
    reject_unknown_fields_(options.reject_unknown_fields_),
    reject_duplicate_keys_(options.reject_duplicate_keys_),
    coerce_scalars_(options.coerce_scalars_),
    issues_(issues) {}

void json_parse_budget::restore_issues(std::size_t count, bool prev_has_recorded_issues) noexcept {
    if (issues_ != nullptr && count < issues_->size()) {
        issues_->erase(issues_->begin() + static_cast<std::ptrdiff_t>(count), issues_->end());
    }
    has_recorded_issues_ = prev_has_recorded_issues;
}

void json_parse_budget::add_issue(const model_path& target, std::string_view code, std::string_view message) {
    has_recorded_issues_ = true;
    if (issues_ != nullptr) {
        issues_->push_back(target.make_issue(code, message));
    }
}

void json_parse_budget::record_unknown_field(std::size_t depth, std::string_view key) {
    if (!reject_unknown_fields_) {
        return;
    }
    if (depth == 0 && ignore_top_level_unknown_ != nullptr && ignore_top_level_unknown_(key)) {
        return;
    }
    add_issue(model_path(path(), key), "unknown_field", "is not declared");
}

bool json_parse_budget::consume_bytes(std::size_t bytes_value) noexcept {
    if (bytes_value > bytes_) {
        exhausted_ = true;
        return false;
    }
    bytes_ -= bytes_value;
    return true;
}

bool json_parse_budget::consume_owned_text(std::size_t bytes, json_text_charge charge, bool first_chunk) noexcept {
    const auto string_bytes = first_chunk ? sizeof(std::string) : std::size_t{0};
    const bool twice = charge == json_text_charge::twice;
    const auto available = (std::numeric_limits<std::size_t>::max)() - string_bytes;
    if (bytes > (twice ? available / 2U : available)) {
        exhausted_ = true;
        return false;
    }
    return consume_bytes(string_bytes + (twice ? 2U * bytes : bytes));
}

std::optional<json_string_token> json_parse_budget::parse_string(std::string_view& input, std::string& decoded, json_text_charge charge) {
    // Model scratch is private to the reader and never aliases the wire.
    const auto prepare = [this, &decoded, charge](std::size_t bytes, bool first) noexcept -> std::string* {
        if (!consume_owned_text(bytes, charge, first)) {
            return nullptr;
        }
        if (first) {
            decoded.clear();
        }
        return &decoded;
    };
    return parse_json_string_impl(input, nullptr, prepare);
}

std::optional<json_string_token> json_parse_budget::parse_member_prefix(std::string_view& input, std::string& decoded) {
    if (!consume_scanned_token()) {
        return std::nullopt;
    }
    const auto token = parse_string(input, decoded);
    if (!token || !consume_json_char(input, ':')) {
        return std::nullopt;
    }
    return token;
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

model_parse_options json_parse_budget::effective_options() const noexcept {
    return {
        .max_array_elements_ = elements_,
        .max_representation_bytes_ = bytes_,
        .max_scanned_tokens_ = scanned_tokens_,
        .reject_unknown_fields_ = reject_unknown_fields_,
        .reject_duplicate_keys_ = reject_duplicate_keys_,
    };
}

bool json_parse_budget::skip_value(std::string_view& input, std::size_t depth) noexcept {
    return skip_json_value_with_budget(input, depth, *this);
}

json_index_node* json_node_buffer::append(json_parse_budget* budget, std::size_t remaining_bytes) {
    if (table_.size() == table_.capacity()) {
        if (table_.empty() && prefix_size_ < prefix_.size()) {
            return &prefix_[prefix_size_++];
        }
        // Even single-digit values need a separator or enclosing delimiter:
        // n more nodes need at least 2n-1 bytes. Only cap geometric growth.
        const auto max_growth = remaining_bytes / 2 + remaining_bytes % 2;
        if (table_.empty()) {
            if (!publish(budget, (std::min)(prefix_.size(), max_growth))) {
                return nullptr;
            }
        } else if (budget && !reserve_json_entries(table_, 1, *budget, max_growth)) {
            return nullptr;
        }
    }
    return &table_.emplace_back();
}

bool json_node_buffer::publish(json_parse_budget* budget, std::size_t additional) {
    if (!table_.empty()) {
        return true;
    }
    const auto capacity = prefix_size_ + additional;
    if (budget && !budget->consume_bytes(capacity * sizeof(json_index_node))) {
        return false;
    }
    if (additional != 0) {
        table_.reserve(capacity);
    }
    table_.assign(prefix_.data(), prefix_.data() + prefix_size_);
    return true;
}

template <typename entry_type>
bool json_index_stack<entry_type>::push_overflow(entry_type entry, json_parse_budget* budget) {
    if (overflow_.size() == overflow_.capacity()) {
        if (budget && !reserve_json_entries(overflow_, inline_size_ + 1, *budget)) {
            return false;
        }
        // Spill the whole stack once. A complete block can then become the
        // document's first allocation, without copying it again at publish.
        if (inline_size_ != 0) {
            if (!budget) {
                overflow_.reserve(inline_size_ + 1);
            }
            overflow_.assign(inline_.begin(), inline_.end());
            inline_size_ = 0;
        }
    }
    overflow_.push_back(entry);
    return true;
}

template <typename entry_type>
bool json_index_stack<entry_type>::publish(std::uint32_t count, std::vector<entry_type>& entries, json_parse_budget* budget) {
    // Never transfer unfinished ancestors, or charge transferred storage twice.
    if (entries.empty() && overflow_.size() == count) {
        entries.swap(overflow_);
        return true;
    }
    if (budget && !reserve_json_entries(entries, count, *budget)) {
        return false;
    }
    if (overflow_.empty()) {
        entries.insert(entries.end(), inline_.data() + (inline_size_ - count), inline_.data() + inline_size_);
        inline_size_ -= count;
    } else {
        const auto first = overflow_.size() - count;
        entries.insert(entries.end(), overflow_.data() + first, overflow_.data() + overflow_.size());
        overflow_.resize(first);
    }
    return true;
}

namespace {

[[nodiscard]] bool to_u32_checked(std::size_t value, std::uint32_t& out) noexcept {
    if (value > (std::numeric_limits<std::uint32_t>::max)()) {
        return false;
    }
    out = static_cast<std::uint32_t>(value);
    return true;
}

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

[[nodiscard]] bool link_array_child(json_index_node& node, std::uint32_t offset, json_index_stack<std::uint32_t>& children, json_parse_budget* budget) {
    // The second child fixes the stride. Only a subsequent mismatch needs
    // an offset table; zero marks that table as unfinished until publication.
    const auto count = node.add_element();
    const auto stride = node.child_link();
    if (stride != 0) {
        if (offset == static_cast<std::uint64_t>(count) * stride) {
            return true;
        }
        if (count == 1) {
            node.set_direct(offset);
            return true;
        }
        for (std::uint32_t i = 0; i < count; ++i) {
            if (!children.push(i * stride, budget)) {
                return false;
            }
        }
        node.set_direct(0);
    }
    return children.push(offset, budget);
}

[[nodiscard]] bool publish_array(json_document& doc, json_index_node& node, json_index_stack<std::uint32_t>& children, json_parse_budget* budget) {
    if (node.child_link() != 0) {
        return true;
    }
    node.set_offsets(static_cast<std::uint32_t>(doc.child_offsets_.size()));
    return children.publish(node.child_count(), doc.child_offsets_, budget);
}

// Keep the sort and pointer lookup in unsigned byte order, without calling
// the full string comparison when the first byte already decides the order.
[[nodiscard]] std::strong_ordering compare_json_keys(std::string_view left, std::string_view right) noexcept {
    if (!left.empty() && !right.empty() && left.front() != right.front()) {
        return static_cast<unsigned char>(left.front()) <=> static_cast<unsigned char>(right.front());
    }
    return left <=> right;
}

// Bound a tag scan to 64 candidates even when every key collides. Larger
// unordered objects keep logarithmic lookup through a sorted permutation.
constexpr std::uint32_t max_tagged_members = 64;

[[nodiscard]] constexpr std::uint32_t object_index_words(std::uint32_t count) noexcept {
    constexpr auto width = static_cast<std::uint32_t>(sizeof(std::uint32_t));
    return 1U + (count <= max_tagged_members ? (count + width - 1U) / width : count);
}

[[nodiscard]] std::byte json_key_tag(std::string_view key) noexcept {
    // Sample both ends of long names without scanning the whole key again.
    constexpr std::size_t sample = 16;
    const std::hash<std::string_view> hash;
    if (key.size() <= 2 * sample) {
        return static_cast<std::byte>(hash(key));
    }
    return static_cast<std::byte>(hash(key.substr(0, sample)) ^ hash(key.substr(key.size() - sample)) ^ key.size());
}

// The same index serves both initial parsing and a later strict extraction.
// Small objects and tagged objects have bounded unsorted member blocks;
// otherwise equal names are adjacent in wire or permutation order.
[[nodiscard]] bool has_duplicate_json_members(const json_document& doc, const json_index_node& node, const char* wire) noexcept {
    const auto count = node.child_count();
    if (count < 2) {
        return false;
    }
    const auto fields = doc.object_members(node);
    const auto key = [&](std::uint32_t i) noexcept {
        return fields[i].key(wire, doc.decoded_keys_.data());
    };
    const auto index = node.uses_offsets() ? std::span(doc.child_offsets_).subspan(node.child_link() + 1U) : std::span<const std::uint32_t>{};
    if (count <= json_document::small_object_limit || (count <= max_tagged_members && node.uses_offsets())) {
        const auto tags = std::as_bytes(index);
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto left = key(i);
            for (std::uint32_t j = i + 1; j < count; ++j) {
                if ((tags.empty() || tags[i] == tags[j]) && left == key(j)) {
                    return true;
                }
            }
        }
        return false;
    }
    const auto ordered_key = [&](std::uint32_t i) noexcept {
        return key(node.uses_offsets() ? index[i] : i);
    };
    for (std::uint32_t i = 1; i < count; ++i) {
        if (ordered_key(i - 1) == ordered_key(i)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool publish_object(json_document& doc, json_index_node& node, json_index_stack<json_index_member>& members, const char* wire, json_parse_budget* budget) {
    const auto count = node.child_count();
    if (count == 0) {
        return true;
    }
    node.set_direct(static_cast<std::uint32_t>(doc.members_.size()));
    if (!members.publish(count, doc.members_, budget)) {
        return false;
    }
    const auto fields = std::span(doc.members_).last(count);
    const auto key = [wire, decoded = doc.decoded_keys_.data()](const json_index_member& member) noexcept {
        return member.key(wire, decoded);
    };
    const auto less = [](std::string_view left, std::string_view right) noexcept {
        return compare_json_keys(left, right) < 0;
    };
    if (count <= json_document::small_object_limit || std::ranges::is_sorted(fields, less, key)) {
        return !budget || !budget->reject_duplicate_keys() || !has_duplicate_json_members(doc, node, wire);
    }
    auto& offsets = doc.child_offsets_;
    const auto words = object_index_words(count);
    if (budget && !reserve_json_entries(offsets, words, *budget)) {
        return false;
    }
    const auto first = static_cast<std::uint32_t>(offsets.size());
    offsets.resize(offsets.size() + words);
    offsets[first] = node.child_link();
    node.set_offsets(first);
    const auto index = std::span(offsets).subspan(first + 1U);
    if (count <= max_tagged_members) {
        const auto tags = std::as_writable_bytes(index);
        for (std::uint32_t i = 0; i < count; ++i) {
            tags[i] = json_key_tag(key(fields[i]));
        }
    } else {
        // Only the lookup permutation is sorted. Traversal stays in wire order.
        std::iota(index.begin(), index.end(), 0U);
        std::ranges::sort(index, less, [&](std::uint32_t position) noexcept {
            return key(fields[position]);
        });
    }
    return !budget || !budget->reject_duplicate_keys() || !has_duplicate_json_members(doc, node, wire);
}

// With whitespace already consumed, scalar tokens have no children to
// stage and their destination cannot move while the token is scanned.
[[nodiscard]] bool index_scalar(std::string_view& input, json_index_node& node) {
    switch (input.front()) {
        case '"': {
            const auto token = parse_json_string_impl(input, nullptr);
            return token && node.index_string(*token);
        }
        case 't':
        case 'f':
        case 'n': {
            using namespace std::string_view_literals;
            const auto first = input.front();
            const auto word = first == 't' ? "true"sv : (first == 'f' ? "false"sv : "null"sv);
            if (!input.starts_with(word)) {
                return false;
            }
            if (first != 'n') {
                node.set_boolean();
            }
            node.length_ = static_cast<std::uint32_t>(word.size());
            break;
        }
        default: {
            const auto number = scan_json_number_token(input);
            if (number.length_ == 0 || !to_u32_checked(number.length_, node.length_)) {
                return false;
            }
            node.set_number(number.nonzero_significand_);
            break;
        }
    }
    input.remove_prefix(node.length_);
    return true;
}

class json_index_builder final {
public:
    json_index_builder(json_document& doc, json_parse_budget& budget) :
        doc_(doc),
        budget_(budget),
        nodes_(doc) {}
    json_index_builder(const json_index_builder&) = delete;
    json_index_builder& operator=(const json_index_builder&) = delete;

    [[nodiscard]] bool build(std::string_view& input, std::size_t depth) {
        return nodes_.append(&budget_, input.size()) && index_container(input, depth, 0) && nodes_.publish(&budget_);
    }

private:
    [[nodiscard]] bool index_container(std::string_view& input, std::size_t depth, std::uint32_t index) {
        const auto before = input.size();
        const bool object = input.front() == '{';
        // Keep the open container local: recursion can relocate the node table.
        json_index_node node(object ? json_node_kind::object : json_node_kind::array);
        if (!(object ? index_object(input, depth, node) : index_array(input, depth, index, node)) || !to_u32_checked(before - input.size(), node.length_)) {
            return false;
        }
        node.offset_ = nodes_[index].offset_;
        nodes_[index] = node;
        return true;
    }

    // The caller has skipped whitespace. Preorder puts the child at the
    // current end even when its descendants relocate the table.
    [[nodiscard]] bool index_node(std::string_view& input, std::size_t depth, std::size_t index) {
        if (depth > max_json_depth || input.empty() || index >= json_document::max_nodes || !budget_.consume_scanned_token()) {
            return false;
        }
        auto* const node = nodes_.append(&budget_, input.size());
        if (!node || !to_u32_checked(static_cast<std::size_t>(input.data() - doc_.base_ptr_), node->offset_)) {
            return false;
        }
        if (input.front() == '{' || input.front() == '[') {
            return index_container(input, depth, static_cast<std::uint32_t>(index));
        }
        return index_scalar(input, *node);
    }

    [[nodiscard]] bool index_array(std::string_view& input, std::size_t depth, std::uint32_t index, json_index_node& node) {
        const bool complete = consume_json_array_elements(input, depth, [&](std::string_view& element) {
            if (!budget_.consume_element()) {
                return false;
            }
            const auto child = nodes_.size();
            return index_node(element, depth + 1, child) && link_array_child(node, static_cast<std::uint32_t>(child) - index - 1, children_, &budget_);
        });
        return complete && publish_array(doc_, node, children_, &budget_);
    }

    [[nodiscard]] std::optional<json_string_token> parse_key(std::string_view& input) {
        if (!budget_.consume_scanned_token()) {
            return std::nullopt;
        }
        // The document is unpublished until parsing succeeds. Append directly;
        // no temporary key or rollback of a rejected prefix is needed.
        const auto prepare = [this](std::size_t bytes, bool first) noexcept -> std::string* {
            return budget_.consume_owned_text(bytes, json_text_charge::twice, first) ? &doc_.decoded_keys_ : nullptr;
        };
        return parse_json_string_impl(input, nullptr, prepare);
    }

    [[nodiscard]] bool index_object(std::string_view& input, std::size_t depth, json_index_node& node) {
        std::size_t key_start = 0;
        const bool complete = consume_json_members(input, depth, [&](const json_string_token& key, std::string_view& value) {
            json_index_member member;
            member.key_escaped_ = key.encoding() == json_string_encoding::escaped;
            if (member.key_escaped_) {
                // Record offsets before nested keys can relocate the string.
                if (!to_u32_checked(key_start, member.key_offset_) || !to_u32_checked(doc_.decoded_keys_.size() - key_start, member.key_length_)) {
                    return false;
                }
            } else if (!to_u32_checked(static_cast<std::size_t>(key.raw().data() - doc_.base_ptr_), member.key_offset_) || !to_u32_checked(key.raw().size(), member.key_length_)) {
                return false;
            }
            skip_json_whitespace(value);
            const auto child = nodes_.size();
            if (!index_node(value, depth + 1, child)) {
                return false;
            }
            member.value_node_ = static_cast<std::uint32_t>(child);
            node.add_member();
            return members_.push(member, &budget_);
        }, [this, &key_start](std::string_view& key_input) {
            key_start = doc_.decoded_keys_.size();
            return parse_key(key_input);
        });
        return complete && publish_object(doc_, node, members_, doc_.base_ptr_, &budget_);
    }

    json_document& doc_;
    json_parse_budget& budget_;
    json_node_buffer nodes_;
    json_index_stack<json_index_member> members_;
    json_index_stack<std::uint32_t> children_;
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
    void append(const std::vector<entry_type>& source, std::vector<entry_type>& target) const {
        if (count_ != 0) {
            const auto entries = std::span(source).subspan(first_, count_);
            target.insert(target.end(), entries.begin(), entries.end());
        }
    }
};

[[nodiscard]] std::span<const json_index_node> subtree_nodes(const json_document& doc, std::uint32_t index) noexcept {
    const auto tail = std::span(doc.nodes_).subspan(index);
    if (index == 0) {
        return tail;
    }
    if (tail.front().child_count() == 0) {
        return tail.first(1);
    }
    const auto end_offset = static_cast<std::size_t>(tail.front().offset_) + tail.front().length_;
    return {tail.begin(), std::ranges::lower_bound(tail, end_offset, {}, &json_index_node::offset_)};
}

// Every non-root node represents exactly one member value or array element.
// The allocation of a lookup table must not affect either logical quota.
[[nodiscard]] bool charge_subtree(json_parse_budget& budget, std::size_t nodes, std::size_t members) noexcept {
    return budget.consume_scanned_tokens(nodes + members) && budget.consume_elements(nodes - 1 - members);
}

struct json_subtree_index final {
    const json_document& source_;
    std::uint32_t root_;
    std::span<const json_index_node> nodes_;
    json_index_range members_;
    json_index_range offsets_;
    json_index_range keys_;

    json_subtree_index(const json_document& source, std::uint32_t root) noexcept :
        source_(source),
        root_(root),
        nodes_(subtree_nodes(source, root)) {
        if (root == 0) {
            members_.count_ = source.members_.size();
            offsets_.count_ = source.child_offsets_.size();
            keys_.count_ = source.decoded_keys_.size();
            return;
        }
        for (const auto& node : nodes_) {
            const bool object = node.kind() == json_node_kind::object;
            if (object) {
                members_.include(source.member_begin(node), node.child_count());
            }
            if (node.uses_offsets()) {
                offsets_.include(node.child_link(), object ? object_index_words(node.child_count()) : node.child_count());
            }
        }
        for (const auto& member : std::span(source.members_).subspan(members_.first_, members_.count_)) {
            if (member.key_escaped_) {
                keys_.include(member.key_offset_, member.key_length_);
            }
        }
    }

    [[nodiscard]] bool charge(json_parse_budget& budget) const noexcept {
        return charge_subtree(budget, nodes_.size(), members_.count_) &&
            budget.consume_bytes(nodes_.size_bytes()) &&
            budget.consume_bytes(members_.count_ * sizeof(json_index_member)) &&
            budget.consume_bytes(offsets_.count_ * sizeof(std::uint32_t)) &&
            (keys_.count_ == 0 || budget.consume_owned_text(keys_.count_, json_text_charge::twice)) &&
            budget.consume_owned_text(nodes_.front().length_);
    }

    void check_depth(std::size_t depth) const {
        if (depth + nodes_.size() <= max_json_depth + 1) {
            return;
        }
        std::array<std::size_t, max_json_depth + 1> open_ends;
        std::size_t open = 0;
        for (const auto& node : nodes_) {
            while (open != 0 && node.offset_ >= open_ends[open - 1]) {
                --open;
            }
            if (depth + open > max_json_depth) {
                throw_json_index_limit();
            }
            if (node.child_count() != 0) {
                open_ends[open++] = static_cast<std::size_t>(node.offset_) + node.length_;
            }
        }
    }

    // The destination is either a fresh document or a checked Model prefix.
    void append_to(json_document& target, std::uint32_t wire_offset) const {
        const auto node_base = static_cast<std::uint32_t>(target.nodes_.size());
        const auto member_base = static_cast<std::uint32_t>(target.members_.size());
        const auto offset_base = static_cast<std::uint32_t>(target.child_offsets_.size());
        const auto key_base = static_cast<std::uint32_t>(target.decoded_keys_.size());
        target.nodes_.insert(target.nodes_.end(), nodes_.begin(), nodes_.end());
        members_.append(source_.members_, target.members_);
        offsets_.append(source_.child_offsets_, target.child_offsets_);
        if (keys_.count_ != 0) {
            target.decoded_keys_.append(source_.decoded_keys_, keys_.first_, keys_.count_);
        }
        if (root_ == 0 && node_base == 0) {
            return;
        }
        const auto old_offset = nodes_.front().offset_;
        for (auto& node : std::span(target.nodes_).subspan(node_base)) {
            node.offset_ = node.offset_ - old_offset + wire_offset;
            if (node.uses_offsets()) {
                node.set_offsets(node.child_link() - offsets_.first_ + offset_base);
                if (node.kind() == json_node_kind::object) {
                    auto& first = target.child_offsets_[node.child_link()];
                    first = first - members_.first_ + member_base;
                }
            } else if (node.kind() == json_node_kind::object && node.child_count() != 0) {
                node.set_direct(node.child_link() - members_.first_ + member_base);
            }
        }
        for (auto& member : std::span(target.members_).subspan(member_base)) {
            member.value_node_ = member.value_node_ - root_ + node_base;
            member.key_offset_ = member.key_escaped_ ? member.key_offset_ - keys_.first_ + key_base : member.key_offset_ - old_offset + wire_offset;
        }
    }
};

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
        return compare_json_keys(key, segment);
    }
    if (const auto order = key.substr(0, first_escape) <=> segment.substr(0, first_escape); order != 0) {
        return order;
    }
    auto key_idx = first_escape;
    auto seg_idx = first_escape;
    while (seg_idx < segment.size()) {
        if (key_idx == key.size()) {
            return std::strong_ordering::less;
        }
        char byte = segment[seg_idx++];
        if (byte == '~') {
            byte = segment[seg_idx++] == '0' ? '~' : '/';
        }
        const auto k = static_cast<unsigned char>(key[key_idx++]);
        const auto s = static_cast<unsigned char>(byte);
        if (k != s) {
            return k <=> s;
        }
    }
    return key_idx == key.size() ? std::strong_ordering::equal : std::strong_ordering::greater;
}

[[nodiscard]] unique_lookup<std::uint32_t> lookup_json_member(const json_document& doc, const json_index_node& node, std::string_view segment, std::size_t first_escape) noexcept {
    const auto fields = doc.object_members(node);
    const auto count = node.child_count();
    if (count <= json_document::small_object_limit || (count <= max_tagged_members && node.uses_offsets())) {
        unique_lookup<std::uint32_t> match;
        const auto repeated = [&](const json_index_member& member) noexcept {
            const auto key = doc.member_key(member);
            if (first_escape == std::string_view::npos ? key == segment : compare_pointer_segment_to_key(key, segment, first_escape) == 0) {
                match.add_occurrence(member.value_node_);
                return match.status_ == unique_lookup_status::repeated;
            }
            return false;
        };
        if (count > json_document::small_object_limit && first_escape == std::string_view::npos) {
            const auto words = std::span(doc.child_offsets_).subspan(node.child_link() + 1U);
            const auto tags = as_chars(std::as_bytes(words).first(count));
            const auto tag = static_cast<char>(json_key_tag(segment));
            for (auto i = tags.find(tag); i != std::string_view::npos; i = tags.find(tag, i + 1)) {
                if (repeated(fields[i])) {
                    break;
                }
            }
        } else {
            // Compare RFC 6901 escapes in place rather than owning decoded text.
            for (const auto& member : fields) {
                if (repeated(member)) {
                    break;
                }
            }
        }
        return match;
    }

    const auto member_at = [&](std::uint32_t position) noexcept -> const json_index_member& {
        return fields[node.uses_offsets() ? doc.child_offsets_[node.child_link() + 1 + position] : position];
    };
    std::uint32_t first = 0;
    auto last = count;
    while (first < last) {
        const auto mid = first + (last - first) / 2;
        const auto& member = member_at(mid);
        const auto key = doc.member_key(member);
        const auto order = compare_pointer_segment_to_key(key, segment, first_escape);
        if (order < 0) {
            first = mid + 1;
        } else if (order > 0) {
            last = mid;
        } else {
            // Equal keys are adjacent and cannot be outside the search window.
            if ((mid > first && doc.member_key(member_at(mid - 1)) == key) || (mid + 1 < last && doc.member_key(member_at(mid + 1)) == key)) {
                return {.status_ = unique_lookup_status::repeated, .value_ = 0};
            }
            return {.status_ = unique_lookup_status::found, .value_ = member.value_node_};
        }
    }
    return {};
}

[[nodiscard]] unique_lookup<std::uint32_t> find_json_document_member(const json_document& doc, std::uint32_t object_node, std::string_view field) noexcept {
    if (object_node >= doc.nodes_.size() || doc.nodes_[object_node].kind() != json_node_kind::object) {
        return {};
    }
    return lookup_json_member(doc, doc.nodes_[object_node], field, std::string_view::npos);
}

[[nodiscard]] std::optional<std::uint32_t> find_json_document_pointer(const json_document& doc, std::uint32_t root_node, std::string_view pointer) noexcept {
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
        if (node.kind() == json_node_kind::object) {
            std::size_t first_escape = 0;
            if (!validate_pointer_segment(key, first_escape)) {
                return std::nullopt;
            }
            const auto match = lookup_json_member(doc, node, key, first_escape);
            if (match.status_ != unique_lookup_status::found) {
                return std::nullopt;
            }
            current = match.value_;
        } else if (node.kind() == json_node_kind::array) {
            if (key.empty() || (key.size() > 1 && key.front() == '0')) {
                return std::nullopt;
            }
            const auto index = parse_integer<std::size_t>(key);
            if (!index || *index >= node.child_count()) {
                return std::nullopt;
            }
            current = doc.array_element(current, static_cast<std::uint32_t>(*index));
        } else {
            return std::nullopt;
        }
    }
    return current;
}

[[nodiscard]] std::shared_ptr<json_document> index_json_document(std::string_view& input, std::size_t depth, std::size_t token_struct_size, bool require_object, json_parse_budget& budget) {
    skip_json_whitespace(input);
    if (depth > max_json_depth || input.empty() || (require_object && input.front() != '{')) {
        return nullptr;
    }
    const auto options = budget.effective_options();
    if (!budget.consume_scanned_token() || !budget.consume_bytes(token_struct_size + sizeof(json_document))) {
        return nullptr;
    }
    auto doc = std::make_shared<json_document>();
    doc->options_ = options;
    doc->base_ptr_ = input.data();
    if (input.front() == '{' || input.front() == '[') {
        if (!json_index_builder(*doc, budget).build(input, depth)) {
            return nullptr;
        }
    } else if (!budget.consume_bytes(sizeof(json_index_node)) || !index_scalar(input, doc->nodes_.emplace_back())) {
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

[[nodiscard]] std::shared_ptr<json_document> parse_borrowed_json_document(std::string_view body, std::size_t token_struct_size, model_parse_options options, bool require_object, bool strip_whitespace, std::string_view& out_slice) {
    json_parse_budget budget(options);
    auto doc = index_complete_json_document(body, token_struct_size, require_object, budget);
    if (doc) {
        out_slice = strip_whitespace ? doc->node_slice(doc->nodes_.front()) : body;
    }
    return doc;
}

[[nodiscard]] std::shared_ptr<json_document> parse_owned_json_document(std::string& body, std::size_t token_struct_size, model_parse_options options, bool require_object, bool strip_whitespace, std::string_view& out_slice) {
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

[[nodiscard]] std::shared_ptr<json_document> parse_owning_field_json_document(std::string_view& input, std::size_t depth, std::size_t token_struct_size, bool require_object, json_parse_budget& budget, std::string_view& out_slice) {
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

[[nodiscard]] std::shared_ptr<json_document> clone_json_document_subtree(const json_document& source, std::uint32_t node_index, std::string_view slice, std::string_view& out_slice) {
    auto doc = std::make_shared<json_document>();
    doc->owns_storage_ = true;
    doc->options_ = source.options_;
    doc->storage_.assign(slice);
    doc->base_ptr_ = doc->storage_.data();
    json_subtree_index(source, node_index).append_to(*doc, 0);
    if (node_index == 0) {
        // A borrowed root may include the original leading whitespace.
        doc->base_ptr_ += source.base_ptr_ - slice.data();
    }
    out_slice = std::string_view(doc->storage_);
    return doc;
}

[[nodiscard]] std::size_t prepare_indexing_value_slot(json_wire_sink& wire, json_document_build_block& block) {
    auto& state = *block.builder_;
    if (state.depth_ != 0 && !state.pending_member_.active_ && state.nodes_[state.open_nodes_[state.depth_ - 1]].child_count() != 0) {
        wire.push_back(',');
    }
    return wire.size();
}

void link_indexing_child_node(json_document_build_block& block, std::uint32_t node_index) {
    auto& state = *block.builder_;
    if (state.depth_ == 0) {
        return;
    }
    const auto parent_index = state.open_nodes_[state.depth_ - 1];
    auto& parent = state.nodes_[parent_index];
    if (state.pending_member_.active_) {
        state.pending_member_.active_ = false;
        parent.add_member();
        const json_index_member member{
            .key_offset_ = state.pending_member_.key_offset_,
            .key_length_ = state.pending_member_.key_length_,
            .value_node_ = node_index,
            .key_escaped_ = state.pending_member_.key_escaped_,
        };
        (void)state.members_.push(member, nullptr);
    } else {
        (void)link_array_child(parent, node_index - parent_index - 1, state.children_, nullptr);
    }
}

[[nodiscard]] std::uint32_t allocate_indexing_node(json_document_build_block& block, std::size_t offset, json_index_node node) {
    auto& state = *block.builder_;
    if (state.depth_ > max_json_depth || state.nodes_.size() >= json_document::max_nodes) {
        throw_json_index_limit();
    }
    const auto node_index = static_cast<std::uint32_t>(state.nodes_.size());
    node.offset_ = require_u32_index(offset);
    *state.nodes_.append(nullptr) = node;
    link_indexing_child_node(block, node_index);
    return node_index;
}

[[nodiscard]] json_index_node& record_indexing_leaf_node(json_document_build_block& block, std::size_t offset, std::size_t length, json_node_kind kind) {
    const auto index = allocate_indexing_node(block, offset, json_index_node(kind, require_u32_index(length)));
    return block.builder_->nodes_[index];
}

template <std::integral integer_type>
void append_indexing_integer(json_wire_sink& wire, json_document_build_block& block, integer_type value, bool stringify) {
    const std::size_t offset = prepare_indexing_value_slot(wire, block);
    if (stringify) {
        wire.push_back('"');
        wire.append_integer(value);
        wire.push_back('"');
        (void)record_indexing_leaf_node(block, offset, wire.size() - offset, json_node_kind::string);
    } else {
        wire.append_integer(value);
        record_indexing_leaf_node(block, offset, wire.size() - offset, json_node_kind::number).set_nonzero_significand(value != 0);
    }
}

}  // namespace

json_node_kind indexed_json_cursor::kind() const noexcept {
    return doc_ != nullptr ? doc_->nodes_[node_index_].kind() : empty_kind_;
}

std::string_view indexed_json_cursor::view() const noexcept {
    if (doc_) {
        return doc_->node_slice(doc_->nodes_[node_index_]);
    }
    return empty_kind_ == json_node_kind::object ? "{}" : "null";
}

bool indexed_json_cursor::has_duplicate_members() const noexcept {
    return doc_ && !doc_->options_.reject_duplicate_keys_ && kind() == json_node_kind::object &&
        has_duplicate_json_members(*doc_, doc_->nodes_[node_index_], doc_->base_ptr_);
}

std::uint32_t indexed_json_cursor::child_count() const noexcept {
    return doc_ != nullptr ? doc_->nodes_[node_index_].child_count() : 0U;
}

indexed_json_cursor indexed_json_cursor::array_element(std::uint32_t position) const noexcept {
    return child(doc_->array_element(node_index_, position));
}

bool indexed_json_cursor::visit_members(function_ref<bool(std::string_view, indexed_json_cursor)> visitor) const {
    if (doc_ != nullptr) {
        for (const auto& member : doc_->object_members(doc_->nodes_[node_index_])) {
            if (!visitor(doc_->member_key(member), child(member.value_node_))) {
                return false;
            }
        }
    }
    return true;
}

unique_lookup<indexed_json_cursor> indexed_json_cursor::find_member(std::string_view field) const noexcept {
    if (doc_ == nullptr) {
        return {};
    }
    const auto match = find_json_document_member(*doc_, node_index_, field);
    if (match.status_ != unique_lookup_status::found) {
        return {.status_ = match.status_, .value_ = {}};
    }
    return {.status_ = unique_lookup_status::found, .value_ = child(match.value_)};
}

bool indexed_json_cursor::read_string(json_parse_budget& budget, json_text_charge charge, std::string_view& raw_out, std::optional<std::string>& decoded_out) const {
    if (doc_ == nullptr) {
        return false;
    }
    const auto& node = doc_->nodes_[node_index_];
    if (node.kind() != json_node_kind::string) {
        return false;
    }
    const std::string_view raw(doc_->base_ptr_ + node.offset_ + 1, node.length_ - 2);
    if (node.escape_overhead() == 0) {
        raw_out = raw;
        return true;
    }
    // Keep the same wire-byte quota as the incremental decoder.
    if (!budget.consume_owned_text(raw.size(), charge)) {
        return false;
    }
    decoded_out = decode_json_escapes(raw, raw.size() - node.escape_overhead());
    return true;
}

std::optional<bool> indexed_json_cursor::read_bool() const noexcept {
    if (doc_ == nullptr) {
        return std::nullopt;
    }
    const auto& node = doc_->nodes_[node_index_];
    if (node.kind() != json_node_kind::boolean) {
        return std::nullopt;
    }
    return doc_->base_ptr_[node.offset_] == 't';
}

std::optional<indexed_json_number> indexed_json_cursor::read_number() const noexcept {
    if (doc_ == nullptr) {
        return std::nullopt;
    }
    const auto& node = doc_->nodes_[node_index_];
    if (node.kind() != json_node_kind::number) {
        return std::nullopt;
    }
    return indexed_json_number{
        .slice_ = doc_->node_slice(node),
        .nonzero_significand_ = node.nonzero_significand(),
    };
}

json_token_storage indexed_json_cursor::to_token_storage() const noexcept {
    return json_token_storage(*doc_owner_, node_index_, doc_->node_slice(doc_->nodes_[node_index_]));
}

bool json_parse_budget::skip_value(const indexed_json_cursor& cursor, std::size_t) noexcept {
    if (!cursor.doc_ || cursor.doc_->nodes_[cursor.node_index_].child_count() == 0) {
        return consume_scanned_token();
    }
    const auto& doc = *cursor.doc_;
    if (cursor.node_index_ == 0) {
        return charge_subtree(*this, doc.nodes_.size(), doc.members_.size());
    }
    const auto nodes = subtree_nodes(doc, cursor.node_index_);
    std::size_t members = 0;
    for (const auto& node : nodes) {
        if (node.kind() == json_node_kind::object) {
            members += node.child_count();
        }
    }
    return charge_subtree(*this, nodes.size(), members);
}

json_token_storage::json_token_storage(std::shared_ptr<json_document> doc, std::uint32_t node_index, std::string_view slice) noexcept :
    doc_(std::move(doc)),
    node_index_(node_index),
    slice_(slice) {}

json_token_storage::json_token_storage(json_token_storage&& other) noexcept :
    doc_(std::move(other.doc_)),
    node_index_(std::exchange(other.node_index_, 0)),
    slice_(std::exchange(other.slice_, {})) {}

json_token_storage::json_token_storage(json_token_storage&& other, std::string_view default_token) noexcept :
    doc_(std::move(other.doc_)),
    node_index_(std::exchange(other.node_index_, 0)),
    slice_(std::exchange(other.slice_, default_token)) {}

json_token_storage::~json_token_storage() noexcept = default;

void json_token_storage::move_assign(json_token_storage&& other, std::string_view default_token) {
    if (this != &other) {
        // A separate parse can borrow any slice of our document, not just
        // this node. Escaped member names are owned even by borrowed documents.
        if (doc_ && other.doc_ && !other.doc_->owns_storage_ && doc_ != other.doc_ &&
            (address_within_range(other.slice_.data(), doc_->storage_.data(), doc_->storage_.size()) ||
                address_within_range(other.slice_.data(), doc_->decoded_keys_.data(), doc_->decoded_keys_.size()))) {
            other.doc_ = clone_json_document_subtree(*other.doc_, other.node_index_, other.slice_, other.slice_);
            other.node_index_ = 0;
        }
        doc_ = std::move(other.doc_);
        node_index_ = std::exchange(other.node_index_, 0);
        slice_ = std::exchange(other.slice_, default_token);
    }
}

json_token_storage json_token_storage::clone(std::string_view default_token) const {
    if (!doc_) {
        return json_token_storage(default_token);
    }
    std::string_view cloned_slice;
    auto cloned_doc = clone_json_document_subtree(*doc_, node_index_, slice_, cloned_slice);
    return json_token_storage(std::move(cloned_doc), 0, cloned_slice);
}

json_token_storage json_token_storage::take_owned(std::string_view default_token) {
    if (!doc_) {
        return json_token_storage(default_token);
    }
    if (doc_->owns_storage_) {
        return json_token_storage(std::move(*this), default_token);
    }
    auto owned = clone(default_token);
    doc_.reset();
    node_index_ = 0;
    slice_ = default_token;
    return owned;
}

std::string json_token_storage::take_string(std::string_view default_token) {
    if (doc_ && doc_.use_count() == 1 && doc_->owns_storage_ && node_index_ == 0 && slice_ == std::string_view(doc_->storage_)) {
        std::string taken(std::move(doc_->storage_));
        doc_.reset();
        node_index_ = 0;
        slice_ = default_token;
        return taken;
    }
    std::string taken(slice_);
    doc_.reset();
    node_index_ = 0;
    slice_ = default_token;
    return taken;
}

json_node_kind json_token_storage::kind(json_node_kind empty_kind) const noexcept {
    return doc_ != nullptr ? doc_->nodes_[node_index_].kind() : empty_kind;
}

model_parse_options json_token_storage::effective_options() const noexcept {
    return doc_ != nullptr ? doc_->options_ : model_parse_options{};
}

indexed_json_cursor json_token_storage::cursor(json_node_kind default_kind) const noexcept {
    if (!doc_) {
        return indexed_json_cursor(nullptr, nullptr, 0, default_kind);
    }
    return indexed_json_cursor(std::addressof(doc_), doc_.get(), node_index_, default_kind);
}

std::optional<json_token_storage> json_token_storage::resolve_pointer(std::string_view pointer) const noexcept {
    if (!doc_) {
        return std::nullopt;
    }
    const auto target_node = find_json_document_pointer(*doc_, node_index_, pointer);
    if (!target_node) {
        return std::nullopt;
    }
    return json_token_storage(doc_, *target_node, doc_->node_slice(doc_->nodes_[*target_node]));
}

std::optional<json_token_storage> json_token_storage::as_object() const noexcept {
    if (!doc_ || doc_->nodes_[node_index_].kind() != json_node_kind::object) {
        return std::nullopt;
    }
    return json_token_storage(doc_, node_index_, doc_->node_slice(doc_->nodes_[node_index_]));
}

bool json_token_storage::visit_elements(function_ref<bool(const json_value&)> visitor) const {
    if (!doc_) {
        return false;
    }
    const auto doc = doc_;
    const auto array_node = node_index_;
    const auto& node = doc->nodes_[array_node];
    if (node.kind() != json_node_kind::array) {
        return false;
    }
    const auto count = node.child_count();
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto child_idx = doc->array_element(array_node, i);
        const json_value element(json_token_storage(doc, child_idx, doc->node_slice(doc->nodes_[child_idx])));
        if (!visitor(element)) {
            return false;
        }
    }
    return true;
}

bool json_token_storage::visit_fields(bool empty_is_object, function_ref<bool(std::string_view, const json_value&)> visitor) const {
    if (!doc_) {
        return empty_is_object;
    }
    const auto doc = doc_;
    const auto& node = doc->nodes_[node_index_];
    if (node.kind() != json_node_kind::object) {
        return false;
    }
    for (const auto& member : doc->object_members(node)) {
        const json_value val(json_token_storage(doc, member.value_node_, doc->node_slice(doc->nodes_[member.value_node_])));
        if (!visitor(doc->member_key(member), val)) {
            return false;
        }
    }
    return true;
}

tl::expected<json_token_storage, model_parse_error> json_token_storage::parse_borrowed(
    std::string_view body, std::size_t token_struct_size, model_parse_options options, bool require_object, const char* error_message, bool strip_whitespace) {
    std::string_view slice;
    auto doc = parse_borrowed_json_document(body, token_struct_size, options, require_object, strip_whitespace, slice);
    if (!doc) {
        return tl::unexpected(model_parse_error(model_parse_error::code_type::invalid_format, error_message));
    }
    return json_token_storage(std::move(doc), 0, slice);
}

tl::expected<json_token_storage, model_parse_error> json_token_storage::parse_owned(
    std::string&& body, std::size_t token_struct_size, model_parse_options options, bool require_object, const char* error_message, bool strip_whitespace) {
    std::string_view slice;
    auto doc = parse_owned_json_document(body, token_struct_size, options, require_object, strip_whitespace, slice);
    if (!doc) {
        return tl::unexpected(model_parse_error(model_parse_error::code_type::invalid_format, error_message));
    }
    return json_token_storage(std::move(doc), 0, slice);
}

std::optional<json_token_storage> json_token_storage::parse_owning_field(
    std::string_view& input, std::size_t depth, std::size_t token_struct_size, bool require_object, json_parse_budget& budget) {
    std::string_view slice;
    auto doc = parse_owning_field_json_document(input, depth, token_struct_size, require_object, budget, slice);
    if (!doc) {
        return std::nullopt;
    }
    return json_token_storage(std::move(doc), 0, slice);
}

std::optional<json_token_storage> json_token_storage::extract_indexed_subtree(
    const indexed_json_cursor& cursor, std::size_t token_struct_size, bool require_object, json_parse_budget& budget) {
    if (require_object && cursor.kind() != json_node_kind::object) {
        return std::nullopt;
    }
    const auto options = budget.effective_options();
    if (!budget.consume_bytes(token_struct_size + sizeof(json_document))) {
        return std::nullopt;
    }
    if (!cursor.doc_) {
        const auto text = cursor.view();
        if (!budget.consume_scanned_token() || !budget.consume_bytes(sizeof(json_index_node)) || !budget.consume_owned_text(text.size())) {
            return std::nullopt;
        }
        auto doc = std::make_shared<json_document>();
        doc->owns_storage_ = true;
        doc->options_ = options;
        doc->storage_.assign(text);
        doc->base_ptr_ = doc->storage_.data();
        doc->nodes_.emplace_back(cursor.empty_kind_, static_cast<std::uint32_t>(text.size()));
        const std::string_view slice(doc->storage_);
        return json_token_storage(std::move(doc), 0, slice);
    }

    const json_subtree_index subtree(*cursor.doc_, cursor.node_index_);
    if (!subtree.charge(budget)) {
        return std::nullopt;
    }
    if (options.reject_duplicate_keys_ && !cursor.doc_->options_.reject_duplicate_keys_) {
        for (const auto& node : subtree.nodes_) {
            if (node.kind() == json_node_kind::object && has_duplicate_json_members(*cursor.doc_, node, cursor.doc_->base_ptr_)) {
                return std::nullopt;
            }
        }
    }
    auto doc = std::make_shared<json_document>();
    doc->owns_storage_ = true;
    doc->options_ = options;
    doc->storage_.assign(cursor.view());
    doc->base_ptr_ = doc->storage_.data();
    subtree.append_to(*doc, 0);
    const std::string_view slice(doc->storage_);
    return json_token_storage(std::move(doc), 0, slice);
}

json_retention::json_retention() noexcept = default;
json_retention::~json_retention() noexcept = default;

void json_retention::retain_token(json_token_storage& token) {
    if (token.doc_ && !token.doc_->owns_storage_) {
        std::string_view slice;
        auto owned = clone_json_document_subtree(*token.doc_, token.node_index_, token.slice_, slice);
        if (token.doc_->decoded_keys_.empty()) {
            token.doc_ = std::move(owned);
            token.node_index_ = 0;
            token.slice_ = slice;
        } else {
            // A sibling token can borrow a decoded key from this document.
            // Keep it intact until every borrowed slice has been copied.
            deferred_.push_back(replacement{.target_ = &token, .owned_ = std::move(owned), .owned_slice_ = slice});
        }
    }
}

void json_retention::finish() noexcept {
    for (auto& change : deferred_) {
        change.target_->doc_ = std::move(change.owned_);
        change.target_->node_index_ = 0;
        change.target_->slice_ = change.owned_slice_;
    }
    deferred_.clear();
}

json_indexing_wire_sink::json_indexing_wire_sink() :
    block_(std::make_shared<json_document_build_block>()) {}

json_indexing_wire_sink::~json_indexing_wire_sink() = default;

void json_indexing_wire_sink::begin_object() {
    auto& state = *block_->builder_;
    const auto index = allocate_indexing_node(*block_, prepare_indexing_value_slot(wire_, *block_), json_index_node(json_node_kind::object));
    state.open_nodes_[state.depth_++] = index;
    wire_.push_back('{');
}

void json_indexing_wire_sink::end_object() {
    auto& state = *block_->builder_;
    wire_.push_back('}');
    auto& node = state.nodes_[state.open_nodes_[--state.depth_]];
    node.length_ = require_u32_index(wire_.size() - node.offset_);
    (void)publish_object(block_->doc_, node, state.members_, wire_.data(), nullptr);
}

void json_indexing_wire_sink::begin_array() {
    auto& state = *block_->builder_;
    const auto index = allocate_indexing_node(*block_, prepare_indexing_value_slot(wire_, *block_), json_index_node(json_node_kind::array));
    state.open_nodes_[state.depth_++] = index;
    wire_.push_back('[');
}

void json_indexing_wire_sink::end_array() {
    auto& state = *block_->builder_;
    wire_.push_back(']');
    auto& node = state.nodes_[state.open_nodes_[--state.depth_]];
    node.length_ = require_u32_index(wire_.size() - node.offset_);
    (void)publish_array(block_->doc_, node, state.children_, nullptr);
}

void json_indexing_wire_sink::append_compiled_member_key(std::string_view encoded_member_key, std::string_view unescaped_name) {
    auto& doc = block_->doc_;
    auto& state = *block_->builder_;
    const bool leading_comma = !encoded_member_key.empty() && encoded_member_key.front() == ',';
    const std::size_t quote_delta = leading_comma ? 2U : 1U;
    const std::size_t punctuation_width = leading_comma ? 4U : 3U;
    const std::size_t key_raw_offset = wire_.size() + quote_delta;
    const std::size_t encoded_key_len = encoded_member_key.size() - punctuation_width;
    wire_.append(encoded_member_key);
    const bool escaped = encoded_key_len != unescaped_name.size();
    if (escaped) {
        const std::uint32_t decoded_offset = require_u32_index(doc.decoded_keys_.size());
        const std::uint32_t decoded_len = require_u32_index(unescaped_name.size());
        doc.decoded_keys_.append(unescaped_name);
        state.pending_member_ = {.key_offset_ = decoded_offset, .key_length_ = decoded_len, .key_escaped_ = true, .active_ = true};
    } else {
        state.pending_member_ = {
            .key_offset_ = require_u32_index(key_raw_offset),
            .key_length_ = require_u32_index(unescaped_name.size()),
            .key_escaped_ = false,
            .active_ = true,
        };
    }
}

void json_indexing_wire_sink::append_dynamic_member_key(bool comma, std::string_view name) {
    auto& doc = block_->doc_;
    auto& state = *block_->builder_;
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
        state.pending_member_ = {
            .key_offset_ = require_u32_index(key_raw_offset),
            .key_length_ = require_u32_index(wire_key_len),
            .key_escaped_ = false,
            .active_ = true,
        };
        return;
    }
    const std::uint32_t decoded_offset = require_u32_index(doc.decoded_keys_.size());
    if (!saw_malformed) {
        doc.decoded_keys_.append(name);
    } else {
        std::size_t dec_begin = 0;
        (void)visit_json_string_escapes(name, [](std::size_t, unsigned char) noexcept {}, [&](std::size_t i, std::size_t width) {
            if (i > dec_begin) {
                doc.decoded_keys_.append(name.data() + dec_begin, i - dec_begin);
            }
            doc.decoded_keys_.append(std::string_view("\xEF\xBF\xBD"));
            dec_begin = i + width;
            return true;
        });
        if (name.size() > dec_begin) {
            doc.decoded_keys_.append(name.data() + dec_begin, name.size() - dec_begin);
        }
    }
    const std::uint32_t decoded_len = require_u32_index(doc.decoded_keys_.size() - decoded_offset);
    state.pending_member_ = {
        .key_offset_ = decoded_offset,
        .key_length_ = decoded_len,
        .key_escaped_ = true,
        .active_ = true,
    };
}

void json_indexing_wire_sink::append_null() {
    const std::size_t offset = prepare_indexing_value_slot(wire_, *block_);
    wire_.append(std::string_view("null"));
    (void)record_indexing_leaf_node(*block_, offset, 4, json_node_kind::null);
}

void json_indexing_wire_sink::append_boolean(bool value) {
    const std::size_t offset = prepare_indexing_value_slot(wire_, *block_);
    const std::string_view literal = value ? std::string_view("true") : std::string_view("false");
    wire_.append(literal);
    (void)record_indexing_leaf_node(*block_, offset, literal.size(), json_node_kind::boolean);
}

void json_indexing_wire_sink::append_string_value(std::string_view value) {
    const std::size_t offset = prepare_indexing_value_slot(wire_, *block_);
    wire_.push_back('"');
    std::size_t chunk_begin = 0;
    std::size_t escape_overhead = 0;
    const auto append_unchanged = [&](std::size_t i) {
        if (i > chunk_begin) {
            wire_.append(value.data() + chunk_begin, i - chunk_begin);
        }
    };
    (void)visit_json_string_escapes(value, [&](std::size_t i, unsigned char byte) {
        escape_overhead += json_escaped_byte_size(byte) - 1;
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
    auto& node = record_indexing_leaf_node(*block_, offset, wire_.size() - offset, json_node_kind::string);
    node.set_escape_overhead(static_cast<std::uint32_t>(escape_overhead));
}

void json_indexing_wire_sink::append_literal_quoted_token(const char* data, std::size_t size) {
    const std::size_t offset = prepare_indexing_value_slot(wire_, *block_);
    wire_.append(data, size);
    (void)record_indexing_leaf_node(*block_, offset, size, json_node_kind::string);
}

void json_indexing_wire_sink::append_literal_number_token(std::string_view formatted, bool nonzero_significand) {
    const std::size_t offset = prepare_indexing_value_slot(wire_, *block_);
    wire_.append(formatted);
    record_indexing_leaf_node(*block_, offset, formatted.size(), json_node_kind::number).set_nonzero_significand(nonzero_significand);
}

void json_indexing_wire_sink::append_binary(byte_view value, bytes_encoding encoding) {
    const std::size_t offset = prepare_indexing_value_slot(wire_, *block_);
    wire_.append_binary(value, encoding);
    (void)record_indexing_leaf_node(*block_, offset, wire_.size() - offset, json_node_kind::string);
}

void json_indexing_wire_sink::append_indexed_token(const json_token_storage& token, json_node_kind empty_kind) {
    auto& doc = block_->doc_;
    auto& state = *block_->builder_;
    const std::string_view raw_view = token.slice_;
    const json_document* const source_doc = token.doc_.get();
    const std::uint32_t source_node_index = token.node_index_;
    const std::size_t wire_start = prepare_indexing_value_slot(wire_, *block_);
    wire_.append(raw_view);
    if (source_doc == nullptr) {
        (void)record_indexing_leaf_node(*block_, wire_start, raw_view.size(), empty_kind);
        return;
    }
    const auto& root = source_doc->nodes_[source_node_index];
    const char* const token_ptr = source_doc->base_ptr_ + root.offset_;
    const std::size_t leading_ws = static_cast<std::size_t>(token_ptr - raw_view.data());
    const std::size_t new_root_offset = wire_start + leading_ws;
    if (root.child_count() == 0) {
        (void)allocate_indexing_node(*block_, new_root_offset, root);
        return;
    }

    const json_subtree_index subtree(*source_doc, source_node_index);
    subtree.check_depth(state.depth_);
    const auto wire_offset = require_u32_index(new_root_offset);
    constexpr auto limit = (std::numeric_limits<std::uint32_t>::max)();
    if (subtree.nodes_.size() > json_document::max_nodes - state.nodes_.size() || root.length_ > limit - wire_offset || subtree.keys_.count_ > limit - require_u32_index(doc.decoded_keys_.size())) {
        throw_json_index_limit();
    }
    link_indexing_child_node(*block_, static_cast<std::uint32_t>(state.nodes_.size()));
    (void)state.nodes_.publish(nullptr, subtree.nodes_.size());
    subtree.append_to(doc, wire_offset);
}

void json_indexing_wire_sink::append_signed_integer(std::int64_t value, bool stringify) {
    append_indexing_integer(wire_, *block_, value, stringify);
}

void json_indexing_wire_sink::append_unsigned_integer(std::uint64_t value, bool stringify) {
    append_indexing_integer(wire_, *block_, value, stringify);
}

void json_indexing_wire_sink::append_float(float value, const char* error_message) {
    if (!std::isfinite(value)) {
        append_null();
        return;
    }
    const std::size_t offset = prepare_indexing_value_slot(wire_, *block_);
    wire_.append_floating(value, error_message);
    record_indexing_leaf_node(*block_, offset, wire_.size() - offset, json_node_kind::number).set_nonzero_significand(value != 0.0f);
}

void json_indexing_wire_sink::append_double(double value, const char* error_message) {
    if (!std::isfinite(value)) {
        append_null();
        return;
    }
    const std::size_t offset = prepare_indexing_value_slot(wire_, *block_);
    wire_.append_floating(value, error_message);
    record_indexing_leaf_node(*block_, offset, wire_.size() - offset, json_node_kind::number).set_nonzero_significand(value != 0.0);
}

json_token_storage json_indexing_wire_sink::finish() && {
    auto& doc = block_->doc_;
    auto& state = *block_->builder_;
    (void)state.nodes_.publish(nullptr);
    doc.storage_ = std::move(wire_).finish();
    doc.base_ptr_ = doc.storage_.data();
    const std::string_view slice(doc.storage_);
    block_->builder_.reset();
    std::shared_ptr<json_document> owned(std::move(block_), &doc);
    return json_token_storage(std::move(owned), 0, slice);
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

void json_wire_sink::append_binary(byte_view value, bytes_encoding encoding) {
    const auto count = model_binary_token_size(value.size(), encoding);
    std::span<char> token;
    if (!overflow_) {
        if (count <= inline_capacity - inline_size_) {
            char* const start = inline_.data() + inline_size_;
            inline_size_ += count;
            token = {start, count};
        } else {
            spill(count);
        }
    }
    if (token.empty()) {
        const auto start = overflow_->size();
        if (count > overflow_->max_size() - start) {
            throw std::length_error("Model binary value exceeds JSON output capacity");
        }
        overflow_->resize(start + count);
        token = {overflow_->data() + start, count};
    }
    write_model_binary_token(token, value, encoding);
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

}  // namespace detail

namespace {

template <typename token_type>
[[nodiscard]] tl::expected<token_type, model_parse_error> parse_json_token_codec(std::string_view text, const char* error_message) {
    bool had_recorded_issues = false;
    detail::json_parse_budget budget(model_parse_options{}, nullptr);
    auto parsed = detail::parse_complete_json_value<token_type>(text, budget, had_recorded_issues);
    if (!parsed) {
        return tl::unexpected(model_parse_error(model_parse_error::code_type::invalid_format, error_message));
    }
    return std::move(*parsed);
}

}  // namespace

tl::expected<json_value, model_parse_error> json_model_codec<json_value>::parse(std::string_view text) {
    return parse_json_token_codec<json_value>(text, "invalid JSON value");
}

tl::expected<json_object, model_parse_error> json_model_codec<json_object>::parse(std::string_view text) {
    return parse_json_token_codec<json_object>(text, "invalid JSON object");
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

}  // namespace ruvia
