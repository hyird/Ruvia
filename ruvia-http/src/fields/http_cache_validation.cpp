#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "fields/http_date_parts.h"
#include "fields/http_field_kind.h"
#include "fields/http_field_text.h"
#include "fields/http_field_validation.h"
#include "fields/http_negotiation_common.h"
#include "message/http_message_access.h"
#include "message/http_message_framing_fields.h"
#include "multipart/http_multipart_syntax.h"
#include "ruvia/decimal_text.h"
#include "ruvia/detail/http_digest_fields.h"
#include "ruvia/detail/parsed_http_date.h"
#include "ruvia/detail/response_header_batch.h"
#include "ruvia/http_cache.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_proxy_forwarding.h"
#include "ruvia/http_representation.h"

namespace ruvia {
namespace {

class vary_header_value_cursor final {
public:
    vary_header_value_cursor(const http_header_range_view& headers, std::string_view field_name) noexcept :
        next_(headers.begin()),
        fields_left_(headers.size()),
        field_name_(field_name),
        fold_separators_(field_name == "accept" || field_name == "accept-charset" || field_name == "accept-encoding" || field_name == "accept-language") {}

    // An all-empty list is present, but contributes no members when
    // combined with other lines (RFC 9110 §5.6.1.2, RFC 9111 §4.1).
    [[nodiscard]] bool next_line(bool first = false) noexcept {
        bool present = false;
        while (fields_left_ != 0) {
            const auto field = *next_;
            ++next_;
            --fields_left_;
            if (http_ascii_equals_ignore_case(field.name(), field_name_)) {
                line_ = http_trim_ows(field.value());
                // Raw header views can bypass wire parsing. In particular,
                // a newline cannot be data in the line-delimited cache key.
                if (!is_valid_http_field_value_bytes(line_)) {
                    valid_ = false;
                    return false;
                }
                if (quote_ == quote_mode::none) {
                    parameter_ = parameter_kind::other;
                    if (fold_separators_) {
                        begin_member();
                        if (line_.empty()) {
                            present = true;
                            continue;
                        }
                    }
                }
                return true;
            }
        }
        // A field boundary can supply an escaped comma, but the end of
        // the combined value cannot complete a quoted-pair or quoted-string.
        if (quote_ != quote_mode::none) {
            valid_ = false;
        }
        return first && present;
    }

    // RFC 9111 §4.1: borrow up to the next edit. Only Accept-family
    // fields fold OWS and token case. The view lasts until the next call.
    [[nodiscard]] std::string_view next_part() noexcept {
        if (std::exchange(charset_member_, false)) {
            auto rest = line_;
            const auto label = detail::take_http_token(rest);
            if (!label.empty() && parameter_ends_here(rest)) {
                if (const auto canonical = detail::registered_charset_token(label); !canonical.empty()) {
                    line_ = rest;
                    return canonical;
                }
            }
        }
        if (!pending_charset_.empty()) {
            return std::exchange(pending_charset_, {});
        }
        if (quote_ == quote_mode::token && line_.starts_with('"')) {
            line_.remove_prefix(1);
            quote_ = quote_mode::none;
        }
        if (quote_ != quote_mode::none && redundant_escape(line_)) {
            line_.remove_prefix(1);
        }
        if (line_.empty()) {
            if (!next_line()) {
                return {};
            }
            // Split Cookie lines use "; " (RFC 9113 §8.2.3, RFC 9114 §4.2.1).
            return field_name_ == "cookie" ? "; " : ", ";
        }
        if (!fold_separators_) {
            return std::exchange(line_, {});
        }
        std::size_t size = 0;
        for (; size < line_.size(); ++size) {
            const char ch = line_[size];
            if (ch == '"') {
                if (quote_ == quote_mode::token) {
                    break;
                }
                quote_ = quote_ == quote_mode::none ? quote_mode::literal : quote_mode::none;
            } else if (quote_ != quote_mode::none && ch == '\\') {
                if (redundant_escape(line_.substr(size))) {
                    break;
                }
                if (size + 1 < line_.size()) {
                    ++size;
                }
            } else if (quote_ != quote_mode::none && (!folds_value() || ch < 'A' || ch > 'Z')) {
                continue;
            } else if (folds_separator(ch)) {
                if (ch == ';' || line_.size() - size < 3 || line_[size + 1] != ' ' || line_[size + 2] == ',' || is_http_ows_char(line_[size + 2])) {
                    break;
                }
                // Route charset names and legacy codings through begin_member().
                const auto member = line_.substr(size + 2);
                if (field_name_ == "accept-charset" || is_legacy_coding(member)) {
                    break;
                }
                reset_weight_budget(member);
                parameter_ = parameter_kind::other;
                ++size;
            } else if (is_http_ows_char(ch)) {
                break;
            } else if (ch == '=') {
                // RFC 9110 §§5.6.6, 12.4.2: media parameters may quote a
                // token, but a quoted weight is not a valid qvalue.
                // Keep nonstandard spacing in the key, but never fold a
                // case-sensitive value as if it were a parameter name.
                while (size + 1 < line_.size() && is_http_ows_char(line_[size + 1])) {
                    ++size;
                }
                const auto value = line_.substr(size + 1);
                if (parameter_ == parameter_kind::count || parameter_ == parameter_kind::charset) {
                    auto rest = value;
                    const auto spelling = detail::consume_http_parameter_value(rest);
                    if (!spelling.empty() && parameter_ends_here(rest)) {
                        const auto prefix = line_.substr(0, size + 1);
                        if (parameter_ == parameter_kind::charset) {
                            pending_charset_ = detail::registered_charset_token(spelling);
                            if (!pending_charset_.empty()) {
                                line_ = rest;
                                return prefix;
                            }
                        } else if (const auto start = detail::http_message_count_start(spelling, count_kind_)) {
                            // Leave significant quoted-pairs to the normal token cursor.
                            line_.remove_prefix(prefix.size() + *start);
                            quote_ = spelling.starts_with('"') ? quote_mode::token : quote_mode::none;
                            return prefix;
                        }
                    }
                }
                if (value.starts_with('"') && field_name_ == "accept" && parameter_ != parameter_kind::weight && quoted_parameter_is_token(value)) {
                    const auto prefix = line_.substr(0, size + 1);
                    line_.remove_prefix(size + 2);
                    quote_ = quote_mode::token;
                    return prefix;
                }
                if (!folds_value()) {
                    const auto length = http_token_prefix_size(value);
                    auto token = value.substr(0, length);
                    // RFC 9111 §4.1, RFC 9110 §12.4.2: explicit weights
                    // compare numerically. Never repair an invalid qvalue.
                    if (parameter_ == parameter_kind::weight && length > 1 && (token.ends_with('0') || token.ends_with('.')) && parse_http_quality_value(token) && parameter_ends_here(value.substr(length))) {
                        while (token.ends_with('0')) {
                            token.remove_suffix(1);
                        }
                        if (token.ends_with('.')) {
                            token.remove_suffix(1);
                        }
                        const auto prefix = line_.substr(0, size + 1 + token.size());
                        line_.remove_prefix(size + 1 + length);
                        return prefix;
                    }
                    size += length;
                }
            } else if (ch >= 'A' && ch <= 'Z') {
                if (size != 0) {
                    break;
                }
                folded_ = static_cast<char>(http_ascii_to_lower(static_cast<unsigned char>(ch)));
                line_.remove_prefix(1);
                return {&folded_, 1};
            }
        }
        if (size != 0) {
            const auto part = line_.substr(0, size);
            line_.remove_prefix(size);
            return part;
        }
        // A trimmed line cannot end in OWS.
        detail::skip_http_ows(line_);
        if (!folds_separator(line_.front())) {
            return " ";
        }
        const char separator = line_.front();
        line_.remove_prefix(1);
        detail::skip_http_ows(line_);
        // RFC 9110 §8.3.1 and RFC 3676 §4: case folding applies equally
        // to token and quoted values, and depends on the media range.
        parameter_ = parameter_kind::other;
        if (separator == ';') {
            // RFC 9110 §§5.6.6, 12.5.1: Accept media ranges can have
            // empty parameter slots. They contribute no constraints.
            if (field_name_ == "accept" && weight_budget_ >= 0) {
                skip_parameter_separators(line_);
                if (line_.empty() || line_.starts_with(',')) {
                    return next_member();
                }
            }
            auto name = parameter_name();
            if (http_ascii_equals_ignore_case(name, "q")) {
                const bool omit = weight_budget_ > 0 && line_[1] == '=' && consume_default_weight();
                if (weight_budget_ > 0) {
                    weight_budget_ = 0;
                }
                if (!omit) {
                    parameter_ = parameter_kind::weight;
                    return "; ";
                }
                if (line_.empty() || line_.starts_with(',')) {
                    return next_member();
                }
                name = parameter_name();
            } else if (weight_budget_ > 0) {
                --weight_budget_;
            }
            if (field_name_ == "accept") {
                if (media_.folds_parameter(name, access_type_)) {
                    parameter_ = http_ascii_equals_ignore_case(name, "charset") ? parameter_kind::charset : parameter_kind::folded;
                } else if (const auto count = media_.count_parameter(name)) {
                    parameter_ = parameter_kind::count;
                    count_kind_ = *count;
                }
            }
            return "; ";
        }
        return next_member();
    }

    [[nodiscard]] bool valid() const noexcept {
        return valid_;
    }

    [[nodiscard]] bool matches(vary_header_value_cursor& other) noexcept {
        // A quote can change how subsequent lines normalize. Start scanning
        // at that line even when both sides have exactly the same prefix.
        for (bool first = true;; first = false) {
            const bool present = next_line(first);
            if (present != other.next_line(first)) {
                return false;
            }
            if (!present) {
                return true;
            }
            if (line_ != other.line_ || (fold_separators_ && line_.find('"') != std::string_view::npos)) {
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
    enum class quote_mode { none,
        literal,
        token };
    enum class parameter_kind { other,
        folded,
        charset,
        count,
        weight };

    [[nodiscard]] bool folds_value() const noexcept {
        return parameter_ == parameter_kind::folded || parameter_ == parameter_kind::charset;
    }

    [[nodiscard]] static bool folds_separator(char ch) noexcept {
        return ch == ',' || ch == ';';
    }

    // RFC 9110 §5.6.4: only DQUOTE and backslash need to stay escaped.
    // At a field-line boundary the escaped octet is the joining comma.
    // Quoted weights are nonstandard: an upstream origin need not apply
    // our recovery rules, so retain their wire spelling in Vary keys.
    [[nodiscard]] bool redundant_escape(std::string_view value) const noexcept {
        return parameter_ != parameter_kind::weight && value.starts_with('\\') && (value.size() == 1 || (value[1] != '"' && value[1] != '\\'));
    }

    [[nodiscard]] static bool quoted_parameter_is_token(std::string_view value) noexcept {
        http_quoted_string_cursor cursor(value);
        unsigned char byte = 0;
        while (cursor.next(byte)) {
            if (!is_http_token_char(byte)) {
                return false;
            }
        }
        if (!cursor.closed() || cursor.consumed() == 2) {
            return false;
        }
        return parameter_ends_here(value.substr(cursor.consumed()));
    }

    [[nodiscard]] static bool parameter_ends_here(std::string_view rest) noexcept {
        rest = http_trim_ows(rest);
        return rest.empty() || folds_separator(rest.front());
    }

    [[nodiscard]] std::string_view parameter_name() const noexcept {
        const auto length = http_token_prefix_size(line_);
        auto rest = line_.substr(length);
        detail::skip_http_ows(rest);
        return rest.starts_with('=') ? line_.substr(0, length) : std::string_view{};
    }

    static void skip_parameter_separators(std::string_view& rest) noexcept {
        while (rest.starts_with(';')) {
            rest.remove_prefix(1);
            detail::skip_http_ows(rest);
        }
    }

    // RFC 9110 §§12.4.2, 12.5.1: Accept can have constraints after q.
    // Only omit a default if the rest of this member proves it is unique
    // and removing it cannot bring an over-limit range back into budget.
    [[nodiscard]] bool consume_default_weight() noexcept {
        const auto value = line_.substr(2);
        if (!value.starts_with('1')) {
            return false;
        }
        const auto length = http_token_prefix_size(value);
        if (!parse_http_quality_value(value.substr(0, length))) {
            return false;
        }
        auto rest = value.substr(length);
        detail::skip_http_ows(rest);
        if (!rest.empty() && !rest.starts_with(',')) {
            if (field_name_ != "accept" || !valid_weight_suffix(rest)) {
                return false;
            }
            skip_parameter_separators(rest);
        }
        line_ = rest;
        return true;
    }

    [[nodiscard]] bool valid_weight_suffix(std::string_view rest) const noexcept {
        auto budget = weight_budget_;
        const auto read_constraint = [&budget](std::string_view name, std::string_view& input) noexcept {
            return --budget > 0 && !http_ascii_equals_ignore_case(name, "q") && detail::consume_http_list_parameter_value(input);
        };
        return visit_member_parameters(rest, read_constraint);
    }

    // Access-Type can follow SITE or MODE, even after a continued quoted
    // parameter. Never infer transfer semantics from an ambiguous selector.
    [[nodiscard]] std::string_view external_access_type(std::string_view rest) const noexcept {
        std::string_view access;
        const auto read = [&access](std::string_view name, std::string_view& input) noexcept {
            if (!http_ascii_equals_ignore_case(name, "access-type")) {
                return detail::consume_http_list_parameter_value(input);
            }
            if (!access.empty()) {
                return false;
            }
            access = detail::consume_http_parameter_value(input);
            return !access.empty();
        };
        return visit_member_parameters(rest, read) ? access : std::string_view{};
    }

    [[nodiscard]] bool visit_member_parameters(std::string_view rest, const auto& read_constraint) const noexcept {
        bool quoted = false;
        const auto valid_part = [&](std::string_view input) noexcept {
            const bool continued = quoted;
            input = input.substr(0, detail::http_scan_unquoted_delimiter(input, 0, ',', quoted));
            return (!continued || detail::consume_http_list_quoted_tail(input)) && detail::consume_http_parameters(input, read_constraint);
        };
        if (!valid_part(rest)) {
            return false;
        }
        if (quoted) {
            // A field boundary inside a quoted value contributes data, not a
            // new member. Look ahead without advancing the emitting cursor.
            auto lookahead = *this;
            lookahead.quote_ = quote_mode::literal;
            do {
                if (!lookahead.next_line() || !valid_part(lookahead.line_)) {
                    return false;
                }
            } while (quoted);
        }
        return true;
    }

    [[nodiscard]] bool is_legacy_coding(std::string_view member) const noexcept {
        if (field_name_ != "accept-encoding" || !http_ascii_starts_with_ignore_case(member, "x-")) {
            return false;
        }
        const auto coding = member.substr(0, http_token_prefix_size(member));
        return detail::is_legacy_coding_token(coding) && parameter_ends_here(member.substr(coding.size()));
    }

    // Zero allows empty slots but prevents eliding a repeated or 65th
    // parameter. A missing member disables both edits.
    void reset_weight_budget(std::string_view member) noexcept {
        constexpr int media_limit = detail::max_media_parameters;
        const bool accept = field_name_ == "accept";
        if (accept) {
            const auto end = member.find_first_of(";,");
            const auto token = http_trim_ows(member.substr(0, end));
            const auto slash = token.find('/');
            media_ = slash == std::string_view::npos ? detail::http_media_type_parts{} : detail::http_media_type_parts{token.substr(0, slash), token.substr(slash + 1)};
            access_type_ = end != member.npos && member[end] == ';' && media_.equals("message", "external-body") ? external_access_type(member.substr(end)) : std::string_view{};
        }
        const int limit = accept ? media_limit : 1;
        weight_budget_ = member.starts_with(';') ? -1 : limit;
    }

    void begin_member() noexcept {
        while (line_.starts_with(',')) {
            line_.remove_prefix(1);
            detail::skip_http_ows(line_);
        }
        if (is_legacy_coding(line_)) {
            line_.remove_prefix(2);
        }
        reset_weight_budget(line_);
        charset_member_ = field_name_ == "accept-charset";
    }

    [[nodiscard]] std::string_view next_member() noexcept {
        begin_member();
        return line_.empty() && !next_line() ? "" : ", ";
    }

    http_header_range_view::iterator next_;
    std::size_t fields_left_;
    std::string_view field_name_;
    std::string_view line_;
    bool fold_separators_;
    bool charset_member_{false};
    std::string_view pending_charset_;
    bool valid_{true};
    detail::http_media_type_parts media_{};
    std::string_view access_type_;
    int weight_budget_{};
    quote_mode quote_{quote_mode::none};
    parameter_kind parameter_{parameter_kind::other};
    detail::message_count count_kind_{};
    char folded_{};
};

struct http_age_field final {
    std::uint64_t seconds_;
    // Borrows the received field value.
    std::string_view digits_;
};

[[nodiscard]] std::optional<http_age_field> parse_http_age_field(std::string_view field_value) noexcept {
    // RFC 9111 §5.1: discard later members before validating the first.
    const auto spelling = http_trim_ows(field_value.substr(0, field_value.find(',')));
    if (const auto age = parse_saturating_decimal(spelling)) {
        return http_age_field{*age, spelling};
    }
    return std::nullopt;
}

[[nodiscard]] bool is_http_304_cache_merge_excluded_header(const detail::http_field_classification& field, std::string_view name) noexcept {
    using enum detail::http_field_kind;
    switch (field.kind_) {
        case trailer:
        case forwarded:
        case early_data:
        case content_type:
        case content_range:
        case content_length:
        case content_encoding:
        case transfer_encoding:
            return true;
        case other:
            // Legacy Digest and Content-MD5 have no registry slot.
            return detail::http_digest_field(name) != detail::http_digest_scope::none;
        default:
            return detail::is_integrity_field(field.kind_);
    }
}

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
            switch (detail::classify_http_field_name(field.name()).response_bit_) {
                case detail::response_header_etag:
                    etag_.add_occurrence(http_trim_ows(field.value()));
                    break;
                case detail::response_header_date:
                    date_.add_occurrence(field.value());
                    break;
                case detail::response_header_connection:
                    if (!nominated_) {
                        nominated_.emplace();
                    }
                    nominated_->update(field.value());
                    break;
                case detail::response_header_last_modified:
                    modified_.add_occurrence(field.value());
                    break;
                case detail::response_header_content_encoding:
                    codings_ = field.value();
                    return true;
            }
        }
        return false;
    }

    // Content codings use the same comma-separated token grammar as field
    // names. An empty result ends the stack; nullopt rejects malformed input.
    [[nodiscard]] std::optional<std::string_view> next_coding() noexcept {
        while (!codings_.empty() || read_to_encoding()) {
            const auto member = detail::read_http_field_name_member(codings_);
            // Match the decoder's treatment of a received identity token:
            // it adds no layer to the stack (RFC 9110 §§8.4, 12.5.3).
            if (!member.name_ || (!member.name_->empty() && !http_ascii_equals_ignore_case(*member.name_, "identity"))) {
                return member.name_;
            }
        }
        return std::string_view{};
    }

    [[nodiscard]] bool valid_metadata() const noexcept {
        if (etag_.status_ == unique_lookup_status::repeated || modified_.status_ == unique_lookup_status::repeated || date_.status_ == unique_lookup_status::repeated) {
            return false;
        }
        if (!nominated_) {
            return true;
        }
        // Dropping a nominated policy or selector can refresh the wrong
        // variant under stale rules (RFC 9110 §7.6.1, RFC 9111 §3.2).
        return nominated_->status() == http_connection_fields_status::valid && std::ranges::none_of(nominated_->tokens(), [](std::string_view token) {
            constexpr auto metadata = detail::response_header_etag | detail::response_header_last_modified | detail::response_header_content_encoding |
                detail::response_header_date | detail::response_header_age | detail::response_header_expires | detail::response_header_cache_control | detail::response_header_vary;
            const auto& field = detail::classify_http_field_name(token);
            return (field.response_bit_ & metadata) != 0 || field.kind_ == detail::http_field_kind::cdn_cache_control;
        });
    }

    std::optional<http_connection_nominated_fields> nominated_;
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
        // Omission preserves the stored stack, not a malformed coding list.
        while (const auto coding = cached.next_coding()) {
            if (coding->empty()) {
                return true;
            }
        }
        return false;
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
        if (!http_ascii_equals_ignore_case(detail::canonical_coding(*left), detail::canonical_coding(*right))) {
            return false;
        }
    }
}

[[nodiscard]] bool is_strong_cache_last_modified(const cache_validator_fields& fields, const detail::parsed_http_date& modified, std::optional<std::time_t> rfc850_reference) noexcept {
    if (fields.date_.status_ != unique_lookup_status::found) {
        return false;
    }
    const auto date = detail::parse_http_date_fields(fields.date_.value_, rfc850_reference, detail::http_date_context::cache);
    return date && detail::http_date_minute_elapsed(modified, *date);
}

}  // namespace

http_vary_spec& http_vary_spec::operator=(const http_vary_spec& other) {
    // In-place vector assignment can leave a mixture of two selector sets.
    if (this != &other) {
        *this = http_vary_spec(other);
    }
    return *this;
}

void http_vary_spec::update(std::string_view field_value) {
    if (wildcard_) {
        return;
    }
    const auto status = http_visit_token_list(field_value, http_field_list_role::recipient, [&](std::string_view token) {
        if (token == "*") {
            return false;
        }
        // Probe borrowed text before owning it: repeated Vary names need no
        // temporary lowercase allocation.
        const auto it = std::ranges::lower_bound(field_names_, token, [](std::string_view left, std::string_view right) noexcept {
            return std::ranges::lexicographical_compare(left, right, {}, http_ascii_to_lower, http_ascii_to_lower);
        });
        if (it == field_names_.end() || !http_ascii_equals_ignore_case(*it, token)) {
            try {
                field_names_.insert(it, http_ascii_lowercase(token));
            } catch (...) {
                // Earlier members may already be committed. A partial Vary
                // must not select a stored response, even after unwinding.
                wildcard_ = true;
                field_names_.clear();
                throw;
            }
        }
        return true;
    });
    // Never reuse a response on a partial set of selecting fields (RFC 9111 §4.1).
    if (status != http_field_list_parse_status::ok) {
        wildcard_ = true;
        field_names_.clear();
    }
}

void http_vary_spec::update_headers(const http_header_range_view& headers) {
    if (wildcard_) {
        return;
    }
    const auto selects = [](http_header_view field) noexcept {
        return http_ascii_equals_ignore_case(field.name(), "Vary");
    };
    auto first = std::ranges::find_if(headers, selects);
    const auto end = headers.end();
    if (first == end) {
        return;
    }
    const auto value = (*first).value();
    ++first;
    // Inserting a selector can move inline strings borrowed by later lines.
    // Keep the original storage alive only when a later read depends on it.
    const auto aliases = [this, selects](http_header_view field) noexcept {
        if (field.name().size() != std::string_view("Vary").size()) {
            return false;
        }
        const auto selected_value = selects(field) ? field.value() : std::string_view{};
        return std::ranges::any_of(field_names_, [&](const std::string& name) noexcept {
            return detail::http_text_aliases_string(field.name(), name) || detail::http_text_aliases_string(selected_value, name);
        });
    };
    http_vary_spec original;
    if (!field_names_.empty() && std::ranges::any_of(first, end, aliases)) {
        original = std::move(*this);
        try {
            *this = original;
        } catch (...) {
            wildcard_ = true;
            throw;
        }
    }
    update(value);
    for (; !wildcard_ && first != end; ++first) {
        const auto field = *first;
        if (selects(field)) {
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
    std::optional<std::string> result(std::in_place);
    auto& key = *result;
    for (const auto& field_name : vary.field_names()) {
        vary_header_value_cursor cursor(request_headers, field_name);
        if (!cursor.next_line(true)) {
            if (!cursor.valid()) {
                return std::nullopt;
            }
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
        if (!cursor.valid()) {
            return std::nullopt;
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
        if (!first_cursor.matches(second_cursor) || !first_cursor.valid() || !second_cursor.valid()) {
            return false;
        }
    }
    return true;
}

std::optional<std::uint64_t> parse_http_age(std::string_view field_value) noexcept {
    const auto age = parse_http_age_field(field_value);
    return age ? std::optional(age->seconds_) : std::nullopt;
}

std::uint64_t compute_http_cache_age(const http_header_range_view& response_headers, std::time_t request_time, std::time_t response_time, std::time_t now) noexcept {
    http_cache_age_input input{.request_time_ = request_time, .response_time_ = response_time, .now_ = now};
    std::optional<std::string_view> date_field;
    for (const auto field : response_headers) {
        if (http_ascii_equals_ignore_case(field.name(), "Date")) {
            // Date is a singleton, unlike Age with its first-member recovery.
            // Never extend freshness by choosing between conflicting clocks.
            if (date_field) {
                return (std::numeric_limits<std::uint64_t>::max)();
            }
            date_field = field.value();
        } else if (!input.age_value_ && http_ascii_equals_ignore_case(field.name(), "Age")) {
            // An invalid first Age counts as zero; later lines cannot replace it.
            input.age_value_ = parse_http_age(field.value()).value_or(0);
        }
    }
    if (date_field) {
        if (const auto date = detail::parse_http_date_fields(*date_field, response_time, detail::http_date_context::cache)) {
            // Only apparent_age sees :60 as one second before its normalized midnight.
            input.date_value_ = date->seconds_ - date->leap_second_;
        }
    }
    return compute_http_cache_age(input);
}

bool is_http_304_forbidden_header(std::string_view field_name) noexcept {
    const auto& field = detail::classify_http_field_name(field_name);
    return is_http_304_cache_merge_excluded_header(field, field_name) || field.kind_ == detail::http_field_kind::content_language || field.name_ == "content-disposition";
}

void sanitize_http_304_response_headers(editable_http_headers headers) noexcept {
    headers.remove_if(is_http_304_forbidden_header);
}

namespace {

[[nodiscard]] http_cache_validator_match match_cache_fields(cache_validator_fields& cached, cache_validator_fields& validating, std::optional<std::time_t> rfc850_reference) noexcept {
    if (!read_matching_cache_validators(cached, validating) || !cached.valid_metadata() || !validating.valid_metadata()) {
        return http_cache_validator_match::none;
    }
    const bool has_etag = validating.etag_.status_ == unique_lookup_status::found;
    const bool has_stored_etag = cached.etag_.status_ == unique_lookup_status::found;
    const auto stored_tag = cached.etag_.value_;
    const auto validating_tag = validating.etag_.value_;
    auto tag_match = http_cache_validator_match::none;
    if (has_etag && has_stored_etag && http_weak_etag_equals(stored_tag, validating_tag)) {
        if (detail::http_is_weak_etag(validating_tag)) {
            tag_match = http_cache_validator_match::weak;
        } else if (!detail::http_is_weak_etag(stored_tag)) {
            return http_cache_validator_match::strong;
        }
    } else if ((has_etag && !is_valid_http_entity_tag(validating_tag)) || (has_stored_etag && !is_valid_http_entity_tag(stored_tag))) {
        return http_cache_validator_match::none;
    }
    // A changed tag does not veto an independent strong date match
    // (RFC 9111 §4.3.4). A strong tag can change with metadata alone.
    if (validating.modified_.status_ == unique_lookup_status::found) {
        const auto validated = detail::parse_http_date_fields(validating.modified_.value_, rfc850_reference, detail::http_date_context::cache);
        // RFC 9111 §4.3.4: use a weak tag match only in the absence of
        // a strong validator. A shared strong date can also introduce a tag.
        const bool strong_date = validated && is_strong_cache_last_modified(validating, *validated, rfc850_reference);
        if (has_etag && !strong_date) {
            return tag_match;
        }
        const auto modified = detail::parse_http_date_fields(cached.modified_.value_, rfc850_reference, detail::http_date_context::cache);
        if (!modified || !validated || *modified != *validated) {
            return http_cache_validator_match::none;
        }
        // RFC 9111 §4.3.4 selects the update set by the new response.
        // A weak date can identify only the most recent matching entry.
        if (!strong_date) {
            return http_cache_validator_match::weak;
        }
        return is_strong_cache_last_modified(cached, *modified, rfc850_reference) ? http_cache_validator_match::strong : http_cache_validator_match::none;
    }
    return !has_etag && cached.etag_.status_ == unique_lookup_status::absent && cached.modified_.status_ == unique_lookup_status::absent ? http_cache_validator_match::unvalidated : tag_match;
}

}  // namespace

http_cache_validator_match match_http_cache_validators(const http_header_range_view& cached_headers, const http_header_range_view& validating_headers, std::optional<std::time_t> rfc850_reference) noexcept {
    cache_validator_fields cached(cached_headers);
    cache_validator_fields validating(validating_headers);
    return match_cache_fields(cached, validating, rfc850_reference);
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

bool merge_http_304_response_headers(editable_http_headers cached_headers, const http_header_range_view& not_modified_headers, std::optional<std::time_t> rfc850_reference) {
    cache_validator_fields cached(cached_headers.headers());
    cache_validator_fields validating(not_modified_headers);
    if (match_cache_fields(cached, validating, rfc850_reference) == http_cache_validator_match::none) {
        return false;
    }
    static constexpr http_connection_nominated_fields empty;
    const auto& nominated = validating.nominated_ ? *validating.nominated_ : empty;
    detail::http_header_descriptor_storage<http_header_view> lines;
    // Check before handing off to any storage adapter (RFC 9110 §5.3).
    std::uint64_t seen = 0;
    for (auto field : not_modified_headers) {
        const auto name = field.name();
        // Reject malformed field lines before filtering (RFC 9110 §5.5).
        // Dropping one could promote a later Age or Expires to first place.
        const auto value = http_trim_ows(field.value());
        const auto& classification = detail::classify_http_field_name(name);
        if (!classification.valid_name(name) || !is_valid_http_field_value_bytes(value)) {
            return false;
        }
        if (is_http_hop_by_hop_or_nominated_field(name, nominated) || is_http_304_cache_merge_excluded_header(classification, name)) {
            continue;
        }
        const auto singleton = classification.response_singleton_bit();
        if ((seen & singleton) != 0) {
            // RFC 9111 §§4.2.1, 5.1: only the first value counts, even
            // when a malformed first Age was discarded.
            if (singleton == detail::response_header_age || singleton == detail::response_header_expires) {
                continue;
            }
            return false;
        }
        seen |= singleton;
        field = http_header_view::forward(name, value);
        if (singleton == detail::response_header_age) {
            const auto age = parse_http_age_field(field.value());
            if (!age) {
                continue;
            }
            field = {name, age->digits_};
        }
        lines.append(field);
    }
    // Age belongs to the previous validation even when the 304 omits it.
    constexpr std::array<std::string_view, 1> discard_names{"Age"};
    detail::http_response_header_batch_access::freshen(cached_headers, {.fields_ = lines.view(), .discard_names_ = discard_names});
    return true;
}

}  // namespace ruvia
