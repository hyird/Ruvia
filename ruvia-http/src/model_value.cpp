#include "ruvia/model_value.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/binary_text_encoding.h"
#include "ruvia/byte_view.h"
#include "ruvia/http_date.h"
#include "ruvia/outbound_bytes.h"

namespace ruvia::detail {

namespace {

void append_padded_uint(std::string& out, unsigned value, std::size_t width) {
    std::array<char, 8> buf{};
    for (std::size_t i = width; i > 0; --i) {
        buf[i - 1] = static_cast<char>('0' + (value % 10U));
        value /= 10U;
    }
    out.append(buf.data(), width);
}

}  // namespace

model_text_storage::model_text_storage(model_text_storage&& other) noexcept :
    value_(std::move(other.value_)) {
    other.assign_borrowed({});
}

model_text_storage& model_text_storage::operator=(model_text_storage&& other) {
    if (this != &other) {
        if (const auto* borrowed = std::get_if<std::string_view>(&other.value_)) {
            const auto* owned = std::get_if<std::string>(&value_);
            if (owned != nullptr && address_within_range(borrowed->data(), owned->data(), owned->size())) {
                assign_owned(*borrowed);
            } else {
                assign_borrowed(*borrowed);
            }
        } else {
            assign_owned(std::move(std::get<std::string>(other.value_)));
        }
        other.assign_borrowed({});
    }
    return *this;
}

void model_text_storage::assign_owned(std::string_view value) {
    std::string owned(value);
    value_.emplace<std::string>(std::move(owned));
}

void model_text_storage::assign_owned(std::string&& value) noexcept {
    value_.emplace<std::string>(std::move(value));
}

void model_text_storage::own_borrowed_in_place() {
    if (const auto* borrowed = std::get_if<std::string_view>(&value_)) {
        assign_owned(*borrowed);
    }
}

model_text_storage model_text_storage::rebind() const& {
    return model_text_storage(std::string(view()));
}

std::string model_text_storage::take() && {
    own_borrowed_in_place();
    std::string taken(std::move(std::get<std::string>(value_)));
    assign_borrowed({});
    return taken;
}

model_text_storage model_text_storage::rebind() && {
    return model_text_storage(std::move(*this).take());
}

void model_text_storage::assign_owned_from(model_text_storage&& source_value) {
    if (this == &source_value) {
        return;
    }
    source_value.own_borrowed_in_place();
    *this = std::move(source_value);
}

model_text_storage::model_text_storage(std::string&& owned) noexcept :
    value_(std::in_place_type<std::string>, std::move(owned)) {}

void throw_model_move_source_owns_destination() {
    throw std::invalid_argument("model move source owns its destination");
}

void append_model_binary(std::string& output, byte_view value, bytes_encoding encoding) {
    output.push_back('"');
    switch (encoding) {
        case bytes_encoding::base64: {
            const auto encoded_size = base64_encoded_size(value.size(), base64_padding::required);
            const auto start = output.size();
            output.resize(start + encoded_size);
            base64_encode(std::span<char>(output.data() + start, encoded_size), value, base64_charset::standard, base64_padding::required);
            break;
        }
        case bytes_encoding::base64url: {
            const auto encoded_size = base64_encoded_size(value.size(), base64_padding::forbidden);
            const auto start = output.size();
            output.resize(start + encoded_size);
            base64_encode(std::span<char>(output.data() + start, encoded_size), value, base64_charset::url_safe, base64_padding::forbidden);
            break;
        }
        case bytes_encoding::hex:
            append_lower_hex(output, value);
            break;
    }
    output.push_back('"');
}

std::optional<bytes> decode_model_binary(std::string_view encoded, bytes_encoding encoding) {
    if (encoded.empty()) {
        return bytes();
    }
    switch (encoding) {
        case bytes_encoding::base64: {
            if (encoded.size() % 4 != 0) {
                return std::nullopt;
            }
            std::vector<std::byte> decoded(base64_decoded_size_bound(encoded.size()));
            const auto decoded_size = base64_decode(encoded, decoded, base64_charset::standard, base64_padding::required);
            if (!decoded_size) {
                return std::nullopt;
            }
            decoded.resize(*decoded_size);
            return bytes(std::move(decoded));
        }
        case bytes_encoding::base64url: {
            std::vector<std::byte> decoded(base64_decoded_size_bound(encoded.size()));
            const auto decoded_size = base64_decode(encoded, decoded, base64_charset::url_safe, base64_padding::optional);
            if (!decoded_size) {
                return std::nullopt;
            }
            decoded.resize(*decoded_size);
            return bytes(std::move(decoded));
        }
        case bytes_encoding::hex: {
            if (encoded.size() % 2 != 0) {
                return std::nullopt;
            }
            std::vector<std::byte> decoded(encoded.size() / 2);
            if (!decode_hex(encoded, decoded)) {
                return std::nullopt;
            }
            return bytes(std::move(decoded));
        }
    }
    return std::nullopt;
}

void append_civil_date(std::string& out, civil_date ymd) {
    const int y = static_cast<int>(ymd.year());
    if (!ymd.ok() || y < 0 || y > 9999) {
        throw std::invalid_argument("civil_date must be a valid date in years 0000..9999");
    }
    append_padded_uint(out, static_cast<unsigned>(y), 4);
    out.push_back('-');
    append_padded_uint(out, static_cast<unsigned>(ymd.month()), 2);
    out.push_back('-');
    append_padded_uint(out, static_cast<unsigned>(ymd.day()), 2);
}

std::optional<utc_microseconds> parse_model_rfc3339_utc(std::string_view text) noexcept {
    return ::ruvia::parse_rfc3339_utc(text);
}

void append_model_rfc3339_utc(std::string& out, utc_microseconds tp, std::uint8_t subsecond_digits) {
    const auto precision = subsecond_digits == 3 ? rfc3339_subsecond_precision::milliseconds : (subsecond_digits == 6 ? rfc3339_subsecond_precision::microseconds : rfc3339_subsecond_precision::seconds);
    std::array<char, rfc3339_utc_max_size> buffer{};
    const auto formatted = ::ruvia::format_rfc3339_utc_to(tp, buffer, precision);
    if (!formatted.has_value()) {
        throw std::invalid_argument("RFC 3339 timestamp must be in years 0000..9999");
    }
    out.append(*formatted);
}

}  // namespace ruvia::detail

namespace ruvia {

string::string(std::string_view value) {
    storage_.assign_owned(value);
}

string::string(const char* value) {
    storage_.assign_owned(value == nullptr ? std::string_view{} : std::string_view(value));
}

string::string(string&& other) noexcept = default;

string& string::operator=(string&& other) {
    storage_.assign_owned_from(std::move(other.storage_));
    return *this;
}

string string::clone() const {
    return rebind_for_model();
}

void string::assign(std::string_view value) & {
    storage_.assign_owned(value);
}

std::string string::take_string() && {
    return std::move(storage_).take();
}

void string::own_for_model() {
    storage_.own_borrowed_in_place();
}

string string::rebind_for_model() const& {
    return string(storage_.rebind());
}

string string::rebind_for_model() && {
    return string(std::move(storage_).rebind());
}

bytes::bytes(byte_view value) :
    items_(value.begin(), value.end()) {}

bytes::bytes(bytes&& other) noexcept :
    items_(std::move(other.items_)) {
    other.items_.clear();
}

bytes& bytes::operator=(bytes&& other) noexcept {
    if (this != &other) {
        items_ = std::move(other.items_);
        other.items_.clear();
    }
    return *this;
}

bytes bytes::clone() const {
    return bytes(view());
}

void bytes::assign(byte_view value) & {
    std::vector<std::byte> owned(value.begin(), value.end());
    items_ = std::move(owned);
}

std::vector<std::byte> bytes::take_bytes() && noexcept {
    std::vector<std::byte> taken(std::move(items_));
    items_.clear();
    return taken;
}

bool bytes::equals(byte_view other) const noexcept {
    return std::ranges::equal(view(), other);
}

bytes bytes::rebind_for_model() const& {
    return bytes(view());
}

bytes bytes::rebind_for_model() && noexcept {
    bytes rebound;
    rebound.items_ = std::move(items_);
    items_.clear();
    return rebound;
}

outbound_bytes::outbound_bytes(const ruvia::bytes& value) :
    storage_(std::in_place_type<std::string>, as_chars(value.view())) {}

outbound_bytes::outbound_bytes(ruvia::bytes&& value) noexcept :
    storage_(std::in_place_type<std::vector<std::byte>>, std::move(value).take_bytes()) {}

outbound_bytes::outbound_bytes(const string& value) :
    storage_(std::in_place_type<std::string>, value.view()) {}

outbound_bytes::outbound_bytes(string&& value) :
    storage_(std::in_place_type<std::string>, std::move(value).take_string()) {}

void uuid::append_to(std::string& output) const {
    std::array<char, text_size> buffer{};
    output.append(format_to(buffer));
}

std::string uuid::to_string() const {
    std::array<char, text_size> buffer{};
    return std::string(format_to(buffer));
}

decimal::decimal(std::string_view text) {
    const auto parsed = try_parse(text);
    if (!parsed) {
        throw std::invalid_argument("invalid decimal literal");
    }
    *this = *parsed;
}

void decimal::append_to(std::string& output) const {
    if (negative_) {
        output.push_back('-');
    }
    std::array<char, 40> digits{};
    std::size_t count = 0;
    auto hi = hi_;
    auto lo = lo_;
    if (hi == 0 && lo == 0) {
        digits[count++] = '0';
    } else {
        while (hi != 0 || lo != 0) {
            digits[count++] = static_cast<char>('0' + divide_10(hi, lo));
        }
    }
    if (scale_ == 0) {
        for (std::size_t i = count; i > 0; --i) {
            output.push_back(digits[i - 1]);
        }
        return;
    }
    if (count <= scale_) {
        output.append("0.");
        output.append(scale_ - count, '0');
        for (std::size_t i = count; i > 0; --i) {
            output.push_back(digits[i - 1]);
        }
        return;
    }
    for (std::size_t i = count; i > scale_; --i) {
        output.push_back(digits[i - 1]);
    }
    output.push_back('.');
    for (std::size_t i = scale_; i > 0; --i) {
        output.push_back(digits[i - 1]);
    }
}

std::string decimal::to_string() const {
    std::string result;
    result.reserve(32);
    append_to(result);
    return result;
}

}  // namespace ruvia
