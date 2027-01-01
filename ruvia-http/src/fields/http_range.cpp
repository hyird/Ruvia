#include "ruvia/http_range.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "fields/http_content_range_wire.h"
#include "fields/http_field_text.h"
#include "fields/http_negotiation_common.h"
#include "message/http_wire_writer.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/detail/http_multipart_ranges.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_multipart.h"
#include "ruvia/http_response.h"

namespace ruvia {
namespace {

constexpr std::string_view boundary_prefix = "--";
constexpr std::string_view part_type_prefix = "\r\nContent-Type: ";
constexpr std::string_view part_range_prefix = "\r\nContent-Range: ";
constexpr std::string_view part_head_end = "\r\n\r\n";
constexpr std::string_view part_end = "\r\n";
constexpr std::string_view multipart_end = "--\r\n";

constexpr std::string_view range_type_prefix = "multipart/byteranges; boundary=";
using range_type_buffer = std::array<char, range_type_prefix.size() + detail::max_multipart_boundary_size + 2>;

// RFC 2046 bchars include neither quote nor backslash. A validated non-token
// boundary therefore needs exactly the two enclosing quotes.
[[nodiscard]] std::string_view format_multipart_range_type(range_type_buffer& buffer, std::string_view boundary) noexcept {
    const bool quote = http_token_prefix_size(boundary) != boundary.size();
    detail::http_raw_wire_sink sink(buffer.data());
    sink.append(range_type_prefix);
    if (quote) {
        sink.append('"');
    }
    sink.append(boundary);
    if (quote) {
        sink.append('"');
    }
    return {buffer.data(), sink.position()};
}

[[nodiscard]] bool range_within_representation(http_byte_range range, std::uint64_t representation_length) noexcept {
    return range.length_ != 0 && range.offset_ < representation_length && range.length_ <= representation_length - range.offset_;
}

[[nodiscard]] bool valid_range_media_type(std::string_view media_type) noexcept {
    return media_type.empty() || is_valid_http_content_type_field_value(media_type);
}

[[nodiscard]] bool valid_multipart_range_fields(std::string_view media_type, std::string_view boundary) noexcept {
    return multipart_boundary::try_parse(boundary).has_value() &&
        (media_type.empty() || detail::valid_http_media_type(media_type, detail::http_media_type_use::content_type, boundary));
}

// RFC 2046 §5.1: even a line starting with the delimiter is reserved.
// Match only the bytes of each selected slice. Its header supplies the
// initial CRLF, and a partial match can continue in another input chunk.
[[nodiscard]] std::uint8_t scan_range_payload(std::string_view bytes, std::string_view boundary, std::uint8_t matched) {
    constexpr std::string_view prefix = "\r\n--";
    static_assert(prefix.size() + detail::max_multipart_boundary_size <= UINT8_MAX);
    while (!bytes.empty()) {
        if (matched == 0) {
            const auto cr = bytes.find('\r');
            if (cr == std::string_view::npos) {
                break;
            }
            bytes.remove_prefix(cr);
        }
        const auto expected = matched < prefix.size() ? prefix[matched] : boundary[matched - prefix.size()];
        if (bytes.front() == expected) {
            if (++matched == prefix.size() + boundary.size()) {
                throw std::invalid_argument("multipart boundary occurs in byte-range payload");
            }
        } else {
            matched = bytes.front() == '\r' ? 1 : 0;
        }
        bytes.remove_prefix(1);
    }
    return matched;
}

template <typename sink_type>
void append_range_part_head(sink_type& sink, std::string_view boundary, std::string_view media_type, http_byte_range range, std::uint64_t representation_length) {
    sink.append(boundary_prefix);
    sink.append(boundary);
    if (!media_type.empty()) {
        sink.append(part_type_prefix);
        sink.append(media_type);
    }
    sink.append(part_range_prefix);
    detail::emit_http_content_range(sink, range, representation_length);
    sink.append(part_head_end);
}

template <typename sink_type>
void append_multipart_range_end(sink_type& sink, std::string_view boundary) {
    sink.append(boundary_prefix);
    sink.append(boundary);
    sink.append(multipart_end);
}

struct multipart_range_size final {
    multipart_range_size(std::size_t boundary_bytes, std::uint64_t representation_length, std::size_t media_type_bytes) noexcept :
        metadata_(boundary_prefix.size() + boundary_bytes + multipart_end.size()),
        total_(metadata_),
        fixed_part_bytes_(boundary_prefix.size() + boundary_bytes + (media_type_bytes == 0 ? 0 : part_type_prefix.size()) + part_range_prefix.size() + detail::http_content_range_fixed_size(representation_length) + part_head_end.size() + part_end.size()),
        media_type_bytes_(media_type_bytes) {}

    [[nodiscard]] bool add(http_byte_range range) noexcept {
        constexpr auto max_bytes = (std::numeric_limits<std::uint64_t>::max)();
        const auto overhead = fixed_part_bytes_ + detail::http_content_range_bounds_size(range);
        if (media_type_bytes_ > max_bytes - overhead) {
            return false;
        }
        const auto part_metadata = overhead + static_cast<std::uint64_t>(media_type_bytes_);
        if (part_metadata > max_bytes - total_ || range.length_ > max_bytes - total_ - part_metadata) {
            return false;
        }
        metadata_ += part_metadata;
        total_ += part_metadata + range.length_;
        return true;
    }

    std::uint64_t metadata_;
    std::uint64_t total_;
    std::uint64_t fixed_part_bytes_;
    std::size_t media_type_bytes_;
};

[[nodiscard]] multipart_range_size measure_multipart_ranges(const detail::http_multipart_ranges& input, std::uint64_t length) {
    if (input.ranges_.size() < 2 || !valid_multipart_range_fields(input.media_type_, input.boundary_)) {
        throw std::invalid_argument("invalid multipart byte-range plan input");
    }
    multipart_range_size size(input.boundary_.size(), length, input.media_type_.size());
    for (const auto& range : input.ranges_) {
        if (!range_within_representation(range, length)) {
            throw std::invalid_argument("multipart range is outside the representation");
        }
        if (!size.add(range)) {
            throw std::length_error("multipart response content length overflows uint64_t");
        }
    }
    return size;
}

// The same wire order applies to resident bytes and scatter/gather plans.
// Only the payload between a part head and its trailing CRLF differs.
template <typename sink_type, typename payload_type>
void append_multipart_ranges(sink_type& output, const detail::http_multipart_ranges& input, std::uint64_t length, const payload_type& payload) {
    for (const auto& range : input.ranges_) {
        append_range_part_head(output, input.boundary_, input.media_type_, range, length);
        payload(range);
        output.append(part_end);
    }
    append_multipart_range_end(output, input.boundary_);
}

// "none" is reserved for advertising lack of range support, not a unit
// for a Range or Content-Range specification (RFC 9110 §§14.3, 18.7).
[[nodiscard]] std::string_view range_unit_prefix(std::string_view value) noexcept {
    const auto unit = value.substr(0, http_token_prefix_size(value));
    return http_ascii_equals_ignore_case(unit, "none") ? std::string_view{} : unit;
}

struct range_decimal final {
    std::uint64_t value_{0};
    std::string_view overflow_digits_;
    bool has_digits_{false};

    [[nodiscard]] bool exact() const noexcept {
        return has_digits_ && overflow_digits_.empty();
    }
};

[[nodiscard]] range_decimal consume_range_decimal(std::string_view& input) noexcept {
    if (input.empty()) {
        return {};
    }
    const char* const begin = input.data();
    const char* const limit = begin + input.size();
    const char* significant = begin;
    while (significant != limit && *significant == '0') {
        ++significant;
    }
    std::uint64_t value = 0;
    const auto [end, error] = std::from_chars(significant, limit, value);
    input.remove_prefix(static_cast<std::size_t>(end - begin));
    if (error == std::errc::result_out_of_range) {
        return {(std::numeric_limits<std::uint64_t>::max)(), std::string_view(significant, end), true};
    }
    return {value, {}, end != begin};
}

[[nodiscard]] bool range_bound_greater(const range_decimal& first, const range_decimal& last) noexcept {
    if (first.value_ != last.value_) {
        return first.value_ > last.value_;
    }
    // At the saturated value, an exact bound sorts before any overflowing
    // bound; overflowing bounds sort by significant width, then by digits.
    const auto left = first.overflow_digits_;
    const auto right = last.overflow_digits_;
    return left.size() > right.size() || (left.size() == right.size() && left > right);
}

struct byte_range_bounds final {
    range_decimal first_;
    range_decimal last_;
};

enum class range_syntax { received_range,
    generated_range,
    content_range };

// Syntax and bound order are independent of the representation length.
[[nodiscard]] std::optional<byte_range_bounds> consume_range_bounds(std::string_view& input, range_syntax syntax) noexcept {
    const auto first = consume_range_decimal(input);
    if (syntax == range_syntax::received_range) {
        detail::skip_http_ows(input);
    }
    if (!input.starts_with('-')) {
        return std::nullopt;
    }
    input.remove_prefix(1);
    if (syntax == range_syntax::received_range) {
        detail::skip_http_ows(input);
    }
    const auto last = consume_range_decimal(input);
    if ((!first.has_digits_ && !last.has_digits_) || (last.has_digits_ && range_bound_greater(first, last))) {
        return std::nullopt;
    }
    if (syntax == range_syntax::content_range && (!first.has_digits_ || !last.has_digits_ || !input.starts_with('/'))) {
        return std::nullopt;
    }
    return byte_range_bounds{first, last};
}

[[nodiscard]] bool at_range_member_end(std::string_view& input) noexcept {
    detail::skip_http_ows(input);
    return input.empty() || input.front() == ',';
}

// A missing result invalidates the field. A zero-length result is a valid
// but unsatisfiable member and does not consume a retained range slot.
[[nodiscard]] std::optional<http_byte_range> consume_byte_range(std::string_view& input, std::uint64_t length) noexcept {
    const auto bounds = consume_range_bounds(input, range_syntax::received_range);
    if (!bounds || !at_range_member_end(input)) {
        return std::nullopt;
    }
    const auto& [first, last] = *bounds;
    if (!first.has_digits_) {
        // RFC 9110 §14.1.2: a nonzero suffix is satisfiable even for an
        // empty representation, but there are no octets to send. Ignore Range.
        if (length == 0 && last.value_ != 0) {
            return std::nullopt;
        }
        const auto size = (std::min)(last.value_, length);
        return http_byte_range{length - size, size};
    }
    if (first.value_ >= length) {
        return http_byte_range{};
    }
    const auto end = last.has_digits_ ? (std::min)(last.value_, length - 1) : length - 1;
    return http_byte_range{first.value_, end - first.value_ + 1};
}

// Retained ranges are disjoint and non-adjacent, but in request order.
// Merge into the first match and compact only after a second match opens
// a gap. Zero means the caller must append a new range.
[[nodiscard]] std::size_t coalesce_byte_range(std::span<http_byte_range> ranges, http_byte_range incoming) noexcept {
    const auto incoming_end = incoming.offset_ + incoming.length_;
    // A retained range cannot touch another retained range. Extending the
    // incoming interval therefore cannot create any additional matches.
    const auto touches = [start = incoming.offset_, incoming_end](const http_byte_range& range) noexcept {
        return range.offset_ <= incoming_end && start <= range.offset_ + range.length_;
    };
    const auto target = std::ranges::find_if(ranges, touches);
    if (target == ranges.end()) {
        return 0;
    }
    const auto target_end = target->offset_ + target->length_;
    if (target->offset_ <= incoming.offset_ && incoming_end <= target_end) {
        return ranges.size();
    }
    auto start = (std::min)(incoming.offset_, target->offset_);
    auto end = (std::max)(incoming_end, target_end);
    auto write = target + 1;
    for (auto current = write; current != ranges.end(); ++current) {
        if (touches(*current)) {
            start = (std::min)(start, current->offset_);
            end = (std::max)(end, current->offset_ + current->length_);
        } else {
            if (write != current) {
                *write = *current;
            }
            ++write;
        }
    }
    *target = {start, end - start};
    return static_cast<std::size_t>(write - ranges.begin());
}

}  // namespace

http_byte_range_set::http_byte_range_set(http_byte_range_set&& other) noexcept {
    *this = std::move(other);
}

http_byte_range_set& http_byte_range_set::operator=(http_byte_range_set&& other) noexcept {
    if (this != &other) {
        if (other.overflow_.empty()) {
            std::copy_n(other.ranges_.begin(), other.count_, ranges_.begin());
        }
        overflow_ = std::move(other.overflow_);
        other.overflow_.clear();
        count_ = std::exchange(other.count_, 0);
        ignored_ = std::exchange(other.ignored_, true);
    }
    return *this;
}

http_multipart_byte_range_plan make_http_multipart_byte_range_plan(const http_byte_range_set& ranges, http_content_length representation_length_value, std::string_view media_type, std::string_view boundary) {
    const detail::http_multipart_ranges input{.ranges_ = ranges, .media_type_ = media_type, .boundary_ = boundary};
    const auto length = representation_length_value.value();
    const auto size = measure_multipart_ranges(input, length);
    range_type_buffer buffer;
    const auto type = format_multipart_range_type(buffer, boundary);
    constexpr auto max_bytes = static_cast<std::size_t>((std::numeric_limits<std::ptrdiff_t>::max)());
    if (size.metadata_ > max_bytes - type.size()) {
        throw std::length_error("multipart response metadata exceeds addressable size");
    }
    auto state = std::make_unique<http_multipart_byte_range_plan::storage>();
    auto& segments = state->segments_;
    if (ranges.size() > (segments.max_size() - 1) / 2) {
        throw std::length_error("multipart response has too many segments");
    }
    segments.reserve(ranges.size() * 2 + 1);
    state->type_size_ = type.size();
    state->metadata_size_ = static_cast<std::size_t>(size.metadata_);
    state->content_length_ = size.total_;
    state->framing_ = std::make_unique_for_overwrite<char[]>(type.size() + state->metadata_size_);
    detail::http_raw_wire_sink sink(state->framing_.get());
    sink.append(type);
    const auto* const metadata = sink.position();

    using kind = http_multipart_byte_range_plan::segment_kind;
    std::size_t offset = 0;
    const auto record_metadata = [&] {
        const auto end = static_cast<std::size_t>(sink.position() - metadata);
        segments.push_back({.kind_ = kind::metadata, .metadata_offset_ = offset, .metadata_length_ = end - offset});
        offset = end;
    };
    append_multipart_ranges(sink, input, length, [&](http_byte_range range) {
        record_metadata();
        segments.push_back({.kind_ = kind::file, .file_offset_ = range.offset_, .file_length_ = range.length_});
        state->file_end_ = (std::max)(state->file_end_, range.offset_ + range.length_);
    });
    detail::check_http_wire_end(sink.position(), metadata + state->metadata_size_);
    record_metadata();
    return http_multipart_byte_range_plan(std::move(state));
}

http_multipart_byte_range_plan http_multipart_byte_range_plan::clone() const {
    if (state_ == nullptr) {
        throw std::invalid_argument("multipart response plan must contain segments");
    }
    const auto bytes = state_->type_size_ + state_->metadata_size_;
    auto copy = std::make_unique<storage>();
    copy->framing_ = std::make_unique_for_overwrite<char[]>(bytes);
    std::copy_n(state_->framing_.get(), bytes, copy->framing_.get());
    copy->segments_ = state_->segments_;
    copy->type_size_ = state_->type_size_;
    copy->metadata_size_ = state_->metadata_size_;
    copy->content_length_ = state_->content_length_;
    copy->file_end_ = state_->file_end_;
    return http_multipart_byte_range_plan(std::move(copy));
}

void detail::set_buffered_multipart_ranges(http_response& response, std::string_view representation, const http_multipart_ranges& input) {
    const auto size = measure_multipart_ranges(input, representation.size());
    std::string body;
    if (size.total_ > body.max_size()) {
        throw std::length_error("multipart static file response exceeds string capacity");
    }
    body.reserve(static_cast<std::size_t>(size.total_));
    detail::http_string_wire_sink sink(body);
    append_multipart_ranges(sink, input, representation.size(), [&](http_byte_range range) {
        const auto bytes = representation.substr(static_cast<std::size_t>(range.offset_), static_cast<std::size_t>(range.length_));
        (void)scan_range_payload(bytes, input.boundary_, 2);
        sink.append(bytes);
    });

    // Finish reading any borrowed part type before replacing the outer field.
    range_type_buffer buffer;
    response.header("Content-Type", format_multipart_range_type(buffer, input.boundary_));
    response.fixed_representation_body(std::move(body));
}

bool detail::valid_generated_range(std::string_view value) noexcept {
    const auto unit = range_unit_prefix(value);
    if (unit.empty() || unit.size() == value.size() || value[unit.size()] != '=') {
        return false;
    }
    const bool bytes = http_ascii_equals_ignore_case(unit, "bytes");
    // RFC 9110 §14.1.1, verified erratum 7306: "=" OWS range-set.
    auto specs = value.substr(unit.size() + 1);
    for (;;) {
        skip_http_ows(specs);
        if (bytes) {
            if (!consume_range_bounds(specs, range_syntax::generated_range)) {
                return false;
            }
        } else {
            // Extension units define their own positions. The generic
            // other-range grammar permits VCHAR except comma (§14.1.1).
            std::size_t size = 0;
            while (size < specs.size() && specs[size] >= '!' && specs[size] <= '~' && specs[size] != ',') {
                ++size;
            }
            if (size == 0) {
                return false;
            }
            specs.remove_prefix(size);
        }
        if (!at_range_member_end(specs)) {
            return false;
        }
        if (specs.empty()) {
            return true;
        }
        specs.remove_prefix(1);
    }
}

http_byte_range_set resolve_http_byte_range_set(std::string_view field_value, http_content_length representation_length_value, http_byte_range_options options) {
    if (options.order_policy_ != http_byte_range_order_policy::coalesce && options.order_policy_ != http_byte_range_order_policy::strict_ascending_disjoint) {
        throw std::invalid_argument("invalid byte range order policy");
    }
    if (options.max_ranges_ == 0) {
        throw std::invalid_argument("HTTP byte range max_ranges_ must be positive");
    }
    const auto representation_length = representation_length_value.value();
    http_byte_range_set result;
    detail::skip_http_ows(field_value);
    constexpr std::string_view unit = "bytes";
    if (!http_ascii_starts_with_ignore_case(field_value, unit)) {
        return result;
    }
    // Only recipients tolerate whitespace before '='.
    auto specs = field_value.substr(unit.size());
    detail::skip_http_ows(specs);
    if (!specs.starts_with('=')) {
        return result;
    }

    const bool strict = options.order_policy_ == http_byte_range_order_policy::strict_ascending_disjoint;
    std::uint64_t earliest_start = representation_length;
    std::uint64_t furthest_end = 0;
    const auto retain = [&](http_byte_range range) {
        const auto end = range.offset_ + range.length_;
        if (strict && range.offset_ < furthest_end) {
            return false;
        }
        // The envelope also makes descending disjoint requests linear.
        const bool may_merge = !strict && result.count_ != 0 && range.offset_ <= furthest_end && end >= earliest_start;
        earliest_start = (std::min)(earliest_start, range.offset_);
        furthest_end = (std::max)(furthest_end, end);
        if (may_merge) {
            const auto kept = coalesce_byte_range({&result.mutable_at(0), result.count_}, range);
            if (kept != 0) {
                if (kept != result.count_) {
                    result.resize_slots(kept);
                }
                return true;
            }
        }
        if (result.count_ == options.max_ranges_) {
            return false;
        }
        result.append_slot(range);
        return true;
    };

    std::size_t empty_members = 0;
    do {
        specs.remove_prefix(1);  // Skip '=' or ','.
        detail::skip_http_ows(specs);
        if (specs.empty() || specs.front() == ',') {
            if (++empty_members > 32) {
                return {};
            }
        } else {
            const auto range = consume_byte_range(specs, representation_length);
            if (!range || (range->length_ != 0 && !retain(*range))) {
                return {};
            }
            result.ignored_ = false;
        }
    } while (!specs.empty());

    // Reuse spill storage throughout parsing, but never pin it to a result
    // that a later bridge reduced to the inline capacity.
    if (result.count_ <= http_byte_range_set::capacity && !result.overflow_.empty()) {
        std::ranges::copy(result.overflow_, result.ranges_.begin());
        std::vector<http_byte_range>{}.swap(result.overflow_);
    }
    return result;
}

namespace {

struct byte_content_range final {
    range_decimal first_;
    range_decimal last_;
    range_decimal total_;  // No digits denotes '*'.
};

[[nodiscard]] std::optional<byte_content_range> parse_byte_content_range(std::string_view spec) noexcept {
    const auto bounds = consume_range_bounds(spec, range_syntax::content_range);
    if (!bounds) {
        return std::nullopt;
    }
    const auto& [first, last] = *bounds;
    spec.remove_prefix(1);
    if (spec == "*") {
        return byte_content_range{first, last, {}};
    }
    const auto total = consume_range_decimal(spec);
    if (!total.has_digits_ || !spec.empty() || !range_bound_greater(total, last)) {
        return std::nullopt;
    }
    return byte_content_range{first, last, total};
}

// A small slice can start beyond UINT64_MAX. Compare first + (length - 1)
// to last in decimal only when the upper bound overflowed (RFC 9110 §14.1.2).
[[nodiscard]] bool matches_byte_range_length(const byte_content_range& range, std::uint64_t length) noexcept {
    if (length == 0) {
        return false;
    }
    auto offset = length - 1;
    if (range.last_.exact()) {
        return range.last_.value_ - range.first_.value_ == offset;
    }
    std::array<char, max_decimal_size> digits;
    auto first = range.first_.exact() ? format_decimal(digits, range.first_.value_) : range.first_.overflow_digits_;
    auto last = range.last_.overflow_digits_;
    while (!last.empty()) {
        const auto sum = offset % 10 + (first.empty() ? 0U : static_cast<unsigned>(first.back() - '0'));
        if (sum % 10 != static_cast<unsigned>(last.back() - '0')) {
            return false;
        }
        offset = offset / 10 + sum / 10;
        if (!first.empty()) {
            first.remove_suffix(1);
        }
        last.remove_suffix(1);
    }
    return offset == 0 && first.empty();
}

}  // namespace

std::optional<http_content_range> parse_http_content_range(std::string_view field_value) noexcept {
    constexpr std::string_view unit = "bytes";
    if (!http_ascii_starts_with_ignore_case(field_value, unit)) {
        return std::nullopt;
    }
    // Tolerate horizontal whitespace only at the received unit separator.
    field_value.remove_prefix(unit.size());
    const auto start = field_value.find_first_not_of(" \t");
    if (start == 0 || start == std::string_view::npos) {
        return std::nullopt;
    }
    const auto range = parse_byte_content_range(field_value.substr(start));
    if (!range || !range->total_.exact()) {
        return std::nullopt;
    }
    return http_content_range::try_make(range->first_.value_, range->last_.value_, range->total_.value_);
}

bool detail::valid_unsatisfied_content_range(std::string_view value) noexcept {
    const auto unit = range_unit_prefix(value);
    if (unit.empty() || !value.substr(unit.size()).starts_with(" */")) {
        return false;
    }
    auto length = value.substr(unit.size() + 3);
    return consume_range_decimal(length).has_digits_ && length.empty();
}

bool detail::valid_partial_content_range(std::string_view value, std::optional<std::uint64_t> content_length, http_field_list_role role) noexcept {
    const auto unit = range_unit_prefix(value);
    if (unit.empty() || unit.size() == value.size() || value[unit.size()] != ' ') {
        return false;
    }
    const auto spec = value.substr(unit.size() + 1);
    if (!http_ascii_equals_ignore_case(unit, "bytes")) {
        // Forward unfamiliar positions without interpreting them (§14.4).
        if (role == http_field_list_role::recipient) {
            return !spec.empty() && !is_http_ows_char(spec.front()) && !spec.starts_with("*/");
        }
        // An extension can define non-integer positions (§14.6), but the
        // range still has two bounds and a complete-length or "*".
        const auto slash = spec.find('/');
        if (slash == std::string_view::npos) {
            return false;
        }
        const auto bounds = spec.substr(0, slash);
        if (bounds.find_first_not_of("0123456789-") != std::string_view::npos) {
            const auto dash = bounds.find('-');
            const auto position_char = [](char c) noexcept {
                return c >= '!' && c <= '~' && c != ',';
            };
            if (dash == std::string_view::npos || dash == 0 || dash + 1 == bounds.size() || !std::ranges::all_of(bounds, position_char)) {
                return false;
            }
            auto length = spec.substr(slash + 1);
            return length == "*" || (consume_range_decimal(length).has_digits_ && length.empty());
        }
        // Integer bounds use the same ordering rules but do not count octets.
        content_length.reset();
    }
    const auto range = parse_byte_content_range(spec);
    return range && (!content_length || matches_byte_range_length(*range, *content_length));
}

std::optional<std::uint64_t> compute_http_byte_range_content_length(std::span<const http_byte_range> ranges, http_content_length representation_length_value, std::string_view media_type, std::string_view boundary) noexcept {
    const auto representation_length = representation_length_value.value();
    if (ranges.empty() || representation_length == 0) {
        return std::nullopt;
    }
    if (ranges.size() == 1) {
        const auto& range = ranges.front();
        if (!range_within_representation(range, representation_length)) {
            return std::nullopt;
        }
        return range.length_;
    }
    if (!valid_multipart_range_fields(media_type, boundary)) {
        return std::nullopt;
    }
    multipart_range_size size(boundary.size(), representation_length, media_type.size());
    for (const auto& range : ranges) {
        if (!range_within_representation(range, representation_length) || !size.add(range)) {
            return std::nullopt;
        }
    }
    return size.total_;
}

std::optional<std::uint64_t> compute_http_byte_range_content_length(const http_byte_range_set& ranges, http_content_length representation_length, std::string_view media_type, std::string_view boundary) noexcept {
    if (ranges.ignored() || ranges.unsatisfiable()) {
        return std::nullopt;
    }
    return compute_http_byte_range_content_length(ranges.ranges(), representation_length, media_type, boundary);
}

http_byte_range_slicer& http_byte_range_slicer::operator=(const http_byte_range_slicer& other) {
    if (this != &other) {
        *this = http_byte_range_slicer(other);
    }
    return *this;
}

http_byte_range_slicer::http_byte_range_slicer(http_byte_range_slicer&& other) noexcept :
    single_range_(other.single_range_),
    ranges_(std::move(other.ranges_)),
    media_type_(std::move(other.media_type_)),
    boundary_(std::move(other.boundary_)),
    content_type_(std::move(other.content_type_)),
    content_range_(other.content_range_),
    content_range_size_(std::exchange(other.content_range_size_, 0)),
    delimiter_progress_(std::exchange(other.delimiter_progress_, 0)),
    single_mode_(std::exchange(other.single_mode_, false)),
    representation_length_(std::exchange(other.representation_length_, 0)),
    content_length_(std::exchange(other.content_length_, 0)),
    current_offset_(std::exchange(other.current_offset_, 0)),
    range_progress_(std::exchange(other.range_progress_, 0)),
    range_index_(std::exchange(other.range_index_, 0)) {}

http_byte_range_slicer& http_byte_range_slicer::operator=(http_byte_range_slicer&& other) noexcept {
    if (this != &other) {
        single_range_ = other.single_range_;
        ranges_ = std::move(other.ranges_);
        media_type_ = std::move(other.media_type_);
        boundary_ = std::move(other.boundary_);
        content_type_ = std::move(other.content_type_);
        content_range_ = other.content_range_;
        content_range_size_ = std::exchange(other.content_range_size_, 0);
        delimiter_progress_ = std::exchange(other.delimiter_progress_, 0);
        single_mode_ = std::exchange(other.single_mode_, false);
        representation_length_ = std::exchange(other.representation_length_, 0);
        content_length_ = std::exchange(other.content_length_, 0);
        current_offset_ = std::exchange(other.current_offset_, 0);
        range_progress_ = std::exchange(other.range_progress_, 0);
        range_index_ = std::exchange(other.range_index_, 0);
    }
    return *this;
}

http_byte_range_slicer::http_byte_range_slicer(const http_byte_range_set& ranges, http_content_length representation_length, std::string_view media_type, std::string_view boundary) :
    http_byte_range_slicer(ranges.ignored() ? std::span<const http_byte_range>{} : ranges.ranges(), representation_length, media_type, boundary) {}

http_byte_range_slicer::http_byte_range_slicer(std::span<const http_byte_range> ranges, http_content_length representation_length_value, std::string_view media_type, std::string_view boundary) :
    representation_length_(representation_length_value.value()) {
    if (ranges.empty() || representation_length_ == 0) {
        throw std::invalid_argument("HTTP byte-range slicer requires at least one range");
    }
    std::uint64_t previous_end = 0;
    const auto validate_range = [this, &previous_end](http_byte_range range) {
        if (!range_within_representation(range, representation_length_)) {
            throw std::invalid_argument("HTTP byte range is outside representation");
        }
        if (range.offset_ < previous_end) {
            throw std::invalid_argument("HTTP byte-range slicer requires ascending non-overlapping ranges");
        }
        previous_end = range.offset_ + range.length_;
    };
    if (ranges.size() == 1) {
        validate_range(ranges.front());
        if (!valid_range_media_type(media_type)) {
            throw std::invalid_argument("invalid HTTP media type for byte-range slicer");
        }
        single_mode_ = true;
        single_range_ = ranges.front();
        if (!media_type.empty()) {
            content_type_.assign(media_type);
        }
        detail::http_raw_wire_sink sink(content_range_.data());
        detail::emit_http_content_range(sink, single_range_, representation_length_);
        content_range_size_ = static_cast<std::uint8_t>(sink.position() - content_range_.data());
        content_length_ = single_range_.length_;
        return;
    }
    if (!valid_multipart_range_fields(media_type, boundary)) {
        std::ranges::for_each(ranges, validate_range);
        throw std::invalid_argument("invalid multipart media type or boundary for byte-range slicer");
    }
    multipart_range_size size(boundary.size(), representation_length_, media_type.size());
    // Range errors take precedence over multipart field errors and size overflow.
    bool fits = true;
    for (const auto& range : ranges) {
        validate_range(range);
        fits = fits && size.add(range);
    }
    if (!fits) {
        throw std::length_error("multipart byte-range response content length overflows uint64_t");
    }
    content_length_ = size.total_;
    range_type_buffer buffer;
    content_type_.assign(format_multipart_range_type(buffer, boundary));
    ranges_.assign(ranges.begin(), ranges.end());
    media_type_.assign(media_type);
    boundary_.assign(boundary);
}

void http_byte_range_slicer::write(std::string_view chunk, std::string& output) {
    write(current_offset_, chunk, output);
}

void http_byte_range_slicer::write(std::uint64_t chunk_offset, std::string_view chunk, std::string& output) {
    const std::size_t total_ranges = range_count();
    if (total_ranges == 0) {
        throw std::logic_error("HTTP byte-range slicer has no ranges");
    }
    if (chunk_offset < current_offset_ || chunk_offset > representation_length_ || chunk.size() > representation_length_ - chunk_offset) {
        throw std::invalid_argument("HTTP byte-range slicer chunk offset is out of bounds");
    }
    if (range_index_ == total_ranges) {
        current_offset_ = chunk_offset + chunk.size();
        return;
    }
    const auto needed_offset = range_at(range_index_).offset_ + range_progress_;
    if (chunk_offset > needed_offset) {
        throw std::invalid_argument("HTTP byte-range slicer chunk skipped over required range bytes");
    }
    const auto chunk_size = chunk.size();
    const std::uint64_t chunk_end = chunk_offset + chunk_size;
    if (chunk_end <= needed_offset) {
        current_offset_ = chunk_end;
        return;
    }

    const bool is_multipart = total_ranges > 1;
    auto delimiter_progress = delimiter_progress_;
    const auto output_size = output.size();
    std::size_t planned_bytes = 0;
    {
        const auto fixed_part_head = is_multipart
            ? boundary_prefix.size() + boundary_.size() + (media_type_.empty() ? 0 : part_type_prefix.size() + media_type_.size()) + part_range_prefix.size() + detail::http_content_range_fixed_size(representation_length_) + part_head_end.size()
            : std::size_t{0};
        auto dry_index = range_index_;
        auto dry_progress = range_progress_;
        const auto add_planned = [&](std::size_t bytes) {
            if (bytes > output.max_size() - output_size - planned_bytes) {
                throw std::length_error("HTTP byte-range slicer output exceeds string size limit");
            }
            planned_bytes += bytes;
        };
        while (dry_index < total_ranges) {
            const auto range = range_at(dry_index);
            const std::uint64_t next_needed = range.offset_ + dry_progress;
            if (chunk_end <= next_needed) {
                break;
            }
            if (dry_progress == 0 && is_multipart) {
                add_planned(fixed_part_head + detail::http_content_range_bounds_size(range));
            }
            const auto slice_start = static_cast<std::size_t>(next_needed - chunk_offset);
            const auto copy_bytes = static_cast<std::size_t>((std::min<std::uint64_t>)(range.length_ - dry_progress, chunk_size - slice_start));
            add_planned(copy_bytes);
            if (is_multipart) {
                delimiter_progress = scan_range_payload(chunk.substr(slice_start, copy_bytes), boundary_, dry_progress == 0 ? 2 : delimiter_progress);
            }
            dry_progress += copy_bytes;
            if (dry_progress != range.length_) {
                break;
            }
            if (is_multipart) {
                add_planned(part_end.size());
            }
            ++dry_index;
            dry_progress = 0;
        }
        if (dry_index == total_ranges && is_multipart) {
            add_planned(boundary_prefix.size() + boundary_.size() + multipart_end.size());
        }
    }
    const detail::http_append_text_source source(chunk, output);
    output.reserve(output_size + planned_bytes);
    detail::http_string_wire_sink sink(output);
    auto index = range_index_;
    auto progress = range_progress_;
    try {
        while (index < total_ranges) {
            const auto range = range_at(index);
            const std::uint64_t next_needed = range.offset_ + progress;
            if (chunk_end <= next_needed) {
                break;
            }
            if (progress == 0 && is_multipart) {
                append_range_part_head(sink, boundary_, media_type_, range, representation_length_);
            }
            const auto slice_start = static_cast<std::size_t>(next_needed - chunk_offset);
            const auto copy_bytes = static_cast<std::size_t>((std::min<std::uint64_t>)(range.length_ - progress, chunk_size - slice_start));
            source.append(output, slice_start, copy_bytes);
            progress += copy_bytes;
            if (progress != range.length_) {
                break;
            }
            if (is_multipart) {
                output.append(part_end);
            }
            ++index;
            progress = 0;
        }
        if (index == total_ranges && is_multipart) {
            append_multipart_range_end(sink, boundary_);
        }
    } catch (...) {
        // All writes append; shrinking restores the original bytes without allocation.
        output.erase(output_size);
        throw;
    }
    current_offset_ = chunk_end;
    range_index_ = index;
    range_progress_ = progress;
    delimiter_progress_ = delimiter_progress;
}

void http_byte_range_slicer::finish() const {
    if (!complete()) {
        throw std::logic_error("HTTP byte-range slicer finished before all ranges completed");
    }
}

void http_byte_range_slicer::reset(std::uint64_t start_offset) noexcept {
    current_offset_ = start_offset;
    delimiter_progress_ = 0;
    range_progress_ = 0;
    range_index_ = 0;
}

}  // namespace ruvia
