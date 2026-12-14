#include "ruvia/http_cache.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "http_date_parts.h"
#include "http_field_text.h"
#include "http_field_validation.h"
#include "http_message_access.h"
#include "http_message_framing_fields.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_header.h"
#include "ruvia/http_proxy_forwarding.h"
#include "ruvia/http_representation.h"
#include "ruvia/http_response.h"
#include "ruvia/http_structured_field.h"

namespace ruvia {
namespace {

// Parse a delta-seconds value (RFC 9111 section 1.2.2): an optionally DQUOTE-wrapped non-negative
// integer. Quoted-pairs have their RFC 9110 section 5.6.4 semantic value, so
// `"6\0"` is equivalent to `60`. Syntactically valid overflow saturates to the
// greatest convenient representation; non-digit / empty input remains invalid.
[[nodiscard]] std::optional<std::uint64_t> parse_delta_seconds(std::string_view value) noexcept {
    if (value.empty() || value.front() != '"') {
        return parse_saturating_decimal(value);
    }
    std::uint64_t result_value = 0;
    bool any_digit = false;
    http_quoted_string_cursor cursor(value);
    unsigned char ch = 0;
    while (cursor.next(ch)) {
        if (ch < '0' || ch > '9') {
            return std::nullopt;
        }
        result_value = accumulate_decimal_digit(result_value, static_cast<unsigned>(ch - '0'));
        any_digit = true;
    }
    if (!cursor.closed() || cursor.consumed() != value.size() || !any_digit) {
        return std::nullopt;
    }
    return result_value;
}

void parse_first_delta_seconds(std::string_view arg, bool& seen, std::optional<std::uint64_t>& seconds) noexcept {
    if (!seen) {
        seen = true;
        seconds = parse_delta_seconds(arg);
    }
}

[[nodiscard]] bool parse_nominated_field_list_arg(std::string_view validated_arg, auto&& add_field) noexcept {
    if (validated_arg.front() != '"') {
        return add_field(validated_arg);
    }

    // Only decoded field names count against the storage limit. Borrow each
    // name unless a quoted-pair interrupts its contiguous spelling.
    std::array<char, (std::numeric_limits<std::uint8_t>::max)()> decoded_name;
    http_quoted_string_cursor cursor(validated_arg);
    std::size_t name_start = 0;
    std::size_t name_size = 0;
    bool copied = false;
    bool trailing_ows = false;
    bool saw_name = false;
    for (;;) {
        unsigned char byte = 0;
        const bool has_byte = cursor.next(byte);
        if (!has_byte || byte == ',') {
            if (name_size != 0) {
                const auto name = copied ? std::string_view(decoded_name.data(), name_size) : validated_arg.substr(name_start, name_size);
                if (!add_field(name)) {
                    return false;
                }
                saw_name = true;
            }
            if (!has_byte) {
                return saw_name;
            }
            name_size = 0;
            trailing_ows = false;
        } else if (is_http_ows_char(static_cast<char>(byte))) {
            trailing_ows = name_size != 0;
        } else {
            if (trailing_ows || name_size == decoded_name.size() || !is_http_token_char(byte)) {
                return false;
            }
            const auto byte_offset = cursor.consumed() - 1;
            if (name_size == 0) {
                name_start = byte_offset;
                copied = false;
            } else if (!copied && byte_offset != name_start + name_size) {
                std::copy_n(validated_arg.data() + name_start, name_size, decoded_name.data());
                copied = true;
            }
            if (copied) {
                decoded_name[name_size] = static_cast<char>(byte);
            }
            ++name_size;
        }
    }
}

[[nodiscard]] bool is_bare_no_transform(std::string_view directive) noexcept {
    return http_ascii_equals_ignore_case(directive, "no-transform");
}
}  // namespace
void cache_control_field_parser::update(std::string_view value) noexcept {
    detail::http_visit_comma_separated_quoted(value, [this](std::string_view token) noexcept {
        const auto eq = token.find('=');
        const bool has_argument = eq != std::string_view::npos;
        const auto name = eq == std::string_view::npos ? token : token.substr(0, eq);
        const auto arg = eq == std::string_view::npos ? std::string_view{} : token.substr(eq + 1);
        const auto parse_field_qualified = [this, has_argument, arg](cache_control_directive directive, cache_control_directive unqualified, cache_control::nominated_field_set& fields) noexcept {
            if (has_argument && !is_http_token_or_quoted_string(arg)) {
                return;
            }
            value_.set(directive);
            if (value_.has(unqualified)) {
                return;
            }
            const auto add_field = [&fields](std::string_view field_name) noexcept {
                return fields.add_lowercase(field_name);
            };
            if (!has_argument || !parse_nominated_field_list_arg(arg, add_field)) {
                value_.set(unqualified);
                fields.clear();
            }
        };
        switch (name.size()) {
            case 6U:
                if (!has_argument && http_ascii_equals_ignore_case(name, "public")) {
                    value_.set(cache_control_directive::public_);
                }
                break;
            case 7U:
                if (http_ascii_equals_ignore_case(name, "max-age")) {
                    parse_first_delta_seconds(arg, max_age_seen_, value_.max_age_);
                } else if (http_ascii_equals_ignore_case(name, "private")) {
                    parse_field_qualified(cache_control_directive::private_, cache_control_directive::private_unqualified, value_.private_fields_);
                }
                break;
            case 8U:
                if (!has_argument && http_ascii_equals_ignore_case(name, "no-store")) {
                    value_.set(cache_control_directive::no_store);
                } else if (http_ascii_equals_ignore_case(name, "no-cache")) {
                    parse_field_qualified(cache_control_directive::no_cache, cache_control_directive::no_cache_unqualified, value_.no_cache_fields_);
                } else if (http_ascii_equals_ignore_case(name, "s-maxage")) {
                    parse_first_delta_seconds(arg, s_max_age_seen_, value_.s_max_age_);
                }
                break;
            case 9U:
                if (!has_argument && http_ascii_equals_ignore_case(name, "immutable")) {
                    value_.set(cache_control_directive::immutable);
                } else if (http_ascii_equals_ignore_case(name, "max-stale")) {
                    if (has_argument) {
                        parse_first_delta_seconds(arg, max_stale_seen_, value_.max_stale_);
                    } else if (!max_stale_seen_) {
                        max_stale_seen_ = true;
                        value_.set(cache_control_directive::max_stale_any);
                    }
                } else if (http_ascii_equals_ignore_case(name, "min-fresh")) {
                    parse_first_delta_seconds(arg, min_fresh_seen_, value_.min_fresh_);
                }
                break;
            case 12U:
                if (is_bare_no_transform(token)) {
                    value_.set(cache_control_directive::no_transform);
                }
                break;
            case 14U:
                if (!has_argument && http_ascii_equals_ignore_case(name, "only-if-cached")) {
                    value_.set(cache_control_directive::only_if_cached);
                } else if (http_ascii_equals_ignore_case(name, "stale-if-error")) {
                    parse_first_delta_seconds(arg, stale_if_error_seen_, value_.stale_if_error_);
                }
                break;
            case 15U:
                if (!has_argument && http_ascii_equals_ignore_case(name, "must-revalidate")) {
                    value_.set(cache_control_directive::must_revalidate);
                }
                break;
            case 16U:
                if (!has_argument && http_ascii_equals_ignore_case(name, "proxy-revalidate")) {
                    value_.set(cache_control_directive::proxy_revalidate);
                }
                break;
            case 22U:
                if (http_ascii_equals_ignore_case(name, "stale-while-revalidate")) {
                    parse_first_delta_seconds(arg, stale_while_revalidate_seen_, value_.stale_while_revalidate_);
                }
                break;
            default:
                break;
        }
        return true;
    });
}

cache_control parse_cache_control(std::string_view value) noexcept {
    cache_control_field_parser parser;
    parser.update(value);
    return std::move(parser).take_control();
}

namespace {

constexpr std::string_view cache_control_name = "Cache-Control";

[[nodiscard]] bool is_cache_control_line(http_header_view field) noexcept {
    return http_ascii_equals_ignore_case(field.name(), cache_control_name);
}

// `first` is a matching line. Continue at that position rather than
// revisiting the part of the header block that preceded it.
[[nodiscard]] cache_control parse_cache_control_lines(http_header_range_view::iterator first, const http_header_range_view::iterator& end) noexcept {
    cache_control_field_parser parser;
    parser.update((*first).value());
    for (++first; first != end; ++first) {
        const auto field = *first;
        if (is_cache_control_line(field)) {
            parser.update(field.value());
        }
    }
    return std::move(parser).take_control();
}

}  // namespace

cache_control parse_cache_control(const http_header_range_view& headers) noexcept {
    const auto first = std::ranges::find_if(headers, is_cache_control_line);
    const auto end = headers.end();
    return first == end ? cache_control{} : parse_cache_control_lines(first, end);
}

bool has_http_cache_no_transform(std::string_view field_value) noexcept {
    bool found = false;
    detail::http_visit_comma_separated_quoted(field_value, [&found](std::string_view directive) noexcept {
        found = is_bare_no_transform(directive);
        return !found;
    });
    return found;
}

bool has_http_cache_no_transform(const http_header_range_view& headers) noexcept {
    for (const auto field : headers) {
        if (is_cache_control_line(field) && has_http_cache_no_transform(field.value())) {
            return true;
        }
    }
    return false;
}

bool cache_control::nominated_field_set::contains(std::string_view field_name) const noexcept {
    for (std::size_t i = 0; i < count_; ++i) {
        if (http_ascii_equals_ignore_case(at(i), field_name)) {
            return true;
        }
    }
    return false;
}

bool cache_control::nominated_field_set::add_lowercase(std::string_view field_name) noexcept {
    if (field_name.empty() || field_name.size() > (std::numeric_limits<std::uint8_t>::max)()) {
        return false;
    }
    if (contains(field_name)) {
        return true;
    }
    if (count_ >= max_nominated_fields || field_name.size() > max_nominated_field_bytes - storage_used_) {
        return false;
    }
    offsets_[count_] = storage_used_;
    lengths_[count_] = static_cast<std::uint8_t>(field_name.size());
    for (std::size_t i = 0; i < field_name.size(); ++i) {
        storage_[storage_used_ + i] = static_cast<char>(http_ascii_to_lower(static_cast<unsigned char>(field_name[i])));
    }
    storage_used_ = static_cast<std::uint16_t>(storage_used_ + field_name.size());
    ++count_;
    return true;
}

bool cache_control::has_private_field(std::string_view field_name) const noexcept {
    return !is_unqualified_private() && private_fields_.contains(field_name);
}

bool cache_control::has_no_cache_field(std::string_view field_name) const noexcept {
    return !is_unqualified_no_cache() && no_cache_fields_.contains(field_name);
}

namespace detail {

struct targeted_cache_control_access final {
    template <typename input_type>
    [[nodiscard]] static std::optional<cache_control> parse(input_type input) {
        http_structured_parser<input_type> parser{std::move(input)};
        parser.spaces();
        if (parser.empty()) {
            return std::nullopt;
        }
        cache_control result;
        bool saw_member = false;
        while (!parser.empty()) {
            const auto key = parser.key();
            if (key.empty()) {
                return std::nullopt;
            }
            saw_member = true;
            auto item = http_structured_item::make_boolean(true);
            if (parser.consume('=')) {
                item = {};
                const bool retain_text = (key == "private" || key == "no-cache") && !parser.empty() && parser.peek() != ':' && parser.peek() != '%';
                if (!parser.member(item, retain_text)) {
                    return std::nullopt;
                }
            } else if (!parser.parameters()) {
                return std::nullopt;
            }

            const auto apply_bool_directive = [&](cache_control_directive dir) noexcept {
                if (const auto b = item.boolean()) {
                    if (*b) {
                        result.set(dir);
                    } else {
                        result.clear_directive(dir);
                    }
                } else {
                    result.clear_directive(dir);
                }
            };
            const auto apply_delta_directive = [&](std::optional<std::uint64_t>& target) noexcept {
                if (const auto value = item.integer(); value && *value >= 0) {
                    target = static_cast<std::uint64_t>(*value);
                } else {
                    target.reset();
                }
            };
            const auto apply_qualified_directive = [&](cache_control_directive flag_dir, cache_control_directive unqual_dir, cache_control::nominated_field_set& fields) noexcept {
                if (const auto b = item.boolean()) {
                    fields.clear();
                    if (*b) {
                        result.set(flag_dir);
                        result.set(unqual_dir);
                    } else {
                        result.clear_directive(flag_dir);
                        result.clear_directive(unqual_dir);
                    }
                } else if (item.kind() == http_structured_item::kind_type::string || item.kind() == http_structured_item::kind_type::token) {
                    fields.clear();
                    result.clear_directive(unqual_dir);
                    result.set(flag_dir);
                    std::array<char, 256> unescaped{};
                    std::string_view list_text = item.text();
                    if (item.kind() == http_structured_item::kind_type::string && item.has_escapes()) {
                        std::size_t out_len = 0;
                        for (std::size_t i = 0; i < item.text().size(); ++i) {
                            if (item.text()[i] == '\\' && i + 1U < item.text().size()) {
                                ++i;
                            }
                            if (out_len >= unescaped.size()) {
                                result.set(unqual_dir);
                                fields.clear();
                                return;
                            }
                            unescaped[out_len++] = item.text()[i];
                        }
                        list_text = std::string_view(unescaped.data(), out_len);
                    }
                    http_field_name_list names(list_text);
                    bool saw_name = false;
                    bool ok = true;
                    while (const auto field_name = names.next()) {
                        saw_name = true;
                        if (!fields.add_lowercase(*field_name)) {
                            ok = false;
                            break;
                        }
                    }
                    if (!saw_name || !names.valid() || !ok) {
                        result.set(unqual_dir);
                        fields.clear();
                    }
                } else {
                    fields.clear();
                    result.clear_directive(flag_dir);
                    result.clear_directive(unqual_dir);
                }
            };

            if (key == "no-store") {
                apply_bool_directive(cache_control_directive::no_store);
            } else if (key == "no-transform") {
                apply_bool_directive(cache_control_directive::no_transform);
            } else if (key == "must-revalidate") {
                apply_bool_directive(cache_control_directive::must_revalidate);
            } else if (key == "proxy-revalidate") {
                apply_bool_directive(cache_control_directive::proxy_revalidate);
            } else if (key == "public") {
                apply_bool_directive(cache_control_directive::public_);
            } else if (key == "immutable") {
                apply_bool_directive(cache_control_directive::immutable);
            } else if (key == "only-if-cached") {
                apply_bool_directive(cache_control_directive::only_if_cached);
            } else if (key == "private") {
                apply_qualified_directive(cache_control_directive::private_, cache_control_directive::private_unqualified, result.private_fields_);
            } else if (key == "no-cache") {
                apply_qualified_directive(cache_control_directive::no_cache, cache_control_directive::no_cache_unqualified, result.no_cache_fields_);
            } else if (key == "max-age") {
                apply_delta_directive(result.max_age_);
            } else if (key == "s-maxage") {
                apply_delta_directive(result.s_max_age_);
            } else if (key == "stale-while-revalidate") {
                apply_delta_directive(result.stale_while_revalidate_);
            } else if (key == "stale-if-error") {
                apply_delta_directive(result.stale_if_error_);
            } else if (key == "min-fresh") {
                apply_delta_directive(result.min_fresh_);
            } else if (key == "max-stale") {
                if (const auto b = item.boolean(); b && *b) {
                    result.set(cache_control_directive::max_stale_any);
                    result.max_stale_.reset();
                } else if (const auto value = item.integer(); value && *value >= 0) {
                    result.clear_directive(cache_control_directive::max_stale_any);
                    result.max_stale_ = static_cast<std::uint64_t>(*value);
                } else {
                    result.clear_directive(cache_control_directive::max_stale_any);
                    result.max_stale_.reset();
                }
            }

            parser.ows();
            if (parser.empty()) {
                break;
            }
            if (!parser.consume(',')) {
                return std::nullopt;
            }
            parser.ows();
            if (parser.empty()) {
                return std::nullopt;
            }
        }
        if (!saw_member) {
            return std::nullopt;
        }
        return result;
    }
};

}  // namespace detail

std::optional<cache_control> parse_targeted_cache_control(std::string_view value) noexcept {
    return detail::targeted_cache_control_access::parse(http_structured_text_input{value});
}

std::optional<cache_control> parse_targeted_cache_control(const http_header_range_view& headers, std::string_view header_name) {
    if (header_name.empty()) {
        return std::nullopt;
    }
    return detail::targeted_cache_control_access::parse(http_structured_header_input{headers.begin(), headers.end(), header_name});
}

targeted_cache_control_selection resolve_targeted_cache_control(const http_header_range_view& headers, std::span<const borrowed_text> target_headers) {
    const auto end = headers.end();
    auto first_standard = end;
    auto standard_name = cache_control_name;
    bool checked_standard = false;
    for (const auto target_entry : target_headers) {
        const auto target_name = target_entry.view();
        if (target_name.empty()) {
            continue;
        }
        if (http_ascii_equals_ignore_case(target_name, cache_control_name)) {
            if (!checked_standard) {
                checked_standard = true;
                first_standard = std::ranges::find_if(headers, is_cache_control_line);
                if (first_standard != end) {
                    standard_name = target_name;
                    break;
                }
            }
            continue;
        }
        if (const auto targeted = parse_targeted_cache_control(headers, target_name)) {
            return {
                .control_ = *targeted,
                .selected_header_ = target_name,
                .targeted_ = true,
            };
        }
    }
    if (!checked_standard) {
        first_standard = std::ranges::find_if(headers, is_cache_control_line);
    }
    if (first_standard == end) {
        return {};
    }
    return {
        .control_ = parse_cache_control_lines(first_standard, end),
        .selected_header_ = standard_name,
        .targeted_ = false,
    };
}

bool strip_http_cache_private_headers(editable_http_headers headers, const cache_control& control, argument_list<std::string_view> protected_fields) noexcept {
    if (control.no_store() || control.is_unqualified_private()) {
        return false;
    }
    for (const auto name : protected_fields) {
        if (control.has_private_field(name)) {
            return false;
        }
    }
    if (control.private_field_count() != 0) {
        headers.remove_if([&control](std::string_view name) noexcept {
            return control.has_private_field(name);
        });
    }
    return true;
}

bool strip_http_cache_no_cache_headers(editable_http_headers headers, const cache_control& control) noexcept {
    if (control.no_store() || control.is_unqualified_no_cache()) {
        return false;
    }
    if (control.no_cache_field_count() != 0) {
        headers.remove_if([&control](std::string_view name) noexcept {
            return control.has_no_cache_field(name);
        });
    }
    return true;
}

namespace {

class cache_control_rewrite final {
public:
    void preserve_directives(std::string_view field_value) {
        detail::http_visit_comma_separated_quoted(field_value, [this](std::string_view token) {
            const auto eq = token.find('=');
            const auto name = http_trim_ows(eq == std::string_view::npos ? token : token.substr(0, eq));
            if (!name.empty() && !http_ascii_equals_ignore_case(name, "max-age")) {
                text_.append_member(token);
            }
            return true;
        });
    }

    void preserve_directives(const http_header_range_view& headers) {
        for (const auto field : headers) {
            if (is_cache_control_line(field)) {
                preserve_directives(field.value());
            }
        }
    }

    void append_max_age(std::optional<std::uint64_t> client_max_age) {
        if (client_max_age) {
            std::array<char, max_decimal_size> digits;
            text_.append_member("max-age=", format_decimal(digits, *client_max_age));
        }
    }

    [[nodiscard]] std::string_view view() const noexcept {
        return text_.view();
    }

    [[nodiscard]] std::string take() && {
        return std::move(text_).take();
    }

private:
    detail::http_field_list_text text_;
};

class vary_header_value_cursor final {
public:
    vary_header_value_cursor(const http_header_range_view& headers, std::string_view field_name) noexcept :
        next_(headers.begin()),
        fields_left_(headers.size()),
        field_name_(field_name),
        fold_separators_(field_name == "accept" || field_name == "accept-charset" || field_name == "accept-encoding" || field_name == "accept-language") {}

    // An empty line is present. Advance the source iterator, not an index:
    // a forward-only header range would otherwise restart at every field.
    [[nodiscard]] bool next_line() noexcept {
        while (fields_left_ != 0) {
            const auto field = *next_;
            ++next_;
            --fields_left_;
            if (http_ascii_equals_ignore_case(field.name(), field_name_)) {
                line_ = http_trim_ows(field.value());
                return true;
            }
        }
        return false;
    }

    // RFC 9111 §4.1: borrow up to the next edit. Only Accept-family
    // fields fold OWS; quoted bytes and canonical separators stay intact.
    [[nodiscard]] std::string_view next_part() noexcept {
        if (line_.empty()) {
            return next_line() ? ", " : std::string_view{};
        }
        if (!fold_separators_) {
            return std::exchange(line_, {});
        }
        bool quoted = false;
        std::size_t size = 0;
        for (; size < line_.size(); ++size) {
            const char ch = line_[size];
            if (ch == '"') {
                quoted = !quoted;
            } else if (quoted) {
                if (ch == '\\' && size + 1 < line_.size()) {
                    ++size;
                }
            } else if (folds_separator(ch)) {
                if (line_.size() - size < 3 || line_[size + 1] != ' ' || is_http_ows_char(line_[size + 2])) {
                    break;
                }
                ++size;
            } else if (is_http_ows_char(ch)) {
                break;
            }
        }
        if (size != 0) {
            const auto part = line_.substr(0, size);
            line_.remove_prefix(size);
            return part;
        }
        // A trimmed line cannot end in OWS.
        skip_ows();
        if (!folds_separator(line_.front())) {
            return " ";
        }
        const char separator = line_.front();
        line_.remove_prefix(1);
        skip_ows();
        return separator == ',' ? ", " : "; ";
    }

    [[nodiscard]] bool matches(vary_header_value_cursor& other) noexcept {
        // Equal whole lines also have equal normalization and line boundaries.
        for (;;) {
            const bool present = next_line();
            if (present != other.next_line()) {
                return false;
            }
            if (!present) {
                return true;
            }
            if (line_ != other.line_) {
                break;
            }
        }

        // A joined line can match several lines, even for opaque fields.
        auto left = next_part();
        auto right = other.next_part();
        while (!left.empty() && !right.empty()) {
            const auto count = (std::min)(left.size(), right.size());
            if (left.substr(0, count) != right.substr(0, count)) {
                return false;
            }
            left.remove_prefix(count);
            right.remove_prefix(count);
            if (left.empty()) {
                left = next_part();
            }
            if (right.empty()) {
                right = other.next_part();
            }
        }
        return left.empty() && right.empty();
    }

private:
    [[nodiscard]] static bool folds_separator(char ch) noexcept {
        return ch == ',' || ch == ';';
    }

    void skip_ows() noexcept {
        while (!line_.empty() && is_http_ows_char(line_.front())) {
            line_.remove_prefix(1);
        }
    }

    http_header_range_view::iterator next_;
    std::size_t fields_left_;
    std::string_view field_name_;
    std::string_view line_;
    bool fold_separators_;
};

struct planned_304_line final {
    std::string_view name_;
    std::string_view value_;
    http_response_header_mode mode_{http_response_header_mode::replace};
};

// These headers replace earlier 304 lines rather than appending to them.
[[nodiscard]] bool replaces_on_repeated_304_field(std::string_view name) noexcept {
    return http_ascii_equals_ignore_case(name, "Date") || http_ascii_equals_ignore_case(name, "ETag") || http_ascii_equals_ignore_case(name, "Content-Location") || http_ascii_equals_ignore_case(name, "Last-Modified");
}
}  // namespace

std::string rewrite_http_cache_control_max_age(std::string_view field_value, std::optional<std::uint64_t> client_max_age) {
    cache_control_rewrite rewritten;
    rewritten.preserve_directives(field_value);
    rewritten.append_max_age(client_max_age);
    return std::move(rewritten).take();
}

std::string rewrite_http_cache_control_max_age(const http_header_range_view& headers, std::optional<std::uint64_t> client_max_age) {
    cache_control_rewrite rewritten;
    rewritten.preserve_directives(headers);
    rewritten.append_max_age(client_max_age);
    return std::move(rewritten).take();
}

void rewrite_http_response_cache_max_age(editable_http_headers response_headers, std::optional<std::uint64_t> client_max_age) {
    cache_control_rewrite rewritten;
    rewritten.preserve_directives(response_headers.headers());
    rewritten.append_max_age(client_max_age);
    const auto text = rewritten.view();
    // The only throwing write is atomic. Retire Expires afterwards with a
    // noexcept removal, without cloning unrelated fields or their storage.
    if (text.empty()) {
        response_headers.remove(cache_control_name);
    } else {
        response_headers.set(cache_control_name, text);
    }
    if (client_max_age) {
        response_headers.remove("Expires");
    }
}

void http_vary_spec::update(std::string_view field_value) {
    if (wildcard_) {
        return;
    }
    detail::http_visit_comma_separated_tokens(field_value, [&](std::string_view token) {
        if (token == "*") {
            wildcard_ = true;
            field_names_.clear();
            return false;
        }
        if (!is_valid_http_header_name(token)) {
            return true;
        }
        // Probe borrowed text before owning it: repeated Vary names need no
        // temporary lowercase allocation.
        const auto it = std::ranges::lower_bound(field_names_, token, [](std::string_view left, std::string_view right) noexcept {
            return std::lexicographical_compare(left.begin(), left.end(), right.begin(), right.end(), [](unsigned char first, unsigned char second) noexcept {
                return http_ascii_to_lower(first) < http_ascii_to_lower(second);
            });
        });
        if (it == field_names_.end() || !http_ascii_equals_ignore_case(*it, token)) {
            field_names_.insert(it, http_ascii_lowercase(token));
        }
        return true;
    });
}

void http_vary_spec::update_headers(const http_header_range_view& headers) {
    for (const auto field : headers) {
        if (http_ascii_equals_ignore_case(field.name(), "Vary")) {
            update(field.value());
            if (wildcard_) {
                break;
            }
        }
    }
}

http_vary_spec parse_http_vary(std::string_view field_value) {
    http_vary_spec spec;
    spec.update(field_value);
    return spec;
}

http_vary_spec parse_http_vary(const http_header_range_view& headers) {
    http_vary_spec spec;
    spec.update_headers(headers);
    return spec;
}

std::optional<std::string> format_http_vary_cache_key(const http_vary_spec& vary, const http_header_range_view& request_headers) {
    if (vary.is_wildcard()) {
        return std::nullopt;
    }
    std::optional<std::string> result(std::in_place);
    auto& key = *result;
    for (const auto& field_name : vary.field_names()) {
        vary_header_value_cursor cursor(request_headers, field_name);
        if (!cursor.next_line()) {
            key.append(field_name).append(":0\n");
            continue;
        }
        // Include the marker and newline when reserving for the first run.
        // Its actual size excludes any amount of discarded OWS.
        constexpr std::string_view marker = ":1:";
        auto part = cursor.next_part();
        const auto prefix = saturating_add(key.size(), field_name.size());
        const auto value_bytes = saturating_add(part.size(), marker.size() + 1);
        detail::reserve_geometric(key, saturating_add(prefix, value_bytes));
        key.append(field_name).append(marker);
        while (!part.empty()) {
            key.append(part);
            part = cursor.next_part();
        }
        key.push_back('\n');
    }
    return result;
}

bool http_vary_requests_match(const http_vary_spec& vary, const http_header_range_view& first_request, const http_header_range_view& second_request) noexcept {
    if (vary.is_wildcard()) {
        return false;
    }
    for (const auto& field_name : vary.field_names()) {
        vary_header_value_cursor first_cursor(first_request, field_name);
        vary_header_value_cursor second_cursor(second_request, field_name);
        if (!first_cursor.matches(second_cursor)) {
            return false;
        }
    }
    return true;
}

namespace {

struct http_age_field final {
    std::uint64_t seconds_;
    // Borrows the received field value.
    std::string_view digits_;
};

[[nodiscard]] std::optional<http_age_field> parse_http_age_field(std::string_view field_value) noexcept {
    // RFC 9111 §5.1: discard later members before validating the first.
    while (!field_value.empty() && is_http_ows_char(field_value.front())) {
        field_value.remove_prefix(1);
    }
    std::uint64_t age = 0;
    std::size_t digits = 0;
    for (; digits < field_value.size() && field_value[digits] >= '0' && field_value[digits] <= '9'; ++digits) {
        age = accumulate_decimal_digit(age, static_cast<unsigned>(field_value[digits] - '0'));
    }
    if (digits == 0) {
        return std::nullopt;
    }
    const auto spelling = field_value.substr(0, digits);
    field_value.remove_prefix(digits);
    while (!field_value.empty() && is_http_ows_char(field_value.front())) {
        field_value.remove_prefix(1);
    }
    if (!field_value.empty() && field_value.front() != ',') {
        return std::nullopt;
    }
    return http_age_field{age, spelling};
}

}  // namespace

std::optional<std::uint64_t> parse_http_age(std::string_view field_value) noexcept {
    const auto age = parse_http_age_field(field_value);
    return age ? std::optional(age->seconds_) : std::nullopt;
}

std::uint64_t compute_http_cache_age(const http_header_range_view& response_headers, std::time_t request_time, std::time_t response_time, std::time_t now) noexcept {
    std::optional<detail::parsed_http_date> date;
    std::optional<std::uint64_t> age_value;
    bool age_seen = false;
    for (const auto field : response_headers) {
        if (!date && http_ascii_equals_ignore_case(field.name(), "Date")) {
            date = detail::parse_http_date_fields(field.value(), response_time, detail::http_date_case::ascii_insensitive);
        } else if (!age_seen && http_ascii_equals_ignore_case(field.name(), "Age")) {
            age_seen = true;
            age_value = parse_http_age(field.value());
        }
    }
    if (date && date->leap_second_ && response_time >= date->seconds_) {
        // An explicit :60 is one second before its normalized time_t.
        // Apply that second only to the age inferred from Date (RFC 9111 §4.2.3).
        const auto date_age = compute_http_cache_age(date->seconds_, std::nullopt, response_time, response_time, now);
        const auto corrected_age = compute_http_cache_age(std::nullopt, age_value, request_time, response_time, now);
        return (std::max)(saturating_add(date_age, std::uint64_t{1}), corrected_age);
    }
    return compute_http_cache_age(date ? std::optional(date->seconds_) : std::nullopt, age_value, request_time, response_time, now);
}

namespace {

[[nodiscard]] bool is_http_304_cache_merge_excluded_header(std::string_view field_name) noexcept {
    switch (field_name.size()) {
        case 6U:
            return http_ascii_equals_ignore_case(field_name, "Digest");
        case 7U:
            return http_ascii_equals_ignore_case(field_name, "Trailer");
        case 11U:
            return http_ascii_equals_ignore_case(field_name, "Content-MD5") || http_ascii_equals_ignore_case(field_name, "Repr-Digest");
        case 12U:
            return http_ascii_equals_ignore_case(field_name, "Content-Type");
        case 13U:
            return http_ascii_equals_ignore_case(field_name, "Content-Range");
        case 14U:
            return http_ascii_equals_ignore_case(field_name, "Content-Length") || http_ascii_equals_ignore_case(field_name, "Content-Digest");
        case 16U:
            return http_ascii_equals_ignore_case(field_name, "Content-Encoding");
        case 17U:
            return http_ascii_equals_ignore_case(field_name, "Transfer-Encoding");
        case 19U:
            return http_ascii_equals_ignore_case(field_name, "Content-Disposition");
        default:
            return false;
    }
}

}  // namespace

bool is_http_304_forbidden_header(std::string_view field_name) noexcept {
    return is_http_304_cache_merge_excluded_header(field_name) || http_ascii_equals_ignore_case(field_name, "Content-Language");
}

void sanitize_http_304_response_headers(editable_http_headers headers) noexcept {
    headers.remove_if(is_http_304_forbidden_header);
}

namespace {

// Collect validators on the same forward pass that compares coding stacks.
// A successful comparison has consumed both blocks, including trailing fields.
class cache_validator_fields final {
public:
    explicit cache_validator_fields(const http_header_range_view& headers) noexcept :
        next_(headers.begin()),
        fields_left_(headers.size()) {}

    [[nodiscard]] bool read_to_encoding() noexcept {
        while (fields_left_ != 0) {
            const auto field = *next_;
            ++next_;
            --fields_left_;
            const auto name = field.name();
            switch (name.size()) {
                case 4:
                    if (http_ascii_equals_ignore_case(name, "ETag")) {
                        etag_.add_occurrence(http_trim_ows(field.value()));
                    } else if (http_ascii_equals_ignore_case(name, "Date")) {
                        date_.add_occurrence(field.value());
                    }
                    break;
                case 13:
                    if (http_ascii_equals_ignore_case(name, "Last-Modified")) {
                        modified_.add_occurrence(field.value());
                    }
                    break;
                case 16:
                    if (http_ascii_equals_ignore_case(name, "Content-Encoding")) {
                        codings_ = field.value();
                        return true;
                    }
                    break;
            }
        }
        return false;
    }

    // Content codings use the same comma-separated token grammar as field
    // names. An empty result ends the stack; nullopt rejects malformed input.
    [[nodiscard]] std::optional<std::string_view> next_coding() noexcept {
        while (!codings_.empty() || read_to_encoding()) {
            const auto member = detail::read_http_field_name_member(codings_);
            if (!member.name_ || !member.name_->empty()) {
                return member.name_;
            }
        }
        return std::string_view{};
    }

    http_unique_field_lookup etag_;
    http_unique_field_lookup modified_;
    http_unique_field_lookup date_;

private:
    http_header_range_view::iterator next_;
    std::size_t fields_left_;
    std::string_view codings_;
};

[[nodiscard]] bool read_matching_cache_validators(cache_validator_fields& cached, cache_validator_fields& validating) noexcept {
    if (!validating.read_to_encoding()) {
        // An omitted Content-Encoding preserves the stored representation.
        while (cached.read_to_encoding()) {
        }
        return true;
    }
    for (;;) {
        const auto right = validating.next_coding();
        const auto left = cached.next_coding();
        if (!left || !right) {
            return false;
        }
        if (left->empty() || right->empty()) {
            return left->empty() && right->empty();
        }
        if (!http_ascii_equals_ignore_case(*left, *right) &&
            !(is_http_gzip_coding_token(*left) && is_http_gzip_coding_token(*right)) &&
            !(detail::is_http_compress_coding_token(*left) && detail::is_http_compress_coding_token(*right))) {
            return false;
        }
    }
}

[[nodiscard]] bool is_strong_cache_last_modified(const cache_validator_fields& fields, const detail::parsed_http_date& modified, std::optional<std::time_t> rfc850_reference) noexcept {
    if (fields.date_.status_ != unique_lookup_status::found) {
        return false;
    }
    const auto date = detail::parse_http_date_fields(fields.date_.value_, rfc850_reference, detail::http_date_case::ascii_insensitive);
    // The date parser represents :60 as the next midnight. The encoded
    // interval from that leap second to a later Date is one second short.
    const auto minimum_encoded_interval = modified.leap_second_ ? 59U : 60U;
    return date && date->seconds_ >= modified.seconds_ &&
        static_cast<std::uint64_t>(date->seconds_) - static_cast<std::uint64_t>(modified.seconds_) >= minimum_encoded_interval;
}

}  // namespace

http_cache_validator_match match_http_cache_validators(const http_header_range_view& cached_headers, const http_header_range_view& validating_headers, std::optional<std::time_t> rfc850_reference) noexcept {
    cache_validator_fields cached(cached_headers);
    cache_validator_fields validating(validating_headers);
    if (!read_matching_cache_validators(cached, validating) || cached.etag_.status_ == unique_lookup_status::repeated || validating.etag_.status_ == unique_lookup_status::repeated) {
        return http_cache_validator_match::none;
    }
    const bool introducing_etag = validating.etag_.status_ == unique_lookup_status::found && cached.etag_.status_ == unique_lookup_status::absent;
    if (introducing_etag) {
        if (!is_valid_http_entity_tag(validating.etag_.value_)) {
            return http_cache_validator_match::none;
        }
        // RFC 9111 §4.3.4: absent a stored tag, another shared strong
        // validator can still identify this response for freshening.
    } else if (validating.etag_.status_ == unique_lookup_status::found) {
        const auto stored_tag = cached.etag_.value_;
        const auto validating_tag = validating.etag_.value_;
        if (detail::http_is_weak_etag(validating_tag)) {
            return http_weak_etag_equals(stored_tag, validating_tag) ? http_cache_validator_match::weak : http_cache_validator_match::none;
        }
        return http_strong_etag_equals(stored_tag, validating_tag) ? http_cache_validator_match::strong : http_cache_validator_match::none;
    }
    if (cached.modified_.status_ == unique_lookup_status::repeated || validating.modified_.status_ == unique_lookup_status::repeated) {
        return http_cache_validator_match::none;
    }
    if (validating.modified_.status_ == unique_lookup_status::found) {
        const auto modified = detail::parse_http_date_fields(cached.modified_.value_, rfc850_reference, detail::http_date_case::ascii_insensitive);
        const auto validated = detail::parse_http_date_fields(validating.modified_.value_, rfc850_reference, detail::http_date_case::ascii_insensitive);
        if (!modified || !validated || *modified != *validated) {
            return http_cache_validator_match::none;
        }
        const bool strong = is_strong_cache_last_modified(cached, *modified, rfc850_reference);
        if (introducing_etag && (!strong || !is_strong_cache_last_modified(validating, *validated, rfc850_reference))) {
            return http_cache_validator_match::none;
        }
        return strong ? http_cache_validator_match::strong : http_cache_validator_match::weak;
    }
    return !introducing_etag && cached.etag_.status_ == unique_lookup_status::absent && cached.modified_.status_ == unique_lookup_status::absent ? http_cache_validator_match::unvalidated : http_cache_validator_match::none;
}

bool weaken_http_cache_etag(editable_http_headers headers) {
    const auto etag = find_unique_http_header(headers.headers(), "ETag");
    if (etag.status_ != unique_lookup_status::found) {
        return etag.status_ == unique_lookup_status::absent;
    }
    const auto value = http_trim_ows(etag.value_);
    if (!is_valid_http_entity_tag(value)) {
        return false;
    }
    if (!value.starts_with("W/")) {
        if (value.size() <= 254U) {
            std::array<char, 256> weak_buffer{'W', '/'};
            std::copy(value.begin(), value.end(), weak_buffer.data() + 2);
            headers.set("ETag", std::string_view(weak_buffer.data(), value.size() + 2U));
        } else {
            const auto weak = weaken_http_etag(value);
            headers.set("ETag", weak);
        }
    }
    return true;
}

bool merge_http_304_response_headers(editable_http_headers cached_headers, const http_header_range_view& not_modified_headers) {
    if (match_http_cache_validators(cached_headers.headers(), not_modified_headers) == http_cache_validator_match::none) {
        return false;
    }
    const auto nominated = parse_http_connection_nominated_fields(not_modified_headers);
    if (nominated.status() != http_connection_fields_status::valid) {
        return false;
    }
    detail::http_header_descriptor_storage<planned_304_line, 16> lines;
    bool age_seen = false;
    const auto append_line = [&](std::string_view name, std::string_view value) {
        planned_304_line line{name, value};
        if (http_ascii_equals_ignore_case(name, "Age")) {
            // RFC 9111 §5.1: an invalid first Age is not repaired by a later one.
            if (std::exchange(age_seen, true)) {
                return;
            }
            const auto age = parse_http_age_field(value);
            if (!age) {
                return;
            }
            line.value_ = age->digits_;
        } else {
            const bool repeated = std::ranges::any_of(lines.view(), [name](const planned_304_line& earlier) noexcept {
                return http_ascii_equals_ignore_case(earlier.name_, name);
            });
            if (repeated) {
                // RFC 9111 §4.2.1: use the first Expires value.
                if (http_ascii_equals_ignore_case(name, "Expires")) {
                    return;
                }
                if (!replaces_on_repeated_304_field(name)) {
                    line.mode_ = http_response_header_mode::append;
                }
            }
        }
        lines.append(line);
    };
    for (const auto field : not_modified_headers) {
        if (is_valid_http_header_name(field.name()) && is_valid_http_header_value(field.value()) && !is_http_hop_by_hop_or_nominated_field(field.name(), nominated) && !is_http_304_cache_merge_excluded_header(field.name())) {
            append_line(field.name(), field.value());
        }
    }
    const auto planned = lines.view();
    // Age belongs to the previous validation even when the 304 omits it.
    if (planned.empty()) {
        cached_headers.remove("Age");
        return true;
    }
    // Only the candidate changes during the edit. Even a self-merge can
    // borrow the original block until the transaction publishes its result.
    cached_headers.transact([planned](editable_http_headers candidate) {
        candidate.remove_if([planned](std::string_view name) noexcept {
            return http_ascii_equals_ignore_case(name, "Age") || std::ranges::any_of(planned, [name](const planned_304_line& line) noexcept {
                return http_ascii_equals_ignore_case(name, line.name_);
            });
        });
        for (const auto& line : planned) {
            if (line.mode_ == http_response_header_mode::append) {
                candidate.append(line.name_, line.value_);
            } else {
                candidate.set(line.name_, line.value_);
            }
        }
    }, planned.size());
    return true;
}

}  // namespace ruvia
