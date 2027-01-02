#include "multipart/http_multipart_syntax.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "fields/http_field_text.h"
#include "fields/http_field_validation.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_multipart.h"
#include "ruvia/url_encoding.h"
#include "uri/http_uri_syntax.h"

namespace ruvia::detail {

namespace {

[[nodiscard]] inline bool http_valid_mime_field_name(std::string_view value) noexcept {
    if (value.empty()) {
        return false;
    }
    return std::ranges::all_of(value, [](char byte) {
        const auto character = static_cast<unsigned char>(byte);
        return character >= 33 && character <= 126 && byte != ':';
    });
}

[[nodiscard]] std::string_view http_consume_mime_token(std::string_view& input) noexcept {
    const auto original = input;
    for (;;) {
        input.remove_prefix(http_token_prefix_size(input));
        // RFC 2045 §5.1 permits two token bytes that HTTP tchar excludes.
        if (input.empty() || (input.front() != '{' && input.front() != '}')) {
            return original.substr(0, original.size() - input.size());
        }
        input.remove_prefix(1);
    }
}

[[nodiscard]] bool http_consume_mime_separator(std::string_view& input, char separator) noexcept {
    if (input.empty() || input.front() != separator) {
        return false;
    }
    input.remove_prefix(1);
    return http_consume_mime_spacing(input);
}

struct mime_parameter final {
    std::string_view attribute_;
    std::optional<std::size_t> index_;
    std::string_view text_;
    std::size_t decoded_size_;
    bool encoded_;
};

// RFC 2231 §§3, 7 (errata 477, 7326): every section must fit a
// contiguous sequence within the field limit, even for opaque parts.
[[nodiscard]] std::optional<mime_parameter> consume_mime_parameter(std::string_view key, std::string_view& input) noexcept {
    const auto attribute = key.substr(0, key.find_first_of("*'%"));
    auto suffix = key.substr(attribute.size());
    if (attribute.empty() || (!suffix.empty() && !suffix.starts_with('*'))) {
        return std::nullopt;
    }
    const bool encoded = suffix.ends_with('*');
    if (encoded) {
        suffix.remove_suffix(1);
    }
    std::optional<std::size_t> index;
    if (!suffix.empty()) {
        suffix.remove_prefix(1);
        if (suffix.empty() || (suffix.size() > 1 && suffix.starts_with('0'))) {
            return std::nullopt;
        }
        index = parse_integer<std::size_t>(suffix);
        if (!index || *index >= max_mime_parameters) {
            return std::nullopt;
        }
    }
    if (!encoded && input.starts_with('"')) {
        http_quoted_string_cursor quoted(input);
        unsigned char byte = 0;
        std::size_t size = 0;
        while (quoted.next(byte)) {
            ++size;
        }
        if (!quoted.closed()) {
            return std::nullopt;
        }
        const auto text = input.substr(1, quoted.consumed() - 2);
        input.remove_prefix(quoted.consumed());
        return mime_parameter{attribute, index, text, size, false};
    }
    auto text = http_consume_mime_token(input);
    if (!encoded) {
        if (text.empty()) {
            return std::nullopt;
        }
        return mime_parameter{attribute, index, text, text.size(), false};
    }
    if (suffix.empty() || suffix == "0") {
        // The initial section requires both separators, even if charset
        // and language are empty. Later encoded sections may be empty.
        // RFC 2978 §2.3 (errata 357, 5433): a MIME token is broader
        // than a charset name. Retain dots in registered legacy aliases
        // such as ANSI_X3.4-1968; the next apostrophe ends the charset.
        const auto charset_end = text.find_first_of("'*|{}");
        if (charset_end == std::string_view::npos || text[charset_end] != '\'') {
            return std::nullopt;
        }
        text.remove_prefix(charset_end + 1);
        const auto language_end = text.find('\'');
        if (language_end == std::string_view::npos || (language_end != 0 && !valid_language_tag(text.substr(0, language_end)))) {
            return std::nullopt;
        }
        text.remove_prefix(language_end + 1);
    }
    auto size = text.size();
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%') {
            if (!decode_percent_byte(text, i)) {
                return std::nullopt;
            }
            i += 2;
            size -= 2;
        } else if (text[i] == '\'' || text[i] == '*') {
            return std::nullopt;
        }
    }
    return mime_parameter{attribute, index, text, size, true};
}

enum class mime_context { ordinary,
    calendar,
    disposition };

template <typename visitor_type>
[[nodiscard]] bool http_visit_mime_parameters(std::string_view input, visitor_type&& visit, mime_context context = mime_context::ordinary) noexcept {
    http_mime_parameter_names parameter_names;
    while (http_consume_mime_spacing(input)) {
        if (input.empty()) {
            return parameter_names.complete();
        }
        if (!http_consume_mime_separator(input, ';')) {
            return false;
        }
        const auto name = http_consume_mime_token(input);
        if (name.empty() || !http_consume_mime_spacing(input) || !http_consume_mime_separator(input, '=')) {
            return false;
        }
        const auto parameter = consume_mime_parameter(name, input);
        if (!parameter) {
            return false;
        }
        // RFC 7578 §§4.2, 5.1.3: an ignored standalone filename* does
        // not participate in the filename sequence.
        if (context == mime_context::disposition && http_ascii_equals_ignore_case(name, "filename*")) {
            if (!parameter_names.record(name)) {
                return false;
            }
            continue;
        }
        const auto attribute = parameter->attribute_;
        if (!parameter_names.record(attribute, parameter->index_, context == mime_context::calendar && repeatable_calendar_parameter(attribute))) {
            return false;
        }
        if constexpr (!std::is_same_v<visitor_type, std::nullptr_t>) {
            if (!visit(*parameter)) {
                return false;
            }
        }
    }
    return false;
}

// The visitor validates section sets before any assembled value is read.
struct message_parameter final {
    struct section final {
        const char* data_;
        std::size_t size_;
        bool encoded_;
    };
    std::array<section, max_mime_parameters> sections_;
    std::size_t count_{0};
    std::size_t decoded_size_{0};

    void consume(const mime_parameter& parameter) noexcept {
        ++count_;
        decoded_size_ += parameter.decoded_size_;
        sections_[parameter.index_.value_or(0)] = {parameter.text_.data(), parameter.text_.size(), parameter.encoded_};
    }

    [[nodiscard]] bool complete() const noexcept {
        return decoded_size_ != 0;
    }

    // Read the validated sections in order without concatenating them.
    struct cursor final {
        std::span<const section> rest_;
        std::size_t offset_{0};

        [[nodiscard]] int next() noexcept {
            while (!rest_.empty()) {
                const auto& part = rest_.front();
                if (offset_ == part.size_) {
                    rest_ = rest_.subspan(1);
                    offset_ = 0;
                    continue;
                }
                if (part.encoded_ && part.data_[offset_] == '%') {
                    offset_ += 3;
                    return *decode_percent_byte({part.data_, part.size_}, offset_ - 3);
                }
                if (part.data_[offset_] == '\\') {
                    ++offset_;  // Already checked by the quoted-string cursor.
                }
                return static_cast<unsigned char>(part.data_[offset_++]);
            }
            return -1;
        }

        [[nodiscard]] bool equals(std::string_view value) const noexcept {
            auto input = *this;
            for (const char ch : value) {
                if (input.next() != ch) {
                    return false;
                }
            }
            return input.next() == -1;
        }

        [[nodiscard]] bool consume_lowercase(std::string_view prefix) noexcept {
            for (const char ch : prefix) {
                const auto byte = next();
                if (byte < 0 || http_ascii_to_lower(static_cast<unsigned char>(byte)) != ch) {
                    return false;
                }
            }
            return true;
        }

        [[nodiscard]] bool equals_lowercase(std::string_view value) const noexcept {
            auto input = *this;
            return input.consume_lowercase(value) && input.next() == -1;
        }
    };

    [[nodiscard]] cursor begin_value() const noexcept {
        return {std::span(sections_).first(count_)};
    }

    [[nodiscard]] multipart_disposition::text disposition_value() const {
        const auto& first = sections_.front();
        if (count_ == 1 && first.size_ == decoded_size_) {
            return std::string_view(first.data_, first.size_);
        }
        std::string result;
        result.reserve(decoded_size_);
        auto input = begin_value();
        for (auto byte = input.next(); byte != -1; byte = input.next()) {
            result.push_back(static_cast<char>(byte));
        }
        return result;
    }
};

// RFC 5545 §§3.1, 8.1: method, component and optinfo all use
// 1*(ALPHA / DIGIT / "-") after removing the parameter's wire quoting.
[[nodiscard]] bool valid_calendar_token(message_parameter::cursor input) noexcept {
    auto ch = input.next();
    do {
        if (ch != '-' && !(ch >= '0' && ch <= '9') && !(ch >= 'A' && ch <= 'Z') && !(ch >= 'a' && ch <= 'z')) {
            return false;
        }
        ch = input.next();
    } while (ch != -1);
    return true;
}

// RFC 2046 §4.1.2: an explicit charset names a character set. Check
// decoded bytes, retaining legacy labels such as ISO_8859-1:1987.
[[nodiscard]] bool valid_text_charset(message_parameter::cursor input) noexcept {
    auto byte = input.next();
    do {
        if (byte < 0x21 || byte > 0x7e) {
            return false;
        }
        byte = input.next();
    } while (byte != -1);
    return true;
}

[[nodiscard]] bool valid_calendar_parameters(std::string_view input) noexcept {
    message_parameter method, component, optinfo, charset;
    const bool valid = http_visit_mime_parameters(input, [&](const mime_parameter& parameter) noexcept {
        const auto name = parameter.attribute_;
        if (http_ascii_equals_ignore_case(name, "charset")) {
            charset.consume(parameter);
            return true;
        }
        if (http_ascii_equals_ignore_case(name, "method")) {
            method.consume(parameter);
            return true;
        }
        if (!repeatable_calendar_parameter(name)) {
            return true;
        }
        // Each standalone occurrence is independent of continued values.
        if (!parameter.index_) {
            const message_parameter::section section{parameter.text_.data(), parameter.text_.size(), parameter.encoded_};
            return valid_calendar_token({std::span(&section, 1)});
        }
        (http_ascii_equals_ignore_case(name, "component") ? component : optinfo).consume(parameter);
        return true;
    }, mime_context::calendar);
    if (!valid || (charset.count_ != 0 && !valid_text_charset(charset.begin_value()))) {
        return false;
    }
    for (const auto* field : {&method, &component, &optinfo}) {
        if (field->count_ != 0 && !valid_calendar_token(field->begin_value())) {
            return false;
        }
    }
    return true;
}

// RFC 7763 §2: a plain US-ASCII hint. The stricter registry grammar
// in §6.1 applies to registered identifiers, not every private variant.
[[nodiscard]] bool valid_markdown_variant(message_parameter::cursor input) noexcept {
    auto ch = input.next();
    do {
        if (ch < 0x20 || ch > 0x7e) {
            return false;
        }
        ch = input.next();
    } while (ch != -1);
    return true;
}

// RFC 5023 §12.1: the document kind is optional, not an open token.
[[nodiscard]] bool valid_atom_type(message_parameter::cursor input) noexcept {
    return input.equals_lowercase("entry") || input.equals_lowercase("feed");
}

// RFC 7111 §5.1: compare the decoded value, including MIME continuations.
[[nodiscard]] bool valid_csv_header(message_parameter::cursor input) noexcept {
    return input.equals("present") || input.equals("absent");
}

// RFC 9112 §§10.1–10.2 and RFC 9110 §2.5: the parameter carries the
// version number alone, not the HTTP/ prefix or a supported-version list.
[[nodiscard]] bool valid_encapsulated_version(message_parameter::cursor input) noexcept {
    const auto major = input.next();
    if (major < '0' || major > '9' || input.next() != '.') {
        return false;
    }
    const auto minor = input.next();
    return minor >= '0' && minor <= '9' && input.next() == -1;
}

// RFC 3261 §§25.1, 27.5 and RFC 3420 §5: only the number, with
// one or more digits on either side. SIP versions compare literally.
[[nodiscard]] bool valid_sip_version(message_parameter::cursor input) noexcept {
    const auto digits_until = [&input](int separator) noexcept {
        auto ch = input.next();
        if (ch < '0' || ch > '9') {
            return false;
        }
        do {
            ch = input.next();
        } while (ch >= '0' && ch <= '9');
        return ch == separator;
    };
    return digits_until('.') && digits_until(-1);
}

[[nodiscard]] bool valid_encapsulated_kind(message_parameter::cursor input) noexcept {
    return input.equals("request") || input.equals("response");
}

// RFC 2046 §§5.2.2, 5.2.3.1: compare decoded counts without converting
// to a machine integer. Length outranks the first unequal digit.
struct decimal_count final {
    message_parameter::cursor significant_{};
    std::size_t digits_{0};

    [[nodiscard]] static std::optional<decimal_count> parse(message_parameter::cursor input, message_count kind) noexcept {
        decimal_count result;
        result.significant_ = input;
        int ch = input.next();
        if (ch == -1) {
            return std::nullopt;
        }
        while (ch == '0') {
            result.significant_ = input;
            ch = input.next();
        }
        if (ch == -1 && kind == message_count::positive) {
            return std::nullopt;
        }
        for (; ch != -1; ch = input.next()) {
            if (ch < '0' || ch > '9') {
                return std::nullopt;
            }
            ++result.digits_;
        }
        return result;
    }

    [[nodiscard]] int compare(const decimal_count& other) const noexcept {
        if (digits_ != other.digits_) {
            return digits_ < other.digits_ ? -1 : 1;
        }
        auto left = significant_;
        auto right = other.significant_;
        for (std::size_t i = 0; i < digits_; ++i) {
            const auto difference = left.next() - right.next();
            if (difference != 0) {
                return difference;
            }
        }
        return 0;
    }
};

[[nodiscard]] bool valid_fragment_numbers(message_parameter::cursor number, message_parameter::cursor total) noexcept {
    const auto position = decimal_count::parse(number, message_count::positive);
    if (!position || total.rest_.empty()) {
        return position.has_value();
    }
    const auto count = decimal_count::parse(total, message_count::positive);
    return count && position->compare(*count) <= 0;
}

// A validated HTTP parameter has one section with quoted-pairs but no
// MIME continuations or percent decoding (RFC 9110 §5.6.4).
[[nodiscard]] message_parameter::section http_parameter_section(std::string_view value) noexcept {
    if (value.starts_with('"')) {
        value = value.substr(1, value.size() - 2);
    }
    return {value.data(), value.size(), false};
}

// Keep the borrowed section alive for the entire predicate call.
[[nodiscard]] bool valid_http_parameter(std::string_view value, bool (*valid)(message_parameter::cursor) noexcept) noexcept {
    const auto section = http_parameter_section(value);
    return valid({std::span(&section, 1)});
}

[[nodiscard]] bool valid_ftp_mode(message_parameter::cursor mode) noexcept {
    return mode.equals_lowercase("ascii") || mode.equals_lowercase("ebcdic") || mode.equals_lowercase("image") ||
        (mode.consume_lowercase("local") && decimal_count::parse(mode, message_count::nonnegative));
}

// RFC 2046 §§5.2.3.2–3: FTP and anonymous FTP share both SITE and MODE.
[[nodiscard]] external_transfer classify_transfer(message_parameter::cursor access) noexcept {
    if (access.equals_lowercase("tftp")) {
        return external_transfer::tftp;
    }
    return access.equals_lowercase("ftp") || access.equals_lowercase("anon-ftp") ? external_transfer::ftp : external_transfer::other;
}

[[nodiscard]] bool valid_external_site(message_parameter::cursor site) noexcept {
    // Accept the explicit root dot or the usual root-relative spelling,
    // but not a bare nickname. Check the decoded name, not MIME sections.
    const auto valid = [](std::string_view host) noexcept {
        if (host.ends_with('.')) {
            host.remove_suffix(1);
        } else if (host.find('.') == std::string_view::npos) {
            return false;
        }
        return is_dns_host_name(host);
    };
    if (site.rest_.size() == 1 && !site.rest_.front().encoded_) {
        const auto& part = site.rest_.front();
        const std::string_view text(part.data_, part.size_);
        if (text.find('\\') == std::string_view::npos) {
            return valid(text);
        }
    }
    std::array<char, 254> decoded;
    std::size_t size = 0;
    for (int byte = site.next(); byte != -1; byte = site.next()) {
        if (size == decoded.size()) {
            return false;
        }
        decoded[size++] = static_cast<char>(byte);
    }
    return valid({decoded.data(), size});
}

// RFC 2046 §5.2.3.5: SERVER is an addr-spec, not a display mailbox.
[[nodiscard]] bool valid_external_server(message_parameter::cursor server) noexcept {
    return consume_addr_spec([&server]() noexcept {
        return server.next();
    });
}

// RFC 2046 §§5.2.3.1–5 and RFC 2017 §3. Only FTP and TFTP define MODE here.
[[nodiscard]] std::optional<external_body_requirements> external_body_parameters(message_parameter::cursor access, message_parameter::cursor permission, message_parameter::cursor mode, message_parameter::cursor size) noexcept {
    if (!size.rest_.empty() && !decimal_count::parse(size, message_count::nonnegative)) {
        return std::nullopt;
    }
    if (!permission.rest_.empty() && !permission.equals_lowercase("read") && !permission.equals_lowercase("read-write")) {
        return std::nullopt;
    }
    if (const auto transfer = classify_transfer(access); transfer != external_transfer::other) {
        if (!mode.rest_.empty()) {
            const bool valid = transfer == external_transfer::tftp ? mode.equals_lowercase("netascii") || mode.equals_lowercase("octet") || mode.equals_lowercase("mail") : valid_ftp_mode(mode);
            if (!valid) {
                return std::nullopt;
            }
        }
        return external_body_requirements{"name", "site"};
    }
    if (access.equals_lowercase("local-file")) {
        return external_body_requirements{"name"};
    }
    if (access.equals_lowercase("mail-server")) {
        return external_body_requirements{"server"};
    }
    if (access.equals_lowercase("url")) {
        return external_body_requirements{"url"};
    }
    return external_body_requirements{};
}

[[nodiscard]] bool collect_mime_parameters(std::string_view input, std::initializer_list<std::pair<std::string_view, message_parameter&>> fields) noexcept {
    return http_visit_mime_parameters(input, [fields](const mime_parameter& parameter) noexcept {
        for (const auto& [field, value] : fields) {
            if (http_ascii_equals_ignore_case(parameter.attribute_, field)) {
                value.consume(parameter);
                break;
            }
        }
        return true;
    });
}

// RFC 2017 §§2–3.1: whitespace separates URL words, not URI octets.
// RFC 2231 §3 also permits long received URLs split into MIME sections.
[[nodiscard]] bool valid_external_url(message_parameter::cursor input, http_field_list_role role) noexcept {
    constexpr std::string_view mailto = "mailto";
    std::size_t scheme_size = 0;
    bool matches_mailto = true;
    bool in_scheme = true;
    std::size_t word = 0;
    unsigned hex_left = 0;
    for (auto byte = input.next(); byte != -1; byte = input.next()) {
        const auto ch = static_cast<char>(byte);
        if (is_http_ows_char(ch)) {
            if (scheme_size == 0) {
                return false;
            }
            word = 0;
            continue;
        }
        if (++word > 40 && role == http_field_list_role::sender) {
            return false;
        }
        if (in_scheme) {
            if (ch == ':') {
                if (scheme_size == 0 || (matches_mailto && scheme_size == mailto.size())) {
                    return false;
                }
                in_scheme = false;
                continue;
            }
            const auto octet = static_cast<unsigned char>(byte);
            if (scheme_size == 0 ? !is_uri_alpha(octet) : !is_uri_scheme_tail(ch)) {
                return false;
            }
            matches_mailto = matches_mailto && scheme_size < mailto.size() && http_ascii_to_lower(octet) == mailto[scheme_size];
            ++scheme_size;
        } else if (hex_left != 0) {
            if (decode_hex_nibble(ch) < 0) {
                return false;
            }
            --hex_left;
        } else if (ch == '%') {
            hex_left = 2;
        } else if (!(uri_component_mask_table[byte] & uri_mask_reg_name) && std::string_view(":/?#[]@").find(ch) == std::string_view::npos) {
            return false;
        }
    }
    return !in_scheme && word != 0 && hex_left == 0;
}

[[nodiscard]] bool valid_message_parameters(std::string_view input, bool partial) noexcept {
    if (partial) {
        message_parameter id, number, total;
        return collect_mime_parameters(input, {{"id", id}, {"number", number}, {"total", total}}) && id.complete() && valid_fragment_numbers(number.begin_value(), total.begin_value());
    }
    // Access-Type can follow its dependent parameters or span MIME sections.
    std::optional<external_body_requirements> keys;
    {
        message_parameter access, permission, mode, size;
        if (!collect_mime_parameters(input, {{"access-type", access}, {"permission", permission}, {"mode", mode}, {"size", size}}) ||
            !access.complete()) {
            return false;
        }
        keys = external_body_parameters(access.begin_value(), permission.begin_value(), mode.begin_value(), size.begin_value());
    }
    if (!keys || keys->primary_.empty()) {
        return keys.has_value();
    }
    message_parameter first, second;
    if (!collect_mime_parameters(input, {{keys->primary_, first}, {keys->secondary_, second}}) || !first.complete()) {
        return false;
    }
    if (keys->primary_ == "url") {
        return valid_external_url(first.begin_value(), http_field_list_role::recipient);
    }
    if (keys->primary_ == "server") {
        return valid_external_server(first.begin_value());
    }
    return keys->secondary_.empty() || (second.complete() && valid_external_site(second.begin_value()));
}

[[nodiscard]] bool valid_parameter_media_type(message_parameter::cursor input, std::string_view key) noexcept {
    // report-type names only the second part's subtype, not a type/subtype pair.
    bool in_subtype = key == "report-type";
    bool token = false;
    for (auto byte = input.next(); byte != -1; byte = input.next()) {
        if (byte == '/' && token && !in_subtype) {
            in_subtype = true;
            token = false;
        } else if (is_http_token_char(static_cast<unsigned char>(byte)) && (byte != '*' || token)) {
            token = true;
        } else {
            return false;
        }
    }
    return in_subtype && token;
}

[[nodiscard]] bool valid_micalg(message_parameter::cursor input) noexcept {
    bool token = false;
    bool trailing_space = false;
    for (auto byte = input.next(); byte != -1; byte = input.next()) {
        if (byte == ',' && token) {
            token = false;
            trailing_space = false;
        } else if (byte == ' ' || byte == '\t') {
            trailing_space = token;
        } else if (!trailing_space && (is_http_token_char(static_cast<unsigned char>(byte)) || byte == '{' || byte == '}')) {
            token = true;
        } else {
            return false;
        }
    }
    return token;
}

// Only MIME part headers use RFC 2231 continuations. The enclosing HTTP
// Content-Type still requires a single ordinary boundary parameter.
[[nodiscard]] bool valid_nested_multipart(std::string_view input, std::string_view subtype, const multipart_boundary& enclosing) noexcept {
    const multipart_requirements required(subtype);
    message_parameter boundary, media_type, micalg;
    const bool valid = http_visit_mime_parameters(input, [&](const mime_parameter& parameter) noexcept {
        const auto name = parameter.attribute_;
        if (http_ascii_equals_ignore_case(name, "boundary")) {
            boundary.consume(parameter);
        } else if (required.names_media_type(name)) {
            media_type.consume(parameter);
        } else if (required.micalg_ && http_ascii_equals_ignore_case(name, "micalg")) {
            micalg.consume(parameter);
        }
        return true;
    });
    if (!valid || !boundary.complete()) {
        return false;
    }
    if (!required.media_type_key_.empty() && (!media_type.complete() || !valid_parameter_media_type(media_type.begin_value(), required.media_type_key_))) {
        return false;
    }
    if (required.micalg_ && (!micalg.complete() || !valid_micalg(micalg.begin_value()))) {
        return false;
    }
    std::array<char, max_multipart_boundary_size> bytes;
    std::size_t size = 0;
    auto cursor = boundary.begin_value();
    for (auto byte = cursor.next(); byte != -1; byte = cursor.next()) {
        if (size == bytes.size()) {
            return false;
        }
        bytes[size++] = static_cast<char>(byte);
    }
    const std::string_view text(bytes.data(), size);
    return !text.starts_with(enclosing.value()) && multipart_boundary::try_parse(text).has_value();
}

[[nodiscard]] std::optional<multipart_boundary> parse_boundary_value(std::string_view input) noexcept {
    if (!input.starts_with('"')) {
        return multipart_boundary::try_parse(input);
    }
    if (input.find('\\') == std::string_view::npos) {
        return multipart_boundary::try_parse(input.substr(1, input.size() - 2));
    }
    std::array<char, max_multipart_boundary_size> decoded;
    std::size_t size = 0;
    http_quoted_string_cursor cursor(input);
    unsigned char byte = 0;
    while (cursor.next(byte)) {
        if (size >= decoded.size()) {
            return std::nullopt;
        }
        decoded[size++] = static_cast<char>(byte);
    }
    if (!cursor.closed()) {
        return std::nullopt;
    }
    return multipart_boundary::try_parse({decoded.data(), size});
}

}  // namespace

std::optional<external_body_requirements> http_external_body_requirements(std::string_view access_type, std::string_view permission, std::string_view mode, std::string_view size) noexcept {
    const auto access = http_parameter_section(access_type);
    const auto rights = http_parameter_section(permission);
    const auto transfer = http_parameter_section(mode);
    const auto octets = http_parameter_section(size);
    return external_body_parameters({std::span(&access, 1)}, {std::span(&rights, permission.empty() ? 0U : 1U)},
        {std::span(&transfer, mode.empty() ? 0U : 1U)}, {std::span(&octets, size.empty() ? 0U : 1U)});
}

bool valid_http_external_url(std::string_view value, http_field_list_role role) noexcept {
    const auto section = http_parameter_section(value);
    return valid_external_url({std::span(&section, 1)}, role);
}

bool valid_http_external_site(std::string_view value) noexcept {
    return valid_http_parameter(value, valid_external_site);
}

bool valid_http_external_server(std::string_view value) noexcept {
    return valid_http_parameter(value, valid_external_server);
}

external_transfer http_external_transfer(std::string_view access) noexcept {
    const auto section = http_parameter_section(access);
    return classify_transfer({std::span(&section, 1)});
}

bool valid_http_calendar_parameter(std::string_view name, std::string_view value) noexcept {
    if (!http_ascii_equals_ignore_case(name, "method") && !repeatable_calendar_parameter(name)) {
        return true;
    }
    return valid_http_parameter(value, valid_calendar_token);
}

bool valid_http_markdown_variant(std::string_view value) noexcept {
    return valid_http_parameter(value, valid_markdown_variant);
}

bool valid_encapsulated_http_parameter(std::string_view name, std::string_view value) noexcept {
    if (http_ascii_equals_ignore_case(name, "version")) {
        return valid_http_parameter(value, valid_encapsulated_version);
    }
    return !http_ascii_equals_ignore_case(name, "msgtype") || valid_http_parameter(value, valid_encapsulated_kind);
}

bool valid_http_sip_version(std::string_view value) noexcept {
    return valid_http_parameter(value, valid_sip_version);
}

bool valid_http_atom_type(std::string_view value) noexcept {
    return valid_http_parameter(value, valid_atom_type);
}

bool valid_http_csv_header(std::string_view value) noexcept {
    return valid_http_parameter(value, valid_csv_header);
}

bool valid_http_text_charset(std::string_view value) noexcept {
    return valid_http_parameter(value, valid_text_charset);
}

std::optional<std::size_t> http_message_count_start(std::string_view value, message_count kind) noexcept {
    const auto section = http_parameter_section(value);
    const auto count = decimal_count::parse({std::span(&section, 1)}, kind);
    if (!count) {
        return std::nullopt;
    }
    const auto start = count->digits_ == 0 ? section.size_ - 1 : count->significant_.offset_;
    return start + value.starts_with('"');
}

bool equal_http_message_counts(std::string_view left, std::string_view right, message_count kind) noexcept {
    const auto a = http_parameter_section(left);
    const auto b = http_parameter_section(right);
    const auto lhs = decimal_count::parse({std::span(&a, 1)}, kind);
    const auto rhs = decimal_count::parse({std::span(&b, 1)}, kind);
    return lhs && rhs && lhs->compare(*rhs) == 0;
}

bool valid_http_fragment_numbers(std::string_view number, std::string_view total) noexcept {
    const auto position = http_parameter_section(number);
    const auto count = http_parameter_section(total);
    return valid_fragment_numbers({std::span(&position, 1)}, {std::span(&count, total.empty() ? 0U : 1U)});
}

// RFC 1847 §§2.1–2.2, RFC 2387 §3.1 (erratum 5578) and RFC 6522 §3.
multipart_requirements::multipart_requirements(std::string_view subtype) noexcept
    :
    micalg_(http_ascii_equals_ignore_case(subtype, "signed")) {
    if (micalg_ || http_ascii_equals_ignore_case(subtype, "encrypted")) {
        media_type_key_ = "protocol";
    } else if (http_ascii_equals_ignore_case(subtype, "related")) {
        media_type_key_ = "type";
    } else if (http_ascii_equals_ignore_case(subtype, "report")) {
        media_type_key_ = "report-type";
    }
}

// The enclosing grammar has already consumed one Token or quoted String.
bool multipart_requirements::accept(std::string_view key, std::string_view value, std::optional<multipart_boundary>* boundary) noexcept {
    if (value.empty()) {
        return false;
    }
    if (http_ascii_equals_ignore_case(key, "boundary")) {
        auto parsed = parse_boundary_value(value);
        if (!parsed) {
            return false;
        }
        if (boundary) {
            *boundary = std::move(parsed);
        }
        return true;
    }
    const bool media_type = names_media_type(key);
    if (!media_type && !(micalg_ && http_ascii_equals_ignore_case(key, "micalg"))) {
        return true;
    }
    const auto section = http_parameter_section(value);
    const message_parameter::cursor cursor{std::span(&section, 1)};
    if (media_type) {
        return valid_parameter_media_type(cursor, std::exchange(media_type_key_, {}));
    }
    micalg_ = false;
    return valid_micalg(cursor);
}

std::optional<multipart_boundary> multipart_boundary_from_parameters(std::string_view suffix, std::string_view subtype) noexcept {
    multipart_requirements required(subtype);
    std::optional<multipart_boundary> boundary;
    http_mime_parameter_names parameter_names;
    const bool valid = consume_http_parameters(suffix, [&](std::string_view key, std::string_view& remaining) noexcept {
        return parameter_names.record(key) && required.accept(key, consume_http_parameter_value(remaining), &boundary);
    });
    if (!valid || !required.media_type_key_.empty() || required.micalg_) {
        return std::nullopt;
    }
    return boundary;
}

std::optional<mime_transfer_encoding> parse_mime_transfer_encoding(std::string_view value) noexcept {
    // RFC 2045 §§6.1, 6.4: a malformed field and an unknown mechanism
    // have different consequences for the part.
    if (!http_consume_mime_spacing(value)) {
        return std::nullopt;
    }
    const auto mechanism = http_consume_mime_token(value);
    if (mechanism.empty() || !http_consume_mime_spacing(value) || !value.empty()) {
        return std::nullopt;
    }
    if (http_ascii_equals_ignore_case(mechanism, "7bit")) {
        return mime_transfer_encoding::seven_bit;
    }
    if (http_ascii_equals_ignore_case(mechanism, "8bit")) {
        return mime_transfer_encoding::eight_bit;
    }
    if (http_ascii_equals_ignore_case(mechanism, "binary")) {
        return mime_transfer_encoding::binary;
    }
    if (http_ascii_equals_ignore_case(mechanism, "base64") || http_ascii_equals_ignore_case(mechanism, "quoted-printable")) {
        return mime_transfer_encoding::encoded;
    }
    return mime_transfer_encoding::unknown;
}

bool valid_mime_media_type(std::string_view value, const multipart_boundary& enclosing_boundary, std::optional<mime_transfer_encoding> encoding) noexcept {
    if (!http_consume_mime_spacing(value)) {
        return false;
    }
    const auto type = http_consume_mime_token(value);
    if (type.empty() || type == "*" || !http_consume_mime_spacing(value) || !http_consume_mime_separator(value, '/')) {
        return false;
    }
    const auto subtype = http_consume_mime_token(value);
    if (subtype.empty() || subtype == "*") {
        return false;
    }
    // RFC 2045 §6.4: an unknown transfer encoding makes the part opaque.
    // Still check the field syntax, but do not interpret its parameters.
    if (encoding == mime_transfer_encoding::unknown) {
        const bool calendar = http_ascii_equals_ignore_case(type, "text") && http_ascii_equals_ignore_case(subtype, "calendar");
        return http_visit_mime_parameters(value, nullptr, calendar ? mime_context::calendar : mime_context::ordinary);
    }
    const bool multipart = http_ascii_equals_ignore_case(type, "multipart");
    const bool message = http_ascii_equals_ignore_case(type, "message");
    const auto is = [subtype](std::string_view name) noexcept {
        return http_ascii_equals_ignore_case(subtype, name);
    };
    // RFC 2046 §§5.2.2, 5.2.3.1: both subtypes require 7bit.
    const bool partial = message && is("partial");
    if (partial || (message && is("external-body"))) {
        return (!encoding || *encoding == mime_transfer_encoding::seven_bit) && valid_message_parameters(value, partial);
    }
    if (multipart) {
        return encoding != mime_transfer_encoding::encoded && valid_nested_multipart(value, subtype, enclosing_boundary);
    }
    const bool text = http_ascii_equals_ignore_case(type, "text");
    const auto optional_parameter = [value](std::string_view name, auto valid) noexcept {
        message_parameter parameter;
        return collect_mime_parameters(value, {{name, parameter}}) &&
            (parameter.count_ == 0 || (parameter.complete() && valid(parameter.begin_value())));
    };
    if (is("atom+xml") && http_ascii_equals_ignore_case(type, "application")) {
        return optional_parameter("type", valid_atom_type);
    }
    if (text && is("csv")) {
        message_parameter charset, header;
        return collect_mime_parameters(value, {{"charset", charset}, {"header", header}}) &&
            (charset.count_ == 0 || valid_text_charset(charset.begin_value())) &&
            (header.count_ == 0 || valid_csv_header(header.begin_value()));
    }
    if (text && is("markdown")) {
        message_parameter charset, variant;
        return collect_mime_parameters(value, {{"charset", charset}, {"variant", variant}}) && valid_text_charset(charset.begin_value()) &&
            (variant.count_ == 0 || valid_markdown_variant(variant.begin_value()));
    }
    if (text && is("vcard")) {
        return optional_parameter("charset", [](message_parameter::cursor input) noexcept {
            return input.equals_lowercase("utf-8");
        });
    }
    if (text && is("calendar")) {
        return valid_calendar_parameters(value);
    }
    if (text) {
        return optional_parameter("charset", valid_text_charset);
    }
    // RFC 2045 §6.4, updated by RFC 6532 §3.5: these legacy composite
    // subtypes do not opt into base64 or quoted-printable. application/http
    // is not a composite MIME type.
    const bool sip = is_sip_message(type, subtype);
    if (encoding == mime_transfer_encoding::encoded && message && (sip || is("http") || is("rfc822"))) {
        return false;
    }
    if (sip) {
        return optional_parameter("version", valid_sip_version);
    }
    if (is("http") && (message || http_ascii_equals_ignore_case(type, "application"))) {
        message_parameter version, kind;
        return collect_mime_parameters(value, {{"version", version}, {"msgtype", kind}}) &&
            (version.count_ == 0 || valid_encapsulated_version(version.begin_value())) &&
            (kind.count_ == 0 || valid_encapsulated_kind(kind.begin_value()));
    }
    // RFC 6533 §6.3 forbids even an explicit UTF-8 charset on global-headers.
    // The attribute excludes RFC 2231 encoding and continuation suffixes.
    const bool global_headers = message && is("global-headers");
    const bool valid = http_visit_mime_parameters(value, [global_headers](const mime_parameter& parameter) noexcept {
        return !global_headers || !http_ascii_equals_ignore_case(parameter.attribute_, "charset");
    });
    if (!valid) {
        return false;
    }
    // HTTP form data normally omits this field (RFC 7578 §4.7).
    if (!encoding || !message) {
        return true;
    }
    using mechanism = mime_transfer_encoding;
    // RFC 9292 §7.
    if (is("bhttp")) {
        return *encoding == mechanism::eight_bit || *encoding == mechanism::binary;
    }
    // RFC 3464 §2.1, RFC 3886 §3.1, RFC 5965 §7.1 and RFC 8098 §3.1.
    if (is("delivery-status") || is("tracking-status") || is("feedback-report") || is("disposition-notification")) {
        return *encoding == mechanism::seven_bit;
    }
    // RFC 6533 §§6.4–6.5 allow base64/quoted-printable on 7-bit transports.
    if (is("global-delivery-status") || is("global-disposition-notification")) {
        return *encoding == mechanism::eight_bit || *encoding == mechanism::encoded;
    }
    // New message subtypes can permit other encodings (RFC 6532 §3.5).
    return true;
}

http_multipart_delimiter_result http_multipart_scan_state::find(std::string_view input, const multipart_boundary& boundary) const noexcept {
    using kind = http_multipart_delimiter_kind;
    constexpr std::string_view prefix = "\r\n--";
    const bool preamble = search_ == http_multipart_delimiter_search::preamble;
    const auto candidates = preamble ? input.substr(0, max_multipart_preamble_bytes + prefix.size()) : input;
    // A part may end at its header block: the preceding CRLF was already consumed.
    bool initial = search_ != http_multipart_delimiter_search::body_continuation && search_offset_ == 0 && input.starts_with('-');
    auto cursor = search_offset_;
    for (;;) {
        const auto offset = initial ? 0 : candidates.find(prefix, cursor);
        if (offset == std::string_view::npos) {
            break;
        }
        const auto start = initial ? 0 : offset + 2;
        // Stop at the first excess byte, even if a later byte or EOF would
        // invalidate the candidate. Streaming may already have hit the limit.
        const auto line = input.substr(start, max_multipart_delimiter_line_bytes + 1);
        const auto [result, bytes] = match_line(line, boundary.value());
        if (bytes > max_multipart_delimiter_line_bytes) {
            return {kind::too_large, offset};
        }
        // Only body parts reserve the dash-boundary at the start of a line.
        if (result == kind::no_match || (preamble && result == kind::invalid)) {
            padding_offset_ = 0;
            initial = false;
            cursor = start;
            continue;
        }
        search_offset_ = offset;
        if (result == kind::need_input) {
            return {result, offset};
        }
        return {result, offset, start + bytes};
    }

    constexpr auto overlap = prefix.size() - 1;
    search_offset_ = input.size() > overlap ? input.size() - overlap : 0;
    if (!preamble) {
        const auto keep_tail = boundary.value().size() + 8;
        const auto available = !input_finished_ && input.size() > keep_tail ? input.size() - keep_tail : 0;
        return {kind::need_input, available};
    }
    // A split separator is not part of the preamble quota.
    if (!input_finished_ && input.size() > max_multipart_preamble_bytes) {
        for (auto size = overlap; size != 0; --size) {
            if (input.ends_with(prefix.substr(0, size))) {
                return {kind::need_input, input.size() - size};
            }
        }
    }
    return {kind::need_input, input.size()};
}

http_multipart_scan_state::delimiter_line http_multipart_scan_state::match_line(std::string_view line, std::string_view boundary) const noexcept {
    using kind = http_multipart_delimiter_kind;
    const auto incomplete = input_finished_ ? kind::no_match : kind::need_input;
    if (padding_offset_ == 0) {
        if (line.size() == 1) {
            return {incomplete};
        }
        if (line[1] != '-') {
            return {kind::no_match};
        }
        const auto suffix = line.substr(2);
        if (suffix.size() < boundary.size()) {
            return {boundary.starts_with(suffix) ? incomplete : kind::no_match};
        }
        if (!suffix.starts_with(boundary)) {
            return {kind::no_match};
        }
    }
    const auto marker_size = boundary.size() + 2;
    const bool close = line.size() > marker_size && line[marker_size] == '-';
    if (close) {
        if (line.size() == marker_size + 1) {
            return {incomplete};
        }
        if (line[marker_size + 1] != '-') {
            return {kind::invalid};
        }
    }
    auto cursor = (std::max)(padding_offset_, marker_size + (close ? 2U : 0U));
    while (cursor < line.size() && is_http_ows_char(line[cursor])) {
        ++cursor;
    }
    padding_offset_ = cursor;
    // Only the closing delimiter may end exactly at the enclosing body's EOF.
    if (cursor == line.size()) {
        return {close && input_finished_ ? kind::close : incomplete, cursor};
    }
    if (line[cursor] != '\r') {
        return {kind::invalid};
    }
    if (cursor + 1 == line.size()) {
        return {incomplete, cursor + 1};
    }
    if (line[cursor + 1] != '\n') {
        return {kind::invalid};
    }
    return {close ? kind::close : kind::part, cursor + 2};
}

std::string_view mime_field::text(std::string& scratch) const {
    if (!folded()) {
        return http_trim_ows(value_);
    }
    // read_mime_field proved every CRLF continues this value. MIME
    // removes only the CRLF, retaining the following whitespace.
    scratch.clear();
    scratch.reserve(value_.size() - 2);
    std::size_t begin = 0;
    for (auto end = first_line_size_; end != std::string_view::npos; end = value_.find('\r', begin)) {
        scratch.append(value_.substr(begin, end - begin));
        begin = end + 2;
    }
    scratch.append(value_.substr(begin));
    return http_trim_ows(scratch);
}

std::optional<mime_field> read_mime_field(std::string_view& headers) noexcept {
    const auto colon = headers.find(':');
    if (colon == std::string_view::npos) {
        return std::nullopt;
    }
    // RFC 5322 §§4, 4.5.8: receive obsolete WSP before the colon in
    // MIME fields only. Leading or embedded whitespace is not field-name.
    auto name = headers.substr(0, colon);
    while (!name.empty() && is_http_ows_char(name.back())) {
        name.remove_suffix(1);
    }
    if (!http_valid_mime_field_name(name)) {
        return std::nullopt;
    }
    headers.remove_prefix(colon + 1);
    const auto value = headers;
    const auto first_line_size = http_field_value_prefix_size(headers);
    headers.remove_prefix(first_line_size);
    auto size = first_line_size;
    while (!headers.empty()) {
        if (!headers.starts_with("\r\n")) {
            return std::nullopt;
        }
        headers.remove_prefix(2);
        if (headers.empty() || !is_http_ows_char(headers.front())) {
            break;
        }
        const auto continuation_size = http_field_value_prefix_size(headers);
        headers.remove_prefix(continuation_size);
        size += 2 + continuation_size;
    }
    return mime_field{name, value.substr(0, size), first_line_size};
}

tl::expected<multipart_disposition, multipart_parse_error> parse_multipart_disposition(std::string_view disposition) {
    if (!http_consume_mime_spacing(disposition) || !http_ascii_equals_ignore_case(http_consume_mime_token(disposition), "form-data")) {
        return tl::unexpected(multipart_parse_error::invalid_content_disposition);
    }

    message_parameter name, filename;
    const bool valid = http_visit_mime_parameters(disposition, [&](const mime_parameter& parameter) noexcept {
        if (http_ascii_equals_ignore_case(parameter.attribute_, "name")) {
            name.consume(parameter);
        } else if (http_ascii_equals_ignore_case(parameter.attribute_, "filename")) {
            filename.consume(parameter);
        }
        return true;
    }, mime_context::disposition);
    if (!valid) {
        return tl::unexpected(multipart_parse_error::invalid_content_disposition);
    }
    if (!name.count_) {
        return tl::unexpected(multipart_parse_error::missing_field_name);
    }

    return multipart_disposition{name.disposition_value(), filename.count_ ? std::optional(filename.disposition_value()) : std::nullopt};
}

}  // namespace ruvia::detail

namespace ruvia {

http_protocol_error make_http_protocol_error(multipart_boundary_error error) noexcept {
    switch (error) {
        case multipart_boundary_error::not_form_data:
            return http_protocol_error(http_status::unsupported_media_type, static_text{"unsupported_media_type"}, "request body must be multipart/form-data");
        case multipart_boundary_error::invalid_boundary:
            break;
    }
    return http_protocol_error(http_status::bad_request, static_text{"multipart_invalid_boundary"}, "invalid multipart boundary");
}

tl::expected<multipart_boundary, multipart_boundary_error> parse_multipart_boundary(std::string_view content_type_value) noexcept {
    const auto [type, suffix] = detail::split_http_field_parameters(content_type_value);
    if (!http_ascii_equals_ignore_case(type, "multipart/form-data")) {
        return tl::unexpected(multipart_boundary_error::not_form_data);
    }
    auto boundary = detail::multipart_boundary_from_parameters(suffix, "form-data");
    if (!boundary) {
        return tl::unexpected(multipart_boundary_error::invalid_boundary);
    }
    return std::move(*boundary);
}

}  // namespace ruvia
