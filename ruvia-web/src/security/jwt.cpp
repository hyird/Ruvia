#include "ruvia/jwt.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <forward_list>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <openssl/crypto.h>

#include "context/context_access.h"
#include "context/inline_storage.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/context.h"
#include "ruvia/crypto.h"
#include "ruvia/detail/uri_syntax.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_status.h"
#include "ruvia/json_codec.h"
#include "ruvia/utf8.h"
#include "security/asymmetric_verifier.h"
#include "security/jwt_numeric_date.h"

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

// RFC 7519 §2: a colon makes URI syntax mandatory. Preserve the exact
// decoded spelling, including scheme case and percent escapes, for comparison.
[[nodiscard]] bool jwt_string_or_uri(std::string_view text) noexcept {
    return text.find(':') == std::string_view::npos || is_valid_uri(text);
}

[[nodiscard]] bool jwt_decode_string_or_uri(std::string_view& value, std::string& decoded) {
    return jwt_decode_json_string_into(value, decoded) && jwt_string_or_uri(decoded);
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
        if (!jwt_decode_string_or_uri(value, item)) {
            out.pop_back();
            return false;
        }
        return true;
    }

    const bool consumed = consume_json_array_elements(value, 1, [&out](std::string_view& element) {
        auto& item = out.emplace_back();
        if (!jwt_decode_string_or_uri(element, item)) {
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

struct jwt_header_skip_budget final {
    std::size_t elements_{32};
    std::size_t scanned_tokens_{128};

    [[nodiscard]] bool consume_element() noexcept {
        if (elements_ == 0) {
            return false;
        }
        --elements_;
        return true;
    }

    [[nodiscard]] bool consume_scanned_token() noexcept {
        if (scanned_tokens_ == 0) {
            return false;
        }
        --scanned_tokens_;
        return true;
    }
};

struct jwt_parsed_header final {
    std::string algorithm_;
    std::optional<std::string> key_id_;
};

[[nodiscard]] tl::expected<jwt_parsed_header, jwt_error> jwt_parse_jose_header(std::string_view json) {
    if (json.size() > max_jwt_header_bytes) {
        return tl::unexpected(jwt_error(jwt_error_code::invalid_header, "JWT JOSE header exceeds maximum size"));
    }
    jwt_header_skip_budget header_budget;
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
        if (name == "cty") {
            const auto parsed = parse_json_string(value, &decoded_value);
            if (!parsed) {
                return false;
            }
            // RFC 7519 §7.2 step 8: a nested JWT is not a JSON claims set.
            // RFC 7515 §4.1.10 permits omitting the application/ prefix.
            const auto media_type = http_media_type_only(json_string_text(*parsed, decoded_value));
            return !media_type.empty() && !http_ascii_equals_ignore_case(media_type, "JWT") && !http_ascii_equals_ignore_case(media_type, "application/jwt");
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
        return skip_json_value_with_budget(value, 1, header_budget);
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

enum class jwt_algorithm : std::uint8_t {
    hs256,
    hs384,
    hs512,
    rs256,
    es256,
    eddsa,
};

[[nodiscard]] std::optional<jwt_algorithm> try_jwt_algorithm_from_hmac(hmac_digest algorithm) noexcept {
    switch (algorithm) {
        case hmac_digest::sha256:
            return jwt_algorithm::hs256;
        case hmac_digest::sha384:
            return jwt_algorithm::hs384;
        case hmac_digest::sha512:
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

void validate_jwt_hmac_secret(std::size_t digest_size, std::string_view secret) {
    if (secret.size() > hmac_max_input_size) {
        throw std::invalid_argument("JWT HMAC secret exceeds maximum size");
    }
    // RFC 7518 section 3.2: the key must be at least as large as the hash output.
    if (secret.size() < digest_size) {
        throw std::invalid_argument("JWT HMAC secret is shorter than the selected algorithm's digest");
    }
}

constexpr std::size_t max_jwt_encoded_header_bytes = base64_encoded_size(max_jwt_header_bytes, base64_padding::forbidden);

[[nodiscard]] tl::expected<jwt_parsed_header, jwt_error> decode_jose_header_segment(std::string_view encoded_header) {
    if (encoded_header.size() > max_jwt_encoded_header_bytes) {
        return tl::unexpected(jwt_error(jwt_error_code::invalid_header, "JWT JOSE header exceeds maximum size"));
    }
    jwt_decoded_section header_section;
    if (!header_section.decode(encoded_header)) {
        return tl::unexpected(jwt_error(jwt_error_code::malformed_token, "JWT JOSE header is not valid base64url"));
    }
    return jwt_parse_jose_header(header_section.view());
}

void validate_jwt_custom_claims(std::span<const jwt_claim_view> claims, std::span<const std::string_view> custom_member_names) {
    const auto total = claims.size() + custom_member_names.size();
    const auto name_at = [&](std::size_t index) noexcept {
        return index < claims.size() ? claims[index].name_.view() : custom_member_names[index - claims.size()];
    };
    for (std::size_t i = 0; i < total; ++i) {
        const auto name = name_at(i);
        if (name.empty() || detail::jwt_is_reserved_claim(name)) {
            throw std::invalid_argument("JWT custom claim name is empty or reserved");
        }
        // The payload writer replaces each ill-formed UTF-8 subpart with U+FFFD, so
        // two distinct ill-formed names could serialize as one; only well-formed
        // names keep the raw uniqueness check equal to the signed one.
        if (!::ruvia::is_valid_utf8(name)) {
            throw std::invalid_argument("JWT custom claim name must be well-formed UTF-8");
        }
        for (std::size_t j = 0; j < i; ++j) {
            if (name_at(j) == name) {
                throw std::invalid_argument("JWT custom claim names must be unique");
            }
        }
    }
}

// Encodes the base64url signature into `out`. The caller has validated the
// secret with validate_jwt_hmac_secret and bounded signing_input by
// hmac_max_input_size.
[[nodiscard]] std::string_view jwt_hmac_encode(hmac_digest digest, std::string_view secret, std::string_view signing_input, std::span<char> out) {
    std::array<std::byte, hmac_max_digest_size> mac{};
    if (!compute_hmac(digest, secret, signing_input, mac)) {
        throw std::runtime_error("JWT HMAC computation failed");
    }
    const auto digest_size = hmac_digest_size(digest);
    return base64_encode(out, byte_view(mac.data(), digest_size), base64_charset::url_safe, base64_padding::forbidden);
}

}  // namespace

bool jwt_is_reserved_claim(std::string_view name) noexcept {
    return jwt_reserved_claim_bit(name) != 0;
}

bool jwt_payload_access::decode_jwt_payload_claim(jwt_payload& payload_value, std::string_view key, std::string_view& value, std::uint8_t& seen_reserved_mask) {
    if (const auto bit = detail::jwt_reserved_claim_bit(key); bit != 0) {
        if ((seen_reserved_mask & bit) != 0) {
            return false;
        }
        seen_reserved_mask |= bit;
        switch (bit) {
            case 1U << 0:
                return detail::jwt_decode_string_or_uri(value, payload_value.issuer_);
            case 1U << 1:
                return detail::jwt_decode_string_or_uri(value, payload_value.subject_);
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

std::string sign_jwt(const jwt_sign_options& options) {
    return detail::sign_jwt_with_custom_members({}, {}, options);
}

namespace detail {

std::string sign_jwt_with_custom_members(std::string_view custom_members, std::span<const std::string_view> custom_member_names, const jwt_sign_options& options) {
    jwt_algorithm algorithm = jwt_algorithm::hs256;
    std::optional<hmac_digest> hmac_digest_opt;
    std::optional<asymmetric_signature_algorithm> asym_alg_opt;
    std::string_view key_material;

    if (const auto* hmac_key = std::get_if<jwt_hmac_key>(&options.key_.credential())) {
        const auto alg = try_jwt_algorithm_from_hmac(hmac_key->algorithm_);
        if (!alg) {
            throw std::invalid_argument("unsupported JWT HMAC signing algorithm");
        }
        algorithm = *alg;
        hmac_digest_opt = hmac_key->algorithm_;
        key_material = hmac_key->secret_.view();
    } else if (const auto* asym_key = std::get_if<jwt_asymmetric_private_key>(&options.key_.credential())) {
        const auto alg = try_jwt_algorithm_from_asymmetric(asym_key->algorithm_);
        if (!alg) {
            throw std::invalid_argument("unsupported JWT asymmetric signing algorithm");
        }
        algorithm = *alg;
        asym_alg_opt = asym_key->algorithm_;
        key_material = asym_key->private_key_pem_.view();
    }

    validate_jwt_custom_claims(options.claims_, custom_member_names);
    if ((options.expires_in_.has_value() && options.expires_in_->count() < 0) || (options.not_before_delay_.has_value() && options.not_before_delay_->count() < 0)) {
        throw std::invalid_argument("JWT signing time offsets must not be negative");
    }
    if (!options.audience_.empty() && !options.audiences_.empty()) {
        throw std::invalid_argument("JWT signing accepts either audience_ or audiences_, not both");
    }
    if (!jwt_string_or_uri(options.issuer_.view()) || !jwt_string_or_uri(options.subject_.view()) || !jwt_string_or_uri(options.audience_.view())) {
        throw std::invalid_argument("JWT issuer, subject and audience must be StringOrURI values");
    }
    for (const auto& aud : options.audiences_) {
        if (aud.empty() || !jwt_string_or_uri(aud.view())) {
            throw std::invalid_argument("JWT audience entry must be a non-empty StringOrURI");
        }
    }
    if (!options.key_id_.empty() && !::ruvia::is_valid_utf8(options.key_id_.view())) {
        throw std::invalid_argument("JWT key_id must be well-formed UTF-8");
    }

    if (hmac_digest_opt.has_value()) {
        validate_jwt_hmac_secret(hmac_digest_size(*hmac_digest_opt), key_material);
    } else if (key_material.empty()) {
        throw std::invalid_argument("asymmetric JWT signing requires private_key_pem_");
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
        if (header_json.size() > max_jwt_header_bytes) {
            throw std::invalid_argument("JWT JOSE header exceeds maximum size");
        }
        const auto header_size = base64_encoded_size(header_json.size(), base64_padding::forbidden);
        encoded_header_storage.resize(header_size);
        jwt_base64_url_encode_into(encoded_header_storage, header_json.view());
        encoded_header = encoded_header_storage;
    }

    const auto now = std::chrono::system_clock::now();

    std::size_t payload_reserve = 64U + options.issuer_.size() + options.subject_.size() + options.audience_.size() + options.id_.size() + (options.expires_in_.has_value() ? 20U : 0U) + (options.not_before_delay_.has_value() ? 20U : 0U) + custom_members.size();
    for (const auto& aud : options.audiences_) {
        payload_reserve += aud.size() + 4U;
    }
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
    } else if (!options.audiences_.empty()) {
        if (!first) {
            payload.push_back(',');
        }
        first = false;
        append_json_string(payload, "aud");
        payload.append(":[");
        for (std::size_t i = 0; i < options.audiences_.size(); ++i) {
            if (i != 0) {
                payload.push_back(',');
            }
            append_json_string(payload, options.audiences_[i].view());
        }
        payload.push_back(']');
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
        throw std::invalid_argument("JWT payload exceeds maximum representable size");
    }
    const auto signing_input_size = payload_offset + encoded_payload_size;

    std::size_t initial_signature_size = 0;
    if (hmac_digest_opt.has_value()) {
        if (signing_input_size > hmac_max_input_size) {
            throw std::invalid_argument("JWT signing input exceeds maximum HMAC input size");
        }
        initial_signature_size = base64_encoded_size(hmac_digest_size(*hmac_digest_opt), base64_padding::forbidden);
        if (initial_signature_size > (std::numeric_limits<std::size_t>::max)() - signing_input_size - 1) {
            throw std::invalid_argument("JWT token exceeds maximum representable size");
        }
    }

    std::string token;
    token.resize(signing_input_size + 1 + initial_signature_size);
    encoded_header.copy(token.data(), encoded_header.size());
    token[encoded_header.size()] = '.';
    jwt_base64_url_encode_into(std::span<char>(token.data() + payload_offset, encoded_payload_size), payload.view());
    token[signing_input_size] = '.';
    const std::string_view signing_input(token.data(), signing_input_size);

    if (hmac_digest_opt.has_value()) {
        (void)jwt_hmac_encode(*hmac_digest_opt, key_material, signing_input, std::span<char>(token.data() + signing_input_size + 1, initial_signature_size));
        return token;
    }

    const auto raw_sig = sign_asymmetric(*asym_alg_opt, key_material, as_bytes(signing_input));
    const auto encoded_sig_size = base64_encoded_size(raw_sig.size(), base64_padding::forbidden);
    if (encoded_sig_size > (std::numeric_limits<std::size_t>::max)() - signing_input_size - 1) {
        throw std::invalid_argument("JWT token exceeds maximum representable size");
    }
    token.resize(signing_input_size + 1 + encoded_sig_size);
    jwt_base64_url_encode_into(std::span<char>(token.data() + signing_input_size + 1, encoded_sig_size), raw_sig);
    return token;
}

// The credential views borrow either the standalone call's options or the
// immutable middleware state. Only the latter retains a plan across requests.
struct prepared_jwt_key final {
    jwt_algorithm algorithm_;
    std::variant<jwt_hmac_key, asymmetric_verifier> credential_;
    std::string_view id_;
};

using jwt_key_ring = std::vector<prepared_jwt_key>;
using jwt_verification_plan = std::variant<prepared_jwt_key, jwt_key_ring>;

namespace {

constexpr std::size_t min_rs256_signature_bytes = 256;
constexpr std::size_t max_rs256_signature_bytes = 2048;
constexpr std::size_t fixed_p1363_or_ed25519_signature_bytes = 64;

[[nodiscard]] prepared_jwt_key prepare_jwt_hmac_key(hmac_digest algorithm, std::string_view secret, std::string_view id = {}) {
    const auto alg = try_jwt_algorithm_from_hmac(algorithm);
    if (!alg) {
        throw std::invalid_argument("unsupported JWT HMAC verification algorithm");
    }
    validate_jwt_hmac_secret(hmac_digest_size(algorithm), secret);
    return prepared_jwt_key{*alg, jwt_hmac_key{.algorithm_ = algorithm, .secret_ = secret}, id};
}

[[nodiscard]] prepared_jwt_key prepare_jwt_public_key(asymmetric_signature_algorithm algorithm, std::string_view public_key_pem, std::string_view id = {}) {
    const auto alg = try_jwt_algorithm_from_asymmetric(algorithm);
    if (!alg) {
        throw std::invalid_argument("unsupported JWT asymmetric verification algorithm");
    }
    auto verifier = asymmetric_verifier::from_pem(algorithm, public_key_pem);
    return prepared_jwt_key{*alg, std::move(verifier), id};
}

[[nodiscard]] prepared_jwt_key prepare_jwt_key(const jwt_verification_key::credential_type& credential, std::string_view id = {}) {
    if (const auto* hmac_key = std::get_if<jwt_verification_key::hmac_credential>(&credential)) {
        return prepare_jwt_hmac_key(hmac_key->algorithm_, hmac_key->secret_, id);
    }
    const auto& asym_key = std::get<jwt_verification_key::public_key_credential>(credential);
    return prepare_jwt_public_key(asym_key.algorithm_, asym_key.public_key_pem_, id);
}

[[nodiscard]] tl::expected<void, jwt_error> verify_jwt_signature_credential(const prepared_jwt_key& key, std::string_view signing_input, std::string_view encoded_signature) {
    if (const auto* hmac_key = std::get_if<jwt_hmac_key>(&key.credential_)) {
        const auto digest = hmac_key->algorithm_;
        if (signing_input.size() > hmac_max_input_size) {
            return tl::unexpected(jwt_error(jwt_error_code::malformed_token, "JWT signing input exceeds HMAC limit"));
        }
        if (encoded_signature.size() != base64_encoded_size(hmac_digest_size(digest), base64_padding::forbidden)) {
            return tl::unexpected(jwt_error(jwt_error_code::signature_mismatch, "JWT signature mismatch"));
        }
        std::array<char, 88> expected_buf;
        const auto expected = jwt_hmac_encode(digest, hmac_key->secret_.view(), signing_input, expected_buf);
        if (!constant_time_bytes_equal(expected, encoded_signature)) {
            return tl::unexpected(jwt_error(jwt_error_code::signature_mismatch, "JWT signature mismatch"));
        }
        return {};
    }

    const auto& verifier = std::get<asymmetric_verifier>(key.credential_);
    if (key.algorithm_ == jwt_algorithm::es256 || key.algorithm_ == jwt_algorithm::eddsa) {
        constexpr std::size_t expected_encoded_size = base64_encoded_size(fixed_p1363_or_ed25519_signature_bytes, base64_padding::forbidden);
        if (encoded_signature.size() != expected_encoded_size) {
            return tl::unexpected(jwt_error(jwt_error_code::signature_mismatch, "JWT signature size mismatch"));
        }
        std::array<std::byte, fixed_p1363_or_ed25519_signature_bytes> decoded_sig{};
        const auto decoded_len = base64_decode(encoded_signature, decoded_sig, base64_decode_charset::url_safe, base64_decode_padding::forbidden);
        if (!decoded_len || *decoded_len != fixed_p1363_or_ed25519_signature_bytes) {
            return tl::unexpected(jwt_error(jwt_error_code::signature_mismatch, "JWT signature encoding invalid"));
        }
        if (!verifier.verify(as_bytes(signing_input), decoded_sig)) {
            return tl::unexpected(jwt_error(jwt_error_code::signature_mismatch, "JWT signature verification failed"));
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
    if (!verifier.verify(as_bytes(signing_input), byte_view(decoded_sig.data(), *decoded_len))) {
        return tl::unexpected(jwt_error(jwt_error_code::signature_mismatch, "JWT signature verification failed"));
    }
    return {};
}

[[nodiscard]] jwt_verification_plan prepare_jwt_verification(const jwt_verify_options& options) {
    if (options.max_token_bytes_ == 0) {
        throw std::invalid_argument("JWT max_token_bytes must be greater than zero");
    }
    if (options.leeway_.count() < 0) {
        throw std::invalid_argument("JWT verification leeway must not be negative");
    }
    if (!options.audience_.empty() && !options.audiences_.empty()) {
        throw std::invalid_argument("JWT verification accepts either audience_ or audiences_, not both");
    }
    for (const auto& aud : options.audiences_) {
        if (aud.empty()) {
            throw std::invalid_argument("JWT verification audience entry must not be empty");
        }
    }
    if (options.expiration_claim_ != jwt_expiration_claim_policy::require && options.expiration_claim_ != jwt_expiration_claim_policy::allow_missing) {
        throw std::invalid_argument("JWT expiration claim policy is invalid");
    }

    const auto& credential = options.key_.credential();
    if (const auto* keys = std::get_if<borrowed_span<jwt_verification_key>>(&credential)) {
        if (keys->empty()) {
            throw std::invalid_argument("JWT verification key set must not be empty");
        }
        jwt_key_ring ring;
        ring.reserve(keys->view().size());
        for (const auto& entry : keys->view()) {
            const auto id = entry.key_id();
            if (!::ruvia::is_valid_utf8(id)) {
                throw std::invalid_argument("JWT verification key_id must be well-formed UTF-8");
            }
            if (std::ranges::find(ring, id, &prepared_jwt_key::id_) != ring.end()) {
                throw std::invalid_argument("JWT verification key_id values must be unique");
            }
            ring.push_back(prepare_jwt_key(entry.credential(), id));
        }
        return jwt_verification_plan(std::move(ring));
    }
    if (const auto* hmac = std::get_if<jwt_hmac_key>(&credential)) {
        return jwt_verification_plan(prepare_jwt_hmac_key(hmac->algorithm_, hmac->secret_.view()));
    }
    const auto& pub = std::get<jwt_asymmetric_public_key>(credential);
    return jwt_verification_plan(prepare_jwt_public_key(pub.algorithm_, pub.public_key_pem_.view()));
}

[[nodiscard]] verified_jwt verify_jwt_internal(const jwt_verify_options& options, const jwt_verification_plan& plan) {
    if (options.token_.size() > options.max_token_bytes_) {
        return tl::unexpected(jwt_error(jwt_error_code::malformed_token, "JWT exceeds max_token_bytes"));
    }

    const auto parts = jwt_split_token(options.token_.view());
    if (!parts) {
        return tl::unexpected(jwt_error(jwt_error_code::malformed_token, "JWT must consist of three dot-separated segments"));
    }

    std::string parsed_alg;
    std::string parsed_kid;
    if (parts->header_.size() > max_jwt_encoded_header_bytes) {
        return tl::unexpected(jwt_error(jwt_error_code::invalid_header, "JWT JOSE header exceeds maximum size"));
    }
    if (const auto* ring = std::get_if<jwt_key_ring>(&plan)) {
        auto parsed_header = decode_jose_header_segment(parts->header_);
        if (!parsed_header) {
            return tl::unexpected(std::move(parsed_header).error());
        }
        parsed_alg = std::move(parsed_header->algorithm_);
        const std::string_view token_kid = parsed_header->key_id_.has_value() ? std::string_view(*parsed_header->key_id_) : std::string_view{};
        const auto matched = std::ranges::find(*ring, token_kid, &prepared_jwt_key::id_);
        if (matched == ring->end()) {
            return tl::unexpected(jwt_error(jwt_error_code::unknown_key_id, "no JWT verification key matched token key id"));
        }
        if (parsed_alg != jwt_algorithm_name(matched->algorithm_)) {
            return tl::unexpected(jwt_error(jwt_error_code::algorithm_mismatch, "JWT header algorithm does not match verification key algorithm"));
        }
        if (parsed_header->key_id_.has_value()) {
            parsed_kid = std::move(*parsed_header->key_id_);
        }
        const auto verified_sig = verify_jwt_signature_credential(*matched, parts->signing_input_, parts->signature_);
        if (!verified_sig) {
            return tl::unexpected(verified_sig.error());
        }
    } else {
        const auto& key = std::get<prepared_jwt_key>(plan);
        const auto verified_sig = verify_jwt_signature_credential(key, parts->signing_input_, parts->signature_);
        if (!verified_sig) {
            return tl::unexpected(verified_sig.error());
        }
        const auto expected_alg = jwt_algorithm_name(key.algorithm_);
        if (parts->header_ == jwt_default_encoded_header(key.algorithm_)) {
            parsed_alg.assign(expected_alg);
        } else {
            auto parsed_header = decode_jose_header_segment(parts->header_);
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
    const bool audience_matched = !options.audience_.empty()
        ? payload_value->has_audience(options.audience_.view())
        : (!options.audiences_.empty()
                  ? std::ranges::any_of(options.audiences_.view(), [&](borrowed_text expected) noexcept {
        return payload_value->has_audience(expected.view());
    })
                  : payload_value->audiences().empty());
    if (!audience_matched) {
        return tl::unexpected(jwt_error(jwt_error_code::claim_mismatch, "JWT audience mismatch"));
    }

    std::string raw_payload;
    std::move(payload_json).assign_to(raw_payload);
    return std::pair<jwt_payload, std::string>{std::move(*payload_value), std::move(raw_payload)};
}

}  // namespace

verified_jwt verify_jwt_with_raw_payload(const jwt_verify_options& options) {
    const auto plan = prepare_jwt_verification(options);
    return verify_jwt_internal(options, plan);
}

}  // namespace detail

tl::expected<jwt_payload, jwt_error> verify_jwt(const jwt_verify_options& options) {
    auto verified = detail::verify_jwt_with_raw_payload(options);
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
        auto parsed_header = detail::decode_jose_header_segment(parts->header_);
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

namespace {

std::optional<std::string_view> extract_auth_token(std::string_view authorization, std::string_view scheme) noexcept {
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
    const auto token = authorization.substr(token_offset);
    return is_valid_http_token68(token) ? std::optional(token) : std::nullopt;
}

}  // namespace

std::optional<std::string_view> extract_bearer_token(borrowed_text authorization) noexcept {
    return extract_auth_token(authorization.view(), "Bearer");
}

namespace detail {

struct jwt_auth_state final {
    explicit jwt_auth_state(jwt_auth_config input) :
        config_(std::move(input)),
        challenge_(config_.scheme_) {
        if (!is_valid_http_header_name(config_.header_name_) || !is_valid_http_header_name(config_.scheme_)) {
            throw std::invalid_argument("JWT authentication requires a valid header name and scheme");
        }
        if (config_.allow_query_token_ && config_.query_param_name_.empty()) {
            throw std::invalid_argument("JWT query token requires a parameter name");
        }
        const bool bearer = http_ascii_equals_ignore_case(config_.scheme_, "Bearer");
        if (bearer || !config_.realm_.empty()) {
            if (!is_valid_http_header_value(config_.realm_) || config_.realm_.find_first_of("\"\\") != std::string::npos) {
                throw std::invalid_argument("invalid JWT authentication realm");
            }
            challenge_.append(" realm=\"").append(config_.realm_).push_back('"');
        }
        if (bearer) {
            invalid_token_challenge_ = challenge_ + ", error=\"invalid_token\"";
            invalid_request_challenge_ = challenge_ + ", error=\"invalid_request\"";
        }
        audiences_.reserve(config_.audiences_.size());
        for (const auto& aud : config_.audiences_) {
            audiences_.emplace_back(aud);
        }
        options_ = {.issuer_ = config_.issuer_, .subject_ = config_.subject_, .audience_ = config_.audience_, .audiences_ = audiences_, .leeway_ = config_.leeway_, .expiration_claim_ = config_.expiration_claim_, .max_token_bytes_ = config_.max_token_bytes_};
        auto inputs = options_;
        if (config_.keys_.size() == 1 && config_.keys_.front().key_id().empty()) {
            const auto& front = config_.keys_.front();
            if (const auto* hmac = std::get_if<jwt_verification_key::hmac_credential>(&front.credential())) {
                inputs.key_ = jwt_verifier::hmac(hmac->algorithm_, hmac->secret_);
            } else {
                const auto& pub = std::get<jwt_verification_key::public_key_credential>(front.credential());
                inputs.key_ = jwt_verifier::asymmetric(pub.algorithm_, pub.public_key_pem_);
            }
        } else {
            inputs.key_ = jwt_verifier::key_set(borrowed_span<jwt_verification_key>(config_.keys_));
        }
        plan_ = prepare_jwt_verification(inputs);
    }
    ~jwt_auth_state() {
        for (auto& key : config_.keys_) {
            if (auto* hmac = std::get_if<jwt_verification_key::hmac_credential>(&key.mutable_credential())) {
                if (!hmac->secret_.empty()) {
                    OPENSSL_cleanse(hmac->secret_.data(), hmac->secret_.size());
                }
            }
        }
    }
    jwt_auth_state(const jwt_auth_state&) = delete;
    jwt_auth_state& operator=(const jwt_auth_state&) = delete;

    struct request_token final {
        std::string_view value_;
        bool from_query_;
    };

    [[nodiscard]] tl::expected<request_token, jwt_auth_failure> token(const context& c) const {
        const auto request = c.request();
        const auto header = request.unique_header(config_.header_name_);
        if (header.status_ == unique_lookup_status::repeated) {
            return tl::unexpected(jwt_auth_failure::invalid_request);
        }
        if (config_.allow_query_token_) {
            const auto query = request.unique_query(config_.query_param_name_);
            if (query.status_ == unique_lookup_status::repeated) {
                return tl::unexpected(jwt_auth_failure::invalid_request);
            }
            if (query.status_ == unique_lookup_status::found) {
                if (header.status_ == unique_lookup_status::found || query.value_.empty()) {
                    return tl::unexpected(jwt_auth_failure::invalid_request);
                }
                return request_token{query.value_, true};
            }
        }
        if (header.status_ == unique_lookup_status::found) {
            if (const auto value = extract_auth_token(header.value_, config_.scheme_)) {
                return request_token{*value, false};
            }
            if (http_ascii_equals_ignore_case(header.value_.substr(0, header.value_.find_first_of(" \t")), config_.scheme_)) {
                return tl::unexpected(jwt_auth_failure::invalid_token);
            }
        }
        return tl::unexpected(jwt_auth_failure::missing);
    }

    jwt_auth_config config_;
    std::vector<borrowed_text> audiences_;
    std::string challenge_;
    std::string invalid_token_challenge_;
    std::string invalid_request_challenge_;
    jwt_verify_options options_;
    jwt_verification_plan plan_;
};

std::shared_ptr<const jwt_auth_state> prepare_jwt_auth(jwt_auth_config config) {
    return std::make_shared<const jwt_auth_state>(std::move(config));
}

jwt_auth_result verify_jwt_request(const jwt_auth_state& state, context& c) {
    const auto token = state.token(c);
    if (!token) {
        return tl::unexpected(token.error());
    }
    auto options = state.options_;
    options.token_ = token->value_;
    auto verified = verify_jwt_internal(options, state.plan_);
    if (!verified) {
        return tl::unexpected(jwt_auth_failure::invalid_token);
    }
    if (token->from_query_ && http_ascii_equals_ignore_case(state.config_.scheme_, "Bearer")) {
        context_access::response_state(c).default_private_cache_on_success();
    }
    return std::move(*verified);
}

task<void> reject_jwt_request(const jwt_auth_state& state, context& c, jwt_auth_failure failure) {
    // RFC 6750 §§3–3.1 applies only to Bearer, not custom schemes.
    std::string_view challenge = state.challenge_;
    const bool bad_request = failure == jwt_auth_failure::invalid_request && !state.invalid_request_challenge_.empty();
    if (bad_request) {
        challenge = state.invalid_request_challenge_;
    } else if (failure == jwt_auth_failure::invalid_token && !state.invalid_token_challenge_.empty()) {
        challenge = state.invalid_token_challenge_;
    }
    const std::array<http_header_view, 1> headers{http_header_view{"WWW-Authenticate", challenge}};
    const auto error = bad_request
        ? http_error_view{.status_ = http_status::bad_request, .code_ = "invalid_request", .message_ = "invalid token request"}
        : http_error_view{.status_ = http_status::unauthorized, .code_ = "unauthorized", .message_ = "missing, invalid or expired token"};
    co_await c.response().respond_error(error, response_options{.headers_ = headers});
}

namespace {

[[nodiscard]] task<void> authenticate_jwt_payload(std::shared_ptr<const jwt_auth_state> state, context& c, next& next_value) {
    auto verified = verify_jwt_request(*state, c);
    if (!verified) {
        co_await reject_jwt_request(*state, c, verified.error());
        co_return;
    }
    const auto binding = c.state().bind(verified->first);
    co_await next_value();
}

}  // namespace

}  // namespace detail

jwt_auth_middleware<void>::jwt_auth_middleware(jwt_auth_config config) :
    state_(detail::prepare_jwt_auth(std::move(config))) {}

task<void> jwt_auth_middleware<void>::invoke(context& c, next& next_value) const {
    if (!state_) {
        throw std::logic_error("moved-from jwt_auth_middleware cannot be invoked");
    }
    return detail::context_operation_scope(c).attach(detail::authenticate_jwt_payload(state_, c, next_value));
}

const jwt_payload* try_jwt_payload(const context& c) noexcept {
    return c.state().try_get<jwt_payload>();
}

const jwt_payload* try_jwt_payload(const buffered_context& c) noexcept {
    return c.state().try_get<jwt_payload>();
}

const jwt_payload* try_jwt_payload(const stream_context& c) noexcept {
    return c.state().try_get<jwt_payload>();
}

const jwt_payload* try_jwt_payload(const upgraded_context& c) noexcept {
    return c.state().try_get<jwt_payload>();
}

}  // namespace ruvia
