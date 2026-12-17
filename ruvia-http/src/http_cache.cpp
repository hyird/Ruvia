#include "ruvia/http_cache.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "http_field_text.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header_views.h"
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

}  // namespace

void cache_control_field_parser::update(std::string_view value) noexcept {
    detail::http_visit_comma_separated_quoted(value, [this](std::string_view token) noexcept {
        const auto eq = token.find('=');
        const bool has_argument = eq != std::string_view::npos;
        const auto name = eq == std::string_view::npos ? token : token.substr(0, eq);
        const auto arg = eq == std::string_view::npos ? std::string_view{} : token.substr(eq + 1);
        const auto parse_field_qualified = [this, has_argument, arg](cache_control_directive directive, cache_control_directive unqualified, cache_control::nominated_field_set& fields) noexcept {
            // RFC 9111 §§5.2.2.3 and 5.2.2.7: restrictive directives fail
            // closed to their unqualified form when the field list is absent,
            // malformed, or unparseable.
            value_.set(directive);
            if (value_.has(unqualified)) {
                return;
            }
            const auto add_field = [&fields](std::string_view field_name) noexcept {
                return fields.add_lowercase(field_name);
            };
            if (!has_argument || !is_http_token_or_quoted_string(arg) || !parse_nominated_field_list_arg(arg, add_field)) {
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
                if (http_ascii_equals_ignore_case(name, "no-store")) {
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
    [[nodiscard]] static std::optional<cache_control> parse(http_structured_parser parser) {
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
    return detail::targeted_cache_control_access::parse(http_structured_parser{http_structured_text_input{value}});
}

std::optional<cache_control> parse_targeted_cache_control(const http_header_range_view& headers, std::string_view header_name) {
    if (header_name.empty()) {
        return std::nullopt;
    }
    return detail::targeted_cache_control_access::parse(http_structured_parser{http_structured_header_input{headers.begin(), headers.end(), header_name}});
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

}  // namespace ruvia
