#include "ruvia/http_header.h"

#include <algorithm>
#include <array>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "http_field_kind.h"
#include "http_field_text.h"
#include "http_message_access.h"
#include "ruvia/byte_view.h"
#include "ruvia/http_response.h"

namespace ruvia::detail {

namespace {

struct http_field_definition final {
    std::string_view name_;
    http_field_kind kind_;
    std::uint32_t response_bit_;
};

// One spelling authority for both directions. Length-indexed ranges keep
// classification bounded to the names of the same size without allocation.
constexpr auto http_field_definitions = std::to_array<http_field_definition>({
    {"te", http_field_kind::te, 0},
    {"date", http_field_kind::other, response_header_date},
    {"etag", http_field_kind::other, response_header_etag},
    {"host", http_field_kind::host, 0},
    {"vary", http_field_kind::other, response_header_vary},
    {"allow", http_field_kind::other, response_header_allow},
    {"range", http_field_kind::range, 0},
    {"accept", http_field_kind::accept, 0},
    {"cookie", http_field_kind::cookie, 0},
    {"expect", http_field_kind::expect, 0},
    {"origin", http_field_kind::origin, 0},
    {"server", http_field_kind::other, response_header_server},
    {"trailer", http_field_kind::trailer, response_header_trailer},
    {"upgrade", http_field_kind::upgrade, response_header_upgrade},
    {"if-match", http_field_kind::if_match, 0},
    {"if-range", http_field_kind::if_range, 0},
    {"location", http_field_kind::other, response_header_location},
    {"forwarded", http_field_kind::forwarded, 0},
    {"connection", http_field_kind::connection, response_header_connection},
    {"keep-alive", http_field_kind::other, response_header_keep_alive},
    {"set-cookie", http_field_kind::other, response_header_set_cookie},
    {"user-agent", http_field_kind::user_agent, 0},
    {"content-type", http_field_kind::content_type, response_header_content_type},
    {"accept-ranges", http_field_kind::other, response_header_accept_ranges},
    {"authorization", http_field_kind::authorization, 0},
    {"cache-control", http_field_kind::other, response_header_cache_control},
    {"content-range", http_field_kind::other, response_header_content_range},
    {"if-none-match", http_field_kind::if_none_match, 0},
    {"last-modified", http_field_kind::other, response_header_last_modified},
    {"content-length", http_field_kind::content_length, response_header_content_length},
    {"accept-encoding", http_field_kind::accept_encoding, 0},
    {"x-forwarded-for", http_field_kind::x_forwarded_for, 0},
    {"content-encoding", http_field_kind::content_encoding, response_header_content_encoding},
    {"proxy-connection", http_field_kind::other, response_header_proxy_connection},
    {"if-modified-since", http_field_kind::if_modified_since, 0},
    {"sec-websocket-key", http_field_kind::sec_websocket_key, 0},
    {"transfer-encoding", http_field_kind::transfer_encoding, response_header_transfer_encoding},
    {"x-forwarded-proto", http_field_kind::x_forwarded_proto, 0},
    {"if-unmodified-since", http_field_kind::if_unmodified_since, 0},
    {"proxy-authorization", http_field_kind::proxy_authorization, 0},
    {"sec-websocket-version", http_field_kind::sec_websocket_version, 0},
    {"access-control-max-age", http_field_kind::other, response_header_access_control_max_age},
    {"sec-websocket-protocol", http_field_kind::sec_websocket_protocol, 0},
    {"sec-websocket-extensions", http_field_kind::sec_websocket_extensions, 0},
    {"access-control-allow-origin", http_field_kind::other, response_header_access_control_allow_origin},
    {"access-control-allow-headers", http_field_kind::other, response_header_access_control_allow_headers},
    {"access-control-allow-methods", http_field_kind::other, response_header_access_control_allow_methods},
    {"access-control-expose-headers", http_field_kind::other, response_header_access_control_expose_headers},
    {"access-control-request-method", http_field_kind::access_control_request_method, 0},
    {"access-control-request-headers", http_field_kind::access_control_request_headers, 0},
    {"access-control-allow-credentials", http_field_kind::other, response_header_access_control_allow_credentials},
});

constexpr auto binary_field_name_char_table = [] {
    auto table = http_token_char_table;
    for (unsigned byte = 'A'; byte <= 'Z'; ++byte) {
        table[byte] = false;
    }
    return table;
}();

[[nodiscard]] constexpr bool valid_binary_token(std::string_view name) noexcept {
    std::size_t index = 0;
    while (name.size() - index >= 4) {
        const bool first = binary_field_name_char_table[static_cast<unsigned char>(name[index])];
        const bool second = binary_field_name_char_table[static_cast<unsigned char>(name[index + 1])];
        const bool third = binary_field_name_char_table[static_cast<unsigned char>(name[index + 2])];
        const bool fourth = binary_field_name_char_table[static_cast<unsigned char>(name[index + 3])];
        if (!(first & second & third & fourth)) {
            return false;
        }
        index += 4;
    }
    while (index < name.size()) {
        if (!binary_field_name_char_table[static_cast<unsigned char>(name[index++])]) {
            return false;
        }
    }
    return !name.empty();
}

static_assert([] {
    for (std::size_t i = 0; i < std::size(http_field_definitions); ++i) {
        const auto name = http_field_definitions[i].name_;
        if (!valid_binary_token(name) || (i != 0 && http_field_definitions[i - 1].name_.size() > name.size())) {
            return false;
        }
    }
    return true;
}());

constexpr auto http_field_length_offsets = [] {
    std::array<std::size_t, http_field_definitions[std::size(http_field_definitions) - 1].name_.size() + 2> offsets{};
    std::size_t index = 0;
    for (std::size_t length = 0; length < offsets.size(); ++length) {
        while (index < std::size(http_field_definitions) && http_field_definitions[index].name_.size() < length) {
            ++index;
        }
        offsets[length] = index;
    }
    return offsets;
}();

constexpr auto response_field_names = [] {
    std::array<std::string_view, std::bit_width(response_header_proxy_connection)> names{};
    for (const auto& field : http_field_definitions) {
        if (field.response_bit_ != 0) {
            names[std::countr_zero(field.response_bit_)] = field.name_;
        }
    }
    return names;
}();

enum class field_spelling : std::uint8_t { case_insensitive,
    lowercase };

[[nodiscard]] inline http_field_classification lookup_field(std::string_view name, field_spelling spelling) noexcept {
    if (name.empty() || name.size() >= http_field_length_offsets.size() - 1) {
        return {};
    }
    const auto fold = [spelling](unsigned char byte) noexcept {
        return spelling == field_spelling::lowercase ? byte : http_ascii_to_lower(byte);
    };
    const auto first = fold(static_cast<unsigned char>(name.front()));
    const auto last = fold(static_cast<unsigned char>(name.back()));
    const auto end = http_field_length_offsets[name.size() + 1];
    for (auto index = http_field_length_offsets[name.size()]; index < end; ++index) {
        const auto& field = http_field_definitions[index];
        if (first != static_cast<unsigned char>(field.name_.front()) || last != static_cast<unsigned char>(field.name_.back())) {
            continue;
        }
        if (spelling == field_spelling::lowercase ? name == field.name_ : http_ascii_equals_ignore_case(name, field.name_)) {
            return {field.kind_, field.response_bit_};
        }
    }
    return {};
}

}  // namespace

http_field_classification classify_http_field_name(std::string_view name) noexcept {
    return lookup_field(name, field_spelling::case_insensitive);
}

std::optional<http_field_classification> parse_binary_field_name(std::string_view name) noexcept {
    // An exact match proves token syntax and lowercase at once. Only an
    // extension name still needs a byte scan (RFC 9113 §8.2.1 / RFC 9114 §4.2).
    const auto field = lookup_field(name, field_spelling::lowercase);
    if (field.kind_ == http_field_kind::other && field.response_bit_ == 0 && !valid_binary_token(name)) {
        return std::nullopt;
    }
    return field;
}

http_field_kind classify_http_field(std::string_view name) noexcept {
    return classify_http_field_name(name).kind_;
}

std::uint32_t classify_response_header_name(std::string_view name) noexcept {
    return classify_http_field_name(name).response_bit_;
}

std::string_view response_known_header_lowercase_name(std::uint32_t bit) noexcept {
    if (!std::has_single_bit(bit)) {
        return {};
    }
    const auto index = static_cast<std::size_t>(std::countr_zero(bit));
    return index < response_field_names.size() ? response_field_names[index] : std::string_view{};
}

}  // namespace ruvia::detail

namespace ruvia {

std::optional<std::string_view> http_field_name_list::next() noexcept {
    while (!finished_) {
        const auto member = detail::read_http_field_name_member(remaining_);
        if (!member.name_) {
            finished_ = true;
            return std::nullopt;
        }
        if (!member.has_more_) {
            finished_ = true;
            valid_ = true;
        }
        if (!member.name_->empty()) {
            return member.name_;
        }
    }
    return std::nullopt;
}

namespace {

template <typename target_type>
concept http_header_vector_target = std::same_as<target_type, std::vector<http_header>*>;

}  // namespace

http_header_range_view editable_http_headers::headers() const noexcept {
    // The view cannot be moved: each branch returns a prvalue.
    if (const auto* const lines = std::get_if<std::vector<http_header>*>(&target_)) {
        return http_header_range_view(**lines);
    }
    if (const auto* const block = std::get_if<http_response_headers*>(&target_)) {
        return http_header_range_view(**block);
    }
    return http_header_range_view(*std::get<http_response*>(target_));
}

void editable_http_headers::remove(std::string_view name) noexcept {
    std::visit([name](auto target) noexcept {
        if constexpr (http_header_vector_target<decltype(target)>) {
            auto& fields = *target;
            auto matched_name = name;
            std::optional<http_header> retired;
            std::size_t write_index = 0;
            for (std::size_t read_index = 0; read_index < fields.size(); ++read_index) {
                if (http_ascii_equals_ignore_case(fields[read_index].name(), matched_name)) {
                    if (!retired.has_value()) {
                        retired.emplace(std::move(fields[read_index]));
                        matched_name = retired->name();
                    }
                    continue;
                }
                if (write_index != read_index) {
                    fields[write_index] = std::move(fields[read_index]);
                }
                ++write_index;
            }
            fields.erase(fields.begin() + static_cast<std::ptrdiff_t>(write_index), fields.end());
        } else if (is_valid_http_header_name(name) && detail::response_header_storage_size_fits(name.size(), 0)) {
            // A response block rejects a name no field can carry; no line has
            // such a name, so there is nothing to erase.
            target->remove_header(name);
        }
    }, target_);
}

void editable_http_headers::remove_matching(void* context, bool (*matches)(void*, std::string_view) noexcept) noexcept {
    if (auto* const lines = std::get_if<std::vector<http_header>*>(&target_)) {
        std::erase_if(**lines, [context, matches](const http_header& field) noexcept {
            return matches(context, field.name());
        });
        return;
    }
    if (auto* const block = std::get_if<http_response_headers*>(&target_)) {
        (*block)->remove_headers_if(context, matches);
        return;
    }
    std::get<http_response*>(target_)->headers_.remove_headers_if(context, matches);
}

void editable_http_headers::set(std::string_view name, std::string_view value) {
    std::visit([name, value](auto target) {
        if constexpr (http_header_vector_target<decltype(target)>) {
            // Built before any line is retired: name and value may borrow one.
            http_header replacement(name, value);
            const auto first = std::ranges::find_if(*target, [name](const http_header& field) noexcept {
                return http_ascii_equals_ignore_case(field.name(), name);
            });
            if (first == target->end()) {
                target->push_back(std::move(replacement));
                return;
            }
            *first = std::move(replacement);
            const auto retained_name = first->name();
            target->erase(std::remove_if(first + 1, target->end(), [retained_name](const http_header& field) noexcept {
                return http_ascii_equals_ignore_case(field.name(), retained_name);
            }),
                target->end());
        } else {
            target->header(name, value);
        }
    }, target_);
}

void editable_http_headers::append(std::string_view name, std::string_view value) {
    std::visit([name, value](auto target) {
        if constexpr (http_header_vector_target<decltype(target)>) {
            target->emplace_back(name, value);
        } else {
            target->header(name, value, http_response_header_mode::append);
        }
    }, target_);
}

void editable_http_headers::run_transaction(void (*edit)(void* callable, editable_http_headers candidate), void* callable, std::size_t additional_fields) {
    if (auto* const response = std::get_if<http_response*>(&target_)) {
        auto candidate = (*response)->headers().clone(additional_fields);
        edit(callable, candidate);
        (*response)->commit_headers(std::move(candidate));
        return;
    }
    if (auto* const block = std::get_if<http_response_headers*>(&target_)) {
        auto candidate = (*block)->clone(additional_fields);
        edit(callable, candidate);
        (*block)->commit(std::move(candidate));
        return;
    }
    auto& lines = **std::get_if<std::vector<http_header>*>(&target_);
    if (additional_fields > lines.max_size() - lines.size()) {
        throw std::length_error("HTTP header vector transaction exceeds max_size");
    }
    std::vector<http_header> candidate;
    candidate.reserve(lines.size() + additional_fields);
    candidate.insert(candidate.end(), lines.begin(), lines.end());
    edit(callable, candidate);
    lines.swap(candidate);
}

std::optional<std::string_view> http_field_block::find(std::string_view name) const& noexcept {
    return find_first_http_header(*this, name);
}

http_unique_field_lookup http_field_block::find_unique(std::string_view name) const& noexcept {
    return find_unique_http_header(*this, name);
}

void http_field_block::reserve(std::size_t entry_count) {
    entries_.reserve(entry_count);
}

void http_field_block::reserve(std::size_t entry_count, std::size_t storage_bytes_capacity) {
    // When both allocations can fail, keep the old directory (including
    // its charge) and borrowed text intact until the second one succeeds.
    if (entry_count > entries_.capacity() && storage_bytes_capacity > storage_.capacity()) {
        std::vector<field_ends> grown;
        grown.reserve(entry_count);
        grown.assign(entries_.begin(), entries_.end());
        storage_.reserve(storage_bytes_capacity);
        entries_.swap(grown);
    } else {
        entries_.reserve(entry_count);
        storage_.reserve(storage_bytes_capacity);
    }
}

void http_field_block::append(std::string_view name, std::string_view value) {
    const auto remaining = storage_.max_size() - storage_.size();
    if (name.size() > remaining || value.size() > remaining - name.size()) {
        throw std::length_error("HTTP field block exceeds storage limit");
    }
    const auto name_end = storage_.size() + name.size();
    const auto added = name.size() + value.size();
    if (!detail::address_within_closed_range(name.data(), storage_.data(), storage_.size()) && !detail::address_within_closed_range(value.data(), storage_.data(), storage_.size())) {
        detail::http_field_block_access::reserve_append(*this, 1, added);
        detail::http_field_block_access::append_reserved(*this, name, value);
        return;
    }

    // Either slice can include the old terminator, overwritten by the first append.
    const detail::http_append_text_source name_source(name, storage_);
    const detail::http_append_text_source value_source(value, storage_);
    detail::http_field_block_access::reserve_append(*this, 1, added);
    name_source.append(storage_);
    value_source.append(storage_);
    entries_.push_back({name_end, storage_.size()});
}

void http_field_block::append_lowercase(std::string_view name, std::string_view value) {
    const auto start = storage_.size();
    const auto length = name.size();
    append(name, value);
    detail::http_ascii_lowercase_in_place(storage_.data() + start, length);
}

bool operator==(const http_field_block& left, const http_field_block& right) noexcept {
    return left.entries_ == right.entries_ && left.storage_ == right.storage_;
}

}  // namespace ruvia

namespace ruvia::detail {

bool is_valid_long_http_field_value_bytes(const char* data, std::size_t size) noexcept {
    return http_field_value_prefix_size({data, size}) == size;
}

}  // namespace ruvia::detail
