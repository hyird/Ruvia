#include "ruvia/model_value.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ruvia/binary_text_encoding.h"
#include "ruvia/crypto.h"
#include "ruvia/decimal_text.h"
#include "siphash.h"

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

void write_civil_date(std::span<char, civil_date_wire_size> out, civil_date date) noexcept {
    write_padded_decimal(out.first<4>(), static_cast<unsigned>(static_cast<int>(date.year())));
    out[4] = '-';
    write_padded_decimal(out.subspan<5, 2>(), static_cast<unsigned>(date.month()));
    out[7] = '-';
    write_padded_decimal(out.last<2>(), static_cast<unsigned>(date.day()));
}

}  // namespace

std::uint64_t hash_map_key(std::string_view key) noexcept {
    static const std::array<std::uint64_t, 2> seed = init_map_hash_seed();
    return siphash_1_3(seed).finish(key);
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

}  // namespace ruvia::detail

namespace ruvia {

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

decimal::decimal(std::string_view text) {
    const auto parsed = try_parse(text);
    if (!parsed) {
        throw std::invalid_argument("invalid decimal literal");
    }
    *this = *parsed;
}

void decimal::append_to(std::string& output) const {
    std::array<char, max_text_size> buffer{};
    output.append(format_to(buffer));
}

std::string decimal::to_string() const {
    std::array<char, max_text_size> buffer{};
    return std::string(format_to(buffer));
}

}  // namespace ruvia
