#include "ruvia/http_header.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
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

#include "fields/http_field_kind.h"
#include "fields/http_field_text.h"
#include "message/http_message_access.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_response.h"

namespace ruvia::detail {

namespace {

constexpr http_field_classification extension_field{};

// One spelling authority for lookup, emission and compression policy.
using use = http_header_use;
constexpr auto http_field_definitions = std::to_array<http_field_classification>({
    {"te", http_field_kind::te, use::request},
    {"age", http_field_kind::other, use::response, response_header_age},
    {"via", http_field_kind::via},
    {"date", http_field_kind::date, use::both, response_header_date},
    {"etag", http_field_kind::etag, use::both, response_header_etag},
    {"from", http_field_kind::from, use::request},
    {"host", http_field_kind::host, use::request},
    {"link", http_field_kind::link},
    {"vary", http_field_kind::other, use::response, response_header_vary},
    {"allow", http_field_kind::other, use::response, response_header_allow},
    {"range", http_field_kind::range, use::request},
    {"accept", http_field_kind::accept, use::both, response_header_accept},
    {"cookie", http_field_kind::cookie, use::request},
    {"expect", http_field_kind::expect, use::request},
    {"origin", http_field_kind::origin, use::request},
    {"server", http_field_kind::other, use::response, response_header_server},
    {"alt-svc", http_field_kind::alt_svc, use::response},
    {"expires", http_field_kind::other, use::response, response_header_expires},
    {"referer", http_field_kind::referer, use::request},
    {"trailer", http_field_kind::trailer, use::both, response_header_trailer},
    {"upgrade", http_field_kind::upgrade, use::both, response_header_upgrade},
    {"alt-used", http_field_kind::alt_used, use::request},
    {"if-match", http_field_kind::if_match, use::request},
    {"if-range", http_field_kind::if_range, use::request},
    {"location", http_field_kind::other, use::response, response_header_location},
    {"priority", http_field_kind::priority},
    {"forwarded", http_field_kind::forwarded, use::request},
    {"connection", http_field_kind::connection, use::both, response_header_connection},
    {"early-data", http_field_kind::early_data, use::request},
    {"keep-alive", http_field_kind::other, use::both, response_header_keep_alive},
    {"set-cookie", http_field_kind::other, use::response, response_header_set_cookie},
    {"user-agent", http_field_kind::user_agent, use::request},
    {"repr-digest", http_field_kind::repr_digest},
    {"retry-after", http_field_kind::other, use::response, response_header_retry_after},
    {"accept-patch", http_field_kind::accept_patch, use::response},
    {"accept-query", http_field_kind::accept_query, use::response},
    {"content-type", http_field_kind::content_type, use::both, response_header_content_type},
    {"max-forwards", http_field_kind::max_forwards, use::request},
    {"accept-ranges", http_field_kind::other, use::response, response_header_accept_ranges},
    {"authorization", http_field_kind::authorization, use::request},
    {"cache-control", http_field_kind::cache_control, use::both, response_header_cache_control},
    {"content-range", http_field_kind::content_range, use::both, response_header_content_range},
    {"if-none-match", http_field_kind::if_none_match, use::request},
    {"last-modified", http_field_kind::last_modified, use::both, response_header_last_modified},
    {"accept-charset", http_field_kind::accept_charset, use::request},
    {"content-digest", http_field_kind::content_digest},
    {"content-length", http_field_kind::content_length, use::both, response_header_content_length},
    {"accept-encoding", http_field_kind::accept_encoding, use::both, response_header_accept_encoding},
    {"accept-language", http_field_kind::accept_language, use::request},
    {"x-forwarded-for", http_field_kind::x_forwarded_for},
    {"capsule-protocol", http_field_kind::capsule_protocol, use::both, response_header_capsule_protocol},
    {"content-encoding", http_field_kind::content_encoding, use::both, response_header_content_encoding},
    {"content-language", http_field_kind::content_language},
    {"content-location", http_field_kind::content_location},
    {"proxy-connection", http_field_kind::other, use::both, response_header_proxy_connection},
    {"want-repr-digest", http_field_kind::want_repr_digest},
    {"www-authenticate", http_field_kind::other, use::response},
    {"cdn-cache-control", http_field_kind::cdn_cache_control, use::response},
    {"if-modified-since", http_field_kind::if_modified_since, use::request},
    {"sec-websocket-key", http_field_kind::sec_websocket_key, use::request},
    {"transfer-encoding", http_field_kind::transfer_encoding, use::both, response_header_transfer_encoding},
    {"x-forwarded-proto", http_field_kind::x_forwarded_proto},
    {"proxy-authenticate", http_field_kind::other, use::response},
    {"authentication-info", http_field_kind::authentication_info, use::response},
    {"content-disposition", http_field_kind::other, use::response},
    {"if-unmodified-since", http_field_kind::if_unmodified_since, use::request},
    {"proxy-authorization", http_field_kind::proxy_authorization, use::request},
    {"want-content-digest", http_field_kind::want_content_digest},
    {"sec-websocket-accept", http_field_kind::other, use::response},
    {"sec-websocket-version", http_field_kind::sec_websocket_version},
    {"access-control-max-age", http_field_kind::other, use::response, response_header_access_control_max_age},
    {"sec-websocket-protocol", http_field_kind::sec_websocket_protocol},
    {"sec-websocket-extensions", http_field_kind::sec_websocket_extensions},
    {"proxy-authentication-info", http_field_kind::proxy_authentication_info, use::response},
    {"access-control-allow-origin", http_field_kind::other, use::response, response_header_access_control_allow_origin},
    {"access-control-allow-headers", http_field_kind::other, use::response, response_header_access_control_allow_headers},
    {"access-control-allow-methods", http_field_kind::other, use::response, response_header_access_control_allow_methods},
    {"access-control-expose-headers", http_field_kind::other, use::response, response_header_access_control_expose_headers},
    {"access-control-request-method", http_field_kind::access_control_request_method, use::request},
    {"access-control-request-headers", http_field_kind::access_control_request_headers, use::request},
    {"access-control-allow-credentials", http_field_kind::other, use::response, response_header_access_control_allow_credentials},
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
    static_assert(http_field_definitions.size() <= UINT8_MAX);
    std::array<std::uint8_t, http_field_definitions.back().name_.size() + 2> offsets{};
    std::uint8_t index = 0;
    for (std::size_t length = 0; length < offsets.size(); ++length) {
        while (index < std::size(http_field_definitions) && http_field_definitions[index].name_.size() < length) {
            ++index;
        }
        offsets[length] = index;
    }
    return offsets;
}();

constexpr auto response_field_indices = [] {
    std::array<std::uint8_t, std::bit_width(last_response_header_bit)> indices{};
    for (std::uint8_t i = 0; i < http_field_definitions.size(); ++i) {
        if (const auto bit = http_field_definitions[i].response_bit_; bit != 0) {
            indices[std::countr_zero(bit)] = i;
        }
    }
    return indices;
}();

static_assert([] {
    for (std::size_t slot = 0; slot < response_field_indices.size(); ++slot) {
        if (http_field_definitions[response_field_indices[slot]].response_bit_ != (1U << slot)) {
            return false;
        }
    }
    return true;
}());

enum class field_spelling : std::uint8_t { case_insensitive,
    lowercase };

[[nodiscard]] inline const http_field_classification& lookup_field(std::string_view name, field_spelling spelling) noexcept {
    if (name.empty() || name.size() >= http_field_length_offsets.size() - 1) {
        return extension_field;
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
            return field;
        }
    }
    return extension_field;
}

}  // namespace

const http_field_classification& classify_http_field_name(std::string_view name) noexcept {
    return lookup_field(name, field_spelling::case_insensitive);
}

const http_field_classification* parse_binary_field_name(std::string_view name) noexcept {
    // An exact match proves token syntax and lowercase at once. Only an
    // extension name still needs a byte scan (RFC 9113 §8.2.1 / RFC 9114 §4.2).
    const auto& field = lookup_field(name, field_spelling::lowercase);
    return !field.name_.empty() || valid_binary_token(name) ? &field : nullptr;
}

const http_field_classification& response_known_header(std::uint32_t bit) noexcept {
    assert(std::has_single_bit(bit) && bit <= last_response_header_bit);
    return http_field_definitions[response_field_indices[std::countr_zero(bit)]];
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

editable_http_headers::editable_http_headers(http_response& response) noexcept :
    editable_http_headers(response.headers_) {}

http_header_range_view editable_http_headers::headers() const noexcept {
    // The view cannot be moved: each branch returns a prvalue.
    if (const auto* const lines = std::get_if<std::vector<http_header>*>(&target_)) {
        return http_header_range_view(**lines);
    }
    return http_header_range_view(*std::get<http_response_headers*>(target_));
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
    std::get<http_response_headers*>(target_)->remove_headers_if(context, matches);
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
    if (auto* const block = std::get_if<http_response_headers*>(&target_)) {
        auto candidate = (*block)->clone(additional_fields);
        edit(callable, candidate);
        (*block)->commit(std::move(candidate));
        return;
    }
    auto& lines = *std::get<std::vector<http_header>*>(target_);
    if (additional_fields > lines.max_size() - lines.size()) {
        throw std::length_error("HTTP header vector transaction exceeds max_size");
    }
    std::vector<http_header> candidate;
    candidate.reserve(lines.size() + additional_fields);
    candidate.insert(candidate.end(), lines.begin(), lines.end());
    edit(callable, candidate);
    lines.swap(candidate);
}

std::optional<std::string_view> http_header_block::find(std::string_view name) const& noexcept {
    return find_first_http_header(*this, name);
}

http_unique_field_lookup http_header_block::find_unique(std::string_view name) const& noexcept {
    return find_unique_http_header(*this, name);
}

void http_header_block::reserve(std::size_t entry_count) {
    entries_.reserve(entry_count);
}

void http_header_block::reserve(std::size_t entry_count, std::size_t storage_bytes_capacity) {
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

void http_header_block::append(std::string_view name, std::string_view value) {
    const auto remaining = storage_.max_size() - storage_.size();
    if (name.size() > remaining || value.size() > remaining - name.size()) {
        throw std::length_error("HTTP field block exceeds storage limit");
    }
    const auto name_end = storage_.size() + name.size();
    const auto added = name.size() + value.size();
    if (!detail::address_within_closed_range(name.data(), storage_.data(), storage_.size()) && !detail::address_within_closed_range(value.data(), storage_.data(), storage_.size())) {
        detail::http_header_block_access::reserve_append(*this, 1, added);
        detail::http_header_block_access::append_reserved(*this, name, value);
        return;
    }

    // Either slice can include the old terminator, overwritten by the first append.
    const detail::http_append_text_source name_source(name, storage_);
    const detail::http_append_text_source value_source(value, storage_);
    detail::http_header_block_access::reserve_append(*this, 1, added);
    name_source.append(storage_);
    value_source.append(storage_);
    entries_.push_back({name_end, storage_.size()});
}

void http_header_block::append(http_header_view field) {
    append(field.name(), field.value());
    entries_.back().forwarded_ = field.forwarded();
}

void http_header_block::forward(std::string_view name, std::string_view value) {
    append(http_header_view::forward(name, value));
}

void http_header_block::replace_at(std::size_t index, std::string_view name, std::string_view value) {
    auto& entry = entries_.at(index);
    const auto start = index == 0 ? 0 : entries_[index - 1].value_end_;
    const auto old_size = entry.value_end_ - start;
    const auto remaining = storage_.max_size() - (storage_.size() - old_size);
    if (name.size() > remaining || value.size() > remaining - name.size()) {
        throw std::length_error("HTTP field block exceeds storage limit");
    }
    const auto new_size = name.size() + value.size();
    if (detail::address_within_closed_range(name.data(), storage_.data(), storage_.size()) || detail::address_within_closed_range(value.data(), storage_.data(), storage_.size())) {
        // Either input may straddle the replacement or borrow the shifted suffix.
        std::string replacement;
        replacement.reserve(new_size);
        replacement.append(name).append(value);
        storage_.replace(start, old_size, replacement);
    } else {
        if (new_size != old_size) {
            storage_.replace(start, old_size, new_size, '\0');
        }
        name.copy(storage_.data() + start, name.size());
        value.copy(storage_.data() + start + name.size(), value.size());
    }
    entry = {start + name.size(), start + new_size};
    if (new_size != old_size) {
        for (auto i = index + 1; i < size(); ++i) {
            auto& next = entries_[i];
            next.name_end_ = next.name_end_ - old_size + new_size;
            next.value_end_ = next.value_end_ - old_size + new_size;
        }
    }
}

void http_header_block::set(std::string_view name, std::string_view value) {
    for (std::size_t i = 0; i < size(); ++i) {
        if (http_ascii_equals_ignore_case((*this)[i].name(), name)) {
            replace_at(i, name, value);
            // The retained name precedes every byte shifted by compaction.
            erase_if_from(i + 1, [key = (*this)[i].name()](http_header_view field) noexcept {
                return http_ascii_equals_ignore_case(field.name(), key);
            });
            return;
        }
    }
    append(name, value);
}

void http_header_block::erase(std::string_view name) {
    std::string owned;
    if (detail::address_within_closed_range(name.data(), storage_.data(), storage_.size())) {
        owned.assign(name);
        name = owned;
    }
    erase_if([name](http_header_view field) noexcept {
        return http_ascii_equals_ignore_case(field.name(), name);
    });
}

void http_header_block::append_lowercase(std::string_view name, std::string_view value) {
    const auto start = storage_.size();
    const auto length = name.size();
    append(name, value);
    detail::http_ascii_lowercase_in_place(storage_.data() + start, length);
}

bool operator==(const http_header_block& left, const http_header_block& right) noexcept {
    return left.entries_ == right.entries_ && left.storage_ == right.storage_;
}

}  // namespace ruvia
