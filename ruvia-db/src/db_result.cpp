#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/binary_text_encoding.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/db_executor.h"
#include "ruvia/function_ref.h"

namespace ruvia {

db_value::db_value(std::nullptr_t) noexcept :
    storage_(std::monostate{}) {}

db_value::db_value(const char* value) noexcept :
    storage_(value == nullptr ? storage_type(std::monostate{}) : storage_type(std::in_place_type<borrowed_text>, value)) {}

db_value::db_value(std::string_view value) noexcept :
    storage_(std::in_place_type<borrowed_text>, value) {}

db_value::db_value(byte_view value) noexcept :
    storage_(std::in_place_type<borrowed_bytes>, value) {}

db_value::db_value(const ruvia::bytes& value) noexcept :
    storage_(std::in_place_type<borrowed_bytes>, value.view()) {}

db_value::db_value(std::in_place_type_t<std::string>, std::string value) noexcept :
    storage_(std::in_place_type<std::string>, std::move(value)) {}

db_value::db_value(std::in_place_type_t<ruvia::bytes>, ruvia::bytes value) noexcept :
    storage_(std::in_place_type<ruvia::bytes>, std::move(value)) {}

db_value::db_value(const uuid& value) :
    storage_(std::in_place_type<std::string>, value.to_string()) {}

db_value::db_value(const decimal& value) :
    storage_(std::in_place_type<std::string>) {
    value.append_to(std::get<std::string>(storage_));
}

db_value::db_value(civil_date value) :
    storage_(std::in_place_type<std::string>) {
    detail::append_civil_date(std::get<std::string>(storage_), value);
}

db_value::db_value(utc_seconds value) :
    storage_(std::in_place_type<utc_timestamp_text>) {
    detail::append_rfc3339(std::get<utc_timestamp_text>(storage_).value_, value);
}

db_value::db_value(utc_milliseconds value) :
    storage_(std::in_place_type<utc_timestamp_text>) {
    detail::append_rfc3339(std::get<utc_timestamp_text>(storage_).value_, value);
}

db_value::db_value(utc_microseconds value) :
    storage_(std::in_place_type<utc_timestamp_text>) {
    detail::append_rfc3339(std::get<utc_timestamp_text>(storage_).value_, value);
}

db_value::db_value(const db_value& other) :
    storage_(std::visit([](const auto& value) -> storage_type {
        using value_type = std::remove_cvref_t<decltype(value)>;
        if constexpr (std::is_same_v<value_type, std::string>) {
            return storage_type(std::in_place_type<value_type>, value, value.get_allocator());
        } else if constexpr (std::is_same_v<value_type, ruvia::bytes>) {
            return storage_type(std::in_place_type<value_type>, value.clone());
        } else {
            return storage_type(std::in_place_type<value_type>, value);
        }
    }, other.storage_)) {}

db_value::db_value(bool value) noexcept :
    storage_(std::in_place_type<bool>, value) {}

db_value_type db_value::type() const noexcept {
    return std::visit([](const auto& value) noexcept {
        using value_type = std::remove_cvref_t<decltype(value)>;
        if constexpr (std::is_same_v<value_type, std::monostate>) {
            return db_value_type::null;
        } else if constexpr (std::is_same_v<value_type, borrowed_text> || std::is_same_v<value_type, std::string> || std::is_same_v<value_type, utc_timestamp_text>) {
            return db_value_type::string;
        } else if constexpr (std::is_same_v<value_type, borrowed_bytes> || std::is_same_v<value_type, ruvia::bytes>) {
            return db_value_type::bytes;
        } else if constexpr (std::is_same_v<value_type, std::int64_t>) {
            return db_value_type::signed_value;
        } else if constexpr (std::is_same_v<value_type, std::uint64_t>) {
            return db_value_type::unsigned_value;
        } else if constexpr (std::is_same_v<value_type, double>) {
            return db_value_type::double_;
        } else {
            return db_value_type::bool_;
        }
    }, storage_);
}

std::string_view db_value::text() const& {
    if (const auto* borrowed = std::get_if<borrowed_text>(&storage_)) {
        return borrowed->view();
    }
    if (const auto* timestamp = std::get_if<utc_timestamp_text>(&storage_)) {
        return timestamp->value_;
    }
    return std::get<std::string>(storage_);
}

byte_view db_value::bytes() const& {
    if (const auto* borrowed = std::get_if<borrowed_bytes>(&storage_)) {
        return borrowed->view();
    }
    return std::get<ruvia::bytes>(storage_).view();
}

std::int64_t db_value::signed_value() const {
    return std::get<std::int64_t>(storage_);
}

std::uint64_t db_value::unsigned_value() const {
    return std::get<std::uint64_t>(storage_);
}

double db_value::double_value() const {
    return std::get<double>(storage_);
}

bool db_value::bool_value() const {
    return std::get<bool>(storage_);
}

db_field::db_field() noexcept = default;

db_field::db_field(std::nullptr_t) noexcept {}

db_field::db_field(std::string_view value) :
    storage_(std::in_place_type<std::string>, value) {}

db_field::db_field(std::string&& value) noexcept :
    storage_(std::in_place_type<std::string>, std::move(value)) {}

db_field::db_field(ruvia::bytes&& value) noexcept :
    storage_(std::in_place_type<ruvia::bytes>, std::move(value)) {}

db_field::db_field(borrowed_tag_type, std::string_view value) noexcept :
    storage_(std::in_place_type<borrowed_text>, value) {}

db_field::db_field(signed_tag_type, std::int64_t value) noexcept :
    storage_(std::in_place_type<signed_scalar_type>) {
    auto& scalar = std::get<signed_scalar_type>(storage_);
    scalar.value_ = value;
    const auto converted = std::to_chars(scalar.text_.data(), scalar.text_.data() + scalar.text_.size(), value);
    scalar.length_ = static_cast<std::uint8_t>(converted.ptr - scalar.text_.data());
}

db_field::db_field(unsigned_tag_type, std::uint64_t value) noexcept :
    storage_(std::in_place_type<unsigned_scalar_type>) {
    auto& scalar = std::get<unsigned_scalar_type>(storage_);
    scalar.value_ = value;
    const auto converted = std::to_chars(scalar.text_.data(), scalar.text_.data() + scalar.text_.size(), value);
    scalar.length_ = static_cast<std::uint8_t>(converted.ptr - scalar.text_.data());
}

db_field::db_field(double_tag_type, double value) noexcept :
    storage_(std::in_place_type<double_scalar_type>) {
    auto& scalar = std::get<double_scalar_type>(storage_);
    scalar.value_ = value;
    scalar.single_precision_ = false;
    const auto converted = std::to_chars(scalar.text_.data(), scalar.text_.data() + scalar.text_.size(), value);
    scalar.length_ = static_cast<std::uint8_t>(converted.ptr - scalar.text_.data());
}

db_field::db_field(float_tag_type, float value) noexcept :
    storage_(std::in_place_type<double_scalar_type>) {
    auto& scalar = std::get<double_scalar_type>(storage_);
    scalar.value_ = static_cast<double>(value);
    scalar.single_precision_ = true;
    const auto converted = std::to_chars(scalar.text_.data(), scalar.text_.data() + scalar.text_.size(), value);
    scalar.length_ = static_cast<std::uint8_t>(converted.ptr - scalar.text_.data());
}

db_field::db_field(bool_tag_type, bool value) noexcept :
    storage_(std::in_place_type<bool>, value) {}

db_field db_field::borrowed(std::string_view value) noexcept {
    return db_field(borrowed_tag_type{}, value);
}

db_field::db_field(db_field&& other) noexcept :
    storage_(std::move(other.storage_)) {
    other.storage_.emplace<std::monostate>();
}

// NOLINTNEXTLINE(performance-noexcept-move-constructor)
db_field& db_field::operator=(db_field&& other) noexcept = default;

db_value_type db_field::type() const noexcept {
    return std::visit([](const auto& current) noexcept {
        using current_type = std::remove_cvref_t<decltype(current)>;
        if constexpr (std::is_same_v<current_type, std::monostate>) {
            return db_value_type::null;
        } else if constexpr (std::is_same_v<current_type, std::string> || std::is_same_v<current_type, borrowed_text>) {
            return db_value_type::string;
        } else if constexpr (std::is_same_v<current_type, signed_scalar_type>) {
            return db_value_type::signed_value;
        } else if constexpr (std::is_same_v<current_type, unsigned_scalar_type>) {
            return db_value_type::unsigned_value;
        } else if constexpr (std::is_same_v<current_type, double_scalar_type>) {
            return db_value_type::double_;
        } else if constexpr (std::is_same_v<current_type, bool>) {
            return db_value_type::bool_;
        } else {
            return db_value_type::bytes;
        }
    }, storage_);
}

std::optional<std::string_view> db_field::value() const& noexcept {
    if (const auto* owned = std::get_if<std::string>(&storage_)) {
        return *owned;
    }
    if (const auto* borrowed_val = std::get_if<borrowed_text>(&storage_)) {
        return borrowed_val->view();
    }
    if (const auto* signed_val = std::get_if<signed_scalar_type>(&storage_)) {
        return std::string_view(signed_val->text_.data(), signed_val->length_);
    }
    if (const auto* unsigned_val = std::get_if<unsigned_scalar_type>(&storage_)) {
        return std::string_view(unsigned_val->text_.data(), unsigned_val->length_);
    }
    if (const auto* double_val = std::get_if<double_scalar_type>(&storage_)) {
        return std::string_view(double_val->text_.data(), double_val->length_);
    }
    if (const auto* bool_val = std::get_if<bool>(&storage_)) {
        return *bool_val ? std::string_view("1") : std::string_view("0");
    }
    if (const auto* bytes_val = std::get_if<ruvia::bytes>(&storage_)) {
        return as_chars(bytes_val->view());
    }
    return std::nullopt;
}

std::optional<byte_view> db_field::bytes() const& noexcept {
    if (const auto* bytes_val = std::get_if<ruvia::bytes>(&storage_)) {
        return bytes_val->view();
    }
    if (const auto raw = value()) {
        return as_bytes(*raw);
    }
    return std::nullopt;
}

db_row::db_row(const db_field* fields_value, std::size_t size, const std::string* column_names, std::size_t column_count) noexcept :
    fields_(fields_value, size),
    column_names_(column_names, column_count) {}

db_row::db_row(db_row&& other) noexcept :
    fields_(std::exchange(other.fields_, {})),
    column_names_(std::exchange(other.column_names_, {})) {}

db_row& db_row::operator=(db_row&& other) noexcept {
    if (this != &other) {
        fields_ = std::exchange(other.fields_, {});
        column_names_ = std::exchange(other.column_names_, {});
    }
    return *this;
}

bool db_row::empty() const noexcept {
    return fields_.empty();
}

std::size_t db_row::size() const noexcept {
    return fields_.size();
}

const db_field& db_row::operator[](std::size_t index) const& noexcept {
    return fields_[index];
}

db_field_lookup db_row::find(std::string_view column) const& noexcept {
    db_field_lookup result;
    const auto count = (std::min)(fields_.size(), column_names_.size());
    for (std::size_t index = 0; index < count; ++index) {
        if (column_names_[index] != column) {
            continue;
        }
        result.add_occurrence(&fields_[index]);
        if (result.status_ == unique_lookup_status::repeated) {
            break;
        }
    }
    return result;
}

const db_field& db_row::operator[](std::string_view column) const& {
    const auto lookup = find(column);
    if (lookup.status_ == unique_lookup_status::repeated) {
        throw conversion_error(conversion_error::code_type::invalid_format, "database result has ambiguous column names");
    }
    if (lookup.status_ == unique_lookup_status::absent) {
        throw conversion_error(conversion_error::code_type::missing_column, "database result has no such column");
    }
    return *lookup.value_;
}

const db_field* db_row::begin() const& noexcept {
    return fields_.data();
}

const db_field* db_row::end() const& noexcept {
    return begin() + fields_.size();
}

std::span<const std::string> db_row::column_names() const& noexcept {
    return column_names_;
}

db_rows::db_rows() noexcept = default;

db_rows::db_rows(db_rows&& other) noexcept :
    rows_(std::move(other.rows_)),
    fields_(std::move(other.fields_)),
    column_names_(std::move(other.column_names_)),
    raw_result_(other.raw_result_) {
    other.raw_result_.template emplace<no_raw_result_type>();
}

db_rows::~db_rows() {
    if (const auto* owned = std::get_if<owned_raw_result_type>(&raw_result_)) {
        owned->release_(owned->value_);
    }
}

db_rows& db_rows::operator=(db_rows&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    if (const auto* owned = std::get_if<owned_raw_result_type>(&raw_result_)) {
        owned->release_(owned->value_);
    }
    rows_ = std::move(other.rows_);
    fields_ = std::move(other.fields_);
    column_names_ = std::move(other.column_names_);
    raw_result_ = other.raw_result_;
    other.raw_result_.template emplace<no_raw_result_type>();
    return *this;
}

bool db_rows::empty() const noexcept {
    return rows_.empty();
}

std::size_t db_rows::size() const noexcept {
    return rows_.size();
}

const db_row& db_rows::operator[](std::size_t index) const& noexcept {
    return rows_[index];
}

const db_row* db_rows::begin() const& noexcept {
    return rows_.data();
}

const db_row* db_rows::end() const& noexcept {
    return begin() + rows_.size();
}

const db_row& db_rows::front() const& noexcept {
    return rows_.front();
}

const db_row& db_rows::back() const& noexcept {
    return rows_.back();
}

std::span<const std::string> db_rows::column_names() const& noexcept {
    return column_names_;
}

}  // namespace ruvia

namespace ruvia::detail {

[[noreturn]] void throw_invalid_postgresql_array() {
    throw conversion_error(conversion_error::code_type::invalid_format, "malformed one-dimensional PostgreSQL array");
}

namespace {

struct postgresql_array_text_storage final {
    std::string_view contents_;
    std::optional<std::size_t> elements_;
};

[[nodiscard]] constexpr bool is_postgresql_array_space(char ch) noexcept {
    return ch == ' ' || (ch >= '\t' && ch <= '\r');
}

void skip_postgresql_array_space(std::string_view& source) noexcept {
    while (!source.empty() && is_postgresql_array_space(source.front())) {
        source.remove_prefix(1);
    }
}

[[nodiscard]] std::int32_t read_postgresql_array_bound(std::string_view& source) {
    if (source.starts_with('+')) {
        source.remove_prefix(1);
        if (source.empty() || source.front() < '0' || source.front() > '9') {
            throw_invalid_postgresql_array();
        }
    }
    std::int32_t bound{};
    const auto [end, error] = std::from_chars(source.data(), source.data() + source.size(), bound);
    if (error != std::errc{}) {
        throw_invalid_postgresql_array();
    }
    source.remove_prefix(static_cast<std::size_t>(end - source.data()));
    return bound;
}

[[nodiscard]] constexpr bool is_postgresql_array_null(std::string_view token) noexcept {
    return token.size() == 4 && (token[0] == 'N' || token[0] == 'n') && (token[1] == 'U' || token[1] == 'u') && (token[2] == 'L' || token[2] == 'l') && (token[3] == 'L' || token[3] == 'l');
}

[[nodiscard]] postgresql_array_text_storage parse_postgresql_array_text_impl(std::string_view source) {
    skip_postgresql_array_space(source);
    while (!source.empty() && is_postgresql_array_space(source.back())) {
        source.remove_suffix(1);
    }
    std::optional<std::size_t> elements;
    if (source.starts_with('[')) {
        source.remove_prefix(1);
        auto upper = read_postgresql_array_bound(source);
        std::int32_t lower = 1;
        if (source.starts_with(':')) {
            source.remove_prefix(1);
            lower = upper;
            upper = read_postgresql_array_bound(source);
        }
        if (!source.starts_with(']')) {
            throw_invalid_postgresql_array();
        }
        const auto length = std::int64_t{upper} - lower + 1;
        if (length <= 0 || length > (std::numeric_limits<std::int32_t>::max)() || upper == (std::numeric_limits<std::int32_t>::max)()) {
            throw_invalid_postgresql_array();
        }
        elements = static_cast<std::size_t>(length);
        source.remove_prefix(1);
        skip_postgresql_array_space(source);
        if (!source.starts_with('=')) {
            throw_invalid_postgresql_array();
        }
        source.remove_prefix(1);
        skip_postgresql_array_space(source);
    }
    if (source.size() < 2 || source.front() != '{' || source.back() != '}') {
        throw_invalid_postgresql_array();
    }
    return {source, elements};
}

}  // namespace

void for_each_postgresql_array_element_raw(std::string_view source, function_ref<void(std::optional<std::string_view>)> visit, function_ref<void(std::size_t)> reserve) {
    const auto array = parse_postgresql_array_text_impl(source);
    const auto contents = array.contents_;
    if (array.elements_) {
        if (*array.elements_ > (contents.size() - 1) / 2) {
            throw_invalid_postgresql_array();
        }
        reserve(*array.elements_);
    }
    std::string escaped_token;
    std::size_t element_count = 0;
    std::size_t token_start = 1;
    std::size_t chunk_start = 1;
    // Unquoted, unescaped trailing whitespace does not extend the token.
    std::size_t token_end = 1;
    bool quoted = false;
    bool quoted_token = false;
    bool quote_closed = false;
    bool escaped = false;
    bool has_escapes = false;
    auto append = [&](std::size_t default_end) {
        const std::size_t end = token_end;
        if (quoted || escaped || (end == token_start && !quoted_token) || (array.elements_ && element_count >= *array.elements_)) {
            throw_invalid_postgresql_array();
        }
        std::string_view token;
        if (has_escapes) {
            if (end > chunk_start) {
                escaped_token.append(contents.data() + chunk_start, end - chunk_start);
            }
            token = escaped_token;
        } else {
            token = contents.substr(token_start, end - token_start);
        }
        ++element_count;
        if (!quoted_token && is_postgresql_array_null(token)) {
            visit(std::optional<std::string_view>{});
        } else {
            visit(std::optional<std::string_view>{token});
        }
        token_start = default_end + 1;
        chunk_start = token_start;
        token_end = token_start;
        quoted = false;
        quoted_token = false;
        quote_closed = false;
        has_escapes = false;
    };
    for (std::size_t i = 1; i + 1 < contents.size(); ++i) {
        const char ch = contents[i];
        if (escaped) {
            chunk_start = i;
            token_end = i + 1;
            escaped = false;
        } else if (ch == '\\') {
            if (quote_closed) {
                throw_invalid_postgresql_array();
            }
            if (!has_escapes) {
                has_escapes = true;
                escaped_token.clear();
            }
            if (i > chunk_start) {
                escaped_token.append(contents.data() + chunk_start, i - chunk_start);
            }
            escaped = true;
            quoted_token = true;
        } else if (ch == '"') {
            if (quoted) {
                quoted = false;
                quote_closed = true;
                token_end = i;
            } else {
                if (i != token_start || quoted_token || quote_closed) {
                    throw_invalid_postgresql_array();
                }
                quoted = true;
                quoted_token = true;
                token_start = i + 1;
                chunk_start = i + 1;
            }
        } else if (ch == ',' && !quoted) {
            append(i);
        } else if (!quoted && is_postgresql_array_space(ch)) {
            if (!quoted_token && i == token_start) {
                token_start = i + 1;
                chunk_start = token_start;
                token_end = token_start;
            }
        } else {
            if (quote_closed || (!quoted && (ch == '{' || ch == '}'))) {
                throw_invalid_postgresql_array();
            }
            token_end = i + 1;
        }
    }
    if (token_start != contents.size() - 1 || element_count != 0) {
        append(contents.size() - 1);
    }
    if (array.elements_ && element_count != *array.elements_) {
        throw_invalid_postgresql_array();
    }
}

bytes unescape_postgresql_bytea(std::string_view text) {
    if (text.starts_with("\\x")) {
        constexpr std::string_view whitespace = " \t\r\n";
        auto digit = text.find_first_not_of(whitespace, 2);
        if (digit == std::string_view::npos) {
            return {};
        }
        std::vector<std::byte> decoded;
        decoded.reserve((text.size() - digit) / 2);
        for (; digit < text.size();) {
            const auto high = decode_hex_nibble(text[digit]);
            if (high < 0 && whitespace.find(text[digit]) != std::string_view::npos) {
                ++digit;
                continue;
            }
            if (text.size() - digit < 2) {
                throw conversion_error(conversion_error::code_type::invalid_format, "malformed bytea hex literal");
            }
            const auto low = decode_hex_nibble(text[digit + 1]);
            if ((high | low) < 0) {
                throw conversion_error(conversion_error::code_type::invalid_format, "malformed bytea hex literal");
            }
            decoded.push_back(static_cast<std::byte>((high << 4) | low));
            digit += 2;
        }
        return bytes(std::move(decoded));
    }
    std::vector<std::byte> decoded;
    decoded.reserve(text.size());
    for (std::size_t i = 0; i < text.size();) {
        if (text[i] != '\\') {
            decoded.push_back(static_cast<std::byte>(static_cast<unsigned char>(text[i++])));
            continue;
        }
        if (i + 1 < text.size() && text[i + 1] == '\\') {
            decoded.push_back(static_cast<std::byte>('\\'));
            i += 2;
            continue;
        }
        if (i + 3 < text.size() && text[i + 1] >= '0' && text[i + 1] <= '3' && text[i + 2] >= '0' && text[i + 2] <= '7' && text[i + 3] >= '0' && text[i + 3] <= '7') {
            const auto octet = static_cast<unsigned int>(((text[i + 1] - '0') << 6) | ((text[i + 2] - '0') << 3) | (text[i + 3] - '0'));
            decoded.push_back(static_cast<std::byte>(octet));
            i += 4;
            continue;
        }
        throw conversion_error(conversion_error::code_type::invalid_format, "malformed bytea escape literal");
    }
    return bytes(std::move(decoded));
}

}  // namespace ruvia::detail
