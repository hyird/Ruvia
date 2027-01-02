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
using ruvia::hmac_digest;
using ruvia::jwt_claim_view;
using ruvia::jwt_error_code;
using ruvia::jwt_expiration_claim_policy;
using ruvia::jwt_sign_options;
using ruvia::jwt_signing_key;
using ruvia::jwt_verification_key;
using ruvia::jwt_verifier;
using ruvia::jwt_verify_options;
using ruvia::sign_jwt;

template <typename t>
concept can_borrow_jwt_payload = requires(t&& r) { std::forward<t>(r).value(); };
template <typename t>
concept can_extract_jwt_payload = requires(t&& r) { { std::forward<t>(r).value() } -> std::same_as<ruvia::jwt_payload&&>; };
template <typename t>
concept jwt_claim_allows_rvalue_name = requires(t c) { std::move(c).name(); };
template <typename t>
concept jwt_claim_allows_rvalue_value = requires(t c) { std::move(c).value(); };
template <typename t>
concept jwt_payload_allows_rvalue_claims = requires(t p) { std::move(p).claims(); };
template <typename t>
concept jwt_payload_allows_rvalue_audiences = requires(t p) { std::move(p).audiences(); };

static_assert(can_borrow_jwt_payload<tl::expected<ruvia::jwt_payload, ruvia::jwt_error>&>);
static_assert(can_borrow_jwt_payload<const tl::expected<ruvia::jwt_payload, ruvia::jwt_error>&>);
static_assert(!can_extract_jwt_payload<tl::expected<ruvia::jwt_payload, ruvia::jwt_error>&>);
static_assert(!can_extract_jwt_payload<const tl::expected<ruvia::jwt_payload, ruvia::jwt_error>&>);
static_assert(can_extract_jwt_payload<tl::expected<ruvia::jwt_payload, ruvia::jwt_error>>);
static_assert(!can_extract_jwt_payload<const tl::expected<ruvia::jwt_payload, ruvia::jwt_error>>);
static_assert(!std::is_copy_constructible_v<ruvia::jwt_payload> && !std::is_copy_assignable_v<ruvia::jwt_payload> && std::is_nothrow_move_constructible_v<ruvia::jwt_payload> && std::is_move_assignable_v<ruvia::jwt_payload>);
static_assert(!std::is_copy_constructible_v<ruvia::jwt_claim> && !std::is_copy_assignable_v<ruvia::jwt_claim> && std::is_nothrow_move_constructible_v<ruvia::jwt_claim> && std::is_move_assignable_v<ruvia::jwt_claim>);
static_assert(!std::is_copy_constructible_v<tl::expected<ruvia::jwt_payload, ruvia::jwt_error>> && !std::is_copy_assignable_v<tl::expected<ruvia::jwt_payload, ruvia::jwt_error>> && std::is_move_assignable_v<tl::expected<ruvia::jwt_payload, ruvia::jwt_error>> && std::is_nothrow_move_constructible_v<tl::expected<ruvia::jwt_payload, ruvia::jwt_error>>);
static_assert(!jwt_claim_allows_rvalue_name<ruvia::jwt_claim> && !jwt_claim_allows_rvalue_value<ruvia::jwt_claim> && !jwt_payload_allows_rvalue_claims<ruvia::jwt_payload> && !jwt_payload_allows_rvalue_audiences<ruvia::jwt_payload>);

constexpr std::string_view secret = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
constexpr std::string_view other_secret = "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";

jwt_sign_options sign_options(std::string_view s) {
    return {.key_ = jwt_signing_key::hs256(s), .issuer_ = "ruvia", .subject_ = "user-1"};
}

jwt_verify_options verify_options(std::string_view s) {
    return {.key_ = jwt_verifier::hs256(s)};
}

std::string sign(const jwt_sign_options& o) {
    return sign_jwt(o);
}

tl::expected<ruvia::jwt_payload, ruvia::jwt_error> verify_token(std::string_view tok, jwt_verify_options o) {
    o.token_ = tok;
    return ruvia::verify_jwt(o);
}

tl::expected<ruvia::jwt_payload, ruvia::jwt_error> decode_unv(std::string_view tok) {
    return ruvia::decode_jwt_unverified(tok);
}

template <typename T>
std::optional<jwt_error_code> jwt_failure(const tl::expected<T, ruvia::jwt_error>& result) {
    return result ? std::nullopt : std::optional(result.error().code());
}

std::string verify_sub(std::string_view tok, jwt_verify_options o) {
    const auto p = verify_token(tok, o).value();
    return std::string(p.subject());
}

std::string wire_base64url(std::string_view bytes) {
    std::string enc(4 * ((bytes.size() + 2) / 3) + 1, '\0');
    const auto sz = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(enc.data()), reinterpret_cast<const unsigned char*>(bytes.data()), static_cast<int>(bytes.size()));
    if (sz < 0) {
        throw std::runtime_error("base64 failed");
    }
    enc.resize(static_cast<std::size_t>(sz));
    for (auto& c : enc) {
        c = c == '+' ? '-' : (c == '/' ? '_' : c);
    }
    while (!enc.empty() && enc.back() == '=') {
        enc.pop_back();
    }
    return enc;
}

std::string signed_token(std::string_view s, std::string_view hdr, std::string_view pay) {
    std::string in = wire_base64url(hdr) + "." + wire_base64url(pay);
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned dlen{};
    if (!HMAC(EVP_sha256(), s.data(), static_cast<int>(s.size()), reinterpret_cast<const unsigned char*>(in.data()), in.size(), digest, &dlen)) {
        throw std::runtime_error("HMAC failed");
    }
    return in + "." + wire_base64url({reinterpret_cast<const char*>(digest), dlen});
}

std::string signed_payload(std::string_view s, std::string_view pay) {
    return signed_token(s, R"({"alg":"HS256","typ":"JWT"})", pay);
}

int host_tick_decimal_places() {
    using period = std::chrono::system_clock::duration::period;
    auto den = period::den;
    int places = 0;
    while (den > 1 && den % 10 == 0) {
        den /= 10;
        ++places;
    }
    if (period::num != 1 || den != 1) {
        throw std::runtime_error("requires decimal system_clock ticks");
    }
    return places;
}

struct jwt_pem_keypair final {
    std::string priv_, pub_;
};

[[nodiscard]] jwt_pem_keypair export_jwt_keypair(EVP_PKEY* raw) {
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(raw, &EVP_PKEY_free);
    std::unique_ptr<BIO, decltype(&BIO_free)> b1(BIO_new(BIO_s_mem()), &BIO_free), b2(BIO_new(BIO_s_mem()), &BIO_free);
    if (!key || !b1 || !b2 || PEM_write_bio_PrivateKey(b1.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr) != 1 || PEM_write_bio_PUBKEY(b2.get(), key.get()) != 1) {
        throw std::runtime_error("OpenSSL PEM export failed");
    }
    const auto str = [](BIO* b) {
        char* d = nullptr;
        const long n = BIO_get_mem_data(b, &d);
        return std::string(d, static_cast<std::size_t>(n));
    };
    return {str(b1.get()), str(b2.get())};
}

}  // namespace

TEST(Ruvia, jwt_hmac_keys_claims_move_and_take_semantics) {
    // 1. Round-trip with custom claims, non-ASCII claim name, and rejection of duplicate/reserved/ill-formed claims.
    auto o = sign_options(secret);
    const jwt_claim_view claims[] = {{"role", "admin"}, {"tenant", "acme"}, {"scope", "read:all"}, {"r\xC3\xB4le", "ok"}};
    o.claims_ = claims;
    const auto tok = sign(o);
    const auto p = verify_token(tok, verify_options(secret)).value();
    EXPECT_TRUE(p.issuer() == "ruvia" && p.subject() == "user-1" && p.claims().size() == 4U && p.claim("role") == "admin" && p.claim("tenant") == "acme" && p.claim("scope") == "read:all" && p.claim("r\xC3\xB4le") == "ok");

    for (const auto& bad : std::array<std::vector<jwt_claim_view>, 3>{{{{"role", "a"}, {"role", "b"}}, {{"iss", "x"}}, {{"a\xFF", "1"}, {"a\xFE", "2"}}}}) {
        auto bo = sign_options(secret);
        bo.claims_ = bad;
        EXPECT_THROW((void)sign_jwt(bo), std::invalid_argument);
    }

    // 2. HMAC key lengths (HS256/384/512) with embedded NULs.
    std::string raw_key(257, '\0');
    raw_key.back() = 'k';
    for (const auto& [alg, min_b] : {std::pair{hmac_digest::sha256, std::size_t{32}}, std::pair{hmac_digest::sha384, std::size_t{48}}, std::pair{hmac_digest::sha512, std::size_t{64}}}) {
        for (const auto sz : {min_b, min_b + 1, raw_key.size()}) {
            const std::string_view k(raw_key.data(), sz);
            auto so = sign_options(k);
            so.key_ = jwt_signing_key::hmac(alg, k);
            const auto t = sign(so);
            auto vo = verify_options(k);
            vo.key_ = jwt_verifier::hmac(alg, k);
            EXPECT_EQ(verify_sub(t, vo), "user-1");
            for (const auto bad_sz : {std::size_t{0}, std::size_t{1}, min_b - 1}) {
                const std::string_view sk(raw_key.data(), bad_sz);
                so.key_ = jwt_signing_key::hmac(alg, sk);
                vo.key_ = jwt_verifier::hmac(alg, sk);
                EXPECT_THROW((void)sign_jwt(so), std::invalid_argument);
                EXPECT_THROW((void)verify_token(t, vo), std::invalid_argument);
            }
        }
    }

    // 3. Move/move-assign (long strings, numeric dates, audiences), tl::expected borrow/extract/error-move, and zero-copy take_*.
    {
        const auto long_dates = signed_payload(secret, R"({"iss":"i","sub":"u","aud":["a1","a2"],"exp":1.234567890123456789e999999999999999999999999,"nbf":-9.876543210987654321e999999999999999999999999,"iat":1e-999999999999999999999999,"role":"admin"})");
        auto in = ruvia::decode_jwt_unverified(long_dates).value();
        ASSERT_TRUE(in.expires_at() && in.not_before() && in.issued_at());
        const std::string exp_s(in.expires_at()->text()), nbf_s(in.not_before()->text()), iat_s(in.issued_at()->text());
        ruvia::jwt_payload moved(std::move(in));
        auto assigned = decode_unv(signed_payload(secret, R"({"sub":"other"})")).value();
        assigned = std::move(moved);
        EXPECT_TRUE(assigned.subject() == "u" && assigned.audiences().size() == 2U && assigned.claim("role") == "admin" && assigned.expires_at()->text() == exp_s && assigned.not_before()->text() == nbf_s && assigned.issued_at()->text() == iat_s);
    }
    {
        const std::string sub(128, 's');
        auto so = sign_options(secret);
        so.subject_ = sub;
        auto t = sign(so);
        auto res = ruvia::verify_jwt({.token_ = t, .key_ = jwt_verifier::hs256(secret)});
        ASSERT_TRUE(res.has_value());
        const auto* ptr = res.value().subject().data();
        auto moved = std::move(res);
        EXPECT_EQ(moved.value().subject().data(), ptr);
        const auto extracted = std::move(moved).value();
        t.clear();
        EXPECT_TRUE(extracted.subject() == sub && extracted.subject().data() == ptr && moved.has_value() && res.has_value());

        auto bad = ruvia::decode_jwt_unverified("only.two");
        EXPECT_TRUE(!bad.has_value() && bad.error() == jwt_error_code::malformed_token);
        EXPECT_THROW((void)bad.value(), tl::bad_expected_access<ruvia::jwt_error>);
        EXPECT_THROW((void)std::move(bad).value(), tl::bad_expected_access<ruvia::jwt_error>);
        const auto mb = std::move(bad);
        EXPECT_TRUE(!mb.has_value() && mb.error() == jwt_error_code::malformed_token && bad.error() == jwt_error_code::malformed_token);
    }
    {
        const std::string li(160, 'i'), ls(160, 's'), lj(160, 'j'), lk(64, 'k'), lr(160, 'r');
        auto dec = decode_unv(signed_payload(secret, R"({"iss":")" + li + R"(","sub":")" + ls + R"(","aud":[")" + std::string(160, 'a') + R"("],"jti":")" + lj + R"(",")" + lk + R"(":")" + lr + R"("})")).value();
        const char *pi = dec.issuer().data(), *ps = dec.subject().data(), *pa = dec.audiences()[0].data(), *pj = dec.id().data(), *pk = dec.claims()[0].name().data(), *pv = dec.claims()[0].value().data();
        const auto ti = std::move(dec).take_issuer(), ts = std::move(dec).take_subject(), tj = std::move(dec).take_id();
        const auto ta = std::move(dec).take_audiences();
        auto tc = std::move(dec).take_claims();
        EXPECT_TRUE(ti.data() == pi && ts.data() == ps && ta.size() == 1U && ta[0].data() == pa && tj.data() == pj && tc.size() == 1U);
        const auto tcn = std::move(tc[0]).take_name(), tcv = std::move(tc[0]).take_value();
        EXPECT_TRUE(tcn.data() == pk && tcv.data() == pv && dec.issuer().empty() && dec.subject().empty() && dec.audiences().empty() && dec.id().empty() && dec.claims().empty() && tc[0].value().empty());
    }
}

TEST(Ruvia, jwt_header_payload_security_non_string_claims_and_size_caps) {
    // 1. Wrong secret, tampered payload, algorithm mismatch, alg:none downgrade, malformed syntax, unverified decode.
    auto tok = sign(sign_options(secret));
    EXPECT_EQ(jwt_failure(verify_token(tok, verify_options(other_secret))), jwt_error_code::signature_mismatch);
    auto vo512 = verify_options(secret);
    vo512.key_ = jwt_verifier::hs512(secret);
    EXPECT_EQ(jwt_failure(verify_token(tok, vo512)), jwt_error_code::signature_mismatch);
    EXPECT_EQ(jwt_failure(verify_token(signed_token(secret, R"({"alg":"HS512","typ":"JWT"})", R"({"sub":"u","exp":4102444800})"), verify_options(secret))), jwt_error_code::algorithm_mismatch);

    auto tampered = tok;
    const auto d1 = tampered.find('.');
    ASSERT_NE(d1, std::string::npos);
    tampered[d1 + 2] = tampered[d1 + 2] == 'A' ? 'B' : 'A';
    EXPECT_EQ(jwt_failure(verify_token(tampered, verify_options(secret))), jwt_error_code::signature_mismatch);

    const std::string forged_sig = tok.substr(0, tok.rfind('.') + 1) + "corruptedsignature";
    const auto forged_p = decode_unv(forged_sig).value();
    EXPECT_EQ(forged_p.subject(), "user-1");
    EXPECT_EQ(jwt_failure(verify_token(forged_sig, verify_options(secret))), jwt_error_code::signature_mismatch);

    const std::string none_tok = wire_base64url(R"({"alg":"none","typ":"JWT"})") + "." + wire_base64url(R"({"sub":"admin"})") + ".";
    auto allow_no_exp = verify_options(secret);
    allow_no_exp.expiration_claim_ = jwt_expiration_claim_policy::allow_missing;
    EXPECT_EQ(jwt_failure(verify_token(none_tok, allow_no_exp)), jwt_error_code::signature_mismatch);
    EXPECT_EQ(jwt_failure(verify_token(none_tok + "AAAA", allow_no_exp)), jwt_error_code::signature_mismatch);
    EXPECT_EQ(jwt_failure(verify_token(signed_payload(secret, "not-json"), allow_no_exp)), jwt_error_code::invalid_payload);

    const auto untrusted = decode_unv(signed_token(secret, R"({"alg":"none"})", R"({"sub":"untrusted","exp":1,"nbf":1e999})"));
    ASSERT_TRUE(untrusted.has_value());
    EXPECT_TRUE(untrusted->subject() == "untrusted" && untrusted->expires_at()->text() == "1" && untrusted->not_before()->text() == "1e999");

    for (const auto* bad : {"not-a-jwt", "only.two", "a.b.c.d"}) {
        EXPECT_EQ(jwt_failure(verify_token(bad, verify_options(secret))), jwt_error_code::malformed_token);
    }
    EXPECT_EQ(jwt_failure(ruvia::decode_jwt_unverified("a.!!!.c")), jwt_error_code::malformed_token);

    // 2. Invalid JOSE headers (duplicate, trailing, crit, b64) vs noncritical case-sensitive extension, and unverified header check.
    constexpr std::string_view ok_pay = R"({"sub":"user-1","exp":4102444800})";
    for (const auto* hdr : {R"({"alg":"HS256","alg":"HS256","typ":"JWT"})", R"({"alg":"HS256","kid":"a","kid":"b"})", R"({"alg":"HS256"}junk)", R"({"alg":"HS256","crit":["custom"],"custom":true})", R"({"alg":"HS256","b64":false})", R"({"alg":"HS256","\u006264":false})", R"({"alg":"HS256","b64":false,"crit":["b64"]})", R"({"alg":"HS256","b64":true})", R"({"alg":"HS256","b64":true,"crit":["b64"]})", R"({"alg":"HS256","b64":"false"})", R"({"alg":"HS256","b64":null})"}) {
        EXPECT_EQ(jwt_failure(verify_token(signed_token(secret, hdr, ok_pay), verify_options(secret))), jwt_error_code::invalid_header) << hdr;
    }
    EXPECT_EQ(verify_sub(signed_token(secret, R"({"alg":"HS256","kid":"k1","B64":false})", ok_pay), verify_options(secret)), "user-1");

    for (const auto* header : {R"({"alg":"HS256","cty":"JWT"})", R"({"alg":"HS256","cty":"Application\/jWt"})", R"({"alg":"HS256","cty":true})"}) {
        const auto token = signed_token(secret, header, ok_pay);
        EXPECT_EQ(jwt_failure(verify_token(token, verify_options(secret))), jwt_error_code::invalid_header);
        EXPECT_EQ(jwt_failure(decode_unv(token)), jwt_error_code::invalid_header);
    }
    EXPECT_EQ(verify_sub(signed_token(secret, R"({"alg":"HS256","cty":"application/json"})", ok_pay), verify_options(secret)), "user-1");

    const auto b64_pay = wire_base64url(ok_pay);
    EXPECT_EQ(jwt_failure(decode_unv("." + b64_pay + ".sig")), jwt_error_code::invalid_header);
    EXPECT_EQ(jwt_failure(decode_unv("!!!." + b64_pay + ".sig")), jwt_error_code::malformed_token);
    for (const auto* h : {"not-json", R"({"alg":"HS256","alg":"HS512"})", R"({"typ":"JWT"})", R"({"alg":""})", R"({"alg":"HS256","b64":false,"crit":["b64"]})"}) {
        EXPECT_EQ(jwt_failure(decode_unv(wire_base64url(h) + "." + b64_pay + ".sig")), jwt_error_code::invalid_header) << h;
    }

    // 3. Invalid payloads (duplicate/escaped keys, trailing, bad syntax, depth 65, malformed registered claims) & ignored non-string custom claims.
    const std::string deep = R"({"sub":"u","exp":4102444800,"deep":)" + std::string(65, '[') + std::string(65, ']') + "}";
    for (const std::string_view pay : {std::string_view{R"({"sub":"a","sub":"b","exp":4102444800})"}, std::string_view{R"({"role":"a","role":"b","exp":4102444800})"}, std::string_view{R"({"role":"a","\u0072ole":"b","exp":4102444800})"}, std::string_view{R"({"\u0072ole":"a","r\u006fle":"b","exp":4102444800})"}, std::string_view{R"({"sub":"u","exp":4102444800}junk)"}, std::string_view{R"({"sub":"u","exp":4102444800,"x":[1,]})"}, std::string_view{R"({"sub":"u","exp":4102444800,"x":true,"x":"y"})"}, std::string_view{deep}, std::string_view{R"({"iss":1,"exp":4102444800})"}, std::string_view{R"({"sub":false,"exp":4102444800})"}, std::string_view{R"({"jti":{},"exp":4102444800})"}, std::string_view{R"({"aud":["api",2],"exp":4102444800})"}, std::string_view{R"({"exp":"4102444800"})"}, std::string_view{R"({"nbf":"0","exp":4102444800})"}, std::string_view{R"({"iat":null,"exp":4102444800})"}}) {
        const auto t = signed_payload(secret, pay);
        EXPECT_EQ(jwt_failure(verify_token(t, verify_options(secret))), jwt_error_code::invalid_payload) << pay;
    }
    for (const auto* pay : {R"({"sub":"u","exp":4102444800,"a":true})", R"({"sub":"u","exp":4102444800,"a":5})", R"({"sub":"u","exp":4102444800,"a":["x"]})", R"({"sub":"u","exp":4102444800,"a":{"k":"v"}})", R"({"sub":"u","exp":4102444800,"a":null})"}) {
        const auto t = signed_payload(secret, pay);
        const auto vp = verify_token(t, verify_options(secret)).value(), up = decode_unv(t).value();
        EXPECT_TRUE(vp.claims().empty() && up.claims().empty());
    }
    const auto mixed = verify_token(signed_payload(secret, R"({"sub":"u","exp":4102444800,"email_verified":true,"role":"admin","realm":{}})"), verify_options(secret)).value();
    EXPECT_TRUE(mixed.claims().size() == 1U && mixed.claim("role") == "admin" && !mixed.claim("email_verified").has_value());
    const auto str_admin = verify_token(signed_payload(secret, R"({"sub":"u","exp":4102444800,"admin":"true"})"), verify_options(secret)).value();
    EXPECT_EQ(str_admin.claim("admin"), "true");

    // 4. Configuration validated before token data + max_token_bytes_ & max_jwt_header_bytes ceilings.
    for (const auto* bad_tok : {"", "not-a-jwt", "a.b.c.d", "a.b.c"}) {
        auto vo = verify_options(secret);
        vo.token_ = bad_tok;
        vo.leeway_ = std::chrono::seconds{-1};
        EXPECT_THROW((void)ruvia::verify_jwt(vo), std::invalid_argument);
        vo.leeway_ = std::chrono::seconds{0};
        vo.expiration_claim_ = static_cast<jwt_expiration_claim_policy>(0xFF);
        EXPECT_THROW((void)ruvia::verify_jwt(vo), std::invalid_argument);
        vo.expiration_claim_ = jwt_expiration_claim_policy::require;
        vo.key_ = jwt_verifier::hmac(static_cast<hmac_digest>(0xFF), secret);
        EXPECT_THROW((void)ruvia::verify_jwt(vo), std::invalid_argument);
        vo.key_ = jwt_verifier::asymmetric(static_cast<ruvia::asymmetric_signature_algorithm>(0xFF), "pem");
        EXPECT_THROW((void)ruvia::verify_jwt(vo), std::invalid_argument);
        for (const auto alg : {hmac_digest::sha256, hmac_digest::sha384, hmac_digest::sha512}) {
            vo.key_ = jwt_verifier::hmac(alg, "short");
            EXPECT_THROW((void)ruvia::verify_jwt(vo), std::invalid_argument);
        }
    }

    auto exact = verify_options(secret);
    exact.token_ = tok;
    exact.max_token_bytes_ = tok.size();
    EXPECT_TRUE(ruvia::verify_jwt(exact).has_value() && ruvia::decode_jwt_unverified(tok, tok.size()).has_value());
    exact.max_token_bytes_ = tok.size() - 1;
    EXPECT_EQ(jwt_failure(ruvia::verify_jwt(exact)), jwt_error_code::malformed_token);
    EXPECT_EQ(jwt_failure(ruvia::decode_jwt_unverified(tok, tok.size() - 1)), jwt_error_code::malformed_token);
    exact.max_token_bytes_ = 0;
    EXPECT_THROW((void)ruvia::verify_jwt(exact), std::invalid_argument);
    EXPECT_THROW((void)ruvia::decode_jwt_unverified(tok, 0), std::invalid_argument);

    const std::string huge(ruvia::default_max_jwt_token_bytes, 'x');
    const std::array<jwt_claim_view, 1> hc{{{"blob", huge}}};
    auto hso = sign_options(secret);
    hso.claims_ = hc;
    EXPECT_EQ(jwt_failure(verify_token(sign(hso), verify_options(secret))), jwt_error_code::malformed_token);

    const std::string huge_kid(ruvia::max_jwt_header_bytes, 'x');
    EXPECT_THROW((void)sign_jwt({.key_ = jwt_signing_key::hs256(secret), .key_id_ = huge_kid, .subject_ = "u1"}), std::invalid_argument);
    const std::string big_hdr_tok = wire_base64url(R"({"alg":"HS256","kid":")" + std::string(ruvia::max_jwt_header_bytes + 64, 'a') + R"("})") + "." + wire_base64url(R"({"exp":4102444800})") + "." + std::string(43, 'A');
    EXPECT_EQ(jwt_failure(ruvia::verify_jwt({.token_ = big_hdr_tok, .key_ = jwt_verifier::hs256(secret), .max_token_bytes_ = 65536})), jwt_error_code::invalid_header);
}

TEST(Ruvia, jwt_time_claims_numeric_dates_leeway_and_large_offsets) {
    using namespace std::chrono;
    using sys_clock = system_clock;

    // 1. exp/nbf enforcement, leeway, negative offsets, and monotonic signing timestamps.
    auto no_exp = sign_options(secret);
    no_exp.expires_in_ = std::nullopt;
    const auto tok_no_exp = sign(no_exp);
    EXPECT_EQ(jwt_failure(verify_token(tok_no_exp, verify_options(secret))), jwt_error_code::missing_claim);
    auto allow_no_exp = verify_options(secret);
    allow_no_exp.expiration_claim_ = jwt_expiration_claim_policy::allow_missing;
    EXPECT_EQ(verify_sub(tok_no_exp, allow_no_exp), "user-1");

    auto exp_now = sign_options(secret);
    exp_now.expires_in_ = seconds(0);
    EXPECT_EQ(jwt_failure(verify_token(sign(exp_now), verify_options(secret))), jwt_error_code::expired);
    EXPECT_EQ(jwt_failure(verify_token(signed_payload(secret, R"({"sub":"u","exp":1})"), verify_options(secret))), jwt_error_code::expired);

    const auto now_s = duration_cast<seconds>(sys_clock::now().time_since_epoch()).count();
    const auto recent_exp = signed_payload(secret, R"({"sub":"u","exp":)" + std::to_string(now_s - 10) + "}");
    EXPECT_EQ(jwt_failure(verify_token(recent_exp, verify_options(secret))), jwt_error_code::expired);
    auto lenient = verify_options(secret);
    lenient.leeway_ = seconds{7200};
    EXPECT_EQ(verify_sub(recent_exp, lenient), "u");

    auto fut = sign_options(secret);
    fut.not_before_delay_ = seconds{3600};
    const auto tok_fut = sign(fut);
    EXPECT_EQ(jwt_failure(verify_token(tok_fut, verify_options(secret))), jwt_error_code::not_yet_valid);
    EXPECT_EQ(verify_sub(tok_fut, lenient), "user-1");

    const auto t0 = sys_clock::now();
    auto timed = sign_options(secret);
    timed.not_before_delay_ = seconds(1);
    timed.expires_in_ = seconds(2);
    const auto t_tok = sign(timed);
    const auto t1 = sys_clock::now();
    const auto tp = decode_unv(t_tok).value();
    const auto nbf_tp = tp.not_before()->to_time_point(), exp_tp = tp.expires_at()->to_time_point();
    ASSERT_TRUE(nbf_tp && exp_tp);
    EXPECT_TRUE(*nbf_tp >= t0 + seconds(1) && *nbf_tp < t1 + seconds(2) && *exp_tp >= t0 + seconds(2) && *exp_tp < t1 + seconds(3) && *exp_tp > *nbf_tp);
    timed.not_before_delay_ = seconds(0);
    const auto imm_p = decode_unv(sign(timed)).value();
    EXPECT_LE(*imm_p.not_before()->to_time_point(), sys_clock::now());

    auto neg = sign_options(secret);
    neg.expires_in_ = seconds(-1);
    EXPECT_THROW((void)sign_jwt(neg), std::invalid_argument);
    neg = sign_options(secret);
    neg.not_before_delay_ = seconds(-1);
    EXPECT_THROW((void)sign_jwt(neg), std::invalid_argument);

    // 2. Extreme/fractional epochs & large leeway without host-clock saturation.
    EXPECT_EQ(verify_sub(signed_payload(secret, R"({"sub":"u","exp":9223372036854775807})"), verify_options(secret)), "u");
    EXPECT_EQ(jwt_failure(verify_token(signed_payload(secret, R"({"sub":"u","nbf":99999999999})"), allow_no_exp)), jwt_error_code::not_yet_valid);
    const auto frac = verify_token(signed_payload(secret, R"({"sub":"u","iat":1.5,"exp":4102444800.5})"), verify_options(secret)).value();
    EXPECT_TRUE(frac.issued_at() && frac.issued_at()->text() == "1.5" && frac.issued_at()->to_time_point()->time_since_epoch() == milliseconds(1500));

    auto huge_lw = allow_no_exp;
    huge_lw.leeway_ = seconds{2000000000000LL};
    for (const auto* d : {"999999999999999", "1e999999999999999999999999999999"}) {
        EXPECT_EQ(jwt_failure(verify_token(signed_payload(secret, std::string(R"({"nbf":)") + d + "}"), huge_lw)), jwt_error_code::not_yet_valid);
    }
    for (const auto* d : {"-999999999999999", "-1e999999999999999999999999999999"}) {
        EXPECT_EQ(jwt_failure(verify_token(signed_payload(secret, std::string(R"({"exp":)") + d + "}"), huge_lw)), jwt_error_code::expired);
    }
    EXPECT_EQ(verify_sub(signed_payload(secret, R"({"sub":"covered","nbf":1000000000000,"exp":-1000000000000})"), huge_lw), "covered");

    // 3. Exact JSON numeric date text preservation, conversion boundaries, subticks, and large signing offsets.
    constexpr std::pair<std::string_view, std::optional<milliseconds>> date_cases[]{
        {"0", milliseconds(0)}, {"-0", milliseconds(0)}, {"-0.000e+999999999999999999999999999999", milliseconds(0)}, {"0e-999999999999999999999999999999", milliseconds(0)}, {"1.5", milliseconds(1500)}, {"-1.5", milliseconds(-1500)}, {"-0.5", milliseconds(-500)}, {"15e-1", milliseconds(1500)}, {"1.500000000000000000000000000000000000000000000000", milliseconds(1500)}, {"1e999999999999999999999999999999", std::nullopt}, {"-1e999999999999999999999999999999", std::nullopt}, {"1e309", std::nullopt}, {"-1e309", std::nullopt}, {"1e-4000", std::nullopt}, {"-1e-4000", std::nullopt}, {"1e-999999999999999999999999999999", std::nullopt}, {"1.000000000000000000000000000000000000000000000001", std::nullopt}, {"-1.000000000000000000000000000000000000000000000001", std::nullopt}, {"999999999999999", std::nullopt}, {"-999999999999999", std::nullopt}
    };
    for (const auto& [txt, exact] : date_cases) {
        const auto p = verify_token(signed_payload(secret, R"({"iat":)" + std::string(txt) + "}"), allow_no_exp).value();
        ASSERT_TRUE(!p.expires_at() && !p.not_before() && p.issued_at());
        const auto conv = p.issued_at()->to_time_point();
        EXPECT_TRUE(p.issued_at()->text() == txt && conv.has_value() == exact.has_value() && (!conv || *conv == sys_clock::time_point(*exact))) << txt;
    }
    for (const auto& mag : {"1" + std::string(300, '0') + "e-300", "0." + std::string(300, '0') + "1e301"}) {
        for (const bool neg_flag : {false, true}) {
            const auto p = decode_unv(signed_payload(secret, R"({"iat":)" + std::string(neg_flag ? "-" : "") + mag + "}")).value();
            EXPECT_EQ(p.issued_at()->to_time_point(), sys_clock::time_point(seconds(neg_flag ? -1 : 1)));
        }
    }
    const auto places = host_tick_decimal_places();
    const auto exp_str = "e-" + std::to_string(places);
    for (const auto ep : {sys_clock::time_point::min(), sys_clock::time_point::max(), sys_clock::time_point(sys_clock::duration(-1)), sys_clock::time_point(sys_clock::duration(1))}) {
        const auto d = std::to_string(ep.time_since_epoch().count()) + exp_str;
        const auto p = decode_unv(signed_payload(secret, R"({"iat":)" + d + "}")).value();
        EXPECT_TRUE(p.issued_at()->text() == d && p.issued_at()->to_time_point() == ep);
    }
    const auto max_t = static_cast<std::uint64_t>(sys_clock::time_point::max().time_since_epoch().count());
    const auto min_m = std::uint64_t{0} - static_cast<std::uint64_t>(sys_clock::time_point::min().time_since_epoch().count());
    for (const auto& d : {std::to_string(max_t + 1) + exp_str, "-" + std::to_string(min_m + 1) + exp_str, "1e-" + std::to_string(places + 1), "-1e-" + std::to_string(places + 1)}) {
        const auto oob = decode_unv(signed_payload(secret, R"({"iat":)" + d + "}")).value();
        EXPECT_FALSE(oob.issued_at()->to_time_point().has_value());
    }

    for (const auto off : {duration_cast<seconds>(sys_clock::duration::max()) + 1s, seconds::max()}) {
        auto so = sign_options(secret);
        so.expires_in_ = off;
        so.not_before_delay_ = off;
        const auto b = sys_clock::now();
        const auto t = sign(so);
        const auto a = sys_clock::now();
        const auto p = decode_unv(t).value();
        const auto lo = static_cast<std::uint64_t>(ceil<seconds>(b.time_since_epoch()).count()) + static_cast<std::uint64_t>(off.count());
        const auto hi = static_cast<std::uint64_t>(ceil<seconds>(a.time_since_epoch()).count()) + static_cast<std::uint64_t>(off.count());
        for (const auto* d : {p.expires_at(), p.not_before()}) {
            std::uint64_t val = 0;
            const auto r = std::from_chars(d->text().data(), d->text().data() + d->text().size(), val);
            EXPECT_TRUE(r.ec == std::errc{} && r.ptr == d->text().data() + d->text().size() && val >= lo && val <= hi && !d->to_time_point().has_value());
        }
        EXPECT_EQ(jwt_failure(verify_token(t, verify_options(secret))), jwt_error_code::not_yet_valid);
        so.not_before_delay_ = std::nullopt;
        EXPECT_EQ(verify_sub(sign(so), verify_options(secret)), "user-1");
    }
}

TEST(Ruvia, jwt_string_or_uri_checks_decoded_claims_without_normalizing_them) {
    const std::array<ruvia::borrowed_text, 2> audiences{"api team", "custom://user@[::1]:9000/a%2Fb?q#part"};
    const auto token = sign_jwt({.key_ = jwt_signing_key::hs256(secret), .issuer_ = "HTTPS://Example.org", .subject_ = "urn:example:user:42", .audiences_ = audiences, .id_ = "id: not a URI"});
    auto options = verify_options(secret);
    options.issuer_ = "HTTPS://Example.org";
    options.audience_ = audiences[1];
    const auto verified = verify_token(token, options);
    ASSERT_TRUE(verified.has_value());
    EXPECT_EQ(verified->subject(), "urn:example:user:42");
    EXPECT_EQ(verified->id(), "id: not a URI");
    options.issuer_ = "https://Example.org";
    EXPECT_EQ(jwt_failure(verify_token(token, options)), jwt_error_code::claim_mismatch);

    const std::array<ruvia::borrowed_text, 2> bad_audiences{"api", "urn:bad%2"};
    EXPECT_THROW((void)sign_jwt({.key_ = jwt_signing_key::hs256(secret), .issuer_ = "bad scheme:value"}), std::invalid_argument);
    EXPECT_THROW((void)sign_jwt({.key_ = jwt_signing_key::hs256(secret), .subject_ = "/relative:name"}), std::invalid_argument);
    EXPECT_THROW((void)sign_jwt({.key_ = jwt_signing_key::hs256(secret), .audience_ = "x://host:abc"}), std::invalid_argument);
    EXPECT_THROW((void)sign_jwt({.key_ = jwt_signing_key::hs256(secret), .audiences_ = bad_audiences}), std::invalid_argument);
    for (const auto* payload : {R"({"iss":"bad scheme\u003avalue"})", R"({"sub":"/relative:name"})", R"({"aud":"x://host:abc"})", R"({"aud":["api","urn:bad%2"]})"}) {
        const auto invalid = signed_payload(secret, payload);
        EXPECT_EQ(jwt_failure(decode_unv(invalid)), jwt_error_code::invalid_payload);
        EXPECT_EQ(jwt_failure(verify_token(invalid, verify_options(secret))), jwt_error_code::invalid_payload);
    }
}

TEST(Ruvia, jwt_registered_claims_audiences_and_bearer_extraction) {
    auto so = sign_options(secret);
    so.audience_ = "api";
    const auto tok = sign(so);
    auto ok = verify_options(secret);
    ok.issuer_ = "ruvia";
    ok.audience_ = "api";
    const auto ok_p = verify_token(tok, ok).value();
    EXPECT_EQ(ok_p.audience(), "api");
    ok.issuer_ = "evil";
    EXPECT_EQ(jwt_failure(verify_token(tok, ok)), jwt_error_code::claim_mismatch);
    EXPECT_EQ(jwt_failure(verify_token(tok, verify_options(secret))), jwt_error_code::claim_mismatch);
    auto bad_aud = verify_options(secret);
    bad_aud.audience_ = "other";
    EXPECT_EQ(jwt_failure(verify_token(tok, bad_aud)), jwt_error_code::claim_mismatch);
    const auto un_p = verify_token(sign(sign_options(secret)), verify_options(secret)).value();
    EXPECT_TRUE(un_p.audience().empty());

    // RFC 7519 §4.1.3 audience array & single-string forms.
    const auto multi = signed_payload(secret, R"({"sub":"u","exp":4102444800,"aud":["api","web"]})");
    const auto spaced = signed_payload(secret, R"({"sub":"u","exp":4102444800,"aud":[ "api" , "web" ]})");
    const auto escaped = signed_payload(secret, R"({"sub":"u","exp":4102444800,"aud":["a\"b"]})");
    auto for_web = verify_options(secret);
    for_web.audience_ = "web";
    auto for_mob = verify_options(secret);
    for_mob.audience_ = "mobile";
    auto for_esc = verify_options(secret);
    for_esc.audience_ = "a\"b";
    const auto pm = verify_token(multi, for_web).value(), ps = verify_token(spaced, for_web).value(), pe = verify_token(escaped, for_esc).value();
    EXPECT_TRUE(pm.has_audience("web") && ps.has_audience("web") && pe.has_audience("a\"b"));
    EXPECT_EQ(jwt_failure(verify_token(multi, for_mob)), jwt_error_code::claim_mismatch);
    EXPECT_EQ(jwt_failure(verify_token(multi, verify_options(secret))), jwt_error_code::claim_mismatch);
    const auto dec = ruvia::decode_jwt_unverified(multi).value();
    EXPECT_TRUE(dec.audience() == "api" && dec.has_audience("api") && dec.has_audience("web") && !dec.has_audience("mobile"));
    for (const auto* bad : {R"({"sub":"u","exp":4102444800,"aud":[]})", R"({"sub":"u","exp":4102444800,"aud":[1]})", R"({"sub":"u","exp":4102444800,"aud":["api",2]})"}) {
        auto wa = verify_options(secret);
        wa.audience_ = "api";
        EXPECT_EQ(jwt_failure(verify_token(signed_payload(secret, bad), wa)), jwt_error_code::invalid_payload);
    }

    // extract_bearer_token (RFC 6750 §2.1).
    for (const auto& [in, exp] : {std::pair{"Bearer abc.def.ghi", "abc.def.ghi"}, std::pair{"Bearer    abc.def.ghi", "abc.def.ghi"}, std::pair{"bearer xyz", "xyz"}, std::pair{"Bearer aZ09-._~+/==", "aZ09-._~+/=="}}) {
        EXPECT_EQ(extract_bearer_token(in), exp) << in;
    }
    for (const auto* bad : {"Basic abc", "Bearer", "Bearer    ", "Bearer\tabc", "Bearer abc def", "Bearer a,b", "Bearer =abc", "Bearer ab=c", "Bearer a\"b", "Bearer a\tb", "Bearer abc ", "Bearer ===", "Bearer a;b"}) {
        EXPECT_FALSE(extract_bearer_token(bad).has_value()) << bad;
    }
}

namespace jwt_model_test {

enum class account_tier : std::uint8_t { free,
    pro,
    enterprise };
RUVIA_ENUM(account_tier, RUVIA_ENUM_VALUE(account_tier::free, "free"), RUVIA_ENUM_VALUE(account_tier::pro, "pro"), RUVIA_ENUM_VALUE(account_tier::enterprise, "enterprise"));
RUVIA_MODEL(jwt_custom_claims_model, ruvia::validated, RUVIA_REQUIRED_FIELD(tenant_id, ruvia::uuid), RUVIA_REQUIRED_FIELD(tier, account_tier), RUVIA_REQUIRED_FIELD(quota, std::int64_t), RUVIA_OPTIONAL_FIELD(staff, bool, RUVIA_DEFAULT_VALUE(false)), RUVIA_OPTIONAL_FIELD(scopes, ruvia::model_array<std::string>), RUVIA_OPTIONAL_FIELD(policy, std::string, RUVIA_RAW_JSON));
void validate(const jwt_custom_claims_model& m, ruvia::validator& v) {
    v.field<"quota">(m).min(1, "positive");
}
RUVIA_MODEL(jwt_reserved_claim_model, RUVIA_REQUIRED_FIELD(sub, std::string));

}  // namespace jwt_model_test

TEST(Ruvia, jwt_typed_model_claims_strict_unknown_fields_and_move_assignment) {
    using namespace jwt_model_test;
    const ruvia::uuid ta("018f3b5c-7d8e-7000-8000-112233445566"), tb("018f3b5c-7d8e-7000-8000-aabbccddeeff");
    jwt_custom_claims_model ca, cb, bad_q;
    ca.set<"tenant_id">(ta).set<"tier">(account_tier::enterprise).set<"quota">(5000).set<"staff">(true);
    ca.ensure<"scopes">().emplace_back("read:all");
    ca.set<"policy">(R"({"region":["eu","us"]})");
    const std::string long_scope = "write:billing:" + std::string(1280, 'x');
    ca.ensure<"scopes">().emplace_back(long_scope);

    // Sign with all 7 RFC 7519 registered claims & verify in strict mode.
    const auto tok_a = ruvia::sign_jwt_claims(ca, {.key_ = jwt_signing_key::hs256(secret), .issuer_ = "ruvia-auth", .subject_ = "user-42", .audience_ = "api", .id_ = "jti-001", .expires_in_ = std::chrono::hours(1), .not_before_delay_ = std::chrono::seconds(0)});
    auto va = ruvia::verify_jwt_claims<jwt_custom_claims_model>({.token_ = tok_a, .key_ = jwt_verifier::hs256(secret), .issuer_ = "ruvia-auth", .subject_ = "user-42", .audience_ = "api"}, {.limits_ = {.reject_unknown_fields_ = true}});
    ASSERT_TRUE(va.has_value());
    EXPECT_TRUE(va->payload().issuer() == "ruvia-auth" && va->payload().subject() == "user-42" && va->payload().audience() == "api" && va->payload().id() == "jti-001" && va->payload().expires_at() && va->payload().not_before() && va->payload().issued_at());
    EXPECT_TRUE(va->claims().get<"tenant_id">() == ta && va->claims().get<"tier">() == account_tier::enterprise && va->claims().get<"quota">() == 5000 && va->claims().get<"staff">());
    ASSERT_TRUE(va->claims().has_value<"scopes">() && va->claims().get<"scopes">().size() == 2U);
    ASSERT_TRUE(va->claims().has_value<"policy">());
    EXPECT_EQ(va->claims().get<"policy">(), R"({"region":["eu","us"]})");
    EXPECT_TRUE(va->claims().get<"scopes">()[0] == "read:all" && va->claims().get<"scopes">()[1] == long_scope);

    // Move assignment on jwt_claims_value<M>.
    cb.set<"tenant_id">(tb).set<"tier">(account_tier::pro).set<"quota">(900);
    const auto tok_b = ruvia::sign_jwt_claims(cb, {.key_ = jwt_signing_key::hs256(secret), .subject_ = "sub-b"});
    auto vb = ruvia::verify_jwt_claims<jwt_custom_claims_model>({.token_ = tok_b, .key_ = jwt_verifier::hs256(secret)}, {.limits_ = {.reject_unknown_fields_ = true}});
    ASSERT_TRUE(vb.has_value());
    auto assigned = std::move(*va);
    assigned = std::move(*vb);
    EXPECT_TRUE(assigned.payload().subject() == "sub-b" && assigned.claims().get<"tenant_id">() == tb && assigned.claims().get<"quota">() == 900);

    // Reserved claim conflict, missing custom claims, validation rule failure, and strict rogue field rejection + take_issues().
    jwt_reserved_claim_model res_m;
    res_m.set<"sub">("conflict");
    EXPECT_THROW((void)ruvia::sign_jwt_claims(res_m, {.key_ = jwt_signing_key::hs256(secret)}), std::invalid_argument);
    const auto plain_t = sign(sign_options(secret));
    EXPECT_EQ(jwt_failure(ruvia::verify_jwt_claims<jwt_custom_claims_model>({.token_ = plain_t, .key_ = jwt_verifier::hs256(secret)})), jwt_error_code::missing_claim);
    bad_q.set<"tenant_id">(ta).set<"tier">(account_tier::free).set<"quota">(0);
    const auto bad_q_tok = ruvia::sign_jwt_claims(bad_q, {.key_ = jwt_signing_key::hs256(secret)});
    EXPECT_EQ(jwt_failure(ruvia::verify_jwt_claims<jwt_custom_claims_model>({.token_ = bad_q_tok, .key_ = jwt_verifier::hs256(secret)})), jwt_error_code::invalid_payload);

    const auto rogue = signed_payload(secret, R"({"iss":"ruvia-auth","sub":"u","aud":["api","other"],"exp":4102444800,"nbf":0,"iat":1700000000,"jti":"j","tenant_id":"018f3b5c-7d8e-7000-8000-112233445566","tier":"pro","quota":50,"rogue":1})");
    EXPECT_TRUE(ruvia::verify_jwt_claims<jwt_custom_claims_model>({.token_ = rogue, .key_ = jwt_verifier::hs256(secret), .audience_ = "api"}).has_value());
    auto strict = ruvia::verify_jwt_claims<jwt_custom_claims_model>({.token_ = rogue, .key_ = jwt_verifier::hs256(secret), .audience_ = "api"}, {.limits_ = {.reject_unknown_fields_ = true}});
    ASSERT_FALSE(strict.has_value());
    EXPECT_TRUE(strict.error().code() == jwt_error_code::invalid_payload && strict.error().issues().size() == 1U && strict.error().issues()[0].field() == "rogue" && strict.error().issues()[0].code() == "unknown_field");
    const auto taken = std::move(strict.error()).take_issues();
    EXPECT_TRUE(taken.size() == 1U && taken[0].field() == "rogue" && strict.error().issues().empty());
}

TEST(Ruvia, jwt_asymmetric_key_set_routing_and_algorithm_confusion_defense) {
    const auto rsa1 = export_jwt_keypair(EVP_RSA_gen(2048)), rsa2 = export_jwt_keypair(EVP_RSA_gen(2048));
    const auto ec1 = export_jwt_keypair(EVP_EC_gen("P-256")), ec2 = export_jwt_keypair(EVP_EC_gen("P-256"));
    const auto ed1 = export_jwt_keypair(EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519")), ed2 = export_jwt_keypair(EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519"));

    for (const auto& [alg, name, k1, k2] : {std::tuple{ruvia::asymmetric_signature_algorithm::rs256, "RS256", &rsa1, &rsa2}, std::tuple{ruvia::asymmetric_signature_algorithm::es256, "ES256", &ec1, &ec2}, std::tuple{ruvia::asymmetric_signature_algorithm::eddsa, "EdDSA", &ed1, &ed2}}) {
        const auto tok = sign_jwt({.key_ = jwt_signing_key::asymmetric(alg, k1->priv_), .key_id_ = "k-primary", .issuer_ = "ruvia-asym", .subject_ = "user-asym"});
        const auto ok = ruvia::verify_jwt({.token_ = tok, .key_ = jwt_verifier::asymmetric(alg, k1->pub_), .issuer_ = "ruvia-asym"});
        ASSERT_TRUE(ok.has_value()) << name;
        EXPECT_TRUE(ok->subject() == "user-asym" && ok->algorithm() == name && ok->key_id() == "k-primary");
        for (const auto pos : {tok.find('.') + 2, tok.rfind('.') + 2}) {
            std::string bad = tok;
            bad[pos] = bad[pos] == 'A' ? 'B' : 'A';
            EXPECT_EQ(jwt_failure(ruvia::verify_jwt({.token_ = bad, .key_ = jwt_verifier::asymmetric(alg, k1->pub_)})), jwt_error_code::signature_mismatch);
        }
        EXPECT_EQ(jwt_failure(ruvia::verify_jwt({.token_ = tok, .key_ = jwt_verifier::asymmetric(alg, k2->pub_)})), jwt_error_code::signature_mismatch);
    }
    const auto weak_rsa = export_jwt_keypair(EVP_RSA_gen(1024));
    EXPECT_THROW((void)sign_jwt({.key_ = jwt_signing_key::rs256(weak_rsa.priv_), .subject_ = "u"}), std::invalid_argument);

    // Multi-audience signing & verification.
    const std::array<ruvia::borrowed_text, 2> sign_auds{"api-primary", "api-billing"};
    const std::array<ruvia::borrowed_text, 2> verify_auds{"api-other", "api-billing"};
    const std::array<ruvia::borrowed_text, 1> miss_auds{"api-unrelated"};
    const auto multi_tok = sign_jwt({.key_ = jwt_signing_key::hs256(secret), .subject_ = "u-aud", .audiences_ = sign_auds});
    const auto multi_ok = ruvia::verify_jwt({.token_ = multi_tok, .key_ = jwt_verifier::hs256(secret), .audiences_ = verify_auds});
    ASSERT_TRUE(multi_ok.has_value());
    EXPECT_TRUE(multi_ok->audiences().size() == 2U && multi_ok->has_audience("api-primary") && multi_ok->has_audience("api-billing"));
    const auto multi_miss = ruvia::verify_jwt({.token_ = multi_tok, .key_ = jwt_verifier::hs256(secret), .audiences_ = miss_auds});
    ASSERT_FALSE(multi_miss.has_value());
    EXPECT_EQ(multi_miss.error(), jwt_error_code::claim_mismatch);
    EXPECT_THROW((void)sign_jwt({.key_ = jwt_signing_key::hs256(secret), .audience_ = "a", .audiences_ = sign_auds}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::verify_jwt({.token_ = multi_tok, .key_ = jwt_verifier::hs256(secret), .audience_ = "a", .audiences_ = verify_auds}), std::invalid_argument);

    // Key-set routing by kid + unknown/missing kid + RS256->HS256 and ES256->RS256 confusion attacks.
    const std::array<jwt_verification_key, 4> ring{{jwt_verification_key::hs256(secret, "hmac-1"), jwt_verification_key::rs256(rsa1.pub_, "rsa-1"), jwt_verification_key::es256(ec1.pub_, "ec-1"), jwt_verification_key::eddsa(ed1.pub_, "ed-1")}};
    for (const auto& [tok, sub, kid] : {
             std::tuple{sign_jwt({.key_ = jwt_signing_key::hs256(secret), .key_id_ = "hmac-1", .subject_ = "s-hmac"}), "s-hmac", "hmac-1"},
             std::tuple{sign_jwt({.key_ = jwt_signing_key::rs256(rsa1.priv_), .key_id_ = "rsa-1", .subject_ = "s-rsa"}), "s-rsa", "rsa-1"},
             std::tuple{sign_jwt({.key_ = jwt_signing_key::es256(ec1.priv_), .key_id_ = "ec-1", .subject_ = "s-ec"}), "s-ec", "ec-1"},
             std::tuple{sign_jwt({.key_ = jwt_signing_key::eddsa(ed1.priv_), .key_id_ = "ed-1", .subject_ = "s-ed"}), "s-ed", "ed-1"},
         }) {
        const auto v = ruvia::verify_jwt({.token_ = tok, .key_ = jwt_verifier::key_set(ring)});
        ASSERT_TRUE(v.has_value()) << kid;
        EXPECT_TRUE(v->subject() == sub && v->key_id() == kid);
    }
    const auto no_kid_t = sign_jwt({.key_ = jwt_signing_key::rs256(rsa1.priv_), .subject_ = "u"});
    const auto unk_kid_t = sign_jwt({.key_ = jwt_signing_key::rs256(rsa1.priv_), .key_id_ = "unknown", .subject_ = "u"});
    EXPECT_EQ(jwt_failure(ruvia::verify_jwt({.token_ = no_kid_t, .key_ = jwt_verifier::key_set(ring)})), jwt_error_code::unknown_key_id);
    EXPECT_EQ(jwt_failure(ruvia::verify_jwt({.token_ = unk_kid_t, .key_ = jwt_verifier::key_set(ring)})), jwt_error_code::unknown_key_id);

    const auto forged_hs = sign_jwt({.key_ = jwt_signing_key::hs256(rsa1.pub_), .key_id_ = "rsa-1", .subject_ = "admin"});
    EXPECT_EQ(jwt_failure(ruvia::verify_jwt({.token_ = forged_hs, .key_ = jwt_verifier::key_set(ring)})), jwt_error_code::algorithm_mismatch);
    EXPECT_EQ(jwt_failure(ruvia::verify_jwt({.token_ = forged_hs, .key_ = jwt_verifier::rs256(rsa1.pub_)})), jwt_error_code::signature_mismatch);
    const auto forged_ec = sign_jwt({.key_ = jwt_signing_key::es256(ec1.priv_), .key_id_ = "rsa-1", .subject_ = "admin"});
    EXPECT_EQ(jwt_failure(ruvia::verify_jwt({.token_ = forged_ec, .key_ = jwt_verifier::key_set(ring)})), jwt_error_code::algorithm_mismatch);
}
