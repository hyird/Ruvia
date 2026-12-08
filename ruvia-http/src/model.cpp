#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ruvia/binary_text_encoding.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/json_codec.h"
#include "ruvia/json_value.h"
#include "ruvia/model_form.h"
#include "ruvia/model_json.h"
#include "ruvia/model_schema.h"
#include "ruvia/url_encoding.h"
#include "ruvia/validation_issue.h"

namespace ruvia {

model_parse_error::model_parse_error(code_type code, std::string_view message, std::vector<validation_issue> issues) :
    code_(code),
    message_(message),
    issues_(std::move(issues)) {}

std::string model_parse_error::take_message() && noexcept {
    return std::exchange(message_, {});
}

std::vector<validation_issue> model_parse_error::take_issues() && noexcept {
    auto issues = std::move(issues_);
    issues_.clear();
    return issues;
}

namespace detail::model {

namespace {

[[nodiscard]] bool match_pattern_atoms_from(std::span<const pattern_atom> atoms, std::string_view value, std::size_t atom_index, std::size_t value_index, std::size_t& budget) noexcept {
    if (budget == 0) {
        return false;
    }
    --budget;
    if (atom_index == atoms.size()) {
        return value_index == value.size();
    }

    const auto& atom = atoms[atom_index];
    const std::size_t min_count = atom.quantifier_ == pattern_quantifier::one || atom.quantifier_ == pattern_quantifier::one_or_more ? 1 : 0;
    const std::size_t scan_limit = atom.quantifier_ == pattern_quantifier::one || atom.quantifier_ == pattern_quantifier::zero_or_one ? std::size_t{1} : value.size();
    std::size_t max_count = 0;
    while (max_count < scan_limit && value_index + max_count < value.size()) {
        if (budget == 0) {
            return false;
        }
        --budget;
        if (!atom.bytes_.contains(value[value_index + max_count])) {
            break;
        }
        ++max_count;
    }

    if (max_count < min_count) {
        return false;
    }

    for (std::size_t count = max_count + 1; count-- > min_count;) {
        if (match_pattern_atoms_from(atoms, value, atom_index + 1, value_index + count, budget)) {
            return true;
        }
        if (count == 0) {
            break;
        }
    }
    return false;
}

}  // namespace

bool match_pattern_atoms(std::span<const pattern_atom> atoms, std::string_view value) noexcept {
    std::size_t budget = max_pattern_match_steps;
    return match_pattern_atoms_from(atoms, value, 0, 0, budget);
}

std::string_view model_path::render_to(std::span<char> buffer) const noexcept {
    std::size_t length = 0;
    append_to_buffer(buffer, length);
    return std::string_view(buffer.data(), length);
}

void model_path::render(std::string& output) const {
    output.resize(size_hint());
    output.resize(render_to(output).size());
}

validation_issue model_path::make_issue(std::string_view code, std::string_view message) const {
    if (const auto field = single_field()) {
        return validation_issue({.field_ = *field, .code_ = code, .message_ = message});
    }
    // validation_issue stores only a UTF-8 prefix, so do not materialize bytes
    // beyond its limit. The constructor discards a partial final code point.
    std::array<char, max_validation_text_bytes> buffer;
    return validation_issue({.field_ = render_to(buffer), .code_ = code, .message_ = message});
}

void model_path::append_to_buffer(std::span<char> buffer, std::size_t& length) const noexcept {
    if (parent_ == nullptr) {
        return;
    }
    parent_->append_to_buffer(buffer, length);
    if (length == buffer.size()) {
        return;
    }
    const auto append = [&](std::string_view text) noexcept {
        const auto count = (std::min)(text.size(), buffer.size() - length);
        if (count != 0) {
            std::memcpy(buffer.data() + length, text.data(), count);
            length += count;
        }
    };
    if (indexed_) {
        append("[");
        std::array<char, max_decimal_size> digits;
        append(format_decimal(digits, index_));
        append("]");
    } else if (!field_.empty()) {
        if (length != 0) {
            append(".");
        }
        append(field_);
    }
}

}  // namespace detail::model

bool is_email_like(std::string_view value) noexcept {
    const auto at = value.find('@');
    if (at == std::string_view::npos || at == 0 || at + 1 >= value.size() || value.find('@', at + 1) != std::string_view::npos) {
        return false;
    }
    const auto domain = value.substr(at + 1);
    if (domain.front() == '.' || domain.back() == '.' || domain.find('.') == std::string_view::npos || domain.find("..") != std::string_view::npos) {
        return false;
    }
    for (const char c : value) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte <= 0x20 || byte == 0x7F) {
            return false;
        }
    }
    return true;
}

namespace detail {

std::optional<bool> parse_form_bool(std::string_view decoded) noexcept {
    if (decoded == "true" || decoded == "1") {
        return true;
    }
    if (decoded == "false" || decoded == "0") {
        return false;
    }
    return std::nullopt;
}

std::string_view decode_form_value(std::string_view input, form_value_encoding encoding, std::string& storage) {
    if (encoding == form_value_encoding::decoded) {
        return input;
    }
    return *ruvia::decode_url_component(input, storage, url_decode_mode::form);
}

json_parse_budget::json_parse_budget(model_parse_options options, std::vector<validation_issue>* issues) noexcept :
    elements_(options.max_array_elements_),
    bytes_(options.max_representation_bytes_),
    reject_unknown_fields_(options.reject_unknown_fields_),
    issues_(issues) {}

void json_parse_budget::add_issue(const model::model_path& target, std::string_view code, std::string_view message) {
    has_recorded_issues_ = true;
    if (issues_ != nullptr) {
        issues_->push_back(target.make_issue(code, message));
    }
}

void json_parse_budget::record_unknown_field() {
    if (!reject_unknown_fields_) {
        return;
    }
    unknown_rejected_ = true;
    add_issue(path(), "unknown_field", "is not declared");
}

bool json_parse_budget::consume_bytes(std::size_t bytes_value) noexcept {
    if (bytes_value > bytes_) {
        exhausted_ = true;
        return false;
    }
    bytes_ -= bytes_value;
    return true;
}

bool json_parse_budget::consume_owned_text(std::size_t bytes, std::size_t copies) noexcept {
    return consume_owned_text_chunk(bytes, copies, true);
}

bool json_parse_budget::consume_owned_text_chunk(std::size_t bytes, std::size_t copies, bool first_chunk) noexcept {
    const auto string_bytes = first_chunk ? sizeof(std::string) : std::size_t{0};
    if (bytes > ((std::numeric_limits<std::size_t>::max)() - string_bytes) / copies) {
        exhausted_ = true;
        return false;
    }
    return consume_bytes(bytes * copies + string_bytes);
}

bool json_parse_budget::consume_element() noexcept {
    if (elements_ == 0) {
        exhausted_ = true;
        return false;
    }
    --elements_;
    return true;
}

bool json_parse_budget::skip_value(std::string_view& input, std::size_t depth) noexcept {
    auto consume = [this]() noexcept {
        return consume_element();
    };
    return skip_json_value(input, depth, consume);
}

namespace {

template <typename matches_type>
[[nodiscard]] unique_lookup<std::string_view> find_json_member_if(std::string_view object, const matches_type& matches) {
    unique_lookup<std::string_view> match;
    const auto visited = visit_json_object_fields(object, [&match, &matches](std::string_view key, std::string_view value) {
        if (matches(key)) {
            skip_json_whitespace(value);
            match.add_occurrence(value);
        }
        return match.status_ != unique_lookup_status::repeated;
    });
    if (visited == json_object_visit_result::invalid) {
        throw std::logic_error("json_object token is not a complete JSON object");
    }
    return match;
}

[[nodiscard]] unique_lookup<std::string_view> find_json_pointer_member(std::string_view object, std::string_view segment) {
    const auto first_escape = segment.find('~');
    if (first_escape == std::string_view::npos) {
        return find_json_member(object, segment);
    }

    // RFC 6901 §4: validate escapes before comparing any decoded member name.
    auto decoded_size = segment.size();
    for (auto escape = first_escape; escape != std::string_view::npos; escape = segment.find('~', escape + 2)) {
        if (escape + 1 == segment.size() || (segment[escape + 1] != '0' && segment[escape + 1] != '1')) {
            return {};
        }
        --decoded_size;
    }
    const auto prefix = segment.substr(0, first_escape);
    return find_json_member_if(object, [segment, prefix, decoded_size](std::string_view key) noexcept {
        if (key.size() != decoded_size || !key.starts_with(prefix)) {
            return false;
        }
        auto offset = prefix.size();
        for (auto i = prefix.size(); i < segment.size(); ++i) {
            auto byte = segment[i];
            if (byte == '~') {
                byte = segment[++i] == '0' ? '~' : '/';
            }
            if (key[offset++] != byte) {
                return false;
            }
        }
        return true;
    });
}

}  // namespace

unique_lookup<std::string_view> find_json_member(std::string_view object, std::string_view field) {
    return find_json_member_if(object, [field](std::string_view key) noexcept {
        return key == field;
    });
}

std::optional<decimal> parse_json_fixed_decimal(std::string_view number, bool nonzero_significand) noexcept {
    if (const auto plain = decimal::try_parse(number)) {
        return plain;
    }
    const auto marker = number.find_first_of("eE");
    if (marker == std::string_view::npos) {
        return std::nullopt;
    }
    if (!nonzero_significand) {
        return decimal{};
    }

    auto exponent_text = number.substr(marker + 1);
    if (exponent_text.starts_with('+')) {
        exponent_text.remove_prefix(1);
    }
    const auto exponent = parse_integer<std::ptrdiff_t>(exponent_text);
    if (!exponent) {
        return std::nullopt;
    }
    const bool negative = number.starts_with('-');
    const auto mantissa = number.substr(negative, marker - negative);
    const auto first = mantissa.find_first_not_of("0.");
    const auto last = mantissa.find_last_not_of("0.");
    const auto dot = (std::min)(mantissa.find('.'), mantissa.size());
    const auto digits = static_cast<std::ptrdiff_t>(last - first + 1) - (first < dot && dot < last);

    // The point's position is relative to the first significant digit. Count
    // digits after the shifted point, not after the point in the input.
    const auto unshifted = static_cast<std::ptrdiff_t>(dot + (dot < first)) - static_cast<std::ptrdiff_t>(first);
    if ((unshifted > 0 && *exponent > (std::numeric_limits<std::ptrdiff_t>::max)() - unshifted) ||
        (unshifted < 0 && *exponent < (std::numeric_limits<std::ptrdiff_t>::min)() - unshifted)) {
        return std::nullopt;
    }
    const auto point = unshifted + *exponent;
    constexpr std::ptrdiff_t max_digits = decimal::max_digits;
    if (digits > max_digits || point > max_digits || point < digits - max_digits) {
        return std::nullopt;
    }

    std::uint64_t hi = 0;
    std::uint64_t lo = 0;
    for (const char ch : mantissa.substr(first, last - first + 1)) {
        if (ch != '.') {
            decimal_parse_access::multiply_add_10(hi, lo, static_cast<std::uint32_t>(ch - '0'));
        }
    }
    for (std::ptrdiff_t i = digits; i < point; ++i) {
        decimal_parse_access::multiply_add_10(hi, lo, 0);
    }
    const auto scale = static_cast<std::uint8_t>(point >= digits ? 0 : digits - point);
    return decimal_parse_access::from_parts(hi, lo, scale, negative);
}

namespace {

[[nodiscard]] std::span<char> extend_json_string(std::string& output, std::size_t count) {
    const auto start = output.size();
    if (count > output.max_size() - start) {
        throw std::length_error("Model binary value exceeds JSON output capacity");
    }
    output.resize(start + count);
    return {output.data() + start, count};
}

template <typename prepare_type>
void append_binary_token(byte_view value, bytes_encoding encoding, const prepare_type& prepare) {
    constexpr auto max_payload_size = (std::numeric_limits<std::size_t>::max)() - 2;
    const auto prepare_payload = [&prepare](std::size_t size) {
        if (size > max_payload_size) {
            throw std::length_error("Model binary value exceeds JSON output capacity");
        }
        auto token = prepare(size + 2);
        token.front() = '"';
        token.back() = '"';
        return token.subspan(1, size);
    };
    switch (encoding) {
        case bytes_encoding::base64:
        case bytes_encoding::base64url: {
            const bool url_safe = encoding == bytes_encoding::base64url;
            const auto padding = url_safe ? base64_padding::forbidden : base64_padding::required;
            const auto charset = url_safe ? base64_charset::url_safe : base64_charset::standard;
            (void)base64_encode(prepare_payload(base64_encoded_size(value.size(), padding)), value, charset, padding);
            return;
        }
        case bytes_encoding::hex:
            if (value.size() > max_payload_size / 2) {
                throw std::length_error("Model binary value exceeds JSON output capacity");
            }
            (void)encode_lower_hex(prepare_payload(value.size() * 2), value);
            return;
    }
    throw std::invalid_argument("invalid Model binary encoding");
}

}  // namespace

void append_model_binary(std::string& output, byte_view value, bytes_encoding encoding) {
    append_binary_token(value, encoding, [&output](std::size_t count) {
        return extend_json_string(output, count);
    });
}

void json_wire_sink::append_binary(byte_view value, bytes_encoding encoding) {
    append_binary_token(value, encoding, [this](std::size_t count) -> std::span<char> {
        if (!overflow_) {
            if (count <= inline_capacity - inline_size_) {
                char* const start = inline_.data() + inline_size_;
                inline_size_ += count;
                return {start, count};
            }
            spill(count);
        }
        return extend_json_string(*overflow_, count);
    });
}

std::string json_wire_sink::finish() && {
    if (overflow_) {
        return std::move(*overflow_);
    }
    return std::string(inline_.data(), inline_size_);
}

void json_wire_sink::spill(std::size_t extra) {
    auto& output = overflow_.emplace(std::string_view{});
    try {
        if (extra > output.max_size() - inline_size_) {
            throw std::length_error("JSON output capacity exceeded");
        }
        output.reserve((std::max)(inline_capacity * 2, inline_size_ + extra));
        output.assign(inline_.data(), inline_size_);
    } catch (...) {
        overflow_.reset();
        throw;
    }
}

void json_wire_sink::push_back_slow(char ch) {
    if (!overflow_) {
        spill(1);
    }
    overflow_->push_back(ch);
}

void json_wire_sink::append_slow(const char* data, std::size_t count) {
    if (!overflow_) {
        spill(count);
    }
    overflow_->append(data, count);
}

model_parse_error make_model_validation_error(bool structure_valid, std::vector<validation_issue>&& issues) {
    const auto code = structure_valid ? model_parse_error::code_type::validation_failed : model_parse_error::code_type::invalid_format;
    const std::string_view message = code == model_parse_error::code_type::validation_failed ? "model validation failed" : "invalid model structure";
    return model_parse_error(code, message, std::move(issues));
}

}  // namespace detail

model_parse_result<json_value> json_value::parse(borrowed_text body, model_parse_options options) {
    return parse_token(body.view(), options, false, "invalid JSON value");
}

model_parse_result<json_object> json_object::parse(borrowed_text body, model_parse_options options) {
    return parse_token(body.view(), options, true, "invalid JSON object");
}

json_value::kind_type json_value::kind() const noexcept {
    auto input = view();
    skip_json_whitespace(input);
    if (input.empty()) {
        return kind_type::null;
    }
    switch (input.front()) {
        case '{':
            return kind_type::object;
        case '[':
            return kind_type::array;
        case '"':
            return kind_type::string;
        case 't':
        case 'f':
            return kind_type::boolean;
        case 'n':
            return kind_type::null;
        default:
            return kind_type::number;
    }
}

std::optional<std::string_view> json_value::find_pointer(std::string_view pointer) const& {
    auto selected = view();
    if (pointer.empty()) {
        return selected;
    }
    skip_json_whitespace(selected);
    while (!pointer.empty()) {
        if (pointer.front() != '/') {
            return std::nullopt;
        }
        pointer.remove_prefix(1);
        const auto separator = pointer.find('/');
        const auto key = pointer.substr(0, separator);
        pointer = separator == std::string_view::npos ? std::string_view{} : pointer.substr(separator);

        if (selected.front() == '{') {
            const auto match = detail::find_json_pointer_member(selected, key);
            if (match.status_ != unique_lookup_status::found) {
                return std::nullopt;
            }
            selected = match.value_;
        } else if (selected.front() == '[') {
            if (key.empty() || (key.size() > 1 && key.front() == '0')) {
                return std::nullopt;
            }
            const auto index = parse_integer<std::size_t>(key);
            if (!index) {
                return std::nullopt;
            }
            auto remaining = *index;
            std::optional<std::string_view> element;
            (void)consume_json_array_elements(selected, 0, [&](std::string_view& input) {
                const auto start = input;
                if (!skip_json_value(input, 1)) {
                    return false;
                }
                if (remaining == 0) {
                    element = start.substr(0, start.size() - input.size());
                    return false;
                }
                --remaining;
                return true;
            });
            if (!element) {
                return std::nullopt;
            }
            selected = *element;
        } else {
            return std::nullopt;
        }
    }
    return selected;
}

void append_json(std::string& output, const json_value& value) {
    output.append(value.view());
}

void append_json(std::string& output, const json_object& value) {
    output.append(value.view());
}

std::string to_json(const json_value& value) {
    return std::string(value.view());
}

std::string to_json(const json_object& value) {
    return std::string(value.view());
}

validator& validator::operator=(const validator& other) {
    if (this != &other) {
        auto copied = other.issues_;
        issues_.swap(copied);
    }
    return *this;
}

validator::validator(validator&& other) noexcept :
    issues_(std::move(other.issues_)) {
    other.issues_.clear();
}

validator& validator::operator=(validator&& other) noexcept {
    if (this != &other) {
        issues_ = std::move(other.issues_);
        other.issues_.clear();
    }
    return *this;
}

validator& validator::add(std::string_view field, std::string_view code, std::string_view message) & {
    issues_.push_back(validation_issue({.field_ = field, .code_ = code, .message_ = message}));
    return *this;
}

validator::issue_list_type validator::take_issues() && noexcept {
    auto issues = std::move(issues_);
    issues_.clear();
    return issues;
}

void validator::prepend_issues(std::vector<validation_issue>&& earlier) {
    if (earlier.empty()) {
        return;
    }
    earlier.insert(earlier.end(), std::make_move_iterator(issues_.begin()), std::make_move_iterator(issues_.end()));
    issues_ = std::move(earlier);
}

}  // namespace ruvia
