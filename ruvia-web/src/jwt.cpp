#include "ruvia/jwt.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <forward_list>
#include <limits>
#include <optional>
#include <ratio>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "inline_storage.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/crypto.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_header.h"
#include "ruvia/json_codec.h"
#include "ruvia/json_value.h"
#include "ruvia/utf8.h"

namespace ruvia {

namespace detail {
struct jwt_payload_access final {
    [[nodiscard]] static jwt_claim claim(std::string name, std::string value) noexcept {
        return jwt_claim(std::move(name), std::move(value));
    }

    [[nodiscard]] static bool decode_jwt_payload_claim(jwt_payload& payload_value, std::string_view key, std::string_view& value, std::uint8_t& seen_reserved_mask);
    [[nodiscard]] static std::optional<jwt_payload> decode_payload_json(std::string_view json);
    static void set_header_metadata(jwt_payload& payload_value, std::string algorithm, std::string key_id) noexcept {
        payload_value.algorithm_ = std::move(algorithm);
        payload_value.key_id_ = std::move(key_id);
    }
};

namespace {

using clock_type = std::chrono::system_clock;
using clock_ratio_type = std::ratio_divide<std::chrono::seconds::period, clock_type::period>;
static_assert(clock_ratio_type::den == 1 && clock_ratio_type::num > 1, "JWT date arithmetic requires integral subsecond clock ticks");
static_assert(std::numeric_limits<clock_type::rep>::is_integer && std::numeric_limits<clock_type::rep>::is_signed && std::numeric_limits<clock_type::rep>::digits <= 63);
static_assert(std::numeric_limits<std::chrono::seconds::rep>::is_integer && std::numeric_limits<std::chrono::seconds::rep>::is_signed && std::numeric_limits<std::chrono::seconds::rep>::digits <= 63);
static_assert(std::numeric_limits<std::size_t>::digits <= 64);

constexpr auto ticks_per_second = static_cast<std::uint64_t>(clock_ratio_type::num);
constexpr int tick_decimal_places = [] {
    auto ticks = ticks_per_second;
    int places = 0;
    while (ticks > 1 && ticks % 10 == 0) {
        ticks /= 10;
        ++places;
    }
    return ticks == 1 ? places : -1;
}();
static_assert(tick_decimal_places > 0 && tick_decimal_places <= 18, "JWT date arithmetic requires decimal subsecond clock ticks");

[[nodiscard]] constexpr bool is_digit(char value) noexcept {
    return value >= '0' && value <= '9';
}

[[nodiscard]] constexpr std::uint64_t unsigned_magnitude(std::int64_t value) noexcept {
    // Negating the signed minimum is never an intermediate operation.
    return value < 0 ? static_cast<std::uint64_t>(-(value + 1)) + 1 : static_cast<std::uint64_t>(value);
}

struct decimal_parts final {
    std::string_view text_{};
    std::string_view exponent_{};
    std::size_t integer_end_{};
    std::size_t first_nonzero_{std::string_view::npos};
    std::size_t last_nonzero_{};
    bool negative_{};
    bool exponent_negative_{};
};

// Decomposes a JSON number whose RFC 8259 grammar was already validated by scan_json_number_token.
[[nodiscard]] decimal_parts decompose_validated_decimal(std::string_view text) noexcept {
    decimal_parts parts{.text_ = text};
    std::size_t position = 0;
    if (position < text.size() && text[position] == '-') {
        parts.negative_ = true;
        ++position;
    }
    const auto consume_mantissa_digits = [&] {
        while (position < text.size() && is_digit(text[position])) {
            if (text[position] != '0') {
                if (parts.first_nonzero_ == std::string_view::npos) {
                    parts.first_nonzero_ = position;
                }
                parts.last_nonzero_ = position;
            }
            ++position;
        }
    };
    consume_mantissa_digits();
    parts.integer_end_ = position;
    if (position < text.size() && text[position] == '.') {
        ++position;
        consume_mantissa_digits();
    }
    if (position < text.size() && (text[position] == 'e' || text[position] == 'E')) {
        ++position;
        if (position < text.size() && (text[position] == '+' || text[position] == '-')) {
            parts.exponent_negative_ = text[position] == '-';
            ++position;
        }
        while (position < text.size() && text[position] == '0') {
            ++position;
        }
        parts.exponent_ = text.substr(position);
    }
    return parts;
}

// Orders outside [-64, 64] cannot approach either a <=20-digit seconds
// threshold or a host tick (at most 18 decimal places). Only the final order
// is clipped: a large exponent can cancel a large mantissa displacement.
[[nodiscard]] int clipped_unsigned(std::string_view digits) noexcept {
    if (digits.size() > 2) {
        return 64;
    }
    int value = 0;
    for (const char digit : digits) {
        value = value * 10 + digit - '0';
    }
    return (std::min)(value, 64);
}

[[nodiscard]] int clipped_difference(std::string_view left, std::string_view right) noexcept {
    const bool negative = left.size() < right.size() || (left.size() == right.size() && left < right);
    if (negative) {
        std::swap(left, right);
    }
    if (left.size() > 2 && left.size() - right.size() > 1) {
        return negative ? -64 : 64;
    }
    int value = 0;
    int place = 1;
    int borrow = 0;
    // Decimal subtraction avoids even a size_t overflow when the exponent
    // and the mantissa displacement straddle the largest machine integer.
    while (!left.empty()) {
        int digit = left.back() - '0' - borrow;
        left.remove_suffix(1);
        if (!right.empty()) {
            digit -= right.back() - '0';
            right.remove_suffix(1);
        }
        borrow = digit < 0 ? 1 : 0;
        if (borrow != 0) {
            digit += 10;
        }
        value = (std::min)(64, value + digit * place);
        place = (std::min)(64, place * 10);
    }
    return negative ? -value : value;
}

struct decimal_view final {
    std::string_view digits_;
    std::size_t digit_count_{};
    int order_{};
    bool negative_{};
};

[[nodiscard]] decimal_view normalize_decimal(const decimal_parts& parts) noexcept {
    if (parts.first_nonzero_ == std::string_view::npos) {
        return {};  // Every spelling of signed zero has the same mathematical value.
    }
    const bool shift_negative = parts.first_nonzero_ > parts.integer_end_;
    const auto shift = shift_negative ? parts.first_nonzero_ - parts.integer_end_ - 1 : parts.integer_end_ - parts.first_nonzero_;
    const int clipped_shift = static_cast<int>((std::min<std::size_t>)(shift, 64));
    int order;
    if (parts.exponent_.empty()) {
        order = shift_negative ? -clipped_shift : clipped_shift;
    } else if (shift_negative == parts.exponent_negative_) {
        order = (std::min)(64, clipped_shift + clipped_unsigned(parts.exponent_));
        if (shift_negative) {
            order = -order;
        }
    } else {
        std::array<char, max_decimal_size> buffer;
        const auto shift_digits = format_decimal(buffer, static_cast<std::uint64_t>(shift));
        order = clipped_difference(parts.exponent_, shift_digits);
        if (parts.exponent_negative_) {
            order = -order;
        }
    }
    const auto digits = parts.text_.substr(parts.first_nonzero_, parts.last_nonzero_ - parts.first_nonzero_ + 1);
    const bool contains_point = parts.first_nonzero_ < parts.integer_end_ && parts.last_nonzero_ > parts.integer_end_;
    return {digits, digits.size() - static_cast<std::size_t>(contains_point), order, parts.negative_};
}

[[nodiscard]] char next_digit(std::string_view& digits) noexcept {
    if (!digits.empty() && digits.front() == '.') {
        digits.remove_prefix(1);
    }
    if (digits.empty()) {
        return '0';
    }
    const char digit = digits.front();
    digits.remove_prefix(1);
    return digit;
}

[[nodiscard]] std::strong_ordering compare_decimal(decimal_view left, decimal_view right) noexcept {
    if (left.negative_ != right.negative_) {
        return left.negative_ ? std::strong_ordering::less : std::strong_ordering::greater;
    }
    auto magnitude = std::strong_ordering::equal;
    if (left.digits_.empty() || right.digits_.empty()) {
        magnitude = (!left.digits_.empty()) <=> (!right.digits_.empty());
    } else if (left.order_ != right.order_) {
        magnitude = left.order_ <=> right.order_;
    } else {
        while (!left.digits_.empty() || !right.digits_.empty()) {
            magnitude = next_digit(left.digits_) <=> next_digit(right.digits_);
            if (magnitude != 0) {
                break;
            }
        }
    }
    return left.negative_ ? 0 <=> magnitude : magnitude;
}

struct clock_parts final {
    std::uint64_t seconds_{};
    std::uint64_t fraction_{};
    bool negative_{};
};

[[nodiscard]] clock_parts offset_clock(clock_type::time_point now, std::chrono::seconds offset) noexcept {
    const auto ticks = now.time_since_epoch().count();
    const auto magnitude = unsigned_magnitude(ticks);
    clock_parts parts{magnitude / ticks_per_second, magnitude % ticks_per_second, ticks < 0};
    const auto offset_magnitude = unsigned_magnitude(offset.count());
    if (parts.negative_ == (offset.count() < 0)) {
        // A subsecond clock divides its <=64-bit magnitude by at least ten;
        // adding any signed seconds magnitude therefore fits in uint64_t.
        parts.seconds_ += offset_magnitude;
    } else if (parts.seconds_ >= offset_magnitude) {
        parts.seconds_ -= offset_magnitude;
    } else {
        parts.seconds_ = offset_magnitude - parts.seconds_;
        parts.negative_ = !parts.negative_;
        if (parts.fraction_ != 0) {
            --parts.seconds_;
            parts.fraction_ = ticks_per_second - parts.fraction_;
        }
    }
    if (parts.seconds_ == 0 && parts.fraction_ == 0) {
        parts.negative_ = false;
    }
    return parts;
}

[[nodiscard]] std::string_view format_seconds(std::span<char, 21> output, std::uint64_t seconds, bool negative) noexcept {
    const std::size_t prefix = negative ? 1 : 0;
    if (negative) {
        output[0] = '-';
    }
    const auto digits = format_decimal(std::span<char, max_decimal_size>{output.data() + prefix, max_decimal_size}, seconds);
    return {output.data(), prefix + digits.size()};
}

[[nodiscard]] decimal_view format_clock_decimal(std::span<char, 40> buffer, clock_parts parts) noexcept {
    if (parts.seconds_ == 0 && parts.fraction_ == 0) {
        return {};
    }
    if (parts.seconds_ == 0) {
        int order = 0;
        auto fraction = parts.fraction_;
        auto divisor = ticks_per_second / 10;
        while (fraction < divisor) {
            --order;
            divisor /= 10;
        }
        std::size_t size = 0;
        for (; fraction != 0; divisor /= 10) {
            buffer[size++] = static_cast<char>('0' + fraction / divisor);
            fraction %= divisor;
        }
        return {{buffer.data(), size}, size, order, parts.negative_};
    }
    const auto seconds_digits = format_decimal(std::span<char, max_decimal_size>{buffer.data(), max_decimal_size}, parts.seconds_);
    const int order = static_cast<int>(seconds_digits.size());
    auto size = seconds_digits.size();
    if (parts.fraction_ == 0) {
        while (buffer[size - 1] == '0') {
            --size;
        }
        return {{buffer.data(), size}, size, order, parts.negative_};
    }
    buffer[size++] = '.';
    auto fraction = parts.fraction_;
    for (auto divisor = ticks_per_second / 10; fraction != 0; divisor /= 10) {
        buffer[size++] = static_cast<char>('0' + fraction / divisor);
        fraction %= divisor;
    }
    return {{buffer.data(), size}, size - 1, order, parts.negative_};
}

// Compares an already validated NumericDate to now + offset without narrowing.
[[nodiscard]] std::strong_ordering jwt_compare_numeric_date(std::string_view date, clock_type::time_point now, std::chrono::seconds offset) noexcept {
    std::array<char, 40> buffer;
    return compare_decimal(normalize_decimal(decompose_validated_decimal(date)), format_clock_decimal(buffer, offset_clock(now, offset)));
}

// A validated nonnegative offset rounds up; zero rounds down to whole seconds.
[[nodiscard]] std::string_view jwt_signing_date(std::span<char, 21> output, clock_type::time_point now, std::chrono::seconds offset) noexcept {
    auto parts = offset_clock(now, offset);
    // Integer offsets preserve the fraction, so rounding the exact sum is
    // equivalent to rounding now first, without ever constructing host ticks.
    if (parts.fraction_ != 0 && (offset.count() == 0 ? parts.negative_ : !parts.negative_)) {
        ++parts.seconds_;
    }
    return format_seconds(output, parts.seconds_, parts.negative_ && parts.seconds_ != 0);
}

[[nodiscard]] constexpr std::uint8_t jwt_reserved_claim_bit(std::string_view name) noexcept {
    if (name.size() != 3) {
        return 0;
    }
    if (name == "iss") {
        return 1U << 0;
    }
    if (name == "sub") {
        return 1U << 1;
    }
    if (name == "aud") {
        return 1U << 2;
    }
    if (name == "jti") {
        return 1U << 3;
    }
    if (name == "exp") {
        return 1U << 4;
    }
    if (name == "nbf") {
        return 1U << 5;
    }
    if (name == "iat") {
        return 1U << 6;
    }
    return 0;
}

[[nodiscard]] constexpr bool jwt_is_reserved_claim(std::string_view name) noexcept {
    return jwt_reserved_claim_bit(name) != 0;
}

// Duplicate names are detected once the object is complete; any duplicate
// rejects the object, so visiting each field on demand changes nothing for
// callers while avoiding a pre-pass skip and field slice buffering.
template <typename visitor_type>
[[nodiscard]] bool visit_unique_jwt_json_object_fields(std::string_view json, visitor_type&& visitor) {
    // Literal names are views into json. Escaped names arrive decoded in storage
    // that lives for one visitor call, so only those are copied; list nodes keep
    // each copy at a stable address.
    static constexpr std::size_t inline_capacity = 16;
    std::array<std::string_view, inline_capacity> inline_names;
    std::size_t inline_count = 0;
    std::vector<std::string_view> heap_names;
    std::forward_list<std::string> decoded_names;
    const auto record_name = [&](std::string_view stored_name) {
        if (!heap_names.empty()) {
            heap_names.push_back(stored_name);
        } else if (inline_count < inline_capacity) {
            inline_names[inline_count++] = stored_name;
        } else {
            heap_names.reserve(inline_capacity * 2U);
            heap_names.assign(inline_names.begin(), inline_names.end());
            heap_names.push_back(stored_name);
        }
    };
    auto input = json;
    auto& visitor_ref = visitor;
    std::string decoded_key;
    const bool consumed = consume_json_object_members(input, 0, &decoded_key, [&](const json_string_token& key, std::string_view& value_input) {
        const std::string_view name = json_string_text(key, decoded_key);
        if (key.encoding() == json_string_encoding::literal) {
            record_name(name);
        } else {
            record_name(decoded_names.emplace_front(name));
        }
        return static_cast<bool>(visitor_ref(name, value_input));
    });
    if (!consumed) {
        return false;
    }
    skip_json_whitespace(input);
    if (!input.empty()) {
        return false;
    }
    if (heap_names.empty()) {
        if (inline_count <= 8) {
            for (std::size_t i = 1; i < inline_count; ++i) {
                for (std::size_t j = 0; j < i; ++j) {
                    if (inline_names[i] == inline_names[j]) {
                        return false;
                    }
                }
            }
        } else {
            const std::span<std::string_view> active_names(inline_names.data(), inline_count);
            std::ranges::sort(active_names);
            if (std::ranges::adjacent_find(active_names) != active_names.end()) {
                return false;
            }
        }
    } else {
        std::ranges::sort(heap_names);
        if (std::ranges::adjacent_find(heap_names) != heap_names.end()) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::optional<std::string_view> jwt_parse_json_numeric_date(std::string_view& value) noexcept {
    skip_json_whitespace(value);
    const auto token = scan_json_number_token(value);
    if (token.length_ == 0) {
        return std::nullopt;
    }
    const auto number = value.substr(0, token.length_);
    value.remove_prefix(token.length_);
    return number;
}

[[nodiscard]] bool jwt_decode_json_string_into(std::string_view& value, std::string& decoded) {
    const auto parsed_value = parse_json_string(value, &decoded);
    if (!parsed_value.has_value()) {
        return false;
    }
    if (parsed_value->encoding() == json_string_encoding::literal) {
        decoded.assign(parsed_value->raw());
    }
    return true;
}

// Decode the JWT "aud" claim (RFC 7519 §4.1.3): either a single JSON string or a
// JSON array of strings. Each decoded audience is appended to `out`. On any
// malformed structure (non-string element, unterminated array, trailing junk)
// `out` is cleared and false is returned, so verification fails closed rather
// than acting on a half-parsed list.
[[nodiscard]] bool jwt_decode_audiences(std::vector<std::string>& out, std::string_view& value) {
    skip_json_whitespace(value);
    if (value.empty()) {
        return false;
    }
    if (value.front() != '[') {
        auto& item = out.emplace_back();
        if (!jwt_decode_json_string_into(value, item)) {
            out.pop_back();
            return false;
        }
        return true;
    }

    const bool consumed = consume_json_array_elements(value, 1, [&out](std::string_view& element) {
        auto& item = out.emplace_back();
        if (!jwt_decode_json_string_into(element, item)) {
            out.pop_back();
            return false;
        }
        return true;
    });
    if (!consumed || out.empty()) {
        out.clear();
        return false;
    }
    return true;
}

template <std::size_t capacity>
void jwt_append_json_member(inline_text_buffer<capacity>& out, bool& first, std::string_view name, std::string_view value) {
    if (!first) {
        out.push_back(',');
    }
    first = false;
    append_json_string(out, name);
    out.push_back(':');
    append_json_string(out, value);
}

void jwt_append_json_numeric_date(inline_text_buffer<512>& out, bool& first, std::string_view name, std::string_view value) {
    if (!first) {
        out.push_back(',');
    }
    first = false;
    append_json_string(out, name);
    out.push_back(':');
    out.append(value);
}

struct jwt_parsed_header final {
    std::string algorithm_;
    std::optional<std::string> key_id_;
};

[[nodiscard]] tl::expected<jwt_parsed_header, jwt_error> jwt_parse_jose_header(std::string_view json) {
    if (json.size() > max_jwt_header_bytes) {
        return tl::unexpected(jwt_error(jwt_error_code::invalid_header, "JWT JOSE header exceeds maximum size"));
    }
    json_parse_budget header_budget({
        .max_array_elements_ = 32,
        .max_representation_bytes_ = max_jwt_header_bytes,
        .max_scanned_tokens_ = 128,
    });
    std::size_t field_count = 0;
    std::optional<std::string> algorithm;
    std::optional<std::string> key_id;
    std::string decoded_value;
    bool unsupported_extension = false;
    bool invalid_kid = false;
    const bool valid = visit_unique_jwt_json_object_fields(json, [&](std::string_view name, std::string_view& value) {
        if (++field_count > 32 || !header_budget.consume_scanned_token()) {
            return false;
        }
        if (name == "alg") {
            const auto parsed = parse_json_string(value, &decoded_value);
            if (!parsed.has_value()) {
                return false;
            }
            algorithm.emplace(json_string_text(*parsed, decoded_value));
            return true;
        }
        if (name == "kid") {
            const auto parsed = parse_json_string(value, &decoded_value);
            if (!parsed.has_value()) {
                invalid_kid = true;
                return false;
            }
            const auto text = json_string_text(*parsed, decoded_value);
            if (text.empty()) {
                invalid_kid = true;
                return false;
            }
            key_id.emplace(text);
            return true;
        }
        if (name == "crit" || name == "b64") {
            // No critical extensions are implemented. RFC 7797 section 7
            // forbids b64=false in JWTs; section 6 requires crit whenever
            // b64 is present, even when true. Reject this extension also
            // when crit is missing, rather than silently decoding a payload
            // whose header declares different encoding semantics.
            unsupported_extension = true;
            return false;
        }
        return header_budget.skip_value(value, 1);
    });
    if (!valid || !algorithm.has_value() || algorithm->empty() || unsupported_extension || invalid_kid) {
        return tl::unexpected(jwt_error(jwt_error_code::invalid_header, "invalid JWT JOSE header"));
    }
    return jwt_parsed_header{std::move(*algorithm), std::move(key_id)};
}

// Views into the caller's token.
struct jwt_token_parts final {
    std::string_view header_;
    std::string_view payload_;
    std::string_view signature_;
    std::string_view signing_input_;
};

[[nodiscard]] std::optional<jwt_token_parts> jwt_split_token(std::string_view token) noexcept {
    const auto first = token.find('.');
    const auto second = first == std::string_view::npos ? std::string_view::npos : token.find('.', first + 1);
    if (first == std::string_view::npos || second == std::string_view::npos || token.find('.', second + 1) != std::string_view::npos) {
        return std::nullopt;
    }
    return jwt_token_parts{token.substr(0, first), token.substr(first + 1, second - first - 1), token.substr(second + 1), token.substr(0, second)};
}

void jwt_base64_url_encode_into(std::span<char> out, std::string_view input) noexcept {
    (void)base64_encode(out, as_bytes(input), base64_charset::url_safe, base64_padding::forbidden);
}

struct jwt_decoded_section final {
    static constexpr std::size_t inline_capacity = 256;
    std::array<char, inline_capacity> inline_;
    std::string heap_;
    std::size_t size_{0};

    // False for invalid base64url; only the heap buffer allocation throws.
    [[nodiscard]] bool decode(std::string_view input) {
        const auto bound = base64_decoded_size_bound(input.size());
        char* target = inline_.data();
        if (bound > inline_capacity) {
            heap_.resize(bound);
            target = heap_.data();
        }
        const auto decoded_size = base64_decode(input, std::span<std::byte>(reinterpret_cast<std::byte*>(target), bound), base64_decode_charset::url_safe, base64_decode_padding::forbidden);
        if (!decoded_size) {
            return false;
        }
        size_ = *decoded_size;
        if (!heap_.empty()) {
            heap_.resize(size_);
        }
        return true;
    }

    [[nodiscard]] std::string_view view() const& noexcept RUVIA_LIFETIMEBOUND {
        return heap_.empty() ? std::string_view(inline_.data(), size_) : std::string_view(heap_);
    }
    std::string_view view() const&& = delete;

    void assign_to(std::string& out) && {
        if (!heap_.empty()) {
            out = std::move(heap_);
        } else {
            out.assign(inline_.data(), size_);
        }
    }
};

[[nodiscard]] std::optional<hmac_digest> try_hmac_digest_from_jwt(jwt_hmac_algorithm algorithm) noexcept {
    switch (algorithm) {
        case jwt_hmac_algorithm::hs256:
            return hmac_digest::sha256;
        case jwt_hmac_algorithm::hs384:
            return hmac_digest::sha384;
        case jwt_hmac_algorithm::hs512:
            return hmac_digest::sha512;
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<jwt_algorithm> try_jwt_algorithm_from_hmac(jwt_hmac_algorithm algorithm) noexcept {
    switch (algorithm) {
        case jwt_hmac_algorithm::hs256:
            return jwt_algorithm::hs256;
        case jwt_hmac_algorithm::hs384:
            return jwt_algorithm::hs384;
        case jwt_hmac_algorithm::hs512:
            return jwt_algorithm::hs512;
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<jwt_algorithm> try_jwt_algorithm_from_asymmetric(asymmetric_signature_algorithm algorithm) noexcept {
    switch (algorithm) {
        case asymmetric_signature_algorithm::rs256:
            return jwt_algorithm::rs256;
        case asymmetric_signature_algorithm::es256:
            return jwt_algorithm::es256;
        case asymmetric_signature_algorithm::eddsa:
            return jwt_algorithm::eddsa;
    }
    return std::nullopt;
}

[[nodiscard]] std::string_view jwt_algorithm_name(jwt_algorithm algorithm) noexcept {
    switch (algorithm) {
        case jwt_algorithm::hs256:
            return "HS256";
        case jwt_algorithm::hs384:
            return "HS384";
        case jwt_algorithm::hs512:
            return "HS512";
        case jwt_algorithm::rs256:
            return "RS256";
        case jwt_algorithm::es256:
            return "ES256";
        case jwt_algorithm::eddsa:
            return "EdDSA";
    }
    return {};
}

// The pre-encoded base64url JOSE header when `kid` is absent: {"alg":"<name>","typ":"JWT"}.
[[nodiscard]] std::string_view jwt_default_encoded_header(jwt_algorithm algorithm) noexcept {
    switch (algorithm) {
        case jwt_algorithm::hs256:
            return "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9";
        case jwt_algorithm::hs384:
            return "eyJhbGciOiJIUzM4NCIsInR5cCI6IkpXVCJ9";
        case jwt_algorithm::hs512:
            return "eyJhbGciOiJIUzUxMiIsInR5cCI6IkpXVCJ9";
        case jwt_algorithm::rs256:
            return "eyJhbGciOiJSUzI1NiIsInR5cCI6IkpXVCJ9";
        case jwt_algorithm::es256:
            return "eyJhbGciOiJFUzI1NiIsInR5cCI6IkpXVCJ9";
        case jwt_algorithm::eddsa:
            return "eyJhbGciOiJFZERTQSIsInR5cCI6IkpXVCJ9";
    }
    return {};
}

[[nodiscard]] std::optional<jwt_algorithm> match_default_header_algorithm(std::string_view encoded_header) noexcept {
    for (const auto candidate : {jwt_algorithm::hs256, jwt_algorithm::hs384, jwt_algorithm::hs512, jwt_algorithm::rs256, jwt_algorithm::es256, jwt_algorithm::eddsa}) {
        if (encoded_header == jwt_default_encoded_header(candidate)) {
            return candidate;
        }
    }
    return std::nullopt;
}

[[nodiscard]] tl::expected<void, jwt_error> validate_jwt_hmac_secret(std::size_t digest_size, std::string_view secret) {
    if (secret.size() > hmac_max_input_size) {
        return tl::unexpected(jwt_error(jwt_error_code::invalid_key, "JWT HMAC secret exceeds maximum size"));
    }
    // RFC 7518 section 3.2: the key must be at least as large as the hash output.
    if (secret.size() < digest_size) {
        return tl::unexpected(jwt_error(jwt_error_code::invalid_key, "JWT HMAC secret is shorter than the selected algorithm's digest"));
    }
    return {};
}

[[nodiscard]] tl::expected<void, jwt_error> validate_jwt_custom_claims(std::span<const jwt_claim_view> claims) {
    for (std::size_t i = 0; i < claims.size(); ++i) {
        const auto name = claims[i].name_.view();
        if (name.empty() || detail::jwt_is_reserved_claim(name)) {
            return tl::unexpected(jwt_error(jwt_error_code::invalid_options, "JWT custom claim name is empty or reserved"));
        }
        // The payload writer replaces each ill-formed UTF-8 subpart with U+FFFD, so
        // two distinct ill-formed names could serialize as one; only well-formed
        // names keep the raw uniqueness check equal to the signed one.
        if (!::ruvia::is_valid_utf8(name)) {
            return tl::unexpected(jwt_error(jwt_error_code::invalid_options, "JWT custom claim name must be well-formed UTF-8"));
        }
        for (std::size_t j = 0; j < i; ++j) {
            if (claims[j].name_.view() == name) {
                return tl::unexpected(jwt_error(jwt_error_code::invalid_options, "JWT custom claim names must be unique"));
            }
        }
    }
    return {};
}

// Encodes the base64url signature into `out`. The caller has validated the
// secret with validate_jwt_hmac_secret and bounded signing_input by
// hmac_max_input_size.
[[nodiscard]] tl::expected<std::string_view, jwt_error> jwt_hmac_encode(hmac_digest digest, std::string_view secret, std::string_view signing_input, std::span<char> out) {
    std::array<std::byte, hmac_max_digest_size> mac{};
    if (!compute_hmac(digest, secret, signing_input, mac)) {
        return tl::unexpected(jwt_error(jwt_error_code::crypto_failure, "JWT HMAC signing failed"));
    }
    const auto digest_size = hmac_digest_size(digest);
    return base64_encode(out, byte_view(mac.data(), digest_size), base64_charset::url_safe, base64_padding::forbidden);
}

[[nodiscard]] jwt_error map_asymmetric_crypto_error(asymmetric_crypto_error error, bool signing) {
    switch (error) {
        case asymmetric_crypto_error::invalid_key:
            return jwt_error(jwt_error_code::invalid_key, "invalid PEM key for selected JWT algorithm");
        case asymmetric_crypto_error::invalid_signature:
        case asymmetric_crypto_error::verification_failed:
            return jwt_error(signing ? jwt_error_code::crypto_failure : jwt_error_code::signature_mismatch, "JWT signature verification failed");
        case asymmetric_crypto_error::crypto_failure:
            return jwt_error(jwt_error_code::crypto_failure, "OpenSSL cryptographic operation failed");
    }
    return jwt_error(jwt_error_code::crypto_failure, "JWT cryptographic operation failed");
}

}  // namespace

bool jwt_payload_access::decode_jwt_payload_claim(jwt_payload& payload_value, std::string_view key, std::string_view& value, std::uint8_t& seen_reserved_mask) {
    if (const auto bit = detail::jwt_reserved_claim_bit(key); bit != 0) {
        if ((seen_reserved_mask & bit) != 0) {
            return false;
        }
        seen_reserved_mask |= bit;
        switch (bit) {
            case 1U << 0:
                return detail::jwt_decode_json_string_into(value, payload_value.issuer_);
            case 1U << 1:
                return detail::jwt_decode_json_string_into(value, payload_value.subject_);
            case 1U << 2:
                return jwt_decode_audiences(payload_value.audiences_, value);
            case 1U << 3:
                return detail::jwt_decode_json_string_into(value, payload_value.id_);
            case 1U << 4:
                if (const auto exp = detail::jwt_parse_json_numeric_date(value)) {
                    payload_value.expires_at_.emplace(jwt_numeric_date(*exp));
                    return true;
                }
                return false;
            case 1U << 5:
                if (const auto nbf = detail::jwt_parse_json_numeric_date(value)) {
                    payload_value.not_before_.emplace(jwt_numeric_date(*nbf));
                    return true;
                }
                return false;
            case 1U << 6:
                if (const auto iat = detail::jwt_parse_json_numeric_date(value)) {
                    payload_value.issued_at_.emplace(jwt_numeric_date(*iat));
                    return true;
                }
                return false;
        }
        return false;
    }
    // A claim value can be any JSON value (RFC 7519 §2), and claims that are
    // not understood MUST be ignored (§4). Only string values are exposed
    // through claims(); every other valid JSON value is skipped at depth 1.
    skip_json_whitespace(value);
    if (value.empty()) {
        return false;
    }
    if (value.front() != '"') {
        return skip_json_value(value, 1);
    }
    std::string claim_value;
    if (detail::jwt_decode_json_string_into(value, claim_value)) {
        payload_value.claims_.push_back(detail::jwt_payload_access::claim(std::string(key), std::move(claim_value)));
        return true;
    }
    return false;
}

std::optional<jwt_payload> jwt_payload_access::decode_payload_json(std::string_view json) {
    jwt_payload payload_value;
    std::uint8_t seen_reserved_mask = 0;
    const bool valid = detail::visit_unique_jwt_json_object_fields(json, [&](std::string_view key, std::string_view& value) {
        return decode_jwt_payload_claim(payload_value, key, value, seen_reserved_mask);
    });
    if (!valid) {
        return std::nullopt;
    }
    return payload_value;
}

}  // namespace detail

jwt_claim& jwt_claim::operator=(jwt_claim&& other) noexcept {
    if (this != &other) {
        name_ = std::move(other.name_);
        value_ = std::move(other.value_);
        other.name_.clear();
        other.value_.clear();
    }
    return *this;
}

jwt_payload& jwt_payload::operator=(jwt_payload&& other) noexcept {
    if (this != &other) {
        algorithm_ = std::move(other.algorithm_);
        key_id_ = std::move(other.key_id_);
        issuer_ = std::move(other.issuer_);
        subject_ = std::move(other.subject_);
        audiences_ = std::move(other.audiences_);
        id_ = std::move(other.id_);
        expires_at_ = std::exchange(other.expires_at_, std::nullopt);
        not_before_ = std::exchange(other.not_before_, std::nullopt);
        issued_at_ = std::exchange(other.issued_at_, std::nullopt);
        claims_ = std::move(other.claims_);
        other.algorithm_.clear();
        other.key_id_.clear();
        other.issuer_.clear();
        other.subject_.clear();
        other.audiences_.clear();
        other.id_.clear();
        other.claims_.clear();
    }
    return *this;
}

std::string_view jwt_payload::algorithm() const& noexcept {
    return algorithm_;
}
std::string_view jwt_payload::key_id() const& noexcept {
    return key_id_;
}
std::string_view jwt_payload::issuer() const& noexcept {
    return issuer_;
}
std::string_view jwt_payload::subject() const& noexcept {
    return subject_;
}
std::string_view jwt_payload::audience() const& noexcept {
    return audiences_.empty() ? std::string_view{} : std::string_view(audiences_.front());
}
std::span<const std::string> jwt_payload::audiences() const& noexcept {
    return audiences_;
}
bool jwt_payload::has_audience(std::string_view audience) const noexcept {
    return std::ranges::find(audiences_, audience, [](const auto& value) noexcept {
        return std::string_view(value);
    }) != audiences_.end();
}
std::string_view jwt_payload::id() const& noexcept {
    return id_;
}
const jwt_numeric_date* jwt_payload::expires_at() const& noexcept {
    return expires_at_ ? &*expires_at_ : nullptr;
}
const jwt_numeric_date* jwt_payload::not_before() const& noexcept {
    return not_before_ ? &*not_before_ : nullptr;
}
const jwt_numeric_date* jwt_payload::issued_at() const& noexcept {
    return issued_at_ ? &*issued_at_ : nullptr;
}
std::span<const jwt_claim> jwt_payload::claims() const& noexcept {
    return claims_;
}

std::optional<std::string_view> jwt_payload::claim(std::string_view name) const& noexcept {
    for (const auto& item : claims_) {
        if (item.name() == name) {
            return item.value();
        }
    }
    return std::nullopt;
}

tl::expected<std::string, jwt_error> sign_jwt(const jwt_sign_options& options) {
    return detail::sign_jwt_with_custom_members({}, {}, options);
}

namespace detail {

tl::expected<std::string, jwt_error> sign_jwt_with_custom_members(std::string_view custom_members, std::span<const std::string_view> custom_member_names, const jwt_sign_options& options) {
    jwt_algorithm algorithm = jwt_algorithm::hs256;
    std::optional<hmac_digest> hmac_digest_opt;
    std::optional<asymmetric_signature_algorithm> asym_alg_opt;
    std::string_view key_material;

    if (const auto* hmac_key = std::get_if<jwt_hmac_key>(&options.key_.credential())) {
        const auto alg = try_jwt_algorithm_from_hmac(hmac_key->algorithm_);
        const auto digest = try_hmac_digest_from_jwt(hmac_key->algorithm_);
        if (!alg || !digest) {
            return tl::unexpected(jwt_error(jwt_error_code::invalid_options, "unsupported JWT HMAC signing algorithm"));
        }
        algorithm = *alg;
        hmac_digest_opt = *digest;
        key_material = hmac_key->secret_.view();
    } else if (const auto* asym_key = std::get_if<jwt_asymmetric_private_key>(&options.key_.credential())) {
        const auto alg = try_jwt_algorithm_from_asymmetric(asym_key->algorithm_);
        if (!alg) {
            return tl::unexpected(jwt_error(jwt_error_code::invalid_options, "unsupported JWT asymmetric signing algorithm"));
        }
        algorithm = *alg;
        asym_alg_opt = asym_key->algorithm_;
        key_material = asym_key->private_key_pem_.view();
    }

    if (const auto custom_valid = validate_jwt_custom_claims(options.claims_); !custom_valid) {
        return tl::unexpected(custom_valid.error());
    }
    for (std::size_t i = 0; i < custom_member_names.size(); ++i) {
        const auto name = custom_member_names[i];
        if (name.empty() || jwt_is_reserved_claim(name)) {
            return tl::unexpected(jwt_error(jwt_error_code::invalid_options, "JWT custom claim name is empty or reserved"));
        }
        if (!::ruvia::is_valid_utf8(name)) {
            return tl::unexpected(jwt_error(jwt_error_code::invalid_options, "JWT custom claim name must be well-formed UTF-8"));
        }
        for (const auto& existing : options.claims_) {
            if (existing.name_.view() == name) {
                return tl::unexpected(jwt_error(jwt_error_code::invalid_options, "JWT custom claim names must be unique"));
            }
        }
        for (std::size_t j = 0; j < i; ++j) {
            if (custom_member_names[j] == name) {
                return tl::unexpected(jwt_error(jwt_error_code::invalid_options, "JWT custom claim names must be unique"));
            }
        }
    }
    if ((options.expires_in_.has_value() && options.expires_in_->count() < 0) || (options.not_before_delay_.has_value() && options.not_before_delay_->count() < 0)) {
        return tl::unexpected(jwt_error(jwt_error_code::invalid_options, "JWT signing time offsets must not be negative"));
    }
    if (!options.key_id_.empty() && !::ruvia::is_valid_utf8(options.key_id_.view())) {
        return tl::unexpected(jwt_error(jwt_error_code::invalid_options, "JWT key_id must be well-formed UTF-8"));
    }

    if (hmac_digest_opt.has_value()) {
        if (const auto valid_key = validate_jwt_hmac_secret(hmac_digest_size(*hmac_digest_opt), key_material); !valid_key) {
            return tl::unexpected(valid_key.error());
        }
    } else if (key_material.empty()) {
        return tl::unexpected(jwt_error(jwt_error_code::invalid_key, "asymmetric JWT signing requires private_key_pem_"));
    }

    std::string encoded_header_storage;
    std::string_view encoded_header;
    if (options.key_id_.empty()) {
        encoded_header = jwt_default_encoded_header(algorithm);
    } else {
        inline_text_buffer<256> header_json(32U + options.key_id_.size());
        header_json.push_back('{');
        bool header_first = true;
        jwt_append_json_member(header_json, header_first, "alg", jwt_algorithm_name(algorithm));
        jwt_append_json_member(header_json, header_first, "typ", "JWT");
        jwt_append_json_member(header_json, header_first, "kid", options.key_id_.view());
        header_json.push_back('}');
        const auto header_size = base64_encoded_size(header_json.size(), base64_padding::forbidden);
        encoded_header_storage.resize(header_size);
        jwt_base64_url_encode_into(encoded_header_storage, header_json.view());
        encoded_header = encoded_header_storage;
    }

    const auto now = std::chrono::system_clock::now();

    std::size_t payload_reserve = 64U + options.issuer_.size() + options.subject_.size() + options.audience_.size() + options.id_.size() + (options.expires_in_.has_value() ? 20U : 0U) + (options.not_before_delay_.has_value() ? 20U : 0U) + custom_members.size();
    for (const auto& claim : options.claims_) {
        payload_reserve += claim.name_.size() + claim.value_.size() + 8U;
    }
    inline_text_buffer<512> payload(payload_reserve);
    payload.push_back('{');
    bool first = true;
    if (!options.issuer_.empty()) {
        jwt_append_json_member(payload, first, "iss", options.issuer_);
    }
    if (!options.subject_.empty()) {
        jwt_append_json_member(payload, first, "sub", options.subject_);
    }
    if (!options.audience_.empty()) {
        jwt_append_json_member(payload, first, "aud", options.audience_);
    }
    if (!options.id_.empty()) {
        jwt_append_json_member(payload, first, "jti", options.id_);
    }
    std::array<char, 21> date_buffer;
    jwt_append_json_numeric_date(payload, first, "iat", jwt_signing_date(date_buffer, now, std::chrono::seconds{0}));
    if (options.expires_in_.has_value()) {
        jwt_append_json_numeric_date(payload, first, "exp", jwt_signing_date(date_buffer, now, *options.expires_in_));
    }
    if (options.not_before_delay_.has_value()) {
        jwt_append_json_numeric_date(payload, first, "nbf", jwt_signing_date(date_buffer, now, *options.not_before_delay_));
    }
    for (const auto& claim : options.claims_) {
        jwt_append_json_member(payload, first, claim.name_.view(), claim.value_.view());
    }
    if (!custom_members.empty()) {
        if (!first) {
            payload.push_back(',');
        }
        first = false;
        payload.append(custom_members);
    }
    payload.push_back('}');

    const auto encoded_payload_size = base64_encoded_size(payload.size(), base64_padding::forbidden);
    const auto payload_offset = encoded_header.size() + 1;
    if (encoded_payload_size > (std::numeric_limits<std::size_t>::max)() - 1 - payload_offset) {
        return tl::unexpected(jwt_error(jwt_error_code::invalid_options, "JWT payload exceeds maximum representable size"));
    }
    const auto signing_input_size = payload_offset + encoded_payload_size;

    if (hmac_digest_opt.has_value()) {
        const auto signature_size = base64_encoded_size(hmac_digest_size(*hmac_digest_opt), base64_padding::forbidden);
        if (signature_size > (std::numeric_limits<std::size_t>::max)() - signing_input_size - 1) {
            return tl::unexpected(jwt_error(jwt_error_code::invalid_options, "JWT token exceeds maximum representable size"));
        }
        std::string token;
        token.resize(signing_input_size + 1 + signature_size);
        encoded_header.copy(token.data(), encoded_header.size());
        token[encoded_header.size()] = '.';
        jwt_base64_url_encode_into(std::span<char>(token.data() + payload_offset, encoded_payload_size), payload.view());
        token[signing_input_size] = '.';
        const std::string_view signing_input(token.data(), signing_input_size);
        if (signing_input.size() > hmac_max_input_size) {
            return tl::unexpected(jwt_error(jwt_error_code::invalid_options, "JWT signing input exceeds maximum HMAC input size"));
        }
        const auto encoded_sig = jwt_hmac_encode(*hmac_digest_opt, key_material, signing_input, std::span<char>(token.data() + signing_input_size + 1, signature_size));
        if (!encoded_sig) {
            return tl::unexpected(encoded_sig.error());
        }
        return token;
    }

    std::string token;
    token.resize(signing_input_size + 1);
    encoded_header.copy(token.data(), encoded_header.size());
    token[encoded_header.size()] = '.';
    jwt_base64_url_encode_into(std::span<char>(token.data() + payload_offset, encoded_payload_size), payload.view());
    token[signing_input_size] = '.';
    const std::string_view signing_input(token.data(), signing_input_size);
    auto raw_sig = sign_asymmetric(*asym_alg_opt, key_material, as_bytes(signing_input));
    if (!raw_sig) {
        return tl::unexpected(map_asymmetric_crypto_error(raw_sig.error(), true));
    }
    const auto encoded_sig_size = base64_encoded_size(raw_sig->size(), base64_padding::forbidden);
    token.resize(signing_input_size + 1 + encoded_sig_size);
    jwt_base64_url_encode_into(std::span<char>(token.data() + signing_input_size + 1, encoded_sig_size), *raw_sig);
    return token;
}

namespace {

constexpr std::size_t max_jwt_encoded_header_bytes = base64_encoded_size(max_jwt_header_bytes, base64_padding::forbidden);
constexpr std::size_t min_rs256_signature_bytes = 256;
constexpr std::size_t max_rs256_signature_bytes = 2048;
constexpr std::size_t fixed_p1363_or_ed25519_signature_bytes = 64;

[[nodiscard]] tl::expected<jwt_algorithm, jwt_error> validate_single_verification_credential(const jwt_verification_key::credential_type& credential) {
    if (const auto* hmac_key = std::get_if<jwt_hmac_key>(&credential)) {
        const auto alg = try_jwt_algorithm_from_hmac(hmac_key->algorithm_);
        const auto digest = try_hmac_digest_from_jwt(hmac_key->algorithm_);
        if (!alg || !digest) {
            return tl::unexpected(jwt_error(jwt_error_code::invalid_options, "unsupported JWT HMAC verification algorithm"));
        }
        if (const auto valid = validate_jwt_hmac_secret(hmac_digest_size(*digest), hmac_key->secret_.view()); !valid) {
            return tl::unexpected(valid.error());
        }
        return *alg;
    }
    const auto& asym_key = std::get<jwt_asymmetric_public_key>(credential);
    const auto alg = try_jwt_algorithm_from_asymmetric(asym_key.algorithm_);
    if (!alg) {
        return tl::unexpected(jwt_error(jwt_error_code::invalid_options, "unsupported JWT asymmetric verification algorithm"));
    }
    if (asym_key.public_key_pem_.empty()) {
        return tl::unexpected(jwt_error(jwt_error_code::invalid_key, "asymmetric JWT verification requires public key PEM"));
    }
    return *alg;
}

[[nodiscard]] tl::expected<void, jwt_error> verify_jwt_signature_credential(const jwt_verification_key::credential_type& credential, std::string_view signing_input, std::string_view encoded_signature) {
    if (const auto* hmac_key = std::get_if<jwt_hmac_key>(&credential)) {
        const auto digest = *try_hmac_digest_from_jwt(hmac_key->algorithm_);
        if (signing_input.size() > hmac_max_input_size) {
            return tl::unexpected(jwt_error(jwt_error_code::malformed_token, "JWT signing input exceeds HMAC limit"));
        }
        if (encoded_signature.size() != base64_encoded_size(hmac_digest_size(digest), base64_padding::forbidden)) {
            return tl::unexpected(jwt_error(jwt_error_code::signature_mismatch, "JWT signature mismatch"));
        }
        std::array<char, 88> expected_buf;
        const auto expected = jwt_hmac_encode(digest, hmac_key->secret_.view(), signing_input, expected_buf);
        if (!expected) {
            return tl::unexpected(expected.error());
        }
        if (!constant_time_bytes_equal(*expected, encoded_signature)) {
            return tl::unexpected(jwt_error(jwt_error_code::signature_mismatch, "JWT signature mismatch"));
        }
        return {};
    }

    const auto& asym_key = std::get<jwt_asymmetric_public_key>(credential);
    if (asym_key.algorithm_ == asymmetric_signature_algorithm::es256 || asym_key.algorithm_ == asymmetric_signature_algorithm::eddsa) {
        constexpr std::size_t expected_encoded_size = base64_encoded_size(fixed_p1363_or_ed25519_signature_bytes, base64_padding::forbidden);
        if (encoded_signature.size() != expected_encoded_size) {
            return tl::unexpected(jwt_error(jwt_error_code::signature_mismatch, "JWT signature size mismatch"));
        }
        std::array<std::byte, fixed_p1363_or_ed25519_signature_bytes> decoded_sig{};
        const auto decoded_len = base64_decode(encoded_signature, decoded_sig, base64_decode_charset::url_safe, base64_decode_padding::forbidden);
        if (!decoded_len || *decoded_len != fixed_p1363_or_ed25519_signature_bytes) {
            return tl::unexpected(jwt_error(jwt_error_code::signature_mismatch, "JWT signature encoding invalid"));
        }
        const auto verified = verify_asymmetric(asym_key.algorithm_, asym_key.public_key_pem_.view(), as_bytes(signing_input), decoded_sig);
        if (!verified) {
            return tl::unexpected(map_asymmetric_crypto_error(verified.error(), false));
        }
        return {};
    }

    constexpr std::size_t min_encoded_size = base64_encoded_size(min_rs256_signature_bytes, base64_padding::forbidden);
    constexpr std::size_t max_encoded_size = base64_encoded_size(max_rs256_signature_bytes, base64_padding::forbidden);
    if (encoded_signature.size() < min_encoded_size || encoded_signature.size() > max_encoded_size) {
        return tl::unexpected(jwt_error(jwt_error_code::signature_mismatch, "JWT RSA signature size out of bounds"));
    }
    std::array<std::byte, max_rs256_signature_bytes> decoded_sig{};
    const auto decoded_len = base64_decode(encoded_signature, decoded_sig, base64_decode_charset::url_safe, base64_decode_padding::forbidden);
    if (!decoded_len || *decoded_len < min_rs256_signature_bytes || *decoded_len > max_rs256_signature_bytes) {
        return tl::unexpected(jwt_error(jwt_error_code::signature_mismatch, "JWT signature encoding invalid"));
    }
    const auto verified = verify_asymmetric(asym_key.algorithm_, asym_key.public_key_pem_.view(), as_bytes(signing_input), byte_view(decoded_sig.data(), *decoded_len));
    if (!verified) {
        return tl::unexpected(map_asymmetric_crypto_error(verified.error(), false));
    }
    return {};
}

[[nodiscard]] tl::expected<std::pair<jwt_payload, std::string>, jwt_error> verify_jwt_internal(const jwt_verify_options& options) {
    if (options.max_token_bytes_ == 0) {
        throw std::invalid_argument("JWT max_token_bytes must be greater than zero");
    }
    if (options.leeway_.count() < 0) {
        return tl::unexpected(jwt_error(jwt_error_code::invalid_options, "JWT verification leeway must not be negative"));
    }
    if (options.expiration_claim_ != jwt_expiration_claim_policy::require && options.expiration_claim_ != jwt_expiration_claim_policy::allow_missing) {
        return tl::unexpected(jwt_error(jwt_error_code::invalid_options, "JWT expiration claim policy is invalid"));
    }

    std::optional<jwt_verification_key::credential_type> single_credential;
    jwt_algorithm single_algorithm = jwt_algorithm::hs256;
    std::span<const jwt_verification_key> multi_keys{};
    std::vector<jwt_algorithm> multi_algorithms;

    if (const auto* keys_span = std::get_if<borrowed_span<jwt_verification_key>>(&options.key_.credential())) {
        if (keys_span->empty()) {
            return tl::unexpected(jwt_error(jwt_error_code::invalid_options, "JWT verification key set must not be empty"));
        }
        multi_keys = keys_span->view();
        multi_algorithms.reserve(multi_keys.size());
        for (std::size_t i = 0; i < multi_keys.size(); ++i) {
            const auto& entry = multi_keys[i];
            if (!entry.key_id().empty() && !::ruvia::is_valid_utf8(entry.key_id())) {
                return tl::unexpected(jwt_error(jwt_error_code::invalid_options, "JWT verification key_id must be well-formed UTF-8"));
            }
            const auto valid_alg = validate_single_verification_credential(entry.credential());
            if (!valid_alg) {
                return tl::unexpected(valid_alg.error());
            }
            multi_algorithms.push_back(*valid_alg);
            for (std::size_t j = 0; j < i; ++j) {
                if (multi_keys[j].key_id() == entry.key_id()) {
                    return tl::unexpected(jwt_error(jwt_error_code::invalid_options, "JWT verification key_id values must be unique"));
                }
            }
        }
    } else if (const auto* hmac_key = std::get_if<jwt_hmac_key>(&options.key_.credential())) {
        single_credential.emplace(*hmac_key);
        const auto valid_alg = validate_single_verification_credential(*single_credential);
        if (!valid_alg) {
            return tl::unexpected(valid_alg.error());
        }
        single_algorithm = *valid_alg;
    } else {
        single_credential.emplace(std::get<jwt_asymmetric_public_key>(options.key_.credential()));
        const auto valid_alg = validate_single_verification_credential(*single_credential);
        if (!valid_alg) {
            return tl::unexpected(valid_alg.error());
        }
        single_algorithm = *valid_alg;
    }

    if (options.token_.size() > options.max_token_bytes_) {
        return tl::unexpected(jwt_error(jwt_error_code::malformed_token, "JWT exceeds max_token_bytes"));
    }

    const auto parts = jwt_split_token(options.token_.view());
    if (!parts) {
        return tl::unexpected(jwt_error(jwt_error_code::malformed_token, "JWT must consist of three dot-separated segments"));
    }

    std::string parsed_alg;
    std::string parsed_kid;
    if (!single_credential.has_value()) {
        if (parts->header_.size() > max_jwt_encoded_header_bytes) {
            return tl::unexpected(jwt_error(jwt_error_code::invalid_header, "JWT JOSE header exceeds maximum size"));
        }
        jwt_decoded_section header_section;
        if (!header_section.decode(parts->header_)) {
            return tl::unexpected(jwt_error(jwt_error_code::malformed_token, "JWT JOSE header is not valid base64url"));
        }
        auto parsed_header = jwt_parse_jose_header(header_section.view());
        if (!parsed_header) {
            return tl::unexpected(std::move(parsed_header).error());
        }
        parsed_alg = std::move(parsed_header->algorithm_);
        std::optional<std::size_t> matched_index;
        const std::string_view token_kid = parsed_header->key_id_.has_value() ? std::string_view(*parsed_header->key_id_) : std::string_view{};
        for (std::size_t i = 0; i < multi_keys.size(); ++i) {
            if (multi_keys[i].key_id() == token_kid) {
                matched_index = i;
                break;
            }
        }
        if (!matched_index.has_value()) {
            return tl::unexpected(jwt_error(jwt_error_code::unknown_key_id, "no JWT verification key matched token key id"));
        }
        const auto& matched = multi_keys[*matched_index];
        if (parsed_alg != jwt_algorithm_name(multi_algorithms[*matched_index])) {
            return tl::unexpected(jwt_error(jwt_error_code::algorithm_mismatch, "JWT header algorithm does not match verification key algorithm"));
        }
        if (parsed_header->key_id_.has_value()) {
            parsed_kid = std::move(*parsed_header->key_id_);
        }
        const auto verified_sig = verify_jwt_signature_credential(matched.credential(), parts->signing_input_, parts->signature_);
        if (!verified_sig) {
            return tl::unexpected(verified_sig.error());
        }
    } else {
        const auto verified_sig = verify_jwt_signature_credential(*single_credential, parts->signing_input_, parts->signature_);
        if (!verified_sig) {
            return tl::unexpected(verified_sig.error());
        }
        const auto expected_alg = jwt_algorithm_name(single_algorithm);
        if (parts->header_ == jwt_default_encoded_header(single_algorithm)) {
            parsed_alg.assign(expected_alg);
        } else {
            if (parts->header_.size() > max_jwt_encoded_header_bytes) {
                return tl::unexpected(jwt_error(jwt_error_code::invalid_header, "JWT JOSE header exceeds maximum size"));
            }
            jwt_decoded_section header_section;
            if (!header_section.decode(parts->header_)) {
                return tl::unexpected(jwt_error(jwt_error_code::malformed_token, "JWT JOSE header is not valid base64url"));
            }
            auto parsed_header = jwt_parse_jose_header(header_section.view());
            if (!parsed_header) {
                return tl::unexpected(std::move(parsed_header).error());
            }
            if (parsed_header->algorithm_ != expected_alg) {
                return tl::unexpected(jwt_error(jwt_error_code::algorithm_mismatch, "JWT header algorithm mismatch"));
            }
            parsed_alg = std::move(parsed_header->algorithm_);
            if (parsed_header->key_id_.has_value()) {
                parsed_kid = std::move(*parsed_header->key_id_);
            }
        }
    }

    jwt_decoded_section payload_json;
    if (!payload_json.decode(parts->payload_)) {
        return tl::unexpected(jwt_error(jwt_error_code::malformed_token, "JWT payload is not valid base64url"));
    }
    auto payload_value = jwt_payload_access::decode_payload_json(payload_json.view());
    if (!payload_value) {
        return tl::unexpected(jwt_error(jwt_error_code::invalid_payload, "JWT payload JSON is invalid"));
    }
    jwt_payload_access::set_header_metadata(*payload_value, std::move(parsed_alg), std::move(parsed_kid));

    const auto* expires_at = payload_value->expires_at();
    const auto* not_before = payload_value->not_before();
    if (options.expiration_claim_ == jwt_expiration_claim_policy::require && expires_at == nullptr) {
        return tl::unexpected(jwt_error(jwt_error_code::missing_claim, "JWT missing required exp claim"));
    }
    if (expires_at != nullptr || not_before != nullptr) {
        const auto now = std::chrono::system_clock::now();
        if (expires_at != nullptr && jwt_compare_numeric_date(expires_at->text(), now, -options.leeway_) != std::strong_ordering::greater) {
            return tl::unexpected(jwt_error(jwt_error_code::expired, "JWT is expired"));
        }
        if (not_before != nullptr && jwt_compare_numeric_date(not_before->text(), now, options.leeway_) == std::strong_ordering::greater) {
            return tl::unexpected(jwt_error(jwt_error_code::not_yet_valid, "JWT is not yet valid"));
        }
    }
    if (!options.issuer_.empty() && payload_value->issuer() != options.issuer_.view()) {
        return tl::unexpected(jwt_error(jwt_error_code::claim_mismatch, "JWT issuer mismatch"));
    }
    if (!options.subject_.empty() && payload_value->subject() != options.subject_.view()) {
        return tl::unexpected(jwt_error(jwt_error_code::claim_mismatch, "JWT subject mismatch"));
    }
    if (options.audience_.empty() ? !payload_value->audiences().empty() : !payload_value->has_audience(options.audience_.view())) {
        return tl::unexpected(jwt_error(jwt_error_code::claim_mismatch, "JWT audience mismatch"));
    }

    std::string raw_payload;
    std::move(payload_json).assign_to(raw_payload);
    return std::pair<jwt_payload, std::string>{std::move(*payload_value), std::move(raw_payload)};
}

}  // namespace

tl::expected<std::pair<jwt_payload, std::string>, jwt_error> verify_jwt_with_raw_payload(const jwt_verify_options& options) {
    return verify_jwt_internal(options);
}

}  // namespace detail

tl::expected<jwt_payload, jwt_error> verify_jwt(const jwt_verify_options& options) {
    auto verified = detail::verify_jwt_internal(options);
    if (!verified) {
        return tl::unexpected(std::move(verified).error());
    }
    return std::move(verified->first);
}

tl::expected<jwt_payload, jwt_error> decode_jwt_unverified(borrowed_text token, std::size_t max_token_bytes) {
    if (max_token_bytes == 0) {
        throw std::invalid_argument("JWT max_token_bytes must be greater than zero");
    }
    if (token.size() > max_token_bytes) {
        return tl::unexpected(jwt_error(jwt_error_code::malformed_token, "JWT exceeds max_token_bytes"));
    }
    const auto parts = detail::jwt_split_token(token.view());
    if (!parts) {
        return tl::unexpected(jwt_error(jwt_error_code::malformed_token, "JWT must consist of three dot-separated segments"));
    }
    std::string parsed_alg;
    std::string parsed_kid;
    if (const auto fast_alg = detail::match_default_header_algorithm(parts->header_)) {
        parsed_alg.assign(detail::jwt_algorithm_name(*fast_alg));
    } else {
        if (parts->header_.size() > detail::max_jwt_encoded_header_bytes) {
            return tl::unexpected(jwt_error(jwt_error_code::invalid_header, "JWT JOSE header exceeds maximum size"));
        }
        detail::jwt_decoded_section header_value;
        if (!header_value.decode(parts->header_)) {
            return tl::unexpected(jwt_error(jwt_error_code::malformed_token, "JWT JOSE header is not valid base64url"));
        }
        auto parsed_header = detail::jwt_parse_jose_header(header_value.view());
        if (!parsed_header) {
            return tl::unexpected(std::move(parsed_header).error());
        }
        parsed_alg = std::move(parsed_header->algorithm_);
        if (parsed_header->key_id_.has_value()) {
            parsed_kid = std::move(*parsed_header->key_id_);
        }
    }
    detail::jwt_decoded_section payload_json;
    if (!payload_json.decode(parts->payload_)) {
        return tl::unexpected(jwt_error(jwt_error_code::malformed_token, "JWT payload is not valid base64url"));
    }
    auto payload_value = detail::jwt_payload_access::decode_payload_json(payload_json.view());
    if (!payload_value) {
        return tl::unexpected(jwt_error(jwt_error_code::invalid_payload, "JWT payload JSON is invalid"));
    }
    detail::jwt_payload_access::set_header_metadata(*payload_value, std::move(parsed_alg), std::move(parsed_kid));
    return std::move(*payload_value);
}

std::optional<std::string_view> extract_bearer_token(borrowed_text authorization_input) noexcept {
    const std::string_view authorization = authorization_input.view();
    constexpr std::string_view scheme = "Bearer";
    if (authorization.size() <= scheme.size() || !http_ascii_equals_ignore_case(authorization.substr(0, scheme.size()), scheme)) {
        return std::nullopt;
    }
    if (authorization[scheme.size()] != ' ') {
        return std::nullopt;
    }
    auto token_offset = scheme.size();
    while (token_offset < authorization.size() && authorization[token_offset] == ' ') {
        ++token_offset;
    }
    // RFC 6750 §2.1: b64token = 1*( ALPHA / DIGIT / "-" / "." / "_" / "~" /
    // "+" / "/" ) *"=".
    const auto is_b64token_char = [](char value) noexcept {
        return (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z') || (value >= '0' && value <= '9') || value == '-' || value == '.' || value == '_' || value == '~' || value == '+' || value == '/';
    };
    const auto token = authorization.substr(token_offset);
    std::size_t index = 0;
    while (index < token.size() && is_b64token_char(token[index])) {
        ++index;
    }
    if (index == 0) {
        return std::nullopt;
    }
    while (index < token.size() && token[index] == '=') {
        ++index;
    }
    if (index != token.size()) {
        return std::nullopt;
    }
    return token;
}

jwt_numeric_date::jwt_numeric_date(std::string_view text) :
    text_(text) {}

jwt_numeric_date::jwt_numeric_date(jwt_numeric_date&& other) noexcept :
    text_(std::move(other.text_)) {
    other.text_.clear();
}

jwt_numeric_date& jwt_numeric_date::operator=(jwt_numeric_date&& other) noexcept {
    if (this != &other) {
        text_ = std::move(other.text_);
        other.text_.clear();
    }
    return *this;
}

std::string_view jwt_numeric_date::text() const& noexcept {
    return text_.empty() ? std::string_view{"0"} : std::string_view{text_};
}

std::optional<std::chrono::system_clock::time_point> jwt_numeric_date::to_time_point() const noexcept {
    using system_clock = std::chrono::system_clock;
    auto date = detail::normalize_decimal(detail::decompose_validated_decimal(text()));
    if (date.digits_.empty()) {
        return system_clock::time_point{};
    }
    const int tick_order = date.order_ + detail::tick_decimal_places;
    if (tick_order <= 0 || tick_order > 19 || date.digit_count_ > static_cast<std::size_t>(tick_order)) {
        return std::nullopt;
    }
    std::uint64_t ticks = 0;
    for (int position = 0; position < tick_order; ++position) {
        ticks = ticks * 10 + static_cast<unsigned>(detail::next_digit(date.digits_) - '0');
    }
    constexpr auto minimum = (std::numeric_limits<system_clock::rep>::min)();
    constexpr auto maximum = (std::numeric_limits<system_clock::rep>::max)();
    const auto limit = date.negative_ ? detail::unsigned_magnitude(minimum) : static_cast<std::uint64_t>(maximum);
    if (ticks > limit) {
        return std::nullopt;
    }
    const auto count = date.negative_ ? (ticks == detail::unsigned_magnitude(minimum) ? minimum : -static_cast<system_clock::rep>(ticks)) : static_cast<system_clock::rep>(ticks);
    return system_clock::time_point{system_clock::duration{count}};
}

}  // namespace ruvia
