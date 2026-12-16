#include <algorithm>
#include <array>
#include <bitset>
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include "context_access.h"
#include "request_cookie.h"
#include "request_negotiation.h"
#include "route_table.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/context.h"
#include "ruvia/crypto.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_error.h"
#include "ruvia/http_header.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_request.h"
#include "ruvia/url_encoding.h"

namespace ruvia {

namespace detail {

namespace {

// The request target has already been validated. Raw '&' and '=' never
// split a percent triplet, so both lookup and materialization can consume it whole.
[[nodiscard]] char consume_query_byte(std::string_view& input) noexcept {
    const auto byte = input.front();
    if (byte != '%') {
        input.remove_prefix(1);
        return byte == '+' ? ' ' : byte;
    }
    static constexpr auto hex = [] {
        std::array<unsigned char, 128> digits{};
        for (std::size_t i = 0; i < digits.size(); ++i) {
            digits[i] = static_cast<unsigned char>(decode_hex_nibble(static_cast<char>(i)));
        }
        return digits;
    }();
    const auto high = hex[static_cast<unsigned char>(input[1])];
    const auto low = hex[static_cast<unsigned char>(input[2])];
    input.remove_prefix(3);
    return static_cast<char>((high << 4) | low);
}

[[nodiscard]] bool form_query_name_matches(std::string_view raw_name, std::string_view name) noexcept {
    if (raw_name.size() < name.size()) {
        return false;
    }
    for (const char byte : name) {
        if (raw_name.empty() || consume_query_byte(raw_name) != byte) {
            return false;
        }
    }
    return raw_name.empty();
}

// A missing literal byte rules out the key only if it cannot be encoded.
// When the first byte already matches, probe the other end of the key.
[[nodiscard]] bool query_may_contain(std::string_view raw_query, std::string_view name) noexcept {
    if (name.empty() || raw_query.front() == '%') {
        return true;
    }
    const char probe = raw_query.front() == name.front() ? name.back() : name.front();
    return raw_query.find(probe) != std::string_view::npos || raw_query.find('%') != std::string_view::npos || (probe == ' ' && raw_query.find('+') != std::string_view::npos);
}

enum class query_lookup { first,
    unique };

// All sparse lookups count the same nonempty wire pairs as enumeration.
template <typename visitor_type>
bool visit_query_matches(std::string_view raw_query, std::string_view name, const visitor_type& visit) {
    constexpr std::size_t probe_threshold = 64;
    if (raw_query.size() >= probe_threshold && !query_may_contain(raw_query, name)) {
        return true;
    }
    std::size_t index = 0;
    return visit_url_encoded_pairs(raw_query, [&](std::string_view key, std::string_view value) {
        const auto current = index++;
        return !form_query_name_matches(key, name) || visit(current, key, value);
    });
}

// The private permutation groups by length before comparing key bytes.
[[nodiscard]] std::strong_ordering compare_query_names(std::string_view left, std::string_view right) noexcept {
    return left.size() == right.size() ? left <=> right : left.size() <=> right.size();
}

[[nodiscard]] bool query_name_less(std::string_view left, std::string_view right) noexcept {
    return compare_query_names(left, right) < 0;
}

// Literal slices borrow the wire. Only percent triplets shrink.
[[nodiscard]] std::size_t query_decode_bytes(std::string_view input) noexcept {
    std::size_t escapes = 0;
    bool plus = false;
    for (const char byte : input) {
        escapes += static_cast<std::size_t>(byte == '%');
        plus |= byte == '+';
    }
    return plus || escapes != 0 ? input.size() - 2 * escapes : 0;
}

[[nodiscard]] http_unique_field_lookup lookup_query(std::string_view raw_query, std::string_view name, context_request_storage& storage, query_lookup mode) {
    auto& cache = storage.query_;
    if (cache) {
        if (const auto group = cache->cached_values(name)) {
            if (group->empty()) {
                return {};
            }
            if (mode == query_lookup::unique && group->size() != 1) {
                return {.status_ = unique_lookup_status::repeated, .value_ = {}};
            }
            return {.status_ = unique_lookup_status::found, .value_ = group->front()};
        }
        if (const auto* fields = cache->materialized()) {
            if (mode == query_lookup::unique) {
                return fields->unique(name);
            }
            if (const auto value = fields->get(name)) {
                return {.status_ = unique_lookup_status::found, .value_ = *value};
            }
            return {};
        }
    }

    http_unique_field_lookup field;
    std::size_t index = 0;
    // Resolve multiplicity first: a repeated unique lookup never decodes a value.
    visit_query_matches(raw_query, name, [&](std::size_t current, std::string_view, std::string_view value) noexcept {
        field.add_occurrence(value);
        index = current;
        return mode == query_lookup::unique && field.status_ != unique_lookup_status::repeated;
    });
    if (field.status_ == unique_lookup_status::found) {
        if (const auto bytes = query_decode_bytes(field.value_)) {
            field.value_ = (cache ? *cache : cache.emplace()).decode_value(raw_query, index, field.value_, bytes);
        }
    }
    return field;
}

[[nodiscard]] std::size_t query_field_count(std::string_view raw_query) noexcept {
    // Count nonempty segments, not separators: "&&" cannot inflate the reservation.
    std::size_t pair_count = !raw_query.empty() && raw_query.front() != '&';
    // Skip long runs of text with find; count nearby separators in one pass.
    constexpr std::size_t scan_window = 64;
    auto remaining = raw_query;
    while (remaining.size() > 1) {
        const auto first = remaining.find('&');
        if (first == std::string_view::npos) {
            break;
        }
        remaining.remove_prefix(first);
        const auto count = (std::min)(remaining.size() - 1, scan_window);
        for (std::size_t i = 0; i < count; ++i) {
            pair_count += static_cast<std::size_t>(remaining[i] == '&') & static_cast<std::size_t>(remaining[i + 1] != '&');
        }
        remaining.remove_prefix(count);
    }
    return pair_count;
}

[[nodiscard]] std::string_view decode_query_component(std::string_view input, char*& cursor) noexcept {
    const auto* begin = cursor;
    while (!input.empty()) {
        *cursor++ = consume_query_byte(input);
    }
    return {begin, cursor};
}

}  // namespace

char* request_query_cache::reserve_decoded(std::size_t size, std::unique_ptr<char[]>& spill) {
    auto& used = std::get<sparse_fields>(fields_).inline_used_;
    if (size > inline_bytes_.size() - used) {
        spill = std::make_unique_for_overwrite<char[]>(size);
        return spill.get();
    }
    auto* const start = inline_bytes_.data() + used;
    used += size;
    return start;
}

std::string_view request_query_cache::decode_value(std::string_view raw_query, std::size_t index, std::string_view value, std::size_t bytes) & {
    auto& sparse = std::get<sparse_fields>(fields_);
    if (sparse.decoded_index_ != std::string_view::npos) {
        return sparse.decoded_index_ == index ? sparse.decoded_value_ : fields(raw_query)[index].value();
    }
    auto* cursor = reserve_decoded(bytes, scalar_bytes_);
    sparse.decoded_index_ = index;
    sparse.decoded_value_ = decode_query_component(value, cursor);
    return sparse.decoded_value_;
}

const request_name_value_list& request_query_cache::fields(std::string_view raw_query) & {
    if (const auto* list = materialized()) {
        return *list;
    }
    const auto& sparse = std::get<sparse_fields>(fields_);
    const auto decoded_index = sparse.decoded_index_;
    std::unique_ptr<char[]> bytes;
    std::vector<http_header_view> fields;
    const auto pair_count = query_field_count(raw_query);
    fields.reserve(pair_count);
    // For short lists, inspecting components directly is cheaper than
    // probing the whole query before splitting it.
    constexpr std::size_t probe_threshold = 4;
    const bool measure_components = pair_count < probe_threshold || raw_query.find('%') != std::string_view::npos || raw_query.find('+') != std::string_view::npos;
    std::size_t capacity = 0;
    std::size_t first_encoded = 0;
    std::size_t end_encoded = 0;
    const auto measure = [&](std::string_view input) noexcept {
        if (const auto size = query_decode_bytes(input)) {
            if (capacity == 0) {
                first_encoded = fields.size();
            }
            end_encoded = fields.size() + 1;
            capacity += size;
        }
    };
    (void)visit_url_encoded_pairs(raw_query, [&](std::string_view key, std::string_view value) {
        if (measure_components) {
            measure(key);
            if (fields.size() == decoded_index) {
                value = sparse.decoded_value_;
            } else {
                measure(value);
            }
        }
        fields.emplace_back(key, value);
    });
    if (capacity != 0) {
        auto* cursor = reserve_decoded(capacity - sparse.group_bytes_, bytes);
        const auto decode_form = [&](std::string_view input) noexcept {
            return has_url_encoding(input, url_decode_mode::form) ? decode_query_component(input, cursor) : input;
        };
        // Start at each selected group's first occurrence, even if literal.
        // Its views are already decoded and must never be interpreted as wire.
        std::span<const std::string_view> first;
        std::span<const std::string_view> second;
        if (sparse.group_bytes_ != 0) {
            first = first_.view();
            first_encoded = (std::min)(first_encoded, first_.first_field_);
            if (more_) {
                second = more_->second_.view();
                first_encoded = (std::min)(first_encoded, more_->second_.first_field_);
            }
        }
        for (std::size_t i = first_encoded; i < end_encoded; ++i) {
            auto& field = fields[i];
            const auto key = decode_form(field.name());
            const auto reuse = [&](const value_group& group, std::span<const std::string_view>& pending) {
                if (pending.empty() || i < group.first_field_ || (i != group.first_field_ && key != fields[group.first_field_].name())) {
                    return false;
                }
                field = http_header_view{key, pending.front()};
                pending = pending.subspan(1);
                return true;
            };
            if (!reuse(first_, first) && !(more_ && reuse(more_->second_, second))) {
                field = http_header_view{key, i == decoded_index ? field.value() : decode_form(field.value())};
            }
        }
    }
    return fields_.emplace<expanded_fields>(std::move(bytes), request_name_value_list_access::make(std::move(fields))).list_;
}

std::span<const std::string_view> request_query_cache::value_group::view() const& noexcept {
    if (const auto* single = std::get_if<std::string_view>(&items_)) {
        return {single, 1};
    }
    if (const auto* pair = std::get_if<value_pair>(&items_)) {
        return *pair;
    }
    return std::get<std::vector<std::string_view>>(items_);
}

std::optional<std::span<const std::string_view>> request_query_cache::cached_values(std::string_view name) const& noexcept {
    if (first_.first_field_ == std::string_view::npos) {
        return std::nullopt;
    }
    if (const auto* sparse = std::get_if<sparse_fields>(&fields_)) {
        if (form_query_name_matches(sparse->first_name_, name)) {
            return first_.view();
        }
        if (more_ && form_query_name_matches(std::get<std::string_view>(more_->remaining_), name)) {
            return more_->second_.view();
        }
        return std::nullopt;
    }

    const auto fields = std::get<expanded_fields>(fields_).list_.entries();
    if (fields[first_.first_field_].name() == name) {
        return first_.view();
    }
    if (!more_) {
        return std::nullopt;
    }
    if (fields[more_->second_.first_field_].name() == name) {
        return more_->second_.view();
    }
    if (const auto* single = std::get_if<single_field>(&more_->remaining_)) {
        return std::span(&single->value_, fields[single->index_].name() == name ? 1U : 0U);
    }
    if (const auto* index = std::get_if<value_index>(&more_->remaining_)) {
        return indexed_values(*index, fields, name);
    }
    return std::nullopt;
}

std::span<const std::string_view> request_query_cache::collect_group(std::string_view raw_query, std::string_view name) & {
    // Gather wire views before publishing any pointers. The key always
    // borrows the request, never the caller's lookup argument.
    std::array<std::string_view, 16> prefix;
    std::size_t count = 0;
    std::size_t first_field = 0;
    std::string_view first_name;
    std::vector<std::string_view> overflow;
    std::size_t bytes = 0;
    bool all_encoded = true;
    auto* const sparse = std::get_if<sparse_fields>(&fields_);
    const auto collect = [&](std::size_t index, std::string_view key, std::string_view value) {
        if (count == 0) {
            first_field = index;
            first_name = key;
        }
        if (sparse && index != sparse->decoded_index_) {
            const auto size = query_decode_bytes(value);
            bytes += size;
            all_encoded &= size != 0;
        }
        if (count < prefix.size()) {
            prefix[count] = value;
        } else {
            if (count == prefix.size()) {
                constexpr std::size_t max_reserve = 4096 / sizeof(std::string_view);
                const auto remaining = sparse
                    ? query_field_count(raw_query.substr(static_cast<std::size_t>(key.data() - raw_query.data())))
                    : std::get<expanded_fields>(fields_).list_.size() - index;
                overflow.reserve((std::min)(max_reserve, count + remaining));
                overflow.assign(prefix.begin(), prefix.end());
            }
            overflow.push_back(value);
        }
        ++count;
        return true;
    };
    if (sparse) {
        visit_query_matches(raw_query, name, collect);
    } else {
        const auto fields = std::get<expanded_fields>(fields_).list_.entries();
        for (std::size_t i = 0; i < fields.size(); ++i) {
            if (fields[i].name() == name) {
                collect(i, fields[i].name(), fields[i].value());
            }
        }
    }
    if (count == 0) {
        return {};
    }
    if (count > 2 && count <= prefix.size()) {
        overflow.assign(prefix.data(), prefix.data() + count);
    }

    std::unique_ptr<additional_groups> more;
    if (first_.first_field_ != std::string_view::npos) {
        more = std::make_unique<additional_groups>();
        more->remaining_ = first_name;
    }
    auto& group = more ? more->second_ : first_;
    if (sparse) {
        auto values = count <= 2 ? std::span(prefix).first(count) : std::span(overflow);
        if (sparse->decoded_index_ == first_field) {
            values.front() = sparse->decoded_value_;
            values = values.subspan(1);
        }
        if (bytes != 0) {
            auto* cursor = reserve_decoded(bytes, group.bytes_);
            for (auto& value : values) {
                if (all_encoded || has_url_encoding(value, url_decode_mode::form)) {
                    value = decode_query_component(value, cursor);
                }
            }
            sparse->group_bytes_ += bytes;
        }
        if (!more) {
            sparse->first_name_ = first_name;
        }
    }
    // All allocations have succeeded. Publish into address-stable storage.
    if (more) {
        more_ = std::move(more);
    }
    group.first_field_ = first_field;
    if (count == 1) {
        return {&group.items_.emplace<std::string_view>(prefix.front()), 1};
    }
    if (count == 2) {
        return group.items_.emplace<value_pair>(value_pair{prefix[0], prefix[1]});
    }
    return group.items_.emplace<std::vector<std::string_view>>(std::move(overflow));
}

const request_query_cache::value_index& request_query_cache::index_remaining_values(std::span<const http_header_view> fields, std::size_t remaining) & {
    const auto& second = more_->second_;
    value_index index;
    index.values_ = std::make_unique_for_overwrite<std::string_view[]>(remaining);
    if (std::ranges::is_sorted(fields, {}, &http_header_view::name)) {
        // Both selected groups are contiguous. Skip their runs in wire order.
        std::size_t out = 0;
        for (std::size_t i = 0; i < fields.size();) {
            if (i == first_.first_field_) {
                i += first_.view().size();
            } else if (i == second.first_field_) {
                i += second.view().size();
            } else {
                index.values_[out++] = fields[i++].value();
            }
        }
    } else {
        index.order_ = std::make_unique_for_overwrite<std::size_t[]>(remaining);
        const auto key = [fields](std::size_t position) noexcept {
            return fields[position].name();
        };
        const auto first_name = key(first_.first_field_);
        const auto second_name = key(second.first_field_);
        std::size_t count = 0;
        for (std::size_t i = 0; i < fields.size(); ++i) {
            if (key(i) != first_name && key(i) != second_name) {
                index.order_[count++] = i;
            }
        }
        const std::span indices(index.order_.get(), remaining);
        if (!std::ranges::is_sorted(indices, query_name_less, key)) {
            std::ranges::sort(indices, [key](std::size_t left, std::size_t right) noexcept {
                const auto comparison = compare_query_names(key(left), key(right));
                return comparison == 0 ? left < right : comparison < 0;
            });
        }
        for (std::size_t i = 0; i < remaining; ++i) {
            index.values_[i] = fields[indices[i]].value();
        }
    }
    return more_->remaining_.emplace<value_index>(std::move(index));
}

std::span<const std::string_view> request_query_cache::indexed_values(const value_index& index, std::span<const http_header_view> fields, std::string_view name) const& noexcept {
    const auto& second = more_->second_;
    const auto first_size = first_.view().size();
    const auto second_size = second.view().size();
    if (index.order_) {
        const std::span order(index.order_.get(), fields.size() - first_size - second_size);
        const auto range = std::ranges::equal_range(order, name, query_name_less, [fields](std::size_t i) noexcept {
            return fields[i].name();
        });
        return {index.values_.get() + (range.begin() - order.begin()), range.size()};
    }
    const auto range = std::ranges::equal_range(fields, name, {}, &http_header_view::name);
    const auto begin = static_cast<std::size_t>(range.begin() - fields.begin());
    const auto skip = (begin > first_.first_field_ ? first_size : 0) + (begin > second.first_field_ ? second_size : 0);
    return {index.values_.get() + (begin - skip), range.size()};
}

std::span<const std::string_view> request_query_cache::values(std::string_view raw_query, std::string_view name) & {
    if (first_.first_field_ == std::string_view::npos) {
        return collect_group(raw_query, name);
    }
    if (const auto group = cached_values(name)) {
        return *group;
    }
    if (!more_) {
        return collect_group(raw_query, name);
    }
    // A miss must not decode unrelated fields or build a sorted index.
    std::size_t match = 0;
    if (const auto* list = materialized()) {
        const auto it = std::ranges::find(*list, name, &http_header_view::name);
        if (it == list->end()) {
            return {};
        }
        match = static_cast<std::size_t>(it - list->begin());
    } else if (visit_query_matches(raw_query, name, [&match](std::size_t index, std::string_view, std::string_view) noexcept {
        match = index;
        return false;
    })) {
        return {};
    }
    const auto entries = fields(raw_query).entries();
    const auto remaining = entries.size() - first_.view().size() - more_->second_.view().size();
    if (remaining == 1) {
        auto& single = more_->remaining_.emplace<single_field>(match, entries[match].value());
        return {&single.value_, 1};
    }
    return indexed_values(index_remaining_values(entries, remaining), entries, name);
}

}  // namespace detail

namespace {

[[nodiscard]] const request_name_value_list& empty_request_fields() noexcept {
    static const request_name_value_list empty = detail::request_name_value_list_access::make();
    return empty;
}

// Validate all captures together, including a wildcard not selected by the
// caller. Only multiple escaped values need descriptors to delimit their bytes.
[[nodiscard]] bool decode_route_params(std::span<const std::string_view> names, std::span<const std::string_view> values, detail::context_request_storage& storage) {
    auto& cache = storage.route_params_;
    std::bitset<detail::max_route_params> encoded;
    std::size_t capacity = 0;
    std::size_t decoded_index = values.size();
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (has_url_encoding(values[i], url_decode_mode::percent)) {
            encoded.set(i);
            decoded_index = i;
            // Captures are disjoint slices of the same request path.
            capacity += values[i].size();
        }
    }
    if (capacity == 0) {
        cache.emplace<std::size_t>(values.size());
        return true;
    }
    const bool multiple = encoded.count() > 1;
    auto fields = detail::request_name_value_list_access::make();
    if (multiple) {
        detail::request_name_value_list_access::reserve(fields, values.size());
    }
    auto& bytes = storage.decoded_route_params_;
    bytes.resize(capacity);
    std::size_t cursor = 0;
    for (std::size_t i = 0; i < values.size(); ++i) {
        auto value = values[i];
        if (encoded[i]) {
            const auto out = std::span<char>(bytes).subspan(cursor);
            const auto size = decode_url_bytes(value, out, names[i] == "*" ? url_decode_mode::path : url_decode_mode::percent);
            if (!size) {
                bytes.clear();
                cache.emplace<detail::route_param_status>(detail::route_param_status::invalid);
                return false;
            }
            value = std::string_view(out.data(), *size);
            cursor += *size;
        }
        if (multiple) {
            detail::request_name_value_list_access::push_back(fields, http_header_view{names[i], value});
        }
    }
    if (multiple) {
        cache.emplace<request_name_value_list>(std::move(fields));
    } else {
        bytes.resize(cursor);
        cache.emplace<std::size_t>(decoded_index);
    }
    return true;
}

// The route binding supplies two parallel spans. Keep the current binding
// separate from the request-owned bytes that survive materialization.
struct route_param_view final {
    std::span<const std::string_view> names_;
    std::span<const std::string_view> values_;
    detail::context_request_storage& storage_;

    [[nodiscard]] bool prepare() const {
        const auto* status = std::get_if<detail::route_param_status>(&storage_.route_params_);
        return !status || (*status == detail::route_param_status::unread && decode_route_params(names_, values_, storage_));
    }

    [[nodiscard]] std::string_view value_at(std::size_t index) const noexcept {
        if (const auto* decoded = std::get_if<std::size_t>(&storage_.route_params_)) {
            return index == *decoded ? std::string_view(storage_.decoded_route_params_) : values_[index];
        }
        return std::get<request_name_value_list>(storage_.route_params_)[index].value();
    }

    [[nodiscard]] std::optional<std::string_view> get(std::string_view name) const noexcept {
        for (std::size_t i = 0; i < names_.size(); ++i) {
            if (names_[i] == name) {
                return value_at(i);
            }
        }
        return std::nullopt;
    }
};

}  // namespace

request_name_value_list::request_name_value_list(request_name_value_list&& other) noexcept :
    owned_(std::move(other.owned_)),
    case_insensitive_(other.case_insensitive_) {
    items_ = owned_.empty() ? other.items_ : std::span<const http_header_view>(owned_);
    other.items_ = {};
}

request_name_value_list::request_name_value_list(std::vector<http_header_view> fields) noexcept :
    owned_(std::move(fields)),
    items_(owned_) {}

request_name_value_list::request_name_value_list(std::span<const http_header_view> headers) noexcept :
    items_(headers),
    case_insensitive_(true) {}

bool request_name_value_list::names_equal(std::string_view left, std::string_view right) const noexcept {
    return case_insensitive_ ? http_ascii_equals_ignore_case(left, right) : left == right;
}

std::optional<std::string_view> request_name_value_list::get(std::string_view name) const& noexcept {
    for (const auto& item : items_) {
        if (names_equal(item.name(), name)) {
            return item.value();
        }
    }
    return std::nullopt;
}

http_unique_field_lookup request_name_value_list::unique(std::string_view name) const& noexcept {
    http_unique_field_lookup result;
    for (const auto& item : items_) {
        if (names_equal(item.name(), name)) {
            result.add_occurrence(item.value());
            if (result.status_ == unique_lookup_status::repeated) {
                break;
            }
        }
    }
    return result;
}

std::size_t request_name_value_list::count(std::string_view name) const noexcept {
    std::size_t result_value = 0;
    for (const auto& item : items_) {
        if (names_equal(item.name(), name)) {
            ++result_value;
        }
    }
    return result_value;
}

void request_name_value_list::reserve(std::size_t count) {
    owned_.reserve(count);
    items_ = owned_;
}

void request_name_value_list::push_back(http_header_view value) {
    owned_.push_back(value);
    items_ = owned_;
}

std::string_view context_request::method() const noexcept {
    return context_->request_.method();
}

http_known_method context_request::known_method() const noexcept {
    return context_->request_.known_method();
}

std::string_view context_request::path() const noexcept {
    return context_->request_.path();
}

std::string_view context_request::scheme() const noexcept {
    return context_->request_.scheme();
}

std::string_view context_request::authority() const noexcept {
    return context_->request_.authority();
}

std::string_view context_request::target() const noexcept {
    return context_->request_.target();
}

http_protocol_version context_request::protocol_version() const noexcept {
    return context_->request_.protocol_version();
}

http_request_target_form context_request::target_form() const noexcept {
    return context_->request_.target_form();
}

std::string_view context_request::route_path() const noexcept {
    return context_->route_path_;
}

http_priority context_request::priority() const noexcept {
    if (const auto priority = context_->runtime_services().request_priority()) {
        return *priority;
    }
    const auto parsed_value = parse_http_priority(context_->request_.headers());
    return parsed_value ? parsed_value->request_priority() : http_priority{};
}

std::optional<std::string_view> context_request::header(std::string_view name) const {
    return context_->request_.header(name);
}

const request_name_value_list& context_request::header_fields() const {
    auto& cache = context_->request_storage().headers_;
    if (!cache) {
        cache.emplace(detail::request_name_value_list_access::borrow_headers(context_->request_.headers()));
    }
    return *cache;
}

const request_name_value_list& context_request::query_fields() const {
    const auto raw_query = context_->request_.query_string();
    if (raw_query.empty()) {
        return empty_request_fields();
    }
    auto& cache = context_->request_storage().query_;
    return (cache ? *cache : cache.emplace()).fields(raw_query);
}

std::optional<std::string_view> context_request::query(std::string_view name) const {
    const auto raw_query = context_->request_.query_string();
    if (raw_query.empty()) {
        return std::nullopt;
    }
    const auto result = detail::lookup_query(raw_query, name, context_->request_storage(), detail::query_lookup::first);
    return result.status_ == unique_lookup_status::found ? std::optional(result.value_) : std::nullopt;
}

std::span<const std::string_view> context_request::queries(std::string_view name) const {
    const auto raw_query = context_->request_.query_string();
    if (raw_query.empty()) {
        return {};
    }
    auto& cache = context_->request_storage().query_;
    return (cache ? *cache : cache.emplace()).values(raw_query, name);
}

http_unique_field_lookup context_request::unique_query(std::string_view name) const {
    const auto raw_query = context_->request_.query_string();
    if (raw_query.empty()) {
        return {};
    }
    return detail::lookup_query(raw_query, name, context_->request_storage(), detail::query_lookup::unique);
}

std::optional<std::string_view> context_request::cookie(std::string_view name) const {
    if (const auto& cache = context_->request_storage().cookies_) {
        return cache->get(name);
    }
    return context_->request_.cookie(name);
}

http_unique_field_lookup context_request::unique_cookie(std::string_view name) const {
    if (const auto& cache = context_->request_storage().cookies_) {
        return cache->unique(name);
    }
    return detail::unique_request_cookie(context_->request_, name);
}

http_unique_field_lookup context_request::unique_header(std::string_view name) const {
    return context_->request_.unique_header(name);
}

const request_name_value_list& context_request::cookie_fields() const {
    auto& cache = context_->request_storage().cookies_;
    if (cache) {
        return *cache;
    }
    return cache.emplace(detail::request_name_value_list_access::make(detail::request_cookie_fields(context_->request_)));
}

const request_name_value_list& context_request::param_fields() const {
    if (context_->param_count_ == 0) {
        return empty_request_fields();
    }
    auto& storage = context_->request_storage();
    const route_param_view params{{context_->param_names_, context_->param_count_}, {context_->param_values_, context_->param_count_}, storage};
    if (!params.prepare()) {
        throw http_protocol_error(http_status::bad_request, static_text{"invalid_param"}, "invalid route parameter");
    }
    if (const auto* fields = std::get_if<request_name_value_list>(&storage.route_params_)) {
        return *fields;
    }
    auto fields = detail::request_name_value_list_access::make();
    detail::request_name_value_list_access::reserve(fields, params.values_.size());
    for (std::size_t i = 0; i < params.values_.size(); ++i) {
        detail::request_name_value_list_access::push_back(fields, http_header_view{params.names_[i], params.value_at(i)});
    }
    return storage.route_params_.emplace<request_name_value_list>(std::move(fields));
}

std::optional<std::string_view> context_request::param(std::string_view name) const {
    if (context_->param_count_ == 0) {
        return std::nullopt;
    }
    const route_param_view params{{context_->param_names_, context_->param_count_}, {context_->param_values_, context_->param_count_}, context_->request_storage()};
    if (!params.prepare()) {
        throw http_protocol_error(http_status::bad_request, static_text{"invalid_param"}, "invalid route parameter");
    }
    return params.get(name);
}

std::optional<std::string_view> context_request::negotiate(negotiable_field field, argument_list<std::string_view> offers) const noexcept {
    if (offers.empty()) {
        return std::nullopt;
    }
    switch (field) {
        case negotiable_field::media_type:
            return detail::negotiate_request_media_type(context_->request_, offers.span());
        case negotiable_field::encoding:
            return detail::negotiate_request_encoding(context_->request_, offers.span());
        case negotiable_field::language:
            return detail::negotiate_request_token(context_->request_, offers.span(), http_accept_token_match_mode::language_prefix);
        case negotiable_field::charset:
            return detail::negotiate_request_token(context_->request_, offers.span(), http_accept_token_match_mode::charset);
    }
    return std::nullopt;
}

namespace detail {

[[nodiscard]] std::optional<bool> parse_request_bool(std::string_view decoded) noexcept;

namespace {

[[nodiscard]] request_param_error make_request_param_error(request_param_error_code failure_code, std::string_view parameter_name, request_param_source source) {
    const std::string_view error_code = source == request_param_source::query ? "invalid_query" : "invalid_param";
    const std::string_view invalid_message = source == request_param_source::query ? "invalid query" : "invalid route parameter";
    return request_param_error(failure_code, std::string(parameter_name), std::string(error_code), std::string(invalid_message));
}

template <std::floating_point number_type>
[[nodiscard]] tl::expected<number_type, request_param_error> parse_request_floating_param_impl(std::string_view raw, std::string_view parameter_name, request_param_source source) {
    if (raw.empty()) {
        return tl::unexpected(make_request_param_error(request_param_error_code::invalid_value, parameter_name, source));
    }
    number_type value{};
    const auto* last = raw.data() + raw.size();
    const auto [end, error] = std::from_chars(raw.data(), last, value, std::chars_format::general);
    if (error == std::errc{} && end == last && std::isfinite(value)) {
        return value;
    }
    const auto failure_code = (error == std::errc::result_out_of_range && end == last) ? request_param_error_code::out_of_range : request_param_error_code::invalid_value;
    return tl::unexpected(make_request_param_error(failure_code, parameter_name, source));
}

}  // namespace

tl::expected<bool, request_param_error> parse_request_bool_param(std::string_view raw, std::string_view parameter_name, request_param_source source) {
    if (const auto parsed = parse_request_bool(raw)) {
        return *parsed;
    }
    return tl::unexpected(make_request_param_error(request_param_error_code::invalid_value, parameter_name, source));
}

tl::expected<std::int64_t, request_param_error> parse_request_signed_param(std::string_view raw, std::int64_t min_value, std::int64_t max_value, std::string_view parameter_name, request_param_source source) {
    if (raw.empty()) {
        return tl::unexpected(make_request_param_error(request_param_error_code::invalid_value, parameter_name, source));
    }
    std::int64_t value{};
    const auto* last = raw.data() + raw.size();
    const auto [end, error] = std::from_chars(raw.data(), last, value, 10);
    if (error == std::errc{} && end == last) {
        if (value >= min_value && value <= max_value) {
            return value;
        }
        return tl::unexpected(make_request_param_error(request_param_error_code::out_of_range, parameter_name, source));
    }
    const auto failure_code = (error == std::errc::result_out_of_range && end == last) ? request_param_error_code::out_of_range : request_param_error_code::invalid_value;
    return tl::unexpected(make_request_param_error(failure_code, parameter_name, source));
}

tl::expected<std::uint64_t, request_param_error> parse_request_unsigned_param(std::string_view raw, std::uint64_t max_value, std::string_view parameter_name, request_param_source source) {
    if (raw.empty()) {
        return tl::unexpected(make_request_param_error(request_param_error_code::invalid_value, parameter_name, source));
    }
    std::uint64_t value{};
    const auto* last = raw.data() + raw.size();
    const auto [end, error] = std::from_chars(raw.data(), last, value, 10);
    if (error == std::errc{} && end == last) {
        if (value <= max_value) {
            return value;
        }
        return tl::unexpected(make_request_param_error(request_param_error_code::out_of_range, parameter_name, source));
    }
    const auto failure_code = (error == std::errc::result_out_of_range && end == last) ? request_param_error_code::out_of_range : request_param_error_code::invalid_value;
    return tl::unexpected(make_request_param_error(failure_code, parameter_name, source));
}

tl::expected<float, request_param_error> parse_request_float_param(std::string_view raw, std::string_view parameter_name, request_param_source source) {
    return parse_request_floating_param_impl<float>(raw, parameter_name, source);
}

tl::expected<double, request_param_error> parse_request_double_param(std::string_view raw, std::string_view parameter_name, request_param_source source) {
    return parse_request_floating_param_impl<double>(raw, parameter_name, source);
}

tl::expected<long double, request_param_error> parse_request_long_double_param(std::string_view raw, std::string_view parameter_name, request_param_source source) {
    return parse_request_floating_param_impl<long double>(raw, parameter_name, source);
}

tl::expected<std::optional<std::string_view>, request_param_error> try_request_param(const context& context_value, std::string_view name) {
    if (context_value.param_count_ == 0) {
        return std::optional<std::string_view>{};
    }
    const route_param_view params{{context_value.param_names_, context_value.param_count_}, {context_value.param_values_, context_value.param_count_}, context_value.request_storage()};
    if (!params.prepare()) {
        return tl::unexpected(make_request_param_error(request_param_error_code::invalid_value, name, request_param_source::param));
    }
    return params.get(name);
}

}  // namespace detail

std::optional<std::string_view> context_request::signed_cookie(signed_cookie_lookup_options options) const {
    const auto name = options.name_.view();
    const auto secret = options.secret_.view();
    // A missing or repeated name has no verifiable value. Still pass it
    // through the verifier so the local configuration is always checked.
    const auto stored = unique_cookie(name);
    return verify_signed_cookie_value(secret, name, stored.status_ == unique_lookup_status::found ? stored.value_ : std::string_view{});
}

}  // namespace ruvia
