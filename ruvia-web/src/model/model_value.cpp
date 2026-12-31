#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ruvia/binary_text_encoding.h"
#include "ruvia/byte_view.h"
#include "ruvia/crypto.h"
#include "ruvia/detail/civil_date.h"
#include "ruvia/model_containers.h"
#include "ruvia/model_scalars.h"
#include "security/siphash.h"

namespace ruvia::detail {

namespace {

[[nodiscard]] std::array<std::uint64_t, 2> init_map_hash_seed() noexcept {
    std::array<std::uint64_t, 2> seed{};
    if (::ruvia::fill_random_bytes(std::as_writable_bytes(std::span(seed)))) {
        return seed;
    }
    static constexpr int anchor = 0;
    const auto address_entropy = static_cast<std::uint64_t>(std::bit_cast<std::uintptr_t>(&anchor));
    const auto now = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    const auto stack_entropy = static_cast<std::uint64_t>(std::bit_cast<std::uintptr_t>(&seed));
    seed[0] = now ^ address_entropy ^ 0x9e3779b97f4a7c15ULL;
    seed[1] = std::rotl(now, 17) ^ stack_entropy ^ 0xbf58476d1ce4e5b9ULL;
    return seed;
}

}  // namespace

std::uint64_t hash_map_key(std::string_view key) noexcept {
    static const std::array<std::uint64_t, 2> seed = init_map_hash_seed();
    return siphash_1_3(seed).finish(key);
}

std::size_t model_map_bucket_size(std::size_t needed_entries) {
    std::size_t capacity = 32;
    while ((capacity / 4) * 3 < needed_entries) {
        if (capacity > (std::numeric_limits<std::size_t>::max)() / 2) {
            throw std::length_error("ruvia::model_map is too large");
        }
        capacity *= 2;
    }
    return capacity;
}

std::optional<bool> parse_request_bool(std::string_view decoded) noexcept {
    if (decoded == "true" || decoded == "1") {
        return true;
    }
    if (decoded == "false" || decoded == "0") {
        return false;
    }
    return std::nullopt;
}

namespace {

[[nodiscard]] std::size_t binary_payload_size(std::size_t raw_size, bytes_encoding encoding) {
    switch (encoding) {
        case bytes_encoding::base64:
        case bytes_encoding::base64url: {
            const auto padding = encoding == bytes_encoding::base64url ? base64_padding::forbidden : base64_padding::required;
            return base64_encoded_size(raw_size, padding);
        }
        case bytes_encoding::hex:
            if (raw_size > (std::numeric_limits<std::size_t>::max)() / 2) {
                throw std::length_error("Model binary value exceeds output capacity");
            }
            return raw_size * 2;
        default:
            throw std::invalid_argument("invalid Model binary encoding");
    }
}

void write_binary_payload(std::span<char> payload, byte_view value, bytes_encoding encoding) noexcept {
    switch (encoding) {
        case bytes_encoding::base64:
        case bytes_encoding::base64url: {
            const bool url_safe = encoding == bytes_encoding::base64url;
            const auto padding = url_safe ? base64_padding::forbidden : base64_padding::required;
            const auto charset = url_safe ? base64_charset::url_safe : base64_charset::standard;
            (void)base64_encode(payload, value, charset, padding);
            return;
        }
        case bytes_encoding::hex:
            (void)encode_lower_hex(payload, value);
            return;
    }
}

[[nodiscard]] std::span<char> append_space(std::string& output, std::size_t count) {
    const auto start = output.size();
    if (count > output.max_size() - start) {
        throw std::length_error("Model binary value exceeds output capacity");
    }
    output.resize(start + count);
    return {output.data() + start, count};
}

}  // namespace

std::size_t model_binary_token_size(std::size_t raw_size, bytes_encoding encoding) {
    const auto size = binary_payload_size(raw_size, encoding);
    if (size > (std::numeric_limits<std::size_t>::max)() - 2) {
        throw std::length_error("Model binary value exceeds JSON output capacity");
    }
    return size + 2;
}

void write_model_binary_token(std::span<char> token, byte_view value, bytes_encoding encoding) noexcept {
    token.front() = '"';
    token.back() = '"';
    write_binary_payload(token.subspan(1, token.size() - 2), value, encoding);
}

void append_model_binary(std::string& output, byte_view value, bytes_encoding encoding) {
    write_binary_payload(append_space(output, binary_payload_size(value.size(), encoding)), value, encoding);
}

void append_model_binary_token(std::string& output, byte_view value, bytes_encoding encoding) {
    write_model_binary_token(append_space(output, model_binary_token_size(value.size(), encoding)), value, encoding);
}

std::optional<model_bytes> decode_model_binary(std::string_view encoded, bytes_encoding encoding) {
    if (encoded.empty()) {
        return model_bytes();
    }
    switch (encoding) {
        case bytes_encoding::base64:
        case bytes_encoding::base64url: {
            const bool url_safe = encoding == bytes_encoding::base64url;
            if (!url_safe && encoded.size() % 4 != 0) {
                return std::nullopt;
            }
            const auto charset = url_safe ? base64_decode_charset::url_safe : base64_decode_charset::standard;
            const auto padding = url_safe ? base64_decode_padding::optional : base64_decode_padding::required;
            std::vector<std::byte> decoded(base64_decoded_size_bound(encoded.size()));
            const auto decoded_size = base64_decode(encoded, decoded, charset, padding);
            if (!decoded_size) {
                return std::nullopt;
            }
            decoded.resize(*decoded_size);
            return model_bytes(std::move(decoded));
        }
        case bytes_encoding::hex: {
            if (encoded.size() % 2 != 0) {
                return std::nullopt;
            }
            std::vector<std::byte> decoded(encoded.size() / 2);
            if (!decode_hex(encoded, decoded)) {
                return std::nullopt;
            }
            return model_bytes(std::move(decoded));
        }
    }
    return std::nullopt;
}

void format_model_civil_date(civil_date ymd, std::span<char, civil_date_wire_size> output) {
    const int y = static_cast<int>(ymd.year());
    if (!ymd.ok() || y < 0 || y > 9999) {
        throw std::invalid_argument("civil_date must be a valid date in years 0000..9999");
    }
    write_civil_date(output, ymd);
}

void append_civil_date(std::string& out, civil_date ymd) {
    std::array<char, civil_date_wire_size> formatted;
    format_model_civil_date(ymd, formatted);
    out.append(formatted.data(), formatted.size());
}

void throw_model_move_source_owns_destination() {
    throw std::invalid_argument("model move source owns its destination");
}

}  // namespace ruvia::detail

namespace ruvia {
namespace {

[[nodiscard]] bool try_multiply_10(std::uint64_t& hi, std::uint64_t& lo) noexcept {
    constexpr std::uint64_t max_u64 = (std::numeric_limits<std::uint64_t>::max)();
    const std::uint64_t lo_low = (lo & 0xFFFFFFFFULL) * 10ULL;
    const std::uint64_t lo_high = (lo >> 32) * 10ULL + (lo_low >> 32);
    const std::uint64_t carry = lo_high >> 32;
    if (hi > (max_u64 - carry) / 10ULL) {
        return false;
    }
    lo = (lo_high << 32) | (lo_low & 0xFFFFFFFFULL);
    hi = hi * 10ULL + carry;
    return true;
}

[[nodiscard]] std::uint32_t divide_10(std::uint64_t& hi, std::uint64_t& lo) noexcept {
    const std::uint64_t rem_hi = hi % 10ULL;
    hi /= 10ULL;
    const std::uint64_t mid = (rem_hi << 32) | (lo >> 32);
    const std::uint64_t q_mid = mid / 10ULL;
    const std::uint64_t rem_mid = mid % 10ULL;
    const std::uint64_t low = (rem_mid << 32) | (lo & 0xFFFFFFFFULL);
    const std::uint64_t q_low = low / 10ULL;
    const auto rem = static_cast<std::uint32_t>(low % 10ULL);
    lo = (q_mid << 32) | q_low;
    return rem;
}

void strip_trailing_zeros(std::uint64_t& hi, std::uint64_t& lo, std::uint8_t& scale) noexcept {
    if (hi == 0 && lo == 0) {
        scale = 0;
        return;
    }
    while (scale > 0) {
        auto candidate_hi = hi;
        auto candidate_lo = lo;
        if (divide_10(candidate_hi, candidate_lo) != 0) {
            break;
        }
        hi = candidate_hi;
        lo = candidate_lo;
        --scale;
    }
}

}  // namespace

model_string::model_string(std::string_view value) :
    value_(value) {}

model_string::model_string(const char* value) :
    value_(value == nullptr ? std::string_view{} : std::string_view(value)) {}

model_string::model_string(model_string&& other) noexcept :
    value_(std::move(other.value_)) {
    other.value_.clear();
}

model_string& model_string::operator=(model_string&& other) noexcept {
    if (this != &other) {
        std::string moved(std::move(other.value_));
        other.value_.clear();
        value_ = std::move(moved);
    }
    return *this;
}

model_string model_string::clone() const {
    return model_string(view());
}

void model_string::assign(std::string_view value) & {
    std::string owned(value);
    value_ = std::move(owned);
}

std::string model_string::take_string() && noexcept {
    std::string taken(std::move(value_));
    value_.clear();
    return taken;
}

model_bytes::model_bytes(byte_view value) :
    items_(value.begin(), value.end()) {}

model_bytes::model_bytes(model_bytes&& other) noexcept :
    items_(std::move(other.items_)) {
    other.items_.clear();
}

model_bytes& model_bytes::operator=(model_bytes&& other) noexcept {
    if (this != &other) {
        std::vector<std::byte> moved(std::move(other.items_));
        other.items_.clear();
        items_ = std::move(moved);
    }
    return *this;
}

model_bytes model_bytes::clone() const {
    return model_bytes(view());
}

void model_bytes::assign(byte_view value) & {
    std::vector<std::byte> owned(value.begin(), value.end());
    items_ = std::move(owned);
}

std::vector<std::byte> model_bytes::take_bytes() && noexcept {
    std::vector<std::byte> taken(std::move(items_));
    items_.clear();
    return taken;
}

bool model_bytes::equals(byte_view other) const noexcept {
    return std::ranges::equal(view(), other);
}

void uuid::append_to(std::string& output) const {
    std::array<char, text_size> buffer{};
    output.append(format_to(buffer));
}

std::string uuid::to_string() const {
    std::array<char, text_size> buffer{};
    return std::string(format_to(buffer));
}

uuid uuid::generate_v7() {
    std::array<std::byte, byte_size> octets{};
    if (!fill_random_bytes(std::span<std::byte>(octets.data() + 6, byte_size - 6))) {
        throw std::runtime_error("failed to generate CSPRNG bytes for UUIDv7");
    }
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const std::uint64_t ts = now_ms > 0 ? static_cast<std::uint64_t>(now_ms) : 0ULL;
    octets[0] = static_cast<std::byte>((ts >> 40) & 0xFFU);
    octets[1] = static_cast<std::byte>((ts >> 32) & 0xFFU);
    octets[2] = static_cast<std::byte>((ts >> 24) & 0xFFU);
    octets[3] = static_cast<std::byte>((ts >> 16) & 0xFFU);
    octets[4] = static_cast<std::byte>((ts >> 8) & 0xFFU);
    octets[5] = static_cast<std::byte>(ts & 0xFFU);
    // RFC 9562 §5.7: version 7 (0111) in top 4 bits of octet 6, variant (10) in top 2 bits of octet 8.
    octets[6] = (octets[6] & std::byte{0x0FU}) | std::byte{0x70U};
    octets[8] = (octets[8] & std::byte{0x3FU}) | std::byte{0x80U};
    return uuid(std::span<const std::byte, byte_size>(octets));
}

decimal::decimal(std::string_view text) {
    const auto parsed = try_parse(text);
    if (!parsed) {
        throw std::invalid_argument("invalid decimal literal");
    }
    *this = *parsed;
}

std::optional<decimal> decimal::try_parse(std::string_view text) noexcept {
    return parse(text, nullptr);
}

std::optional<decimal> decimal::parse(std::string_view text, bool* out_of_range) noexcept {
    if (text.empty()) {
        return std::nullopt;
    }
    std::size_t index = 0;
    bool negative = false;
    if (text[index] == '-') {
        negative = true;
        ++index;
    } else if (text[index] == '+') {
        return std::nullopt;
    }
    if (index >= text.size()) {
        return std::nullopt;
    }
    std::uint64_t hi = 0;
    std::uint64_t lo = 0;
    std::size_t int_digits = 0;
    std::size_t frac_digits = 0;
    std::size_t significant_digits = 0;
    bool in_fraction = false;

    for (; index < text.size(); ++index) {
        const char ch = text[index];
        if (ch == '.') {
            if (in_fraction || int_digits == 0) {
                return std::nullopt;
            }
            in_fraction = true;
            continue;
        }
        if (ch < '0' || ch > '9') {
            return std::nullopt;
        }
        const auto digit = static_cast<std::uint32_t>(ch - '0');
        if (in_fraction) {
            ++frac_digits;
        } else {
            ++int_digits;
        }
        if (hi != 0 || lo != 0 || digit != 0 || in_fraction) {
            // Leading fractional zeros after 0. still consume scale.
            ++significant_digits;
        }
        if (frac_digits > max_digits || significant_digits > max_digits) {
            if (out_of_range == nullptr) {
                return std::nullopt;
            }
            // Finish checking the syntax before reporting a range error.
            continue;
        }
        multiply_add_10(hi, lo, digit);
    }
    if (int_digits == 0 || (in_fraction && frac_digits == 0)) {
        return std::nullopt;
    }
    if (frac_digits > max_digits || significant_digits > max_digits) {
        *out_of_range = true;
        return std::nullopt;
    }
    decimal result;
    result.hi_ = hi;
    result.lo_ = lo;
    result.scale_ = static_cast<std::uint8_t>(frac_digits);
    result.negative_ = negative;
    result.normalize_zero();
    return result;
}

std::string_view decimal::format_to(std::span<char, max_text_size> output) const noexcept {
    std::array<char, max_text_size> scratch{};
    std::size_t pos = max_text_size;
    auto hi = hi_;
    auto lo = lo_;
    if (scale_ != 0) {
        auto remaining = scale_;
        while (remaining != 0 && (hi != 0 || lo != 0)) {
            scratch[--pos] = static_cast<char>('0' + divide_10(hi, lo));
            --remaining;
        }
        while (remaining != 0) {
            scratch[--pos] = '0';
            --remaining;
        }
        scratch[--pos] = '.';
    }
    do {
        scratch[--pos] = static_cast<char>('0' + divide_10(hi, lo));
    } while (hi != 0 || lo != 0);
    if (negative_) {
        scratch[--pos] = '-';
    }
    const std::size_t count = max_text_size - pos;
    for (std::size_t i = 0; i < count; ++i) {
        output[i] = scratch[pos + i];
    }
    return std::string_view(output.data(), count);
}

void decimal::append_to(std::string& output) const {
    std::array<char, max_text_size> buffer{};
    output.append(format_to(buffer));
}

std::string decimal::to_string() const {
    std::array<char, max_text_size> buffer{};
    return std::string(format_to(buffer));
}

std::strong_ordering decimal::compare(const decimal& other) const noexcept {
    if (negative_ != other.negative_) {
        return negative_ ? std::strong_ordering::less : std::strong_ordering::greater;
    }
    auto l_hi = hi_;
    auto l_lo = lo_;
    auto l_scale = scale_;
    auto r_hi = other.hi_;
    auto r_lo = other.lo_;
    auto r_scale = other.scale_;
    strip_trailing_zeros(l_hi, l_lo, l_scale);
    strip_trailing_zeros(r_hi, r_lo, r_scale);
    while (l_scale < r_scale) {
        if (!try_multiply_10(l_hi, l_lo)) {
            return negative_ ? std::strong_ordering::less : std::strong_ordering::greater;
        }
        ++l_scale;
    }
    while (r_scale < l_scale) {
        if (!try_multiply_10(r_hi, r_lo)) {
            return negative_ ? std::strong_ordering::greater : std::strong_ordering::less;
        }
        ++r_scale;
    }
    const auto mag = l_hi != r_hi ? (l_hi <=> r_hi) : (l_lo <=> r_lo);
    if (mag == std::strong_ordering::equal) {
        return std::strong_ordering::equal;
    }
    return negative_ ? (0 <=> mag) : mag;
}

model_array<bool>::model_array(model_array&& other) noexcept :
    data_(std::move(other.data_)),
    size_(std::exchange(other.size_, 0)),
    capacity_(std::exchange(other.capacity_, 0)) {}

model_array<bool>& model_array<bool>::operator=(model_array&& other) noexcept {
    if (this != &other) {
        data_ = std::move(other.data_);
        size_ = std::exchange(other.size_, 0);
        capacity_ = std::exchange(other.capacity_, 0);
    }
    return *this;
}

model_array<bool> model_array<bool>::clone() const {
    model_array copy;
    if (size_ != 0) {
        copy.data_ = std::make_unique<bool[]>(size_);
        std::copy_n(data_.get(), size_, copy.data_.get());
        copy.size_ = size_;
        copy.capacity_ = size_;
    }
    return copy;
}

void model_array<bool>::reserve(size_type count) & {
    if (count <= capacity_) {
        return;
    }
    auto next = std::make_unique<bool[]>(count);
    if (size_ != 0) {
        std::copy_n(data_.get(), size_, next.get());
    }
    data_ = std::move(next);
    capacity_ = count;
}

void model_array<bool>::resize(size_type count) & {
    resize(count, false);
}

void model_array<bool>::resize(size_type count, bool value) & {
    if (count <= size_) {
        size_ = count;
        return;
    }
    reserve(count);
    std::fill_n(data_.get() + size_, count - size_, value);
    size_ = count;
}

std::vector<bool> model_array<bool>::take_items() && {
    std::vector<bool> result;
    if (size_ != 0) {
        result.reserve(size_);
        for (size_type i = 0; i < size_; ++i) {
            result.push_back(data_[i]);
        }
    }
    data_.reset();
    size_ = 0;
    capacity_ = 0;
    return result;
}

void model_array<bool>::assign_vector(std::vector<bool>& value) {
    const auto count = value.size();
    if (count == 0) {
        value.clear();
        data_.reset();
        size_ = 0;
        capacity_ = 0;
        return;
    }
    auto next = std::make_unique<bool[]>(count);
    for (size_type i = 0; i < count; ++i) {
        next[i] = static_cast<bool>(value[i]);
    }
    value.clear();
    data_ = std::move(next);
    size_ = count;
    capacity_ = count;
}

bool model_array<bool>::equals(const model_array& other) const noexcept {
    return size_ == other.size_ && std::equal(begin(), end(), other.begin());
}

void model_array<bool>::grow_for_append() {
    if (size_ < capacity_) {
        return;
    }
    constexpr size_type max_count = (std::numeric_limits<size_type>::max)() / 2;
    if (capacity_ > max_count) {
        throw std::length_error("model bool array is too large");
    }
    const size_type next_capacity = capacity_ == 0 ? size_type{4} : capacity_ * 2;
    reserve(next_capacity);
}

void model_array<bool>::emplace_parsed(bool value) {
    grow_for_append();
    data_[size_++] = value;
}

}  // namespace ruvia
