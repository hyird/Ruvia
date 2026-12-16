#include "ruvia/jwt.h"

#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <openssl/bio.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <tl/expected.hpp>

#include "ruvia/jwt_model.h"

namespace {

using ruvia::extract_bearer_token;
using ruvia::jwt_algorithm;
using ruvia::jwt_claim_view;
using ruvia::jwt_error_code;
using ruvia::jwt_expiration_claim_policy;
using ruvia::jwt_hmac_algorithm;
using ruvia::jwt_sign_options;
using ruvia::jwt_signing_key;
using ruvia::jwt_verification_key;
using ruvia::jwt_verifier;
using ruvia::jwt_verify_options;
using ruvia::sign_jwt;

template <typename result_type>
concept can_borrow_jwt_payload = requires(result_type&& result) {
    std::forward<result_type>(result).value();
};

template <typename result_type>
concept can_extract_jwt_payload = requires(result_type&& result) {
    { std::forward<result_type>(result).value() } -> std::same_as<ruvia::jwt_payload&&>;
};

static_assert(can_borrow_jwt_payload<tl::expected<ruvia::jwt_payload, ruvia::jwt_error>&>);
static_assert(can_borrow_jwt_payload<const tl::expected<ruvia::jwt_payload, ruvia::jwt_error>&>);
static_assert(!can_extract_jwt_payload<tl::expected<ruvia::jwt_payload, ruvia::jwt_error>&>);
static_assert(!can_extract_jwt_payload<const tl::expected<ruvia::jwt_payload, ruvia::jwt_error>&>);
static_assert(can_extract_jwt_payload<tl::expected<ruvia::jwt_payload, ruvia::jwt_error>>);
static_assert(!can_extract_jwt_payload<const tl::expected<ruvia::jwt_payload, ruvia::jwt_error>>);

// Deterministic test keys, not production secrets. Large enough for HS512.
constexpr std::string_view secret = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
constexpr std::string_view other_secret = "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";

jwt_sign_options sign_options(std::string_view secret_value) {
    jwt_sign_options options;
    options.key_ = jwt_signing_key::hs256(secret_value);
    options.issuer_ = "ruvia";
    options.subject_ = "user-1";
    return options;
}

jwt_verify_options verify_options(std::string_view secret_value) {
    jwt_verify_options options;
    options.key_ = jwt_verifier::hs256(secret_value);
    return options;
}

std::string sign(const jwt_sign_options& options) {
    return sign_jwt(options).value();
}

tl::expected<ruvia::jwt_payload, ruvia::jwt_error> verify_token(ruvia::borrowed_text token, jwt_verify_options options) {
    options.token_ = token.view();
    return ruvia::verify_jwt(options);
}

tl::expected<ruvia::jwt_payload, ruvia::jwt_error> decode_token_unverified(ruvia::borrowed_text token) {
    return ruvia::decode_jwt_unverified(token);
}

// Standard OpenSSL primitives prepare independent wire input for malformed JWTs.
std::string wire_base64url(std::string_view bytes) {
    std::string encoded(4 * ((bytes.size() + 2) / 3) + 1, '\0');
    const auto size = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(encoded.data()), reinterpret_cast<const unsigned char*>(bytes.data()), static_cast<int>(bytes.size()));
    if (size < 0) {
        throw std::runtime_error("test base64 encoding failed");
    }
    encoded.resize(static_cast<std::size_t>(size));
    for (auto& byte : encoded) {
        if (byte == '+') {
            byte = '-';
        } else if (byte == '/') {
            byte = '_';
        }
    }
    while (!encoded.empty() && encoded.back() == '=') {
        encoded.pop_back();
    }
    return encoded;
}

std::string signed_token_with_header_and_payload(std::string_view secret_value, std::string_view header_json, std::string_view payload_json) {
    const auto header_value = wire_base64url(header_json);
    const auto payload_value = wire_base64url(payload_json);
    std::string signing_input(std::string(header_value) + "." + payload_value);
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned digest_size{};
    if (HMAC(EVP_sha256(), secret_value.data(), static_cast<int>(secret_value.size()), reinterpret_cast<const unsigned char*>(signing_input.data()), signing_input.size(), digest, &digest_size) == nullptr) {
        throw std::runtime_error("test HMAC signing failed");
    }
    const auto signature = wire_base64url(std::string_view(reinterpret_cast<const char*>(digest), digest_size));
    signing_input.push_back('.');
    signing_input.append(signature);
    return signing_input;
}

std::string signed_token_with_payload(std::string_view secret_value, std::string_view payload_json) {
    return signed_token_with_header_and_payload(secret_value, R"({"alg":"HS256","typ":"JWT"})", payload_json);
}

// Describe host ticks using public chrono metadata, without converting a
// boundary through floating point or overflowing a host time_point.
int host_tick_decimal_places() {
    using period = std::chrono::system_clock::duration::period;
    auto denominator = period::den;
    int places = 0;
    while (denominator > 1 && denominator % 10 == 0) {
        denominator /= 10;
        ++places;
    }
    if (period::num != 1 || denominator != 1) {
        throw std::runtime_error("test requires decimal system_clock ticks");
    }
    return places;
}

}  // namespace

TEST(Ruvia, jwt_sign_verify_round_trip_preserves_claims) {
    auto options = sign_options(secret);
    const jwt_claim_view claims[] = {
        {.name_ = std::string_view("role"), .value_ = std::string_view("admin")},
        {.name_ = std::string_view("tenant"), .value_ = std::string_view("acme")},
        {.name_ = std::string_view("scope"), .value_ = std::string_view("read:all")},
    };
    options.claims_ = claims;
    const auto token = sign(options);

    const auto payload_value = verify_token(token, verify_options(secret)).value();
    EXPECT_EQ(payload_value.issuer(), std::string_view("ruvia"));
    EXPECT_EQ(payload_value.subject(), std::string_view("user-1"));
    EXPECT_EQ(payload_value.claims().size(), std::size_t{3});
    EXPECT_EQ(payload_value.claim("role").value_or(""), std::string_view("admin"));
    EXPECT_EQ(payload_value.claim("tenant").value_or(""), std::string_view("acme"));
    EXPECT_EQ(payload_value.claim("scope").value_or(""), std::string_view("read:all"));
}

TEST(Ruvia, jwt_payload_is_move_only_and_transfers_storage) {
    static_assert(!std::is_copy_constructible_v<ruvia::jwt_payload>);
    static_assert(!std::is_copy_assignable_v<ruvia::jwt_payload>);
    static_assert(std::is_nothrow_move_constructible_v<ruvia::jwt_payload>);
    static_assert(std::is_move_assignable_v<ruvia::jwt_payload>);
    static_assert(!std::is_copy_constructible_v<ruvia::jwt_claim>);
    static_assert(!std::is_copy_assignable_v<ruvia::jwt_claim>);
    static_assert(std::is_nothrow_move_constructible_v<ruvia::jwt_claim>);
    static_assert(std::is_move_assignable_v<ruvia::jwt_claim>);

    const std::string audience(100, 'a');
    const std::string claim_name(90, 'n');
    const std::string claim_value(200, 'v');
    const jwt_claim_view claims[] = {
        {.name_ = claim_name, .value_ = claim_value},
    };
    auto options = sign_options(secret);
    options.audience_ = audience;
    options.claims_ = claims;
    options.not_before_delay_ = std::chrono::seconds(0);
    const auto token = sign(options);
    {
        auto input = ruvia::decode_jwt_unverified(token).value();
        EXPECT_TRUE(input.expires_at() != nullptr);
        EXPECT_TRUE(input.issued_at() != nullptr);
        EXPECT_TRUE(input.not_before() != nullptr);
        const std::string expires_at(input.expires_at() ? input.expires_at()->text() : "");
        const std::string issued_at(input.issued_at() ? input.issued_at()->text() : "");
        const std::string not_before(input.not_before() ? input.not_before()->text() : "");
        ruvia::jwt_payload moved(std::move(input));
        EXPECT_EQ(moved.issuer(), std::string_view("ruvia"));
        EXPECT_EQ(moved.subject(), std::string_view("user-1"));
        EXPECT_TRUE(moved.has_audience(audience));
        EXPECT_EQ(moved.claim(claim_name).value_or("missing"), std::string_view(claim_value));
        EXPECT_TRUE(moved.expires_at() != nullptr);
        EXPECT_TRUE(moved.issued_at() != nullptr);
        EXPECT_TRUE(moved.not_before() != nullptr);
        if (moved.expires_at() && moved.issued_at() && moved.not_before()) {
            EXPECT_EQ(moved.expires_at()->text(), expires_at);
            EXPECT_EQ(moved.issued_at()->text(), issued_at);
            EXPECT_EQ(moved.not_before()->text(), not_before);
        }
    }
}

TEST(Ruvia, jwt_payload_move_transfers_long_numeric_dates) {
    const auto token = signed_token_with_payload(secret, R"({"exp":1.234567890123456789e999999999999999999999999,"nbf":-9.876543210987654321e999999999999999999999999,"iat":1e-999999999999999999999999})");
    {
        auto input = ruvia::decode_jwt_unverified(token).value();
        EXPECT_TRUE(input.expires_at() != nullptr);
        EXPECT_TRUE(input.not_before() != nullptr);
        EXPECT_TRUE(input.issued_at() != nullptr);
        const std::string expires_at(input.expires_at() ? input.expires_at()->text() : "");
        const std::string not_before(input.not_before() ? input.not_before()->text() : "");
        const std::string issued_at(input.issued_at() ? input.issued_at()->text() : "");
        ruvia::jwt_payload moved(std::move(input));
        EXPECT_TRUE(moved.expires_at() != nullptr);
        EXPECT_TRUE(moved.not_before() != nullptr);
        EXPECT_TRUE(moved.issued_at() != nullptr);
        if (moved.expires_at() && moved.not_before() && moved.issued_at()) {
            EXPECT_EQ(moved.expires_at()->text(), expires_at);
            EXPECT_EQ(moved.not_before()->text(), not_before);
            EXPECT_EQ(moved.issued_at()->text(), issued_at);
        }
    }
}

TEST(Ruvia, jwt_sign_rejects_duplicate_custom_claim_names) {
    auto options = sign_options(secret);
    const jwt_claim_view duplicate_claims[] = {
        {.name_ = "role", .value_ = "admin"},
        {.name_ = "role", .value_ = "operator"},
    };
    options.claims_ = duplicate_claims;
    EXPECT_EQ(sign_jwt(options).error(), jwt_error_code::invalid_options);

    auto reserved = sign_options(secret);
    const jwt_claim_view reserved_claims[] = {
        {.name_ = "iss", .value_ = "forbidden"},
    };
    reserved.claims_ = reserved_claims;
    EXPECT_EQ(sign_jwt(reserved).error(), jwt_error_code::invalid_options);

    // Ill-formed names would serialize to the same U+FFFD-substituted name,
    // signing a token whose duplicate claims jwt_verify rejects.
    auto ill_formed = sign_options(secret);
    const jwt_claim_view ill_formed_claims[] = {
        {.name_ = "a\xFF", .value_ = "1"},
        {.name_ = "a\xFE", .value_ = "2"},
    };
    ill_formed.claims_ = ill_formed_claims;
    EXPECT_EQ(sign_jwt(ill_formed).error(), jwt_error_code::invalid_options);

    auto non_ascii = sign_options(secret);
    const jwt_claim_view non_ascii_claims[] = {
        {.name_ = "r\xC3\xB4le", .value_ = "admin"},
    };
    non_ascii.claims_ = non_ascii_claims;
    const auto token = sign(non_ascii);
    const auto payload_value = verify_token(token, verify_options(secret)).value();
    const auto role = payload_value.claim("r\xC3\xB4le");
    EXPECT_TRUE(role.has_value() && *role == std::string_view("admin"));
}

TEST(Ruvia, jwt_verify_rejects_wrong_secret) {
    const auto token = sign(sign_options(secret));
    EXPECT_EQ(verify_token(token, verify_options(other_secret)).error(), jwt_error_code::signature_mismatch);
}

TEST(Ruvia, jwt_hmac_enforces_algorithm_key_lengths_for_signing_and_verification) {
    const struct {
        jwt_hmac_algorithm algorithm_;
        std::size_t minimum_bytes_;
    } cases[] = {
        {jwt_hmac_algorithm::hs256, 32},
        {jwt_hmac_algorithm::hs384, 48},
        {jwt_hmac_algorithm::hs512, 64},
    };
    for (const auto& test : cases) {
        // Include NUL bytes: this is a raw key, not a C string or encoded text.
        std::string key(257, '\0');
        key.back() = 'k';
        for (const auto size : {test.minimum_bytes_, test.minimum_bytes_ + 1, key.size()}) {
            const std::string_view valid_key(key.data(), size);
            auto signing = sign_options(valid_key);
            signing.key_ = jwt_signing_key::hmac(test.algorithm_, valid_key);
            const auto token = sign(signing);
            auto verification = verify_options(valid_key);
            verification.key_ = jwt_verifier::hmac(test.algorithm_, valid_key);
            const auto verified = verify_token(token, verification).value();
            EXPECT_EQ(verified.subject(), std::string_view("user-1"));

            for (const auto short_size : {std::size_t{0}, std::size_t{1}, test.minimum_bytes_ - 1}) {
                const std::string_view short_key(key.data(), short_size);
                signing.key_ = jwt_signing_key::hmac(test.algorithm_, short_key);
                EXPECT_EQ(sign_jwt(signing).error(), jwt_error_code::invalid_key);
                verification.key_ = jwt_verifier::hmac(test.algorithm_, short_key);
                EXPECT_EQ(verify_token(token, verification).error(), jwt_error_code::invalid_key);
            }
        }
    }
}

TEST(Ruvia, jwt_verify_rejects_tampered_payload) {
    auto token = sign(sign_options(secret));
    // Corrupt a byte inside the payload section (after the first '.').
    const auto first_dot = token.find('.');
    EXPECT_TRUE(first_dot != std::string_view::npos);
    const auto i = first_dot + 2;
    token[i] = token[i] == 'A' ? 'B' : 'A';
    EXPECT_EQ(verify_token(token, verify_options(secret)).error(), jwt_error_code::signature_mismatch);
}

TEST(Ruvia, jwt_verify_rejects_algorithm_mismatch) {
    // Signed HS256; verifying as HS512 recomputes a different MAC and fails. The
    // server's configured algorithm is authoritative, so the token cannot dictate
    // the verification algorithm.
    auto options = sign_options(secret);
    options.key_ = jwt_signing_key::hs256(secret);
    const auto token = sign(options);

    auto verify = verify_options(secret);
    verify.key_ = jwt_verifier::hs512(secret);
    EXPECT_EQ(verify_token(token, verify).error(), jwt_error_code::signature_mismatch);

    const auto mismatched_alg_header = signed_token_with_header_and_payload(secret, R"({"alg":"HS512","typ":"JWT"})", R"({"sub":"user-1","exp":4102444800})");
    EXPECT_EQ(verify_token(mismatched_alg_header, verify_options(secret)).error(), jwt_error_code::algorithm_mismatch);
}

TEST(Ruvia, jwt_verify_requires_unique_complete_json_objects) {
    const auto duplicate_algorithm = signed_token_with_header_and_payload(secret, R"({"alg":"HS256","alg":"HS256","typ":"JWT"})", R"({"sub":"user-1","exp":4102444800})");
    EXPECT_EQ(verify_token(duplicate_algorithm, verify_options(secret)).error(), jwt_error_code::invalid_header);

    const auto duplicate_unknown_header = signed_token_with_header_and_payload(secret, R"({"alg":"HS256","kid":"a","kid":"b"})", R"({"sub":"user-1","exp":4102444800})");
    EXPECT_EQ(verify_token(duplicate_unknown_header, verify_options(secret)).error(), jwt_error_code::invalid_header);

    const auto trailing_header = signed_token_with_header_and_payload(secret, R"({"alg":"HS256"}junk)", R"({"sub":"user-1","exp":4102444800})");
    EXPECT_EQ(verify_token(trailing_header, verify_options(secret)).error(), jwt_error_code::invalid_header);

    const auto unsupported_critical_header = signed_token_with_header_and_payload(secret, R"({"alg":"HS256","crit":["custom"],"custom":true})", R"({"sub":"user-1","exp":4102444800})");
    EXPECT_EQ(verify_token(unsupported_critical_header, verify_options(secret)).error(), jwt_error_code::invalid_header);

    for (const auto* payload : {R"({"sub":"first","sub":"second","exp":4102444800})", R"({"role":"first","role":"second","exp":4102444800})", R"({"role":"first","\u0072ole":"second","exp":4102444800})", R"({"\u0072ole":"first","role":"second","exp":4102444800})", R"({"\u0072ole":"first","r\u006fle":"second","exp":4102444800})", R"({"sub":"user-1","exp":4102444800}junk)"}) {
        const auto token = signed_token_with_payload(secret, payload);
        EXPECT_EQ(verify_token(token, verify_options(secret)).error(), jwt_error_code::invalid_payload);
        EXPECT_EQ(decode_token_unverified(token).error(), jwt_error_code::invalid_payload);
    }
}

// RFC 7519 §2: a claim value can be any JSON value; §4: claims that are not
// understood MUST be ignored. Non-string custom claims are accepted and not
// exposed, while JSON syntax and claim-name uniqueness are still enforced.
TEST(Ruvia, jwt_ignores_non_string_custom_claims) {
    const auto nested = [](std::size_t levels) {
        std::string payload(R"({"sub":"user-1","exp":4102444800,"deep":)");
        payload.append(levels, '[');
        payload.append(levels, ']');
        payload.push_back('}');
        return payload;
    };
    for (const auto& payload : {std::string(R"({"sub":"u","exp":4102444800,"admin":true})"), std::string(R"({"sub":"u","exp":4102444800,"scope":5})"), std::string(R"({"sub":"u","exp":4102444800,"roles":["a"]})"), std::string(R"({"sub":"u","exp":4102444800,"cnf":{"jkt":"x"}})"), std::string(R"({"sub":"u","exp":4102444800,"nick":null})")}) {
        const auto token = signed_token_with_payload(secret, payload);
        const auto verified = verify_token(token, verify_options(secret)).value();
        EXPECT_TRUE(verified.claims().empty());
        const auto unverified = decode_token_unverified(token).value();
        EXPECT_TRUE(unverified.claims().empty());
    }
    const auto mixed = signed_token_with_payload(secret, R"({"sub":"u","exp":4102444800,"email_verified":true,"role":"admin","realm_access":{"roles":[]}})");
    const auto mixed_payload = verify_token(mixed, verify_options(secret)).value();
    EXPECT_EQ(mixed_payload.claims().size(), std::size_t{1});
    EXPECT_TRUE(mixed_payload.claim("role") == std::optional<std::string_view>("admin"));
    EXPECT_TRUE(!mixed_payload.claim("email_verified").has_value());

    // Syntax and uniqueness still apply to ignored values; nesting beyond the
    // JSON depth limit stays a parse failure.
    for (const auto& payload : {std::string(R"({"sub":"u","exp":4102444800,"x":[1,]})"), std::string(R"({"sub":"u","exp":4102444800,"x":true,"x":"y"})"), nested(65)}) {
        const auto token = signed_token_with_payload(secret, payload);
        EXPECT_EQ(verify_token(token, verify_options(secret)).error(), jwt_error_code::invalid_payload);
        EXPECT_EQ(decode_token_unverified(token).error(), jwt_error_code::invalid_payload);
    }
    const auto text = signed_token_with_payload(secret, R"({"sub":"u","exp":4102444800,"admin":"true"})");
    const auto text_payload = verify_token(text, verify_options(secret)).value();
    const auto admin = text_payload.claim("admin");
    EXPECT_TRUE(admin.has_value() && *admin == std::string_view("true"));
}

TEST(Ruvia, jwt_verify_rejects_unsupported_payload_encoding_headers) {
    constexpr std::string_view payload_value = R"({"sub":"user-1","exp":4102444800})";
    for (const auto header : {R"({"alg":"HS256","b64":false})", R"({"alg":"HS256","\u006264":false})", R"({"alg":"HS256","b64":false,"crit":["b64"]})", R"({"alg":"HS256","b64":true})", R"({"alg":"HS256","b64":true,"crit":["b64"]})", R"({"alg":"HS256","b64":"false"})", R"({"alg":"HS256","b64":null})"}) {
        // The MAC is valid. Reject the encoding extension itself, including
        // malformed uses that omit crit, rather than misinterpreting payloads.
        const auto token = signed_token_with_header_and_payload(secret, header, payload_value);
        EXPECT_EQ(verify_token(token, verify_options(secret)).error(), jwt_error_code::invalid_header);
    }
    // Noncritical, unrelated extensions remain ignorable; names are case-sensitive.
    const auto ordinary = signed_token_with_header_and_payload(secret, R"({"alg":"HS256","kid":"key-1","B64":false})", payload_value);
    const auto verified = verify_token(ordinary, verify_options(secret)).value();
    EXPECT_EQ(verified.subject(), std::string_view("user-1"));
}

TEST(Ruvia, jwt_verify_rejects_malformed_registered_claim_values) {
    for (const auto* payload : {R"({"iss":1,"exp":4102444800})", R"({"sub":false,"exp":4102444800})", R"({"jti":{},"exp":4102444800})", R"({"aud":["api",2],"exp":4102444800})", R"({"exp":"4102444800"})", R"({"nbf":"0","exp":4102444800})", R"({"iat":null,"exp":4102444800})"}) {
        const auto token = signed_token_with_payload(secret, payload);
        EXPECT_EQ(verify_token(token, verify_options(secret)).error(), jwt_error_code::invalid_payload);
    }
}

TEST(Ruvia, jwt_verify_enforces_time_claims) {
    // A token minted without exp is rejected by default, and accepted only when
    // the caller opts out. Absence is explicit; zero means "expires now".
    auto no_exp = sign_options(secret);
    no_exp.expires_in_ = std::nullopt;
    const auto token_no_exp = sign(no_exp);
    EXPECT_EQ(verify_token(token_no_exp, verify_options(secret)).error(), jwt_error_code::missing_claim);
    auto allow_no_exp = verify_options(secret);
    allow_no_exp.expiration_claim_ = jwt_expiration_claim_policy::allow_missing;
    const auto no_exp_payload = verify_token(token_no_exp, allow_no_exp).value();
    EXPECT_EQ(no_exp_payload.subject(), std::string_view("user-1"));

    auto expires_now = sign_options(secret);
    expires_now.expires_in_ = std::chrono::seconds(0);
    const auto token_expires_now = sign(expires_now);
    EXPECT_EQ(verify_token(token_expires_now, verify_options(secret)).error(), jwt_error_code::expired);

    auto valid_now = sign_options(secret);
    valid_now.not_before_delay_ = std::chrono::seconds(0);
    const auto valid_now_token = sign(valid_now);
    const auto valid_now_payload = decode_token_unverified(valid_now_token).value();
    EXPECT_TRUE(valid_now_payload.not_before() != nullptr);

    // not_before: a token whose nbf is in the future is not yet valid, unless the
    // configured leeway covers the gap.
    auto future = sign_options(secret);
    future.not_before_delay_ = std::chrono::seconds{3600};
    const auto token_future = sign(future);
    EXPECT_EQ(verify_token(token_future, verify_options(secret)).error(), jwt_error_code::not_yet_valid);
    auto lenient = verify_options(secret);
    lenient.leeway_ = std::chrono::seconds{7200};
    const auto future_payload = verify_token(token_future, lenient).value();
    EXPECT_EQ(future_payload.subject(), std::string_view("user-1"));
}

TEST(Ruvia, jwt_not_before_delay_never_starts_before_the_requested_time) {
    using clock_type = std::chrono::system_clock;
    using namespace std::chrono;

    const auto before = clock_type::now();
    auto options = sign_options(secret);
    options.not_before_delay_ = seconds(1);
    const auto token = sign(options);
    const auto after = clock_type::now();
    const auto payload_value = decode_token_unverified(token).value();
    EXPECT_TRUE(payload_value.not_before() != nullptr);
    if (payload_value.not_before()) {
        const auto not_before = payload_value.not_before()->to_time_point();
        EXPECT_TRUE(not_before.has_value());
        if (not_before) {
            EXPECT_TRUE(*not_before >= before + seconds(1));
            EXPECT_TRUE(*not_before < after + seconds(2));
        }
    }

    options.not_before_delay_ = seconds(0);
    const auto immediate = sign(options);
    const auto immediate_payload = decode_token_unverified(immediate).value();
    EXPECT_TRUE(immediate_payload.not_before() != nullptr);
    if (immediate_payload.not_before()) {
        const auto not_before = immediate_payload.not_before()->to_time_point();
        EXPECT_TRUE(not_before.has_value());
        if (not_before) {
            EXPECT_TRUE(*not_before <= clock_type::now());
        }
    }
}

TEST(Ruvia, jwt_expires_in_never_expires_before_requested_duration_or_not_before) {
    using clock_type = std::chrono::system_clock;
    using namespace std::chrono;

    const auto before = clock_type::now();
    auto options = sign_options(secret);
    options.not_before_delay_ = seconds(1);
    options.expires_in_ = seconds(2);
    const auto token = sign(options);
    const auto after = clock_type::now();
    const auto payload_value = decode_token_unverified(token).value();
    EXPECT_TRUE(payload_value.expires_at() != nullptr);
    EXPECT_TRUE(payload_value.not_before() != nullptr);
    if (payload_value.expires_at() && payload_value.not_before()) {
        const auto expires_at = payload_value.expires_at()->to_time_point();
        const auto not_before = payload_value.not_before()->to_time_point();
        EXPECT_TRUE(expires_at.has_value());
        EXPECT_TRUE(not_before.has_value());
        if (expires_at && not_before) {
            EXPECT_TRUE(*expires_at >= before + seconds(2));
            EXPECT_TRUE(*expires_at < after + seconds(3));
            EXPECT_TRUE(*expires_at > *not_before);
        }
    }
}

TEST(Ruvia, jwt_time_options_reject_negative_offsets) {
    auto negative_expiration = sign_options(secret);
    negative_expiration.expires_in_ = std::chrono::seconds(-1);
    EXPECT_EQ(sign_jwt(negative_expiration).error(), jwt_error_code::invalid_options);

    auto negative_not_before = sign_options(secret);
    negative_not_before.not_before_delay_ = std::chrono::seconds(-1);
    EXPECT_EQ(sign_jwt(negative_not_before).error(), jwt_error_code::invalid_options);

    auto negative_leeway = verify_options(secret);
    negative_leeway.leeway_ = std::chrono::seconds(-1);
    const auto token = sign(sign_options(secret));
    EXPECT_EQ(verify_token(token, negative_leeway).error(), jwt_error_code::invalid_options);

    auto invalid_expiration_claim = verify_options(secret);
    invalid_expiration_claim.expiration_claim_ = static_cast<jwt_expiration_claim_policy>(0xFF);
    EXPECT_EQ(verify_token(token, invalid_expiration_claim).error(), jwt_error_code::invalid_options);
}

TEST(Ruvia, jwt_verify_enforces_registered_claims) {
    auto options = sign_options(secret);
    options.audience_ = "api";
    const auto token = sign(options);

    // Matching issuer/audience passes.
    auto ok = verify_options(secret);
    ok.issuer_ = "ruvia";
    ok.audience_ = "api";
    const auto verified = verify_token(token, ok).value();
    EXPECT_EQ(verified.audience(), std::string_view("api"));

    // A wrong expected issuer is rejected; the audience matches, so it is the only failure.
    auto bad_issuer = ok;
    bad_issuer.issuer_ = "evil";
    EXPECT_EQ(verify_token(token, bad_issuer).error(), jwt_error_code::claim_mismatch);

    // RFC 7519 §4.1.3: a token minted for an audience is rejected by a verifier
    // that configures none, so it cannot leak into an unrelated service.
    auto no_audience = verify_options(secret);
    EXPECT_EQ(verify_token(token, no_audience).error(), jwt_error_code::claim_mismatch);
    for (const auto* payload : {R"({"sub":"u","exp":4102444800,"aud":"other"})", R"({"sub":"u","exp":4102444800,"aud":["other","web"]})"}) {
        const auto foreign = signed_token_with_payload(secret, payload);
        EXPECT_EQ(verify_token(foreign, no_audience).error(), jwt_error_code::claim_mismatch);
    }
    const auto empty_audience = signed_token_with_payload(secret, R"({"sub":"u","exp":4102444800,"aud":[]})");
    EXPECT_EQ(verify_token(empty_audience, no_audience).error(), jwt_error_code::invalid_payload);
    // A token without "aud" still verifies with no configured audience.
    const auto unaudienced = sign(sign_options(secret));
    const auto unaudienced_payload = verify_token(unaudienced, no_audience).value();
    EXPECT_TRUE(unaudienced_payload.audience().empty());

    // A wrong expected audience is rejected.
    auto bad_audience = verify_options(secret);
    bad_audience.audience_ = "other";
    EXPECT_EQ(verify_token(token, bad_audience).error(), jwt_error_code::claim_mismatch);
}

TEST(Ruvia, jwt_verify_supports_audience_array) {
    // RFC 7519 §4.1.3: aud may be a single string OR an array of strings. A
    // configured audience must be accepted iff it is one of the token's values.
    const auto multi = signed_token_with_payload(secret, R"({"sub":"u","exp":4102444800,"aud":["api","web"]})");

    auto for_api = verify_options(secret);
    for_api.audience_ = "api";
    const auto api_payload = verify_token(multi, for_api).value();
    EXPECT_EQ(api_payload.subject(), std::string_view("u"));
    auto for_web = verify_options(secret);
    for_web.audience_ = "web";
    EXPECT_TRUE(verify_token(multi, for_web).value().has_audience("web"));

    const auto spaced = signed_token_with_payload(secret, R"({"sub":"u","exp":4102444800,"aud":[ "api" , "web" ]})");
    EXPECT_TRUE(verify_token(spaced, for_web).value().has_audience("web"));

    // The critical negative: an audience NOT in the array must be rejected --
    // array support must not become a fail-open path.
    auto for_mobile = verify_options(secret);
    for_mobile.audience_ = "mobile";
    EXPECT_EQ(verify_token(multi, for_mobile).error(), jwt_error_code::claim_mismatch);

    // Accessors: audience() reports the first entry; has_audience covers the set.
    const auto decoded = decode_token_unverified(multi).value();
    EXPECT_EQ(decoded.audience(), std::string_view("api"));
    EXPECT_TRUE(decoded.has_audience("api"));
    EXPECT_TRUE(decoded.has_audience("web"));
    EXPECT_TRUE(!decoded.has_audience("mobile"));

    // An escaped array element is decoded before matching.
    const auto escaped = signed_token_with_payload(secret, R"({"sub":"u","exp":4102444800,"aud":["a\"b"]})");
    auto for_escaped = verify_options(secret);
    for_escaped.audience_ = "a\"b";
    EXPECT_TRUE(verify_token(escaped, for_escaped).value().has_audience("a\"b"));

    // Malformed / non-string members yield an empty set -> fail closed.
    for (const auto* payload : {R"({"sub":"u","exp":4102444800,"aud":[]})", R"({"sub":"u","exp":4102444800,"aud":[1]})", R"({"sub":"u","exp":4102444800,"aud":["api",2]})"}) {
        const auto bad = signed_token_with_payload(secret, payload);
        auto want_api = verify_options(secret);
        want_api.audience_ = "api";
        EXPECT_EQ(verify_token(bad, want_api).error(), jwt_error_code::invalid_payload);
    }

    // The single-string form is unchanged (regression guard).
    const auto single = signed_token_with_payload(secret, R"({"sub":"u","exp":4102444800,"aud":"api"})");
    auto want_api_single = verify_options(secret);
    want_api_single.audience_ = "api";
    const auto single_payload = verify_token(single, want_api_single).value();
    EXPECT_EQ(single_payload.audience(), std::string_view("api"));
    auto want_other_single = verify_options(secret);
    want_other_single.audience_ = "other";
    EXPECT_EQ(verify_token(single, want_other_single).error(), jwt_error_code::claim_mismatch);
}

TEST(Ruvia, jwt_verify_handles_extreme_and_fractional_epoch_claims) {
    const auto far_exp = signed_token_with_payload(secret, R"({"sub":"u","exp":99999999999})");
    const auto far_exp_payload = verify_token(far_exp, verify_options(secret)).value();
    EXPECT_EQ(far_exp_payload.subject(), std::string_view("u"));

    const auto max_exp = signed_token_with_payload(secret, R"({"sub":"u","exp":9223372036854775807})");
    const auto max_exp_payload = verify_token(max_exp, verify_options(secret)).value();
    EXPECT_EQ(max_exp_payload.subject(), std::string_view("u"));

    const auto fractional = signed_token_with_payload(secret, R"({"sub":"u","iat":1.5,"exp":4102444800.5})");
    const auto fractional_payload = verify_token(fractional, verify_options(secret)).value();
    EXPECT_TRUE(fractional_payload.issued_at() != nullptr);
    if (fractional_payload.issued_at()) {
        EXPECT_EQ(fractional_payload.issued_at()->text(), std::string_view("1.5"));
        const auto issued_at = fractional_payload.issued_at()->to_time_point();
        EXPECT_TRUE(issued_at.has_value());
        if (issued_at) {
            EXPECT_EQ(issued_at->time_since_epoch(), std::chrono::milliseconds(1500));
        }
    }

    auto allow_no_exp = verify_options(secret);
    allow_no_exp.expiration_claim_ = jwt_expiration_claim_policy::allow_missing;
    const auto far_nbf = signed_token_with_payload(secret, R"({"sub":"u","nbf":99999999999})");
    EXPECT_EQ(verify_token(far_nbf, allow_no_exp).error(), jwt_error_code::not_yet_valid);
}

TEST(Ruvia, jwt_large_leeway_does_not_collapse_out_of_range_dates_to_host_limits) {
    auto options = verify_options(secret);
    options.expiration_claim_ = jwt_expiration_claim_policy::allow_missing;
    options.leeway_ = std::chrono::seconds{2000000000000LL};
    for (const auto* date : {"999999999999999", "1e999999999999999999999999999999"}) {
        const auto token = signed_token_with_payload(secret, std::string(R"({"nbf":)") + date + "}");
        EXPECT_EQ(verify_token(token, options).error(), jwt_error_code::not_yet_valid);
    }
    for (const auto* date : {"-999999999999999", "-1e999999999999999999999999999999"}) {
        const auto token = signed_token_with_payload(secret, std::string(R"({"exp":)") + date + "}");
        EXPECT_EQ(verify_token(token, options).error(), jwt_error_code::expired);
    }

    // A large leeway is itself legal: it covers dates outside the host clock's
    // range when their mathematical distance is small enough.
    const auto covered = signed_token_with_payload(secret, R"({"sub":"covered","nbf":1000000000000,"exp":-1000000000000})");
    const auto payload_value = verify_token(covered, options).value();
    EXPECT_EQ(payload_value.subject(), std::string_view("covered"));
}

TEST(Ruvia, jwt_numeric_dates_own_exact_json_text_and_convert_only_exact_values) {
    using clock_type = std::chrono::system_clock;
    const struct {
        std::string_view text_;
        std::optional<std::chrono::milliseconds> exact_;
    } cases[] = {
        {"0", std::chrono::milliseconds(0)},
        {"-0", std::chrono::milliseconds(0)},
        {"-0.000e+999999999999999999999999999999", std::chrono::milliseconds(0)},
        {"0e-999999999999999999999999999999", std::chrono::milliseconds(0)},
        {"1.5", std::chrono::milliseconds(1500)},
        {"-1.5", std::chrono::milliseconds(-1500)},
        {"-0.5", std::chrono::milliseconds(-500)},
        {"15e-1", std::chrono::milliseconds(1500)},
        {"1.500000000000000000000000000000000000000000000000", std::chrono::milliseconds(1500)},
        {"1e999999999999999999999999999999", std::nullopt},
        {"-1e999999999999999999999999999999", std::nullopt},
        {"1e309", std::nullopt},
        {"-1e309", std::nullopt},
        {"1e-4000", std::nullopt},
        {"-1e-4000", std::nullopt},
        {"1e-999999999999999999999999999999", std::nullopt},
        {"-1e-999999999999999999999999999999", std::nullopt},
        {"1.000000000000000000000000000000000000000000000001", std::nullopt},
        {"-1.000000000000000000000000000000000000000000000001", std::nullopt},
        {"999999999999999", std::nullopt},
        {"-999999999999999", std::nullopt},
    };
    for (const auto& test : cases) {
        const auto payload_value = [&] {
            const auto token = signed_token_with_payload(secret, std::string(R"({"iat":)") + std::string(test.text_) + "}");
            auto options = verify_options(secret);
            options.expiration_claim_ = jwt_expiration_claim_policy::allow_missing;
            auto wrong_key = options;
            wrong_key.key_ = jwt_verifier::hs256(other_secret);
            EXPECT_EQ(verify_token(token, wrong_key).error(), jwt_error_code::signature_mismatch);
            return verify_token(token, options).value();
        }();
        EXPECT_TRUE(payload_value.expires_at() == nullptr);
        EXPECT_TRUE(payload_value.not_before() == nullptr);
        EXPECT_TRUE(payload_value.issued_at() != nullptr);
        if (payload_value.issued_at()) {
            EXPECT_EQ(payload_value.issued_at()->text(), test.text_);
            const auto converted = payload_value.issued_at()->to_time_point();
            EXPECT_EQ(converted.has_value(), test.exact_.has_value());
            if (converted && test.exact_) {
                EXPECT_EQ(*converted, clock_type::time_point(*test.exact_));
            }
        }
    }

    const auto owned = [&] {
        const auto token = signed_token_with_payload(secret, R"({"exp":1.234567890123456789e999999999999999999999999,"nbf":-9.876543210987654321e999999999999999999999999,"iat":1e-999999999999999999999999})");
        return verify_token(token, verify_options(secret)).value();
    }();
    EXPECT_TRUE(owned.expires_at() != nullptr);
    EXPECT_TRUE(owned.not_before() != nullptr);
    EXPECT_TRUE(owned.issued_at() != nullptr);
    if (owned.expires_at() && owned.not_before() && owned.issued_at()) {
        EXPECT_EQ(owned.expires_at()->text(), std::string_view("1.234567890123456789e999999999999999999999999"));
        EXPECT_EQ(owned.not_before()->text(), std::string_view("-9.876543210987654321e999999999999999999999999"));
        EXPECT_EQ(owned.issued_at()->text(), std::string_view("1e-999999999999999999999999"));
        EXPECT_TRUE(!owned.expires_at()->to_time_point().has_value());
        EXPECT_TRUE(!owned.not_before()->to_time_point().has_value());
        EXPECT_TRUE(!owned.issued_at()->to_time_point().has_value());
    }
    // Decimal exponent and mantissa displacement cancel before range checks.
    // Each spelling is exactly one second despite hundreds of input digits.
    for (const auto& magnitude : {"1" + std::string(300, '0') + "e-300", "0." + std::string(300, '0') + "1e301"}) {
        for (const bool negative : {false, true}) {
            const auto date = std::string((negative ? "-" : "")) + magnitude;
            const auto token = signed_token_with_payload(secret, std::string(R"({"iat":)") + date + "}");
            const auto payload_value = decode_token_unverified(token).value();
            EXPECT_TRUE(payload_value.issued_at() != nullptr);
            if (payload_value.issued_at()) {
                const auto converted = payload_value.issued_at()->to_time_point();
                EXPECT_TRUE(converted.has_value());
                if (converted) {
                    EXPECT_EQ(*converted, clock_type::time_point(std::chrono::seconds(negative ? -1 : 1)));
                }
            }
        }
    }
}

TEST(Ruvia, jwt_numeric_date_conversion_preserves_host_endpoints_and_rejects_subticks) {
    using clock_type = std::chrono::system_clock;
    const auto places = host_tick_decimal_places();
    const auto exponent = "e-" + std::string(std::to_string(places));
    for (const auto expected : {clock_type::time_point::min(), clock_type::time_point::max(), clock_type::time_point(clock_type::duration(-1)), clock_type::time_point(clock_type::duration(1))}) {
        const auto date = std::string(std::to_string(expected.time_since_epoch().count())) + exponent;
        const auto token = signed_token_with_payload(secret, std::string(R"({"iat":)") + date + "}");
        const auto payload_value = decode_token_unverified(token).value();
        EXPECT_TRUE(payload_value.issued_at() != nullptr);
        if (payload_value.issued_at()) {
            EXPECT_EQ(payload_value.issued_at()->text(), date);
            const auto converted = payload_value.issued_at()->to_time_point();
            EXPECT_TRUE(converted.has_value());
            if (converted) {
                EXPECT_EQ(*converted, expected);
            }
        }
    }
    const auto max_ticks = static_cast<std::uint64_t>(clock_type::time_point::max().time_since_epoch().count());
    const auto min_magnitude = std::uint64_t{0} - static_cast<std::uint64_t>(clock_type::time_point::min().time_since_epoch().count());
    for (const auto& date : {std::string(std::to_string(max_ticks + 1)) + exponent, "-" + std::string(std::to_string(min_magnitude + 1)) + exponent, "1e-" + std::string(std::to_string(places + 1)), "-1e-" + std::string(std::to_string(places + 1))}) {
        const auto token = signed_token_with_payload(secret, std::string(R"({"iat":)") + date + "}");
        const auto payload_value = decode_token_unverified(token).value();
        EXPECT_TRUE(payload_value.issued_at() != nullptr);
        if (payload_value.issued_at()) {
            EXPECT_EQ(payload_value.issued_at()->text(), date);
            EXPECT_TRUE(!payload_value.issued_at()->to_time_point().has_value());
        }
    }
}

TEST(Ruvia, jwt_signing_large_offsets_preserves_mathematical_seconds_without_saturation) {
    using namespace std::chrono;
    using clock_type = system_clock;
    for (const auto offset : {seconds{2000000000000LL}, seconds::max()}) {
        auto options = sign_options(secret);
        options.expires_in_ = offset;
        options.not_before_delay_ = offset;
        const auto before = clock_type::now();
        const auto token = sign(options);
        const auto after = clock_type::now();
        const auto payload_value = decode_token_unverified(token).value();
        EXPECT_TRUE(payload_value.expires_at() != nullptr);
        EXPECT_TRUE(payload_value.not_before() != nullptr);
        EXPECT_TRUE(payload_value.issued_at() != nullptr);
        const auto offset_seconds = static_cast<std::uint64_t>(offset.count());
        const auto lower = static_cast<std::uint64_t>(ceil<seconds>(before.time_since_epoch()).count()) + offset_seconds;
        const auto upper = static_cast<std::uint64_t>(ceil<seconds>(after.time_since_epoch()).count()) + offset_seconds;
        for (const auto* date : {payload_value.expires_at(), payload_value.not_before()}) {
            if (!date) {
                continue;
            }
            // Parse the JSON integer independently, rather than going through
            // the same host-clock conversion that previously saturated it.
            std::uint64_t value = 0;
            const auto text = date->text();
            const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
            EXPECT_TRUE(parsed.ec == std::errc{});
            EXPECT_EQ(parsed.ptr, text.data() + text.size());
            EXPECT_TRUE(value >= lower);
            EXPECT_TRUE(value <= upper);
            EXPECT_TRUE(!date->to_time_point().has_value());
        }
        if (payload_value.issued_at()) {
            const auto issued_at = payload_value.issued_at()->to_time_point();
            EXPECT_TRUE(issued_at.has_value());
            if (issued_at) {
                EXPECT_TRUE(*issued_at >= floor<seconds>(before));
                EXPECT_TRUE(*issued_at <= floor<seconds>(after));
            }
        }
        EXPECT_EQ(verify_token(token, verify_options(secret)).error(), jwt_error_code::not_yet_valid);
        options.not_before_delay_ = std::nullopt;
        const auto expiration_only = sign(options);
        const auto verified = verify_token(expiration_only, verify_options(secret)).value();
        EXPECT_EQ(verified.subject(), std::string_view("user-1"));
    }
}

TEST(Ruvia, jwt_verify_rejects_expired_token) {
    // exp is a Unix timestamp; 1 (1970) is far in the past, so this token is
    // expired regardless of the current clock and must be rejected -- the core
    // reason exp exists. jwt_sign can only mint future exp, so craft it directly.
    const auto expired = signed_token_with_payload(secret, R"({"sub":"user-1","exp":1})");
    EXPECT_EQ(verify_token(expired, verify_options(secret)).error(), jwt_error_code::expired);

    // leeway applies to exp as well as nbf: a token that expired a few seconds
    // ago is rejected by default but accepted when leeway covers the gap.
    const auto now_seconds = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const std::string recent_payload(R"({"sub":"user-1","exp":)" + std::string(std::to_string(now_seconds - 10)) + "}");
    const auto recently_expired = signed_token_with_payload(secret, recent_payload);
    EXPECT_EQ(verify_token(recently_expired, verify_options(secret)).error(), jwt_error_code::expired);
    auto lenient = verify_options(secret);
    lenient.leeway_ = std::chrono::seconds{3600};
    const auto recently_expired_payload = verify_token(recently_expired, lenient).value();
    EXPECT_EQ(recently_expired_payload.subject(), std::string_view("user-1"));
}

TEST(Ruvia, jwt_decode_unverified_reads_claims_without_authenticating) {
    // jwt_decode_unverified reads the payload WITHOUT checking the signature -- it
    // provides no authentication. Pin that contract: it returns the claims even
    // for a token whose signature has been corrupted, while jwt_verify rejects the
    // same token. Callers must never treat the unverified payload as trusted.
    const auto token = sign(sign_options(secret));
    const auto decoded = decode_token_unverified(token).value();
    EXPECT_EQ(decoded.subject(), std::string_view("user-1"));

    std::string forged(std::string(std::string_view(token).substr(0, token.rfind('.') + 1)) + "corruptedsignature");
    const auto decoded_forged = decode_token_unverified(forged).value();
    EXPECT_EQ(decoded_forged.subject(), std::string_view("user-1"));
    EXPECT_EQ(verify_token(forged, verify_options(secret)).error(), jwt_error_code::signature_mismatch);
}

TEST(Ruvia, jwt_decode_unverified_validates_jose_header) {
    const auto payload = wire_base64url(R"({"sub":"user-1","exp":4102444800})");
    const auto check_header = [&](std::string token, jwt_error_code expected) {
        EXPECT_EQ(decode_token_unverified(token).error(), expected);
    };
    check_header(std::string(".") + payload + ".sig", jwt_error_code::invalid_header);
    check_header(std::string("!!!.") + payload + ".sig", jwt_error_code::malformed_token);
    check_header(wire_base64url("not-json") + "." + payload + ".sig", jwt_error_code::invalid_header);
    check_header(wire_base64url(R"({"alg":"HS256","alg":"HS512"})") + "." + payload + ".sig", jwt_error_code::invalid_header);
    check_header(wire_base64url(R"({"typ":"JWT"})") + "." + payload + ".sig", jwt_error_code::invalid_header);
    check_header(wire_base64url(R"({"alg":""})") + "." + payload + ".sig", jwt_error_code::invalid_header);
    check_header(wire_base64url(R"({"alg":"HS256","b64":false,"crit":["b64"]})") + "." + payload + ".sig", jwt_error_code::invalid_header);
}

TEST(Ruvia, jwt_verify_rejects_malformed_token) {
    const auto verify = verify_options(secret);
    EXPECT_EQ(verify_token("not-a-jwt", verify).error(), jwt_error_code::malformed_token);
    EXPECT_EQ(verify_token("only.two", verify).error(), jwt_error_code::malformed_token);
    EXPECT_EQ(verify_token("a.b.c.d", verify).error(), jwt_error_code::malformed_token);
    EXPECT_EQ(decode_token_unverified("a.!!!.c").error(), jwt_error_code::malformed_token);
}

TEST(Ruvia, jwt_verify_rejects_none_algorithm_downgrade) {
    // The canonical JWT forgery (the "alg:none" attack): an attacker crafts a
    // header claiming no signature algorithm and strips the signature, hoping the
    // verifier trusts the token's own alg field and skips authentication. Ruvia
    // recomputes the MAC with the server-configured algorithm and compares it to
    // the token's signature, so the forgery fails the signature gate before the
    // alg field is even inspected. The exp requirement is disabled here so the
    // rejection can only come from the signature/alg gates, never a missing exp.
    const auto header_value = wire_base64url(R"({"alg":"none","typ":"JWT"})");
    const auto payload_value = wire_base64url(R"({"sub":"admin"})");

    // "<header>.<payload>." -- an empty third section, as an alg:none token has.
    std::string forged{};
    forged.append(header_value.data(), header_value.size());
    forged.push_back('.');
    forged.append(payload_value.data(), payload_value.size());
    forged.push_back('.');

    auto verify = verify_options(secret);
    verify.expiration_claim_ = jwt_expiration_claim_policy::allow_missing;
    EXPECT_EQ(verify_token(forged, verify).error(), jwt_error_code::signature_mismatch);

    // The same forgery with attacker-supplied junk in the signature slot is also
    // rejected: no chosen string equals HMAC(secret, signing_input).
    const std::string forged_junk(std::string(forged) + "AAAA");
    EXPECT_EQ(verify_token(forged_junk, verify).error(), jwt_error_code::signature_mismatch);
}

TEST(Ruvia, jwt_verify_rejects_signed_non_object_payload) {
    auto verify = verify_options(secret);
    verify.expiration_claim_ = jwt_expiration_claim_policy::allow_missing;
    const auto token = signed_token_with_payload(secret, "not-json");
    EXPECT_EQ(verify_token(token, verify).error(), jwt_error_code::invalid_payload);
}

static_assert(!std::is_copy_constructible_v<tl::expected<ruvia::jwt_payload, ruvia::jwt_error>>);
static_assert(!std::is_copy_assignable_v<tl::expected<ruvia::jwt_payload, ruvia::jwt_error>>);
static_assert(std::is_move_assignable_v<tl::expected<ruvia::jwt_payload, ruvia::jwt_error>>);
static_assert(std::is_nothrow_move_constructible_v<tl::expected<ruvia::jwt_payload, ruvia::jwt_error>>);

TEST(Ruvia, jwt_result_borrows_and_extracts_owned_payload_without_changing_category) {
    const std::string subject(128, 's');
    auto signing = sign_options(secret);
    signing.subject_ = subject;
    auto token = sign(signing);
    auto options = verify_options(secret);
    options.token_ = token;
    auto verified = ruvia::verify_jwt(options);
    ASSERT_TRUE(verified.has_value());
    const auto& payload = verified.value();
    EXPECT_EQ(&payload, &verified.value());
    EXPECT_EQ(payload.subject(), subject);
    const auto* subject_storage = payload.subject().data();
    auto moved = std::move(verified);
    ASSERT_TRUE(moved.has_value());
    EXPECT_EQ(moved.value().subject().data(), subject_storage);
    const auto extracted = std::move(moved).value();
    token.clear();
    EXPECT_EQ(extracted.subject(), subject);
    EXPECT_EQ(extracted.subject().data(), subject_storage);
    EXPECT_TRUE(moved.has_value());
    EXPECT_TRUE(verified.has_value());
}

TEST(Ruvia, jwt_result_rejects_payload_access_on_errors_and_preserves_error_on_move) {
    auto failed = ruvia::decode_jwt_unverified("only.two");
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error(), jwt_error_code::malformed_token);
    EXPECT_THROW((void)failed.value(), tl::bad_expected_access<ruvia::jwt_error>);
    EXPECT_THROW((void)std::move(failed).value(), tl::bad_expected_access<ruvia::jwt_error>);
    EXPECT_EQ(failed.error(), jwt_error_code::malformed_token);
    const auto moved = std::move(failed);
    EXPECT_FALSE(moved.has_value());
    EXPECT_EQ(moved.error(), jwt_error_code::malformed_token);
    EXPECT_EQ(failed.error(), jwt_error_code::malformed_token);
}

TEST(Ruvia, jwt_verify_validates_configuration_before_rejecting_token_data) {
    for (const auto* token : {"", "not-a-jwt", "a.b.c.d", "a.b.c"}) {
        auto options = verify_options(secret);
        options.token_ = token;
        options.leeway_ = std::chrono::seconds{-1};
        EXPECT_EQ(ruvia::verify_jwt(options).error(), jwt_error_code::invalid_options);

        options.leeway_ = std::chrono::seconds{0};
        options.expiration_claim_ = static_cast<jwt_expiration_claim_policy>(0xFF);
        EXPECT_EQ(ruvia::verify_jwt(options).error(), jwt_error_code::invalid_options);

        options.expiration_claim_ = jwt_expiration_claim_policy::require;
        options.key_ = jwt_verifier::hmac(static_cast<jwt_hmac_algorithm>(0xFF), secret);
        EXPECT_EQ(ruvia::verify_jwt(options).error(), jwt_error_code::invalid_options);
        options.key_ = jwt_verifier::asymmetric(static_cast<ruvia::asymmetric_signature_algorithm>(0xFF), "pem");
        EXPECT_EQ(ruvia::verify_jwt(options).error(), jwt_error_code::invalid_options);

        for (const auto algorithm : {jwt_hmac_algorithm::hs256, jwt_hmac_algorithm::hs384, jwt_hmac_algorithm::hs512}) {
            options.key_ = jwt_verifier::hmac(algorithm, "");
            EXPECT_EQ(ruvia::verify_jwt(options).error(), jwt_error_code::invalid_key);
            options.key_ = jwt_verifier::hmac(algorithm, "too-short");
            EXPECT_EQ(ruvia::verify_jwt(options).error(), jwt_error_code::invalid_key);
        }
    }
}

TEST(Ruvia, jwt_decode_unverified_returns_untrusted_claims_without_time_or_signature_checks) {
    const auto token = signed_token_with_header_and_payload(secret, R"({"alg":"none"})", R"({"sub":"untrusted","exp":1,"nbf":1e999})");
    const auto decoded = ruvia::decode_jwt_unverified(token);
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded.value().subject(), std::string_view("untrusted"));
    ASSERT_NE(decoded.value().expires_at(), nullptr);
    EXPECT_EQ(decoded.value().expires_at()->text(), std::string_view("1"));
    ASSERT_NE(decoded.value().not_before(), nullptr);
    EXPECT_EQ(decoded.value().not_before()->text(), std::string_view("1e999"));
}

TEST(Ruvia, extract_bearer_token_extraction) {
    EXPECT_TRUE(extract_bearer_token("Bearer abc.def.ghi").value() == std::string_view("abc.def.ghi"));
    EXPECT_TRUE(extract_bearer_token("Bearer    abc.def.ghi").value() == std::string_view("abc.def.ghi"));
    EXPECT_TRUE(extract_bearer_token("bearer xyz").value() == std::string_view("xyz"));  // scheme is case-insensitive
    EXPECT_TRUE(!extract_bearer_token("Basic abc").has_value());
    EXPECT_TRUE(!extract_bearer_token("Bearer").has_value());  // scheme only, no token
    EXPECT_TRUE(!extract_bearer_token("Bearer    ").has_value());
    EXPECT_TRUE(!extract_bearer_token("Bearer\tabc").has_value());  // auth-param separator is SP, not HTAB
    // RFC 6750 §2.1: b64token = 1*( ALPHA / DIGIT / "-" / "." / "_" / "~" / "+" / "/" ) *"=".
    EXPECT_TRUE(extract_bearer_token("Bearer aZ09-._~+/==").value() == std::string_view("aZ09-._~+/=="));
    for (const auto* malformed : {"Bearer abc def", "Bearer a,b", "Bearer =abc", "Bearer ab=c", "Bearer a\"b", "Bearer a\tb", "Bearer abc ", "Bearer ===", "Bearer a;b"}) {
        EXPECT_TRUE(!extract_bearer_token(malformed).has_value());
    }
}

TEST(Ruvia, jwt_payload_audiences_and_move_assignment) {
    auto verify = verify_options(secret);
    verify.audience_ = "aud-2";
    verify.expiration_claim_ = jwt_expiration_claim_policy::allow_missing;
    const auto token = signed_token_with_payload(secret, R"({"iss":"issuer","sub":"user","aud":["aud-1","aud-2"],"exp":1700000000,"role":"admin"})");
    auto decoded = decode_token_unverified(token).value();
    EXPECT_EQ(decoded.audiences().size(), std::size_t{2});
    if (decoded.audiences().size() == 2) {
        EXPECT_EQ(std::string_view(decoded.audiences()[0]), std::string_view("aud-1"));
        EXPECT_EQ(std::string_view(decoded.audiences()[1]), std::string_view("aud-2"));
    }
    const auto other_token = signed_token_with_payload(secret, R"({"sub":"other"})");
    auto assigned = decode_token_unverified(other_token).value();
    assigned = std::move(decoded);
    EXPECT_EQ(assigned.subject(), std::string_view("user"));
    EXPECT_EQ(assigned.audiences().size(), std::size_t{2});
    EXPECT_TRUE(assigned.expires_at() != nullptr && assigned.expires_at()->text() == "1700000000");
    EXPECT_EQ(assigned.claim("role"), std::optional<std::string_view>("admin"));
}

namespace {

template <typename claim_type>
concept jwt_claim_allows_rvalue_name = requires(claim_type c) { std::move(c).name(); };
template <typename claim_type>
concept jwt_claim_allows_rvalue_value = requires(claim_type c) { std::move(c).value(); };
template <typename payload_type>
concept jwt_payload_allows_rvalue_claims = requires(payload_type p) { std::move(p).claims(); };
template <typename payload_type>
concept jwt_payload_allows_rvalue_audiences = requires(payload_type p) { std::move(p).audiences(); };

}  // namespace

TEST(Ruvia, jwt_payload_and_claim_take_methods_transfer_buffers_and_clear_source) {
    static_assert(!jwt_claim_allows_rvalue_name<ruvia::jwt_claim>);
    static_assert(!jwt_claim_allows_rvalue_value<ruvia::jwt_claim>);
    static_assert(!jwt_payload_allows_rvalue_claims<ruvia::jwt_payload>);
    static_assert(!jwt_payload_allows_rvalue_audiences<ruvia::jwt_payload>);

    const std::string long_iss(160, 'i');
    const std::string long_sub(160, 's');
    const std::string long_jti(160, 'j');
    const std::string long_claim_key(64, 'k');
    const std::string long_role(160, 'r');
    const std::string payload_json = R"({"iss":")" + long_iss + R"(","sub":")" + long_sub + R"(","aud":[")" + std::string(160, 'a') + R"("],"jti":")" + long_jti + R"(",")" + long_claim_key + R"(":")" + long_role + R"("})";
    const auto token = signed_token_with_payload(secret, payload_json);
    auto decoded = decode_token_unverified(token).value();

    const char* const iss_ptr = decoded.issuer().data();
    const char* const sub_ptr = decoded.subject().data();
    const char* const aud_ptr = decoded.audiences()[0].data();
    const char* const jti_ptr = decoded.id().data();
    const char* const role_name_ptr = decoded.claims()[0].name().data();
    const char* const role_val_ptr = decoded.claims()[0].value().data();

    const std::string taken_iss = std::move(decoded).take_issuer();
    const std::string taken_sub = std::move(decoded).take_subject();
    const auto taken_aud = std::move(decoded).take_audiences();
    const std::string taken_jti = std::move(decoded).take_id();
    auto taken_claims = std::move(decoded).take_claims();

    EXPECT_EQ(taken_iss.data(), iss_ptr);
    EXPECT_EQ(taken_sub.data(), sub_ptr);
    ASSERT_EQ(taken_aud.size(), std::size_t{1});
    EXPECT_EQ(taken_aud[0].data(), aud_ptr);
    EXPECT_EQ(taken_jti.data(), jti_ptr);
    ASSERT_EQ(taken_claims.size(), std::size_t{1});
    const std::string claim_name = std::move(taken_claims[0]).take_name();
    const std::string claim_value = std::move(taken_claims[0]).take_value();
    EXPECT_EQ(claim_name.data(), role_name_ptr);
    EXPECT_EQ(claim_value.data(), role_val_ptr);

    EXPECT_TRUE(decoded.issuer().empty());
    EXPECT_TRUE(decoded.subject().empty());
    EXPECT_TRUE(decoded.audiences().empty());
    EXPECT_TRUE(decoded.id().empty());
    EXPECT_TRUE(decoded.claims().empty());
    EXPECT_TRUE(taken_claims[0].value().empty());
}

namespace jwt_model_test {

enum class account_tier : std::uint8_t {
    free,
    pro,
    enterprise,
};

RUVIA_ENUM(
    account_tier,
    RUVIA_ENUM_VALUE(account_tier::free, "free"),
    RUVIA_ENUM_VALUE(account_tier::pro, "pro"),
    RUVIA_ENUM_VALUE(account_tier::enterprise, "enterprise"));

RUVIA_MODEL(
    jwt_custom_claims_model,
    RUVIA_REQUIRED_FIELD(tenant_id, ruvia::uuid),
    RUVIA_REQUIRED_FIELD(tier, account_tier),
    RUVIA_REQUIRED_FIELD(quota, std::int64_t, RUVIA_MIN(1, "quota must be positive")),
    RUVIA_OPTIONAL_FIELD(staff, bool, RUVIA_DEFAULT(false)),
    RUVIA_OPTIONAL_FIELD(scopes, ruvia::model_array<ruvia::model_string>));

RUVIA_MODEL(
    jwt_reserved_claim_model,
    RUVIA_REQUIRED_FIELD(sub, ruvia::model_string));

}  // namespace jwt_model_test

TEST(Ruvia, jwt_typed_model_claims_sign_and_verify) {
    using namespace jwt_model_test;

    constexpr std::string_view model_secret = "0123456789abcdef0123456789abcdef";
    const ruvia::uuid tenant("018f3b5c-7d8e-7000-8000-112233445566");

    jwt_custom_claims_model claims;
    claims.set<"tenant_id">(tenant).set<"tier">(account_tier::enterprise).set<"quota">(5000).set<"staff">(true);
    claims.ensure<"scopes">().emplace_back("read:all");
    const std::string long_scope = "write:billing:" + std::string(1280, 'x');
    claims.ensure<"scopes">().emplace_back(long_scope);

    const std::string token = ruvia::sign_jwt_claims(claims, {
                                                                 .key_ = jwt_signing_key::hs256(model_secret),
                                                                 .issuer_ = "ruvia-auth",
                                                                 .subject_ = "user-42",
                                                                 .audience_ = "api",
                                                             })
                                  .value();

    auto verified = ruvia::verify_jwt_claims<jwt_custom_claims_model>({
        .token_ = token,
        .key_ = jwt_verifier::hs256(model_secret),
        .issuer_ = "ruvia-auth",
        .audience_ = "api",
    });
    ASSERT_TRUE(verified.has_value());
    const auto taken = std::move(verified).value();
    EXPECT_EQ(taken.payload().subject(), "user-42");
    EXPECT_EQ(taken.claims().get<"tenant_id">(), tenant);
    EXPECT_EQ(taken.claims().get<"tier">(), account_tier::enterprise);
    EXPECT_EQ(taken.claims().get<"quota">(), 5000);
    EXPECT_TRUE(taken.claims().get<"staff">());
    ASSERT_TRUE(taken.claims().has_value<"scopes">());
    const auto& scopes = *taken.claims().get<"scopes">();
    ASSERT_EQ(scopes.size(), std::size_t{2});
    EXPECT_EQ(scopes[0].view(), "read:all");
    EXPECT_EQ(scopes[1].view(), long_scope);

    // Reserved JWT claim names in custom_claims must be rejected at sign time.
    jwt_reserved_claim_model bad_claims;
    bad_claims.set<"sub">("conflict");
    EXPECT_EQ(ruvia::sign_jwt_claims(bad_claims, {.key_ = jwt_signing_key::hs256(model_secret)}).error(), ruvia::jwt_error_code::invalid_options);

    // Token missing required custom claims reports missing_claim; failing RUVIA_MIN(1) reports invalid_payload.
    const std::string plain_token = ruvia::sign_jwt({.key_ = jwt_signing_key::hs256(model_secret), .subject_ = "user-42"}).value();
    const auto missing = ruvia::verify_jwt_claims<jwt_custom_claims_model>({.token_ = plain_token, .key_ = jwt_verifier::hs256(model_secret)});
    EXPECT_EQ(missing.error(), ruvia::jwt_error_code::missing_claim);

    jwt_custom_claims_model invalid_quota;
    invalid_quota.set<"tenant_id">(tenant).set<"tier">(account_tier::free).set<"quota">(0);
    const std::string invalid_quota_token = ruvia::sign_jwt_claims(invalid_quota, {.key_ = jwt_signing_key::hs256(model_secret)}).value();
    const auto rejected_quota = ruvia::verify_jwt_claims<jwt_custom_claims_model>({.token_ = invalid_quota_token, .key_ = jwt_verifier::hs256(model_secret)});
    EXPECT_EQ(rejected_quota.error(), ruvia::jwt_error_code::invalid_payload);
}

namespace {

struct jwt_pem_keypair final {
    std::string private_pem_;
    std::string public_pem_;
};

[[nodiscard]] std::string jwt_bio_to_string(BIO* bio) {
    char* data = nullptr;
    const long len = BIO_get_mem_data(bio, &data);
    if (len <= 0 || data == nullptr) {
        throw std::runtime_error("OpenSSL BIO_get_mem_data failed");
    }
    return std::string(data, static_cast<std::size_t>(len));
}

[[nodiscard]] jwt_pem_keypair export_jwt_keypair(EVP_PKEY* raw_key) {
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(raw_key, &EVP_PKEY_free);
    if (!key) {
        throw std::runtime_error("OpenSSL EVP key generation failed");
    }
    std::unique_ptr<BIO, decltype(&BIO_free)> priv_bio(BIO_new(BIO_s_mem()), &BIO_free);
    std::unique_ptr<BIO, decltype(&BIO_free)> pub_bio(BIO_new(BIO_s_mem()), &BIO_free);
    if (!priv_bio || !pub_bio ||
        PEM_write_bio_PrivateKey(priv_bio.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr) != 1 ||
        PEM_write_bio_PUBKEY(pub_bio.get(), key.get()) != 1) {
        throw std::runtime_error("OpenSSL PEM export failed");
    }
    return {
        .private_pem_ = jwt_bio_to_string(priv_bio.get()),
        .public_pem_ = jwt_bio_to_string(pub_bio.get()),
    };
}

}  // namespace

TEST(Ruvia, jwt_asymmetric_rs256_es256_eddsa_roundtrip_and_tamper_rejection) {
    const auto rsa_1 = export_jwt_keypair(EVP_RSA_gen(2048));
    const auto rsa_2 = export_jwt_keypair(EVP_RSA_gen(2048));
    const auto ec_1 = export_jwt_keypair(EVP_EC_gen("P-256"));
    const auto ec_2 = export_jwt_keypair(EVP_EC_gen("P-256"));
    const auto ed_1 = export_jwt_keypair(EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519"));
    const auto ed_2 = export_jwt_keypair(EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519"));

    struct asym_jwt_case final {
        ruvia::asymmetric_signature_algorithm algorithm_;
        std::string_view expected_alg_name_;
        const jwt_pem_keypair* primary_;
        const jwt_pem_keypair* secondary_;
    };

    const std::array<asym_jwt_case, 3> cases{{
        {ruvia::asymmetric_signature_algorithm::rs256, "RS256", &rsa_1, &rsa_2},
        {ruvia::asymmetric_signature_algorithm::es256, "ES256", &ec_1, &ec_2},
        {ruvia::asymmetric_signature_algorithm::eddsa, "EdDSA", &ed_1, &ed_2},
    }};

    for (const auto& entry : cases) {
        SCOPED_TRACE(entry.expected_alg_name_);
        const auto signed_tok = ruvia::sign_jwt({
            .key_ = jwt_signing_key::asymmetric(entry.algorithm_, entry.primary_->private_pem_),
            .key_id_ = "k-primary",
            .issuer_ = "ruvia-asym",
            .subject_ = "user-asym",
        });
        ASSERT_TRUE(signed_tok.has_value());

        const auto verified = ruvia::verify_jwt({
            .token_ = *signed_tok,
            .key_ = jwt_verifier::asymmetric(entry.algorithm_, entry.primary_->public_pem_),
            .issuer_ = "ruvia-asym",
        });
        ASSERT_TRUE(verified.has_value());
        EXPECT_EQ(verified->subject(), "user-asym");
        EXPECT_EQ(verified->algorithm(), entry.expected_alg_name_);
        EXPECT_EQ(verified->key_id(), "k-primary");

        // Tamper payload character -> signature_mismatch.
        std::string tampered_payload = *signed_tok;
        const auto first_dot = tampered_payload.find('.');
        ASSERT_NE(first_dot, std::string::npos);
        tampered_payload[first_dot + 2] = tampered_payload[first_dot + 2] == 'A' ? 'B' : 'A';
        EXPECT_EQ(ruvia::verify_jwt({
                                        .token_ = tampered_payload,
                                        .key_ = jwt_verifier::asymmetric(entry.algorithm_, entry.primary_->public_pem_),
                                    })
                      .error(),
            jwt_error_code::signature_mismatch);

        // Tamper signature character -> signature_mismatch.
        std::string tampered_sig = *signed_tok;
        const auto second_dot = tampered_sig.rfind('.');
        ASSERT_NE(second_dot, std::string::npos);
        tampered_sig[second_dot + 2] = tampered_sig[second_dot + 2] == 'A' ? 'B' : 'A';
        EXPECT_EQ(ruvia::verify_jwt({
                                        .token_ = tampered_sig,
                                        .key_ = jwt_verifier::asymmetric(entry.algorithm_, entry.primary_->public_pem_),
                                    })
                      .error(),
            jwt_error_code::signature_mismatch);

        // Wrong public key -> signature_mismatch.
        EXPECT_EQ(ruvia::verify_jwt({
                                        .token_ = *signed_tok,
                                        .key_ = jwt_verifier::asymmetric(entry.algorithm_, entry.secondary_->public_pem_),
                                    })
                      .error(),
            jwt_error_code::signature_mismatch);
    }

    // Weak 1024-bit RSA key is rejected with invalid_key.
    const auto weak_rsa = export_jwt_keypair(EVP_RSA_gen(1024));
    EXPECT_EQ(ruvia::sign_jwt({.key_ = jwt_signing_key::rs256(weak_rsa.private_pem_), .subject_ = "u"}).error(), jwt_error_code::invalid_key);
}

TEST(Ruvia, jwt_key_set_routes_by_kid_and_defends_against_algorithm_confusion) {
    const auto rsa = export_jwt_keypair(EVP_RSA_gen(2048));
    const auto ec = export_jwt_keypair(EVP_EC_gen("P-256"));
    const auto ed = export_jwt_keypair(EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519"));

    const std::array<jwt_verification_key, 4> key_ring{{
        jwt_verification_key::hs256(secret, "hmac-1"),
        jwt_verification_key::rs256(rsa.public_pem_, "rsa-1"),
        jwt_verification_key::es256(ec.public_pem_, "ec-1"),
        jwt_verification_key::eddsa(ed.public_pem_, "ed-1"),
    }};

    const auto hmac_tok = sign_jwt({.key_ = jwt_signing_key::hs256(secret), .key_id_ = "hmac-1", .subject_ = "s-hmac"}).value();
    const auto rsa_tok = sign_jwt({.key_ = jwt_signing_key::rs256(rsa.private_pem_), .key_id_ = "rsa-1", .subject_ = "s-rsa"}).value();
    const auto ec_tok = sign_jwt({.key_ = jwt_signing_key::es256(ec.private_pem_), .key_id_ = "ec-1", .subject_ = "s-ec"}).value();
    const auto ed_tok = sign_jwt({.key_ = jwt_signing_key::eddsa(ed.private_pem_), .key_id_ = "ed-1", .subject_ = "s-ed"}).value();

    for (const auto& [tok, expected_sub, expected_kid] : {
             std::tuple{std::string_view(hmac_tok), "s-hmac", "hmac-1"},
             std::tuple{std::string_view(rsa_tok), "s-rsa", "rsa-1"},
             std::tuple{std::string_view(ec_tok), "s-ec", "ec-1"},
             std::tuple{std::string_view(ed_tok), "s-ed", "ed-1"},
         }) {
        const auto verified = ruvia::verify_jwt({
            .token_ = tok,
            .key_ = jwt_verifier::key_set(key_ring),
        });
        ASSERT_TRUE(verified.has_value()) << expected_kid;
        EXPECT_EQ(verified->subject(), expected_sub);
        EXPECT_EQ(verified->key_id(), expected_kid);
    }

    // Missing kid and unknown kid must both be rejected with unknown_key_id.
    const auto no_kid_tok = sign_jwt({.key_ = jwt_signing_key::rs256(rsa.private_pem_), .subject_ = "s-nokid"}).value();
    EXPECT_EQ(ruvia::verify_jwt({.token_ = no_kid_tok, .key_ = jwt_verifier::key_set(key_ring)}).error(), jwt_error_code::unknown_key_id);

    const auto unknown_kid_tok = sign_jwt({.key_ = jwt_signing_key::rs256(rsa.private_pem_), .key_id_ = "rsa-unknown", .subject_ = "s-unk"}).value();
    EXPECT_EQ(ruvia::verify_jwt({.token_ = unknown_kid_tok, .key_ = jwt_verifier::key_set(key_ring)}).error(), jwt_error_code::unknown_key_id);

    // Canonical RS256 -> HS256 algorithm confusion attack:
    // Attacker uses the public RSA PEM string as an HMAC-SHA256 secret to forge a token carrying kid="rsa-1" and alg="HS256".
    ASSERT_GE(rsa.public_pem_.size(), std::size_t{32});
    const auto forged_hs256 = sign_jwt({
        .key_ = jwt_signing_key::hs256(rsa.public_pem_),
        .key_id_ = "rsa-1",
        .subject_ = "forged-admin",
    });
    ASSERT_TRUE(forged_hs256.has_value());

    const auto confusion_via_set = ruvia::verify_jwt({
        .token_ = *forged_hs256,
        .key_ = jwt_verifier::key_set(key_ring),
    });
    ASSERT_FALSE(confusion_via_set.has_value());
    EXPECT_EQ(confusion_via_set.error(), jwt_error_code::algorithm_mismatch);

    // Direct single-key rs256 verifier also rejects the forged HS256 token!
    const auto confusion_via_single = ruvia::verify_jwt({
        .token_ = *forged_hs256,
        .key_ = jwt_verifier::rs256(rsa.public_pem_),
    });
    ASSERT_FALSE(confusion_via_single.has_value());
    EXPECT_EQ(confusion_via_single.error(), jwt_error_code::signature_mismatch);

    // Cross-asymmetric confusion: EC256 token claiming kid="rsa-1".
    const auto forged_ec_on_rsa_kid = sign_jwt({
        .key_ = jwt_signing_key::es256(ec.private_pem_),
        .key_id_ = "rsa-1",
        .subject_ = "forged-admin",
    });
    ASSERT_TRUE(forged_ec_on_rsa_kid.has_value());
    EXPECT_EQ(ruvia::verify_jwt({.token_ = *forged_ec_on_rsa_kid, .key_ = jwt_verifier::key_set(key_ring)}).error(), jwt_error_code::algorithm_mismatch);
}

TEST(Ruvia, jwt_max_token_bytes_enforces_pre_verification_ceiling_and_rejects_zero) {
    const auto token = sign(sign_options(secret));
    ASSERT_GT(token.size(), std::size_t{10});

    auto exact = verify_options(secret);
    exact.token_ = token;
    exact.max_token_bytes_ = token.size();
    EXPECT_TRUE(ruvia::verify_jwt(exact).has_value());
    EXPECT_TRUE(ruvia::decode_jwt_unverified(token, token.size()).has_value());

    auto one_short = exact;
    one_short.max_token_bytes_ = token.size() - 1;
    EXPECT_EQ(ruvia::verify_jwt(one_short).error(), jwt_error_code::malformed_token);
    EXPECT_EQ(ruvia::decode_jwt_unverified(token, token.size() - 1).error(), jwt_error_code::malformed_token);

    // Oversized token exceeding default_max_jwt_token_bytes is rejected before signature verification.
    const std::string huge_claim(ruvia::default_max_jwt_token_bytes, 'x');
    const std::array<jwt_claim_view, 1> claims{{{.name_ = "blob", .value_ = huge_claim}}};
    auto huge_sign = sign_options(secret);
    huge_sign.claims_ = claims;
    const auto huge_token = sign(huge_sign);
    ASSERT_GT(huge_token.size(), ruvia::default_max_jwt_token_bytes);
    EXPECT_EQ(verify_token(huge_token, verify_options(secret)).error(), jwt_error_code::malformed_token);

    auto zero_budget = verify_options(secret);
    zero_budget.token_ = token;
    zero_budget.max_token_bytes_ = 0;
    EXPECT_THROW((void)ruvia::verify_jwt(zero_budget), std::invalid_argument);
    EXPECT_THROW((void)ruvia::decode_jwt_unverified(token, 0), std::invalid_argument);
}

TEST(Ruvia, jwt_verify_claims_strict_unknown_fields_whitelists_rfc7519_claims_and_supports_move_assignment) {
    using namespace jwt_model_test;

    const ruvia::uuid tenant_a("018f3b5c-7d8e-7000-8000-112233445566");
    const ruvia::uuid tenant_b("018f3b5c-7d8e-7000-8000-aabbccddeeff");

    jwt_custom_claims_model claims_a;
    claims_a.set<"tenant_id">(tenant_a).set<"tier">(account_tier::pro).set<"quota">(100);

    // Include ALL 7 RFC 7519 registered claims: iss, sub, aud, exp, nbf, iat (emitted by sign_jwt_claims), jti.
    const std::string token_a = ruvia::sign_jwt_claims(claims_a, {
                                                                     .key_ = jwt_signing_key::hs256(secret),
                                                                     .issuer_ = "ruvia-issuer",
                                                                     .subject_ = "sub-a",
                                                                     .audience_ = "aud-service",
                                                                     .id_ = "jti-001",
                                                                     .expires_in_ = std::chrono::hours(1),
                                                                     .not_before_delay_ = std::chrono::seconds(0),
                                                                 })
                                    .value();

    auto verified_a = ruvia::verify_jwt_claims<jwt_custom_claims_model>(
        {
            .token_ = token_a,
            .key_ = jwt_verifier::hs256(secret),
            .issuer_ = "ruvia-issuer",
            .subject_ = "sub-a",
            .audience_ = "aud-service",
        },
        {.reject_unknown_fields_ = true});
    ASSERT_TRUE(verified_a.has_value());
    EXPECT_EQ(verified_a->payload().issuer(), "ruvia-issuer");
    EXPECT_EQ(verified_a->payload().subject(), "sub-a");
    EXPECT_EQ(verified_a->payload().audience(), "aud-service");
    EXPECT_EQ(verified_a->payload().id(), "jti-001");
    EXPECT_NE(verified_a->payload().expires_at(), nullptr);
    EXPECT_NE(verified_a->payload().not_before(), nullptr);
    EXPECT_NE(verified_a->payload().issued_at(), nullptr);
    EXPECT_EQ(verified_a->claims().get<"tenant_id">(), tenant_a);

    // Move assignment on jwt_claims_value<M>.
    jwt_custom_claims_model claims_b;
    claims_b.set<"tenant_id">(tenant_b).set<"tier">(account_tier::enterprise).set<"quota">(900);
    const std::string token_b = ruvia::sign_jwt_claims(claims_b, {
                                                                     .key_ = jwt_signing_key::hs256(secret),
                                                                     .subject_ = "sub-b",
                                                                 })
                                    .value();
    auto verified_b = ruvia::verify_jwt_claims<jwt_custom_claims_model>(
        {.token_ = token_b, .key_ = jwt_verifier::hs256(secret)},
        {.reject_unknown_fields_ = true});
    ASSERT_TRUE(verified_b.has_value());

    ruvia::jwt_claims_value<jwt_custom_claims_model> assigned = std::move(*verified_a);
    assigned = std::move(*verified_b);
    EXPECT_EQ(assigned.payload().subject(), "sub-b");
    EXPECT_EQ(assigned.claims().get<"tenant_id">(), tenant_b);
    EXPECT_EQ(assigned.claims().get<"quota">(), 900);

    // Undeclared custom top-level field ("rogue": 1) alongside all 7 registered claims must be rejected!
    const std::string rogue_payload =
        R"({"iss":"ruvia-issuer","sub":"sub-a","aud":["aud-service","other"],"exp":4102444800,"nbf":0,"iat":1700000000,"jti":"jti-rogue",)"
        R"("tenant_id":"018f3b5c-7d8e-7000-8000-112233445566","tier":"pro","quota":50,"rogue":1})";
    const std::string rogue_token = signed_token_with_payload(secret, rogue_payload);

    // Permissive mode ignores "rogue", strict mode rejects it with unknown_field issue!
    EXPECT_TRUE(ruvia::verify_jwt_claims<jwt_custom_claims_model>({
                                                                      .token_ = rogue_token,
                                                                      .key_ = jwt_verifier::hs256(secret),
                                                                      .audience_ = "aud-service",
                                                                  })
            .has_value());

    auto strict_rejected = ruvia::verify_jwt_claims<jwt_custom_claims_model>(
        {
            .token_ = rogue_token,
            .key_ = jwt_verifier::hs256(secret),
            .audience_ = "aud-service",
        },
        {.reject_unknown_fields_ = true});
    ASSERT_FALSE(strict_rejected.has_value());
    EXPECT_EQ(strict_rejected.error().code(), jwt_error_code::invalid_payload);
    ASSERT_EQ(strict_rejected.error().issues().size(), std::size_t{1});
    EXPECT_EQ(strict_rejected.error().issues()[0].field(), "rogue");
    EXPECT_EQ(strict_rejected.error().issues()[0].code(), "unknown_field");

    const auto taken_issues = std::move(strict_rejected.error()).take_issues();
    ASSERT_EQ(taken_issues.size(), std::size_t{1});
    EXPECT_EQ(taken_issues[0].field(), "rogue");
    EXPECT_TRUE(strict_rejected.error().issues().empty());
}

TEST(Ruvia, jwt_enforces_max_jose_header_bytes_on_signing_and_single_key_precheck) {
    const std::string signing_secret(32, 'k');
    const std::string huge_kid(ruvia::max_jwt_header_bytes, 'x');
    const auto sign_res = ruvia::sign_jwt({
        .key_ = ruvia::jwt_signing_key::hs256(signing_secret),
        .key_id_ = huge_kid,
        .subject_ = "u1",
    });
    ASSERT_FALSE(sign_res.has_value());
    EXPECT_EQ(sign_res.error().code(), ruvia::jwt_error_code::invalid_options);

    // Oversized JOSE header in single-key mode must report invalid_header (Step 2)
    // rather than signature_mismatch.
    const std::string oversized_header_json = R"({"alg":"HS256","kid":")" + std::string(ruvia::max_jwt_header_bytes + 64, 'a') + R"("})";
    const std::string forged = wire_base64url(oversized_header_json) + "." + wire_base64url(R"({"exp":4102444800})") + "." + std::string(43, 'A');
    const auto verify_res = ruvia::verify_jwt({
        .token_ = forged,
        .key_ = ruvia::jwt_verifier::hs256(signing_secret),
        .max_token_bytes_ = 65536,
    });
    ASSERT_FALSE(verify_res.has_value());
    EXPECT_EQ(verify_res.error().code(), ruvia::jwt_error_code::invalid_header);
}
