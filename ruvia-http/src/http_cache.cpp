#include "ruvia/http_cache.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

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
        switch (name.size()) {
            case 6U:
                if (!has_argument && http_ascii_equals_ignore_case(name, "public")) {
                    value_.set(cache_control_directive::public_);
                }
                break;
            case 7U:
                if (http_ascii_equals_ignore_case(name, "max-age")) {
                    if (!max_age_seen_) {
                        max_age_seen_ = true;
                        value_.max_age_ = parse_delta_seconds(arg);
                    }
                } else if (http_ascii_equals_ignore_case(name, "private")) {
                    if (!has_argument) {
                        value_.set(cache_control_directive::private_);
                        value_.set(cache_control_directive::private_unqualified);
                        value_.private_fields_.clear();
                    } else if (is_http_token_or_quoted_string(arg)) {
                        value_.set(cache_control_directive::private_);
                        if (!value_.is_unqualified_private()) {
                            const bool added = parse_nominated_field_list_arg(arg, [this](std::string_view field_name) noexcept {
                                return value_.private_fields_.add_lowercase(field_name);
                            });
                            if (!added) {
                                value_.set(cache_control_directive::private_unqualified);
                                value_.private_fields_.clear();
                            }
                        }
                    }
                }
                break;
            case 8U:
                if (!has_argument && http_ascii_equals_ignore_case(name, "no-store")) {
                    value_.set(cache_control_directive::no_store);
                } else if (http_ascii_equals_ignore_case(name, "no-cache")) {
                    if (!has_argument) {
                        value_.set(cache_control_directive::no_cache);
                        value_.set(cache_control_directive::no_cache_unqualified);
                        value_.no_cache_fields_.clear();
                    } else if (is_http_token_or_quoted_string(arg)) {
                        value_.set(cache_control_directive::no_cache);
                        if (!value_.is_unqualified_no_cache()) {
                            const bool added = parse_nominated_field_list_arg(arg, [this](std::string_view field_name) noexcept {
                                return value_.no_cache_fields_.add_lowercase(field_name);
                            });
                            if (!added) {
                                value_.set(cache_control_directive::no_cache_unqualified);
                                value_.no_cache_fields_.clear();
                            }
                        }
                    }
                } else if (http_ascii_equals_ignore_case(name, "s-maxage")) {
                    if (!s_max_age_seen_) {
                        s_max_age_seen_ = true;
                        value_.s_max_age_ = parse_delta_seconds(arg);
                    }
                }
                break;
            case 9U:
                if (!has_argument && http_ascii_equals_ignore_case(name, "immutable")) {
                    value_.set(cache_control_directive::immutable);
                } else if (http_ascii_equals_ignore_case(name, "max-stale")) {
                    if (!max_stale_seen_) {
                        max_stale_seen_ = true;
                        if (!has_argument) {
                            value_.set(cache_control_directive::max_stale_any);
                        } else {
                            value_.max_stale_ = parse_delta_seconds(arg);
                        }
                    }
                } else if (http_ascii_equals_ignore_case(name, "min-fresh")) {
                    if (!min_fresh_seen_) {
                        min_fresh_seen_ = true;
                        value_.min_fresh_ = parse_delta_seconds(arg);
                    }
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
                    if (!stale_if_error_seen_) {
                        stale_if_error_seen_ = true;
                        value_.stale_if_error_ = parse_delta_seconds(arg);
                    }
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
                    if (!stale_while_revalidate_seen_) {
                        stale_while_revalidate_seen_ = true;
                        value_.stale_while_revalidate_ = parse_delta_seconds(arg);
                    }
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
        parser.ows();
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
            http_structured_item item{
                .kind_ = http_structured_item::kind_type::boolean,
                .boolean_ = true,
            };
            if (parser.consume('=')) {
                item = {};
                const bool retain_text = (key == "private" || key == "no-cache") && !parser.empty() && parser.input_.peek() != ':' && parser.input_.peek() != '%';
                if (!parser.member(item, retain_text)) {
                    return std::nullopt;
                }
            } else if (!parser.parameters()) {
                return std::nullopt;
            }

            const auto apply_bool_directive = [&](cache_control_directive dir) noexcept {
                if (item.kind_ == http_structured_item::kind_type::boolean) {
                    if (item.boolean_) {
                        result.set(dir);
                    } else {
                        result.clear_directive(dir);
                    }
                } else {
                    result.clear_directive(dir);
                }
            };
            const auto apply_delta_directive = [&](std::optional<std::uint64_t>& target) noexcept {
                if (item.kind_ == http_structured_item::kind_type::integer && item.integer_ >= 0) {
                    target = static_cast<std::uint64_t>(item.integer_);
                } else {
                    target.reset();
                }
            };
            const auto apply_qualified_directive = [&](cache_control_directive flag_dir, cache_control_directive unqual_dir, cache_control::nominated_field_set& fields) noexcept {
                if (item.kind_ == http_structured_item::kind_type::boolean) {
                    fields.clear();
                    if (item.boolean_) {
                        result.set(flag_dir);
                        result.set(unqual_dir);
                    } else {
                        result.clear_directive(flag_dir);
                        result.clear_directive(unqual_dir);
                    }
                } else if (item.kind_ == http_structured_item::kind_type::string || item.kind_ == http_structured_item::kind_type::token) {
                    fields.clear();
                    result.clear_directive(unqual_dir);
                    result.set(flag_dir);
                    std::array<char, 256> unescaped{};
                    std::string_view list_text = item.text();
                    if (item.kind_ == http_structured_item::kind_type::string && item.has_escapes_) {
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
                if (item.kind_ == http_structured_item::kind_type::boolean && item.boolean_) {
                    result.set(cache_control_directive::max_stale_any);
                    result.max_stale_.reset();
                } else if (item.kind_ == http_structured_item::kind_type::integer && item.integer_ >= 0) {
                    result.clear_directive(cache_control_directive::max_stale_any);
                    result.max_stale_ = static_cast<std::uint64_t>(item.integer_);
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

bool strip_http_cache_private_headers(editable_http_headers headers, const cache_control& control, std::span<const std::string_view> protected_fields) noexcept {
    if (control.no_store() || control.is_unqualified_private()) {
        return false;
    }
    for (const auto name : protected_fields) {
        if (control.has_private_field(name)) {
            return false;
        }
    }
    if (control.private_field_count() != 0) {
        detail::http_header_edit_access::remove_matching(headers, [&control](std::string_view name) noexcept {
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
        detail::http_header_edit_access::remove_matching(headers, [&control](std::string_view name) noexcept {
            return control.has_no_cache_field(name);
        });
    }
    return true;
}

namespace {

template <std::size_t inline_capacity>
struct small_cache_text_sink final {
    std::array<char, inline_capacity> buffer_{};
    std::size_t size_{0};
    std::string overflow_;
    std::size_t reserve_hint_{0};

    void append(std::string_view text) {
        if (!overflow_.empty()) {
            overflow_.append(text);
            return;
        }
        if (text.size() <= buffer_.size() - size_) {
            std::copy(text.begin(), text.end(), buffer_.data() + size_);
            size_ += text.size();
            return;
        }
        overflow_.reserve((std::max)(reserve_hint_, size_ + text.size() + 32));
        overflow_.append(buffer_.data(), size_);
        overflow_.append(text);
    }

    void push_back(char ch) {
        append(std::string_view(&ch, 1));
    }

    [[nodiscard]] bool empty() const noexcept {
        return size_ == 0 && overflow_.empty();
    }

    [[nodiscard]] std::string_view view() const noexcept {
        return !overflow_.empty() ? std::string_view(overflow_) : std::string_view(buffer_.data(), size_);
    }
};

template <typename sink_type>
void append_preserved_cache_control_directives(std::string_view field_value, sink_type& output) {
    detail::http_visit_comma_separated_quoted(field_value, [&](std::string_view token) {
        const auto eq = token.find('=');
        const auto name = http_trim_ows(eq == std::string_view::npos ? token : token.substr(0, eq));
        if (name.empty() || http_ascii_equals_ignore_case(name, "max-age")) {
            return true;
        }
        if (!output.empty()) {
            output.append(", ");
        }
        output.append(token);
        return true;
    });
}

template <typename sink_type>
void finish_rewritten_cache_control_max_age(sink_type& output, std::optional<std::uint64_t> client_max_age) {
    if (!client_max_age) {
        return;
    }
    if (!output.empty()) {
        output.append(", ");
    }
    output.append("max-age=");
    std::array<char, max_decimal_size> buffer{};
    output.append(format_decimal(buffer, *client_max_age));
}

class vary_header_value_cursor final {
public:
    vary_header_value_cursor(const http_header_range_view& headers, std::string_view field_name) noexcept :
        headers_(headers),
        field_name_(field_name),
        fold_separators_(field_name == "accept" || field_name == "accept-charset" || field_name == "accept-encoding" || field_name == "accept-language") {
        move_to_matching_header(0);
        present_ = current_index_ < headers_.size();
    }

    [[nodiscard]] bool present() const noexcept {
        return present_;
    }

    [[nodiscard]] std::optional<char> next() noexcept {
        if (pending_space_) {
            pending_space_ = false;
            return ' ';
        }
        for (;;) {
            if (pos_ < current_slice_.size()) {
                if (!fold_separators_) {
                    return current_slice_[pos_++];
                }
                const char ch = current_slice_[pos_];
                if (in_quotes_) {
                    if (escaped_) {
                        escaped_ = false;
                    } else if (ch == '\\') {
                        escaped_ = true;
                    } else if (ch == '"') {
                        in_quotes_ = false;
                    }
                } else if (is_http_ows_char(ch)) {
                    skip_ows();
                    if (pos_ != current_slice_.size() && folds_separator(current_slice_[pos_])) {
                        continue;
                    }
                    return ' ';
                } else if (folds_separator(ch)) {
                    ++pos_;
                    skip_ows();
                    pending_space_ = true;
                    return ch;
                } else if (ch == '"') {
                    in_quotes_ = true;
                }
                ++pos_;
                return ch;
            }
            if (current_index_ >= headers_.size()) {
                return std::nullopt;
            }
            move_to_matching_header(current_index_ + 1);
            if (current_index_ >= headers_.size()) {
                return std::nullopt;
            }
            pending_space_ = true;
            return ',';
        }
    }

private:
    // RFC 9111 §4.1: elide syntax-only OWS. The Accept family permits
    // OWS on both sides of commas and semicolons (RFC 9110 §12.5).
    [[nodiscard]] static bool folds_separator(char ch) noexcept {
        return ch == ',' || ch == ';';
    }

    void skip_ows() noexcept {
        while (pos_ < current_slice_.size() && is_http_ows_char(current_slice_[pos_])) {
            ++pos_;
        }
    }

    void move_to_matching_header(std::size_t start) noexcept {
        for (current_index_ = start; current_index_ < headers_.size(); ++current_index_) {
            const auto header = headers_[current_index_];
            if (http_ascii_equals_ignore_case(header.name(), field_name_)) {
                current_slice_ = http_trim_ows(header.value());
                pos_ = 0;
                in_quotes_ = false;
                escaped_ = false;
                return;
            }
        }
        current_slice_ = {};
        pos_ = 0;
    }

    const http_header_range_view& headers_;
    std::string_view field_name_;
    bool fold_separators_;
    std::size_t current_index_{0};
    std::string_view current_slice_{};
    std::size_t pos_{0};
    bool present_{false};
    bool pending_space_{false};
    bool in_quotes_{false};
    bool escaped_{false};
};

enum class field_304_action : std::uint8_t {
    replace_all,
    set,
    append,
};

struct planned_304_line final {
    std::string_view name_;
    std::string_view value_;
    field_304_action action_{field_304_action::replace_all};
};

// These headers replace earlier 304 lines rather than appending to them.
[[nodiscard]] bool replaces_on_repeated_304_field(std::string_view name) noexcept {
    return http_ascii_equals_ignore_case(name, "Date") || http_ascii_equals_ignore_case(name, "ETag") || http_ascii_equals_ignore_case(name, "Content-Location") || http_ascii_equals_ignore_case(name, "Last-Modified");
}
}  // namespace

std::string rewrite_http_cache_control_max_age(std::string_view field_value, std::optional<std::uint64_t> client_max_age) {
    std::string output;
    output.reserve(field_value.size() + 28U);
    append_preserved_cache_control_directives(field_value, output);
    finish_rewritten_cache_control_max_age(output, client_max_age);
    return output;
}

std::string rewrite_http_cache_control_max_age(const http_header_range_view& headers, std::optional<std::uint64_t> client_max_age) {
    std::string output;
    std::size_t total_size = 28U;
    for (const auto field : headers) {
        if (http_ascii_equals_ignore_case(field.name(), "Cache-Control")) {
            total_size += field.value().size() + 2U;
        }
    }
    output.reserve(total_size);
    for (const auto field : headers) {
        if (http_ascii_equals_ignore_case(field.name(), "Cache-Control")) {
            append_preserved_cache_control_directives(field.value(), output);
        }
    }
    finish_rewritten_cache_control_max_age(output, client_max_age);
    return output;
}

void rewrite_http_response_cache_max_age(editable_http_headers response_headers, std::optional<std::uint64_t> client_max_age) {
    small_cache_text_sink<256> rewritten;
    for (const auto field : response_headers.headers()) {
        if (http_ascii_equals_ignore_case(field.name(), "Cache-Control")) {
            rewritten.reserve_hint_ += field.value().size() + 2U;
        }
    }
    for (const auto field : response_headers.headers()) {
        if (http_ascii_equals_ignore_case(field.name(), "Cache-Control")) {
            append_preserved_cache_control_directives(field.value(), rewritten);
        }
    }
    finish_rewritten_cache_control_max_age(rewritten, client_max_age);
    response_headers.transact([&rewritten, client_max_age](editable_http_headers candidate) {
        if (rewritten.empty()) {
            candidate.remove("Cache-Control");
        } else {
            candidate.set("Cache-Control", rewritten.view());
        }
        if (client_max_age) {
            candidate.remove("Expires");
        }
    });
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
    std::string key;
    for (const auto& field_name : vary.field_names()) {
        key.append(field_name);
        vary_header_value_cursor cursor(request_headers, field_name);
        if (cursor.present()) {
            key.append(":1:");
            while (const auto byte = cursor.next()) {
                key.push_back(*byte);
            }
        } else {
            key.append(":0");
        }
        key.push_back('\n');
    }
    return key;
}

bool http_vary_requests_match(const http_vary_spec& vary, const http_header_range_view& first_request, const http_header_range_view& second_request) noexcept {
    if (vary.is_wildcard()) {
        return false;
    }
    for (const auto& field_name : vary.field_names()) {
        vary_header_value_cursor first_cursor(first_request, field_name);
        vary_header_value_cursor second_cursor(second_request, field_name);
        if (first_cursor.present() != second_cursor.present()) {
            return false;
        }
        if (!first_cursor.present()) {
            continue;
        }
        for (;;) {
            const auto first_char = first_cursor.next();
            const auto second_char = second_cursor.next();
            if (first_char != second_char) {
                return false;
            }
            if (!first_char.has_value()) {
                break;
            }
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
    std::optional<std::time_t> date_value;
    std::optional<std::uint64_t> age_value;
    bool age_seen = false;
    bool date_at_leap_second = false;
    for (const auto field : response_headers) {
        if (!date_value.has_value() && http_ascii_equals_ignore_case(field.name(), "Date")) {
            date_value = detail::parse_http_cache_date(field.value(), response_time);
            date_at_leap_second = date_value && detail::http_date_uses_leap_second(field.value());
        } else if (!age_seen && http_ascii_equals_ignore_case(field.name(), "Age")) {
            age_seen = true;
            age_value = parse_http_age(field.value());
        }
    }
    if (date_at_leap_second && response_time >= *date_value) {
        // An explicit :60 is one second before its normalized time_t.
        // Apply that second only to the age inferred from Date (RFC 9111 §4.2.3).
        const auto date_age = compute_http_cache_age(date_value, std::nullopt, response_time, response_time, now);
        const auto corrected_age = compute_http_cache_age(std::nullopt, age_value, request_time, response_time, now);
        return (std::max)(saturating_add(date_age, std::uint64_t{1}), corrected_age);
    }
    return compute_http_cache_age(date_value, age_value, request_time, response_time, now);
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

// Stream the coding stack across field lines without joining or allocating.
class cache_content_encoding_cursor final {
public:
    explicit cache_content_encoding_cursor(const http_header_range_view& headers) noexcept :
        field_(headers.begin()),
        end_(headers.end()) {}

    [[nodiscard]] std::string_view next() noexcept {
        while (true) {
            if (!remaining_.empty()) {
                const auto comma = remaining_.find(',');
                const auto token = http_trim_ows(remaining_.substr(0, comma));
                remaining_ = comma == std::string_view::npos ? std::string_view{} : remaining_.substr(comma + 1);
                if (!token.empty()) {
                    if (!is_valid_http_header_name(token)) {
                        valid_ = false;
                        return {};
                    }
                    return token;
                }
            } else {
                if (field_ == end_) {
                    return {};
                }
                const auto field = *field_++;
                if (http_ascii_equals_ignore_case(field.name(), "Content-Encoding")) {
                    present_ = true;
                    remaining_ = field.value();
                }
            }
        }
    }

    bool valid_{true};
    bool present_{false};

private:
    http_header_range_view::iterator field_;
    http_header_range_view::iterator end_;
    std::string_view remaining_;
};

[[nodiscard]] bool cache_content_encodings_match(const http_header_range_view& cached, const http_header_range_view& validating) noexcept {
    cache_content_encoding_cursor left(cached);
    cache_content_encoding_cursor right(validating);
    auto right_token = right.next();
    if (!right.present_) {
        return true;
    }
    while (true) {
        const auto left_token = left.next();
        const bool equal = http_ascii_equals_ignore_case(left_token, right_token) ||
            (is_http_gzip_coding_token(left_token) && is_http_gzip_coding_token(right_token)) ||
            (detail::is_http_compress_coding_token(left_token) && detail::is_http_compress_coding_token(right_token));
        if (!left.valid_ || !right.valid_ || !equal) {
            return false;
        }
        if (left_token.empty()) {
            return true;
        }
        right_token = right.next();
    }
}

struct cache_validator_fields final {
    http_unique_field_lookup etag_;
    http_unique_field_lookup modified_;
    http_unique_field_lookup date_;

    explicit cache_validator_fields(const http_header_range_view& headers) noexcept {
        for (const auto field : headers) {
            if (http_ascii_equals_ignore_case(field.name(), "ETag")) {
                etag_.add_occurrence(http_trim_ows(field.value()));
            } else if (http_ascii_equals_ignore_case(field.name(), "Last-Modified")) {
                modified_.add_occurrence(field.value());
            } else if (http_ascii_equals_ignore_case(field.name(), "Date")) {
                date_.add_occurrence(field.value());
            }
        }
    }
};

[[nodiscard]] bool is_strong_cache_last_modified(const cache_validator_fields& fields, std::time_t modified, bool modified_at_leap_second, std::optional<std::time_t> rfc850_reference) noexcept {
    if (fields.date_.status_ != unique_lookup_status::found) {
        return false;
    }
    const auto date = detail::parse_http_cache_date(fields.date_.value_, rfc850_reference);
    // The date parser represents :60 as the next midnight. The encoded
    // interval from that leap second to a later Date is one second short.
    const auto minimum_encoded_interval = modified_at_leap_second ? 59U : 60U;
    return date && *date >= modified &&
        static_cast<std::uint64_t>(*date) - static_cast<std::uint64_t>(modified) >= minimum_encoded_interval;
}

// Every name the replacement lines carry is retired from the stored block, then
// the lines are written back in order.
void replace_stored_304_fields(editable_http_headers stored_headers, std::span<const planned_304_line> replacements) {
    // Age measures time since the most recent origin validation, so the
    // previously stored value cannot survive an Age-less 304.
    stored_headers.remove("Age");
    for (const auto& line : replacements) {
        if (line.action_ == field_304_action::replace_all) {
            stored_headers.remove(line.name_);
        }
    }
    for (const auto& line : replacements) {
        if (line.action_ == field_304_action::append) {
            stored_headers.append(line.name_, line.value_);
        } else {
            stored_headers.set(line.name_, line.value_);
        }
    }
}

[[nodiscard]] bool header_range_overlaps(const http_header_range_view& cached, std::span<const planned_304_line> lines) noexcept {
    for (const auto& line : lines) {
        for (const auto existing : cached) {
            if (detail::http_text_overlaps(line.name_, existing.name()) || detail::http_text_overlaps(line.name_, existing.value()) || detail::http_text_overlaps(line.value_, existing.name()) || detail::http_text_overlaps(line.value_, existing.value())) {
                return true;
            }
        }
    }
    return false;
}

}  // namespace

http_cache_validator_match match_http_cache_validators(const http_header_range_view& cached_headers, const http_header_range_view& validating_headers, std::optional<std::time_t> rfc850_reference) noexcept {
    if (!cache_content_encodings_match(cached_headers, validating_headers)) {
        return http_cache_validator_match::none;
    }
    const cache_validator_fields cached(cached_headers);
    const cache_validator_fields validating(validating_headers);
    if (cached.etag_.status_ == unique_lookup_status::repeated || validating.etag_.status_ == unique_lookup_status::repeated) {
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
        const auto modified = detail::parse_http_cache_date(cached.modified_.value_, rfc850_reference);
        const auto validated = detail::parse_http_cache_date(validating.modified_.value_, rfc850_reference);
        const bool modified_at_leap_second = detail::http_date_uses_leap_second(cached.modified_.value_);
        if (!modified || !validated || *modified != *validated || modified_at_leap_second != detail::http_date_uses_leap_second(validating.modified_.value_)) {
            return http_cache_validator_match::none;
        }
        const bool strong = is_strong_cache_last_modified(cached, *modified, modified_at_leap_second, rfc850_reference);
        if (introducing_etag && (!strong || !is_strong_cache_last_modified(validating, *validated, modified_at_leap_second, rfc850_reference))) {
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
    std::array<planned_304_line, 16> inline_lines{};
    std::size_t inline_count = 0;
    std::vector<planned_304_line> overflow_lines;
    bool age_seen = false;
    const auto append_line = [&](std::string_view name, std::string_view value) {
        planned_304_line line{name, value, field_304_action::replace_all};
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
            line.action_ = field_304_action::set;  // The commit already clears Age.
        } else {
            const auto current = overflow_lines.empty() ? std::span<const planned_304_line>(inline_lines.data(), inline_count) : std::span<const planned_304_line>(overflow_lines);
            const bool repeated = std::ranges::any_of(current, [name](const planned_304_line& earlier) noexcept {
                return http_ascii_equals_ignore_case(earlier.name_, name);
            });
            if (repeated) {
                // RFC 9111 §4.2.1: use the first Expires value.
                if (http_ascii_equals_ignore_case(name, "Expires")) {
                    return;
                }
                line.action_ = replaces_on_repeated_304_field(name) ? field_304_action::set : field_304_action::append;
            }
        }
        if (!overflow_lines.empty()) {
            overflow_lines.push_back(line);
        } else if (inline_count < inline_lines.size()) {
            inline_lines[inline_count++] = line;
        } else {
            overflow_lines.reserve(not_modified_headers.size());
            overflow_lines.assign(inline_lines.begin(), inline_lines.end());
            overflow_lines.push_back(line);
        }
    };
    for (const auto field : not_modified_headers) {
        if (is_valid_http_header_name(field.name()) && is_valid_http_header_value(field.value()) && !is_http_hop_by_hop_or_nominated_field(field.name(), nominated) && !is_http_304_cache_merge_excluded_header(field.name())) {
            append_line(field.name(), field.value());
        }
    }
    const auto planned = overflow_lines.empty() ? std::span<planned_304_line>(inline_lines.data(), inline_count) : std::span<planned_304_line>(overflow_lines);
    if (planned.empty()) {
        replace_stored_304_fields(cached_headers, planned);
        return true;
    }
    std::vector<http_header> owned_lines;
    if (header_range_overlaps(cached_headers.headers(), planned)) {
        // Retarget the plan before editing the aliased block. Reserve once so
        // the owned text remains stable until all replacements are applied.
        owned_lines.reserve(planned.size());
        for (auto& line : planned) {
            const auto& owned = owned_lines.emplace_back(line.name_, line.value_);
            line.name_ = owned.name();
            line.value_ = owned.value();
        }
    }
    // Several lines are rewritten: an http_response takes all of them or none.
    cached_headers.transact([planned](editable_http_headers candidate) {
        replace_stored_304_fields(candidate, planned);
    }, planned.size());
    return true;
}

}  // namespace ruvia
