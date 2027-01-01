#include "ruvia/http_cache.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "fields/http_field_text.h"
#include "fields/http_sf_parser.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header_views.h"

namespace ruvia {
namespace {

void parse_first_delta_seconds(std::string_view arg, bool& seen, std::optional<std::uint64_t>& seconds) noexcept {
    if (!seen) {
        seen = true;
        seconds = detail::parse_delta_seconds(arg);
    }
}

[[nodiscard]] bool parse_nominated_field_list_arg(std::string_view arg, bool continued, bool more, auto&& add_field) {
    if (!continued) {
        if (!arg.starts_with('"')) {
            return is_valid_http_header_name(arg) && add_field(arg, arg.size());
        }
        arg.remove_prefix(1);
    }
    if (!more) {
        if (!arg.ends_with('"')) {
            return false;
        }
        arg.remove_suffix(1);
    }

    // Report both the source span and decoded length to skip unescaping plain names.
    std::size_t name_start = 0;
    std::size_t name_end = 0;
    std::size_t name_size = 0;
    bool trailing_ows = false;
    for (std::size_t byte_offset = 0;; ++byte_offset) {
        // Even a quoted-pair encoding the implicit comma separates names
        // after decoding, so no field name can straddle a line boundary.
        const auto start = byte_offset;
        if (byte_offset < arg.size() && arg[byte_offset] == '\\') {
            if (++byte_offset == arg.size() && !more) {
                return false;
            }
        }
        const auto byte = static_cast<unsigned char>(byte_offset == arg.size() ? ',' : arg[byte_offset]);
        if (byte == ',') {
            if (name_size != 0) {
                if (!add_field(arg.substr(name_start, name_end - name_start), name_size)) {
                    return false;
                }
            }
            if (byte_offset == arg.size()) {
                return true;
            }
            name_size = 0;
            trailing_ows = false;
        } else if (is_http_ows_char(static_cast<char>(byte))) {
            trailing_ows = name_size != 0;
        } else {
            if (trailing_ows || !is_http_token_char(byte)) {
                return false;
            }
            if (name_size == 0) {
                name_start = start;
            }
            name_end = byte_offset + 1;
            ++name_size;
        }
    }
}

// RFC 8246 §2 ignores the value, not malformed syntax. A closing quote
// must end the argument, even when the list walker sees another open quote.
[[nodiscard]] bool valid_immutable_argument(std::string_view part, bool continued) noexcept {
    return (continued ? detail::consume_http_list_quoted_tail(part) : detail::consume_http_list_parameter_value(part)) && part.empty();
}

[[nodiscard]] bool is_cache_restriction(std::string_view name) noexcept {
    return http_ascii_equals_ignore_case(name, "private") || http_ascii_equals_ignore_case(name, "no-cache") || http_ascii_equals_ignore_case(name, "no-store");
}

[[nodiscard]] bool is_bare_no_transform(std::string_view directive) noexcept {
    return http_ascii_equals_ignore_case(directive, "no-transform");
}

[[nodiscard]] bool line_has_no_transform(std::string_view line, bool& quoted) noexcept {
    bool found = false;
    detail::visit_http_list_line(line, quoted, [&found](std::string_view part, bool continued) noexcept {
        found = !continued && is_bare_no_transform(part);
        return !found;
    });
    return found;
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
    cache_control_rewrite(const auto& source, std::optional<std::uint64_t> client_max_age) {
        preserve_directives(source);
        if (qualifier_start_ != 0) {
            text_.truncate(qualifier_start_);
        }
        // A retained extension can span lines. Validate the combined policy
        // before an open quoted-string could swallow the new max-age.
        if (!text_.empty() && !is_valid_http_response_field(cache_control_name, text_.view())) {
            throw std::invalid_argument("Cannot regenerate invalid Cache-Control directives");
        }
        if (client_max_age) {
            std::array<char, max_decimal_size> digits;
            text_.append_member("max-age=", format_decimal(digits, *client_max_age));
        }
    }

    [[nodiscard]] std::string_view view() const& noexcept {
        return text_.view();
    }

    [[nodiscard]] std::string take() && {
        return std::move(text_).take();
    }

private:
    void preserve_directives(std::string_view field_value) {
        detail::visit_http_list_line(field_value, quoted_, [this](std::string_view token, bool continued) {
            if (continued && qualifier_start_ != 0) {
                append_qualifier(token, true);
                return true;
            }
            if (continued && pending_immutable_) {
                const bool valid = valid_immutable_argument(token, true);
                pending_immutable_ = valid && quoted_;
                if (valid && !quoted_) {
                    text_.append_member("immutable");
                }
                return true;
            }
            if (!continued) {
                const auto eq = token.find('=');
                const auto name = http_trim_ows(token.substr(0, eq));
                preserve_ = !name.empty() && !http_ascii_equals_ignore_case(name, "max-age");
                // A rewritten response is generated locally. Keep recognized
                // values in sender form even when the peer used the alternate
                // spelling permitted on receipt (RFC 9111 §5.2).
                if (eq != std::string_view::npos && is_cache_restriction(name)) {
                    preserve_ = false;
                    text_.append_member(name);
                    if (eq == name.size() && !http_ascii_equals_ignore_case(name, "no-store")) {
                        qualifier_start_ = text_.view().size();
                        append_qualifier(token.substr(eq + 1), false);
                    }
                    return true;
                }
                if (eq == name.size() && http_ascii_equals_ignore_case(name, "immutable")) {
                    // RFC 8246 §2: ignore the argument, not the directive.
                    // Never promote a directive inside a continued quoted value.
                    const bool valid = valid_immutable_argument(token.substr(eq + 1), false);
                    if (quoted_) {
                        preserve_ = false;
                        pending_immutable_ = valid;
                        return true;
                    }
                    if (valid) {
                        text_.append_member(name);
                        return true;
                    }
                }
                if (eq == name.size() && !quoted_ && token.substr(eq + 1).starts_with('"') && (http_ascii_equals_ignore_case(name, "s-maxage") || http_ascii_equals_ignore_case(name, "stale-if-error") || http_ascii_equals_ignore_case(name, "stale-while-revalidate"))) {
                    // RFC 9111 §1.2.2: saturate for arithmetic, not for forwarding.
                    text_.append_member(token.substr(0, eq + 1));
                    append_seconds(token.substr(eq + 2));
                    return true;
                }
            }
            if (preserve_) {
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

    void append_seconds(std::string_view tail) {
        std::size_t start = 0;
        for (std::size_t i = 0; i < tail.size(); ++i) {
            if (tail[i] == '"' && i + 1 == tail.size() && i != 0) {
                text_.append_bytes(tail.substr(start, i - start));
                return;
            }
            if (tail[i] == '\\') {
                text_.append_bytes(tail.substr(start, i - start));
                start = ++i;
            }
            if (i == tail.size() || tail[i] < '0' || tail[i] > '9') {
                break;
            }
        }
        throw std::invalid_argument("Invalid quoted Cache-Control seconds");
    }

    // RFC 9110 §5.6.1: ignore empty #field-name members on receipt,
    // but never regenerate them inside private or no-cache. As in the
    // cache parser, a malformed or unfinished qualifier restricts all fields.
    void append_qualifier(std::string_view arg, bool continued) {
        const bool valid = parse_nominated_field_list_arg(arg, continued, quoted_, [this](std::string_view name, std::size_t size) {
            text_.append_bytes(text_.view().size() == qualifier_start_ ? "=\"" : ", ");
            // Field names are tokens: no decoded byte needs quoting (§5.6.4).
            while (size != name.size()) {
                const auto escape = name.find('\\');
                text_.append_bytes(name.substr(0, escape));
                name.remove_prefix(escape + 1);
                size -= escape;
            }
            text_.append_bytes(name);
            return true;
        });
        if (!valid) {
            text_.truncate(qualifier_start_);
        } else if (quoted_) {
            return;
        } else if (text_.view().size() != qualifier_start_) {
            text_.append_bytes("\"");
        }
        qualifier_start_ = 0;
    }

    std::size_t qualifier_start_{0};
    detail::http_field_list_text text_;
    bool quoted_{false};
    bool preserve_{false};
    bool pending_immutable_{false};
};

}  // namespace

void cache_control_field_parser::update(std::string_view value) noexcept {
    detail::visit_http_list_line(value, quoted_, [this](std::string_view token, bool continued) noexcept {
        const auto parse_field_qualified = [this, continued](cache_control_directive directive, std::string_view arg) noexcept {
            const bool privacy = directive == cache_control_directive::private_;
            const auto unqualified = privacy ? cache_control_directive::private_unqualified : cache_control_directive::no_cache_unqualified;
            auto& fields = privacy ? value_.private_fields_ : value_.no_cache_fields_;
            if (!continued) {
                value_.set(directive);
                if (value_.has(unqualified)) {
                    return;
                }
                saw_field_name_ = false;
            }
            const auto add_field = [this, &fields](std::string_view field_name, std::size_t size) noexcept {
                saw_field_name_ = true;
                if (size == field_name.size()) {
                    return fields.add_lowercase(field_name);
                }
                std::array<char, (std::numeric_limits<std::uint8_t>::max)()> decoded;
                if (size > decoded.size()) {
                    return false;
                }
                std::size_t used = 0;
                for (const char byte : field_name) {
                    if (byte != '\\') {
                        decoded[used++] = byte;
                    }
                }
                return fields.add_lowercase({decoded.data(), used});
            };
            // RFC 9111 §§5.2.2.4 and 5.2.2.7: do not expose a partial
            // field list. An incomplete or malformed list is unqualified.
            if (!parse_nominated_field_list_arg(arg, continued, quoted_, add_field) || (!quoted_ && !saw_field_name_)) {
                value_.set(unqualified);
                fields.clear();
            } else if (quoted_) {
                value_.set(unqualified);
                pending_directive_ = directive;
            } else if (continued) {
                value_.clear_directive(unqualified);
            }
        };
        if (continued) {
            const auto pending = std::exchange(pending_directive_, {});
            if (pending == cache_control_directive::private_ || pending == cache_control_directive::no_cache) {
                parse_field_qualified(pending, token);
            } else if (pending == cache_control_directive::immutable && valid_immutable_argument(token, true)) {
                if (quoted_) {
                    pending_directive_ = pending;
                } else {
                    value_.set(pending);
                }
            }
            return true;
        }
        const auto eq = token.find('=');
        const bool has_argument = eq != std::string_view::npos;
        const auto name = http_trim_ows(token.substr(0, eq));
        // Whitespace before '=' must not hide a restriction or narrow its
        // scope. Do not repair freshness grants or other directives.
        if (has_argument && eq != name.size() && !is_cache_restriction(name)) {
            return true;
        }
        const auto arg = eq == name.size() ? token.substr(eq + 1) : std::string_view{};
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
                    parse_field_qualified(cache_control_directive::private_, arg);
                }
                break;
            case 8U:
                if (http_ascii_equals_ignore_case(name, "no-store")) {
                    value_.set(cache_control_directive::no_store);
                } else if (http_ascii_equals_ignore_case(name, "no-cache")) {
                    parse_field_qualified(cache_control_directive::no_cache, arg);
                } else if (http_ascii_equals_ignore_case(name, "s-maxage")) {
                    parse_first_delta_seconds(arg, s_max_age_seen_, value_.s_max_age_);
                }
                break;
            case 9U:
                // RFC 8246 §2 ignores the argument, not the directive.
                if (http_ascii_equals_ignore_case(name, "immutable") && (!has_argument || valid_immutable_argument(arg, false))) {
                    if (quoted_) {
                        pending_directive_ = cache_control_directive::immutable;
                    } else {
                        value_.set(cache_control_directive::immutable);
                    }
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
                } else if (!has_argument && http_ascii_equals_ignore_case(name, "must-understand")) {
                    value_.set(cache_control_directive::must_understand);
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
    bool quoted = false;
    return line_has_no_transform(field_value, quoted);
}

bool has_http_cache_no_transform(const http_header_range_view& headers) noexcept {
    bool quoted = false;
    for (const auto field : headers) {
        if (is_cache_control_line(field) && line_has_no_transform(field.value(), quoted)) {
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
    [[nodiscard]] static std::optional<cache_control> parse(http_sf_parser parser) {
        parser.spaces();
        if (parser.empty()) {
            return std::nullopt;
        }
        std::optional<cache_control> parsed(std::in_place);
        auto& result = *parsed;
        while (!parser.empty()) {
            const auto key = parser.key();
            http_sf_value item;
            if (key == "private" || key == "no-cache") {
                const bool privacy = key == "private";
                const auto flag = privacy ? cache_control_directive::private_ : cache_control_directive::no_cache;
                const auto unqualified = privacy ? cache_control_directive::private_unqualified : cache_control_directive::no_cache_unqualified;
                auto& fields = privacy ? result.private_fields_ : result.no_cache_fields_;
                fields.clear();
                // The inserted comma separates names. Keep parsing SF syntax
                // after an unusable list, but never expose a partial set.
                bool valid = true;
                const auto add = [&fields](std::string_view name) noexcept {
                    return fields.add_lowercase(name);
                };
                const auto collect = [&](std::string_view chunk) noexcept {
                    valid = valid && !item.has_escapes_ && http_visit_token_list(chunk, http_field_list_role::recipient, add) == http_field_list_parse_status::ok;
                };
                if (!parser.dictionary_value(item, collect)) {
                    return std::nullopt;
                }
                if (item.kind_ != http_sf_value::kind_type::string && item.boolean() != true) {
                    result.clear_directive(flag);
                    result.clear_directive(unqualified);
                    continue;
                }
                result.set(flag);
                if (valid && fields.count_ != 0) {
                    result.clear_directive(unqualified);
                } else {
                    fields.clear();
                    result.set(unqualified);
                }
                continue;
            }
            if (key.empty() || !parser.dictionary_value(item)) {
                return std::nullopt;
            }

            const auto apply_bool_directive = [&](cache_control_directive dir) noexcept {
                if (item.boolean() == true) {
                    result.set(dir);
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

            if (key == "no-store") {
                apply_bool_directive(cache_control_directive::no_store);
            } else if (key == "no-transform") {
                apply_bool_directive(cache_control_directive::no_transform);
            } else if (key == "must-revalidate") {
                apply_bool_directive(cache_control_directive::must_revalidate);
            } else if (key == "must-understand") {
                apply_bool_directive(cache_control_directive::must_understand);
            } else if (key == "proxy-revalidate") {
                apply_bool_directive(cache_control_directive::proxy_revalidate);
            } else if (key == "public") {
                apply_bool_directive(cache_control_directive::public_);
            } else if (key == "immutable") {
                apply_bool_directive(cache_control_directive::immutable);
            } else if (key == "max-age") {
                apply_delta_directive(result.max_age_);
            } else if (key == "s-maxage") {
                apply_delta_directive(result.s_max_age_);
            } else if (key == "stale-while-revalidate") {
                apply_delta_directive(result.stale_while_revalidate_);
            } else if (key == "stale-if-error") {
                apply_delta_directive(result.stale_if_error_);
            }
        }
        return parsed;
    }
};

}  // namespace detail

std::optional<cache_control> parse_targeted_cache_control(std::string_view value) noexcept {
    return detail::targeted_cache_control_access::parse(detail::http_sf_parser{value});
}

std::optional<cache_control> parse_targeted_cache_control(const http_header_range_view& headers, std::string_view header_name) {
    if (header_name.empty()) {
        return std::nullopt;
    }
    return detail::targeted_cache_control_access::parse(detail::http_sf_parser{headers, header_name});
}

targeted_cache_control_selection resolve_targeted_cache_control(const http_header_range_view& headers, std::span<const borrowed_text> target_headers) {
    for (const auto target_entry : target_headers) {
        const auto target_name = target_entry.view();
        // RFC 9213 §2.2: neither standard field can override a targeted policy.
        if (target_name.empty() || http_ascii_equals_ignore_case(target_name, cache_control_name) || http_ascii_equals_ignore_case(target_name, "Expires")) {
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
    const auto first_standard = std::ranges::find_if(headers, is_cache_control_line);
    const auto end = headers.end();
    if (first_standard == end) {
        return {};
    }
    return {
        .control_ = parse_cache_control_lines(first_standard, end),
        .selected_header_ = cache_control_name,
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
    return cache_control_rewrite(field_value, client_max_age).take();
}

std::string rewrite_http_cache_control_max_age(const http_header_range_view& headers, std::optional<std::uint64_t> client_max_age) {
    return cache_control_rewrite(headers, client_max_age).take();
}

void rewrite_http_response_cache_max_age(editable_http_headers response_headers, std::optional<std::uint64_t> client_max_age) {
    const cache_control_rewrite rewritten(response_headers.headers(), client_max_age);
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
