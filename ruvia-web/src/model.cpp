#include <algorithm>
#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iterator>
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

#include "form_url_encoding.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_header.h"
#include "ruvia/json_codec.h"
#include "ruvia/json_value.h"
#include "ruvia/model_binding.h"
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

namespace {

[[nodiscard]] bool content_type_parameters_allow_utf8(std::string_view content_type) noexcept {
    const auto first_semi = content_type.find(';');
    if (first_semi == std::string_view::npos) {
        return true;
    }
    auto rest = content_type.substr(first_semi + 1);
    while (!rest.empty()) {
        std::size_t idx = 0;
        bool in_quotes = false;
        while (idx < rest.size()) {
            const char ch = rest[idx];
            if (in_quotes) {
                if (ch == '\\' && idx + 1 < rest.size()) {
                    idx += 2;
                    continue;
                }
                if (ch == '"') {
                    in_quotes = false;
                }
            } else if (ch == '"') {
                in_quotes = true;
            } else if (ch == ';') {
                break;
            }
            ++idx;
        }
        const auto param = http_trim_ows(rest.substr(0, idx));
        rest = idx < rest.size() ? rest.substr(idx + 1) : std::string_view{};
        if (param.empty()) {
            continue;
        }
        const auto eq = param.find('=');
        if (eq == std::string_view::npos) {
            return false;
        }
        const auto name = param.substr(0, eq);
        auto value = param.substr(eq + 1);
        if (!http_ascii_equals_ignore_case(name, "charset")) {
            continue;
        }
        if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
            value = value.substr(1, value.size() - 2);
            constexpr std::string_view expected = "utf-8";
            std::size_t matched = 0;
            for (std::size_t pos = 0; pos < value.size(); ++pos) {
                char ch = value[pos];
                if (ch == '\\') {
                    if (pos + 1 >= value.size()) {
                        return false;
                    }
                    ch = value[++pos];
                }
                if (matched == expected.size() || http_ascii_to_lower(static_cast<unsigned char>(ch)) != static_cast<unsigned char>(expected[matched])) {
                    return false;
                }
                ++matched;
            }
            if (matched != expected.size()) {
                return false;
            }
        } else if (!http_ascii_equals_ignore_case(value, "utf-8")) {
            return false;
        }
    }
    return true;
}

}  // namespace

bool is_json_media_type(std::string_view content_type) noexcept {
    if (!is_valid_http_content_type_field_value(content_type) || !content_type_parameters_allow_utf8(content_type)) {
        return false;
    }
    const auto media = http_media_type_only(content_type);
    if (http_ascii_equals_ignore_case(media, "application/json")) {
        return true;
    }
    constexpr std::string_view prefix = "application/";
    constexpr std::string_view suffix = "+json";
    return media.size() > prefix.size() + suffix.size() && http_ascii_equals_ignore_case(media.substr(0, prefix.size()), prefix) && http_ascii_equals_ignore_case(media.substr(media.size() - suffix.size()), suffix);
}

bool is_form_urlencoded_media_type(std::string_view content_type) noexcept {
    if (!is_valid_http_content_type_field_value(content_type) || !content_type_parameters_allow_utf8(content_type)) {
        return false;
    }
    return http_ascii_equals_ignore_case(http_media_type_only(content_type), "application/x-www-form-urlencoded");
}

namespace detail {

request_bind_error make_request_bind_error(model_parse_error&& error, http_status_code validation_status, std::string_view invalid_format_message) {
    if (error.code() == model_parse_error::code_type::validation_failed || !error.issues().empty()) {
        return request_bind_error(validation_status, request_bind_error_code::validation_failed, "validation_failed", "request validation failed", {}, std::move(error).take_issues());
    }
    return request_bind_error(http_status::bad_request, request_bind_error_code::invalid_format, "invalid_request", invalid_format_message.empty() ? std::move(error).take_message() : std::string(invalid_format_message));
}

void validate_request_model_parse_options(const request_model_parse_options& options) {
    validate_model_parse_options(options.parse_);
    if (!options.validation_error_status_.is_error()) {
        throw std::invalid_argument("request model validation error status must be a 4xx or 5xx HTTP status code");
    }
}

}  // namespace detail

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

void json_parse_budget::record_unknown_field(std::size_t depth, std::string_view key) {
    if (!reject_unknown_fields_) {
        return;
    }
    if (exempt_top_level_jwt_claims_ && depth == 0 && key.size() == 3 &&
        (key == "iss" || key == "sub" || key == "aud" || key == "exp" || key == "nbf" || key == "iat" || key == "jti")) {
        return;
    }
    add_issue(model::model_path(path(), key), "unknown_field", "is not declared");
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

[[nodiscard]] bool publish_object(json_document& doc, json_index_node& node, json_index_stack<json_index_member>& members, const char* wire, json_parse_budget* budget) {
    const auto count = node.child_count();
    if (count == 0) {
        return true;
    }
    node.set_direct(static_cast<std::uint32_t>(doc.members_.size()));
    if (!members.publish(count, doc.members_, budget)) {
        return false;
    }
    if (count <= json_document::small_object_limit) {
        return true;
    }

    const auto fields = std::span(doc.members_).last(count);
    const auto key = [wire, decoded = doc.decoded_keys_.data()](const json_index_member& member) noexcept {
        return member.key(wire, decoded);
    };
    const auto less = [](std::string_view left, std::string_view right) noexcept {
        return compare_json_keys(left, right) < 0;
    };
    if (std::ranges::is_sorted(fields, less, key)) {
        return true;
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
        return true;
    }
    // Only the lookup permutation is sorted. Equal keys are always reported
    // as repeated; traversal uses the original member order.
    std::iota(index.begin(), index.end(), 0U);
    std::ranges::sort(index, less, [&](std::uint32_t position) noexcept {
        return key(fields[position]);
    });
    return true;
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
    json_subtree_index(source, node_index).append_to(*doc, 0);
    if (node_index == 0) {
        // A borrowed root may include the original leading whitespace.
        doc->base_ptr_ += source.base_ptr_ - slice.data();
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
        doc->nodes_.emplace_back(cursor.empty_kind_, static_cast<std::uint32_t>(text.size()));
        out_slice = std::string_view(doc->storage_);
        return doc;
    }

    const json_subtree_index subtree(*cursor.doc_, cursor.node_index_);
    if (!subtree.charge(budget)) {
        return nullptr;
    }
    auto doc = std::make_shared<json_document>();
    doc->owns_storage_ = true;
    doc->options_ = options;
    doc->storage_.assign(cursor.doc_->node_slice(cursor.node()));
    doc->base_ptr_ = doc->storage_.data();
    subtree.append_to(*doc, 0);
    out_slice = doc->storage_;
    return doc;
}

bool json_parse_budget::skip_value(const indexed_json_cursor& cursor, std::size_t) noexcept {
    if (!cursor.doc_ || cursor.node().child_count() == 0) {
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

json_indexing_wire_sink::json_indexing_wire_sink() :
    doc_(std::make_shared<json_document>()),
    nodes_(*doc_) {
    doc_->owns_storage_ = true;
}

json_indexing_wire_sink::~json_indexing_wire_sink() = default;

std::size_t json_indexing_wire_sink::prepare_value_slot() {
    if (depth_ != 0 && !pending_member_.active_ && nodes_[open_nodes_[depth_ - 1]].child_count() != 0) {
        wire_.push_back(',');
    }
    return wire_.size();
}

std::uint32_t json_indexing_wire_sink::allocate_node(std::size_t offset, json_index_node node) {
    if (depth_ > max_json_depth || nodes_.size() >= json_document::max_nodes) {
        throw_json_index_limit();
    }
    const auto node_index = static_cast<std::uint32_t>(nodes_.size());
    node.offset_ = require_u32_index(offset);
    *nodes_.append(nullptr) = node;
    link_child_node(node_index);
    return node_index;
}

void json_indexing_wire_sink::link_child_node(std::uint32_t node_index) {
    if (depth_ == 0) {
        return;
    }
    const auto parent_index = open_nodes_[depth_ - 1];
    auto& parent = nodes_[parent_index];
    if (pending_member_.active_) {
        pending_member_.active_ = false;
        parent.add_member();
        const json_index_member member{
            .key_offset_ = pending_member_.key_offset_,
            .key_length_ = pending_member_.key_length_,
            .value_node_ = node_index,
            .key_escaped_ = pending_member_.key_escaped_,
        };
        (void)members_.push(member, nullptr);
    } else {
        (void)link_array_child(parent, node_index - parent_index - 1, children_, nullptr);
    }
}

json_index_node& json_indexing_wire_sink::record_leaf_node(std::size_t offset, std::size_t length, json_node_kind kind) {
    const auto index = allocate_node(offset, json_index_node(kind, require_u32_index(length)));
    return nodes_[index];
}

void json_indexing_wire_sink::begin_object() {
    const auto index = allocate_node(prepare_value_slot(), json_index_node(json_node_kind::object));
    open_nodes_[depth_++] = index;
    wire_.push_back('{');
}

void json_indexing_wire_sink::end_object() {
    wire_.push_back('}');
    auto& node = nodes_[open_nodes_[--depth_]];
    node.length_ = require_u32_index(wire_.size() - node.offset_);
    (void)publish_object(*doc_, node, members_, wire_.data(), nullptr);
}

void json_indexing_wire_sink::begin_array() {
    const auto index = allocate_node(prepare_value_slot(), json_index_node(json_node_kind::array));
    open_nodes_[depth_++] = index;
    wire_.push_back('[');
}

void json_indexing_wire_sink::end_array() {
    wire_.push_back(']');
    auto& node = nodes_[open_nodes_[--depth_]];
    node.length_ = require_u32_index(wire_.size() - node.offset_);
    (void)publish_array(*doc_, node, children_, nullptr);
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
    record_leaf_node(offset, 4, json_node_kind::null);
}

void json_indexing_wire_sink::append_boolean(bool value) {
    const std::size_t offset = prepare_value_slot();
    const std::string_view literal = value ? std::string_view("true") : std::string_view("false");
    wire_.append(literal);
    record_leaf_node(offset, literal.size(), json_node_kind::boolean);
}

void json_indexing_wire_sink::append_string_value(std::string_view value) {
    const std::size_t offset = prepare_value_slot();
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
    auto& node = record_leaf_node(offset, wire_.size() - offset, json_node_kind::string);
    node.set_escape_overhead(static_cast<std::uint32_t>(escape_overhead));
}

void json_indexing_wire_sink::append_literal_quoted_token(const char* data, std::size_t size) {
    const std::size_t offset = prepare_value_slot();
    wire_.append(data, size);
    record_leaf_node(offset, size, json_node_kind::string);
}

void json_indexing_wire_sink::append_literal_number_token(std::string_view formatted, bool nonzero_significand) {
    const std::size_t offset = prepare_value_slot();
    wire_.append(formatted);
    record_leaf_node(offset, formatted.size(), json_node_kind::number).set_nonzero_significand(nonzero_significand);
}

void json_indexing_wire_sink::append_binary(byte_view value, bytes_encoding encoding) {
    const std::size_t offset = prepare_value_slot();
    wire_.append_binary(value, encoding);
    record_leaf_node(offset, wire_.size() - offset, json_node_kind::string);
}

void json_indexing_wire_sink::append_indexed_token(std::string_view raw_view, const json_document* source_doc, std::uint32_t source_node_index, json_node_kind empty_kind) {
    const std::size_t wire_start = prepare_value_slot();
    wire_.append(raw_view);
    if (source_doc == nullptr) {
        record_leaf_node(wire_start, raw_view.size(), empty_kind);
        return;
    }
    const auto& root = source_doc->nodes_[source_node_index];
    const char* const token_ptr = source_doc->base_ptr_ + root.offset_;
    const std::size_t leading_ws = static_cast<std::size_t>(token_ptr - raw_view.data());
    const std::size_t new_root_offset = wire_start + leading_ws;
    if (root.child_count() == 0) {
        (void)allocate_node(new_root_offset, root);
        return;
    }

    const json_subtree_index subtree(*source_doc, source_node_index);
    subtree.check_depth(depth_);
    const auto wire_offset = require_u32_index(new_root_offset);
    constexpr auto limit = (std::numeric_limits<std::uint32_t>::max)();
    if (subtree.nodes_.size() > json_document::max_nodes - nodes_.size() || root.length_ > limit - wire_offset || subtree.keys_.count_ > limit - require_u32_index(doc_->decoded_keys_.size())) {
        throw_json_index_limit();
    }
    link_child_node(static_cast<std::uint32_t>(nodes_.size()));
    (void)nodes_.publish(nullptr, subtree.nodes_.size());
    subtree.append_to(*doc_, wire_offset);
}

std::shared_ptr<json_document> json_indexing_wire_sink::finish(std::string_view& out_slice) && {
    (void)nodes_.publish(nullptr);
    doc_->storage_ = std::move(wire_).finish();
    doc_->base_ptr_ = doc_->storage_.data();
    out_slice = std::string_view(doc_->storage_);
    return std::move(doc_);
}

unique_lookup<std::uint32_t> find_json_document_member(const json_document& doc, std::uint32_t object_node, std::string_view field) noexcept {
    if (object_node >= doc.nodes_.size() || doc.nodes_[object_node].kind() != json_node_kind::object) {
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
