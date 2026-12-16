#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/json_codec.h"
#include "ruvia/json_value.h"
#include "ruvia/validation_issue.h"

namespace ruvia::detail {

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

// Folds indexing builder scratch into the document's single heap allocation;
// builder_ is reset in finish() before returning an aliased shared_ptr<json_document>.
struct json_document_build_block final {
    struct pending_member final {
        std::uint32_t key_offset_{0};
        std::uint32_t key_length_{0};
        bool key_escaped_{false};
        bool active_{false};
    };

    struct builder_state final {
        explicit builder_state(json_document& doc) noexcept :
            nodes_(doc) {}

        json_node_buffer nodes_;
        std::size_t depth_{0};
        pending_member pending_member_{};
        std::array<std::uint32_t, max_json_depth + 1> open_nodes_{};
        json_index_stack<json_index_member> members_;
        json_index_stack<std::uint32_t> children_;
    };

    json_document doc_;
    std::optional<builder_state> builder_;

    json_document_build_block() noexcept {
        doc_.owns_storage_ = true;
        builder_.emplace(doc_);
    }
};

}  // namespace ruvia::detail
