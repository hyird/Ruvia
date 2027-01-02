#include "ruvia/crypto.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>

#include <gtest/gtest.h>
#include <openssl/bio.h>
#include <openssl/crypto.h>
#include <openssl/ec.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>

#include "ruvia/cookie_signing.h"
#include "ruvia/http_protocol.h"
#include "ruvia/session.h"

namespace {

struct pem_keypair final {
    std::string priv_, pub_;
};

[[nodiscard]] pem_keypair export_pem(EVP_PKEY* raw) {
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

TEST(Ruvia, crypto_sha256_hmac_ct_eq_random_and_provider_error_cleanup) {
    // 1. SHA-256 vectors, streaming, state guards, reset/reuse, u64_le.
    const ruvia::sha256_digest abc_exp{std::byte{0xba}, std::byte{0x78}, std::byte{0x16}, std::byte{0xbf}, std::byte{0x8f}, std::byte{0x01}, std::byte{0xcf}, std::byte{0xea}, std::byte{0x41}, std::byte{0x41}, std::byte{0x40}, std::byte{0xde}, std::byte{0x5d}, std::byte{0xae}, std::byte{0x22}, std::byte{0x23}, std::byte{0xb0}, std::byte{0x03}, std::byte{0x61}, std::byte{0xa3}, std::byte{0x96}, std::byte{0x17}, std::byte{0x7a}, std::byte{0x9c}, std::byte{0xb4}, std::byte{0x10}, std::byte{0xff}, std::byte{0x61}, std::byte{0xf2}, std::byte{0x00}, std::byte{0x15}, std::byte{0xad}};
    EXPECT_EQ(ruvia::sha256_of("abc"), abc_exp);
    ruvia::sha256 h;
    h.update("a");
    h.update(ruvia::byte_view{});
    h.update("bc");
    EXPECT_EQ(h.finish(), abc_exp);
    EXPECT_THROW(h.update("x"), std::logic_error);
    EXPECT_THROW(h.update_u64_le(1), std::logic_error);
    EXPECT_THROW((void)h.finish(), std::logic_error);

    h.reset();
    h.update("def");
    EXPECT_EQ(h.finish(), ruvia::sha256_of("def"));
    h.reset();
    const std::string src(2048, '\0');
    h.update(std::string_view(src).substr(0, 511));
    h.update(std::string_view(src).substr(511, 2));
    h.update(std::string_view(src).substr(513));
    ruvia::sha256_digest oneshot{};
    ASSERT_TRUE(ruvia::compute_sha256(ruvia::as_bytes(src), oneshot));
    EXPECT_EQ(h.finish(), oneshot);
    EXPECT_THROW(h.update("tail"), std::logic_error);

    h.reset();
    h.update_u64_le(0x0102030405060708ULL);
    EXPECT_EQ(h.finish(), ruvia::sha256_of(std::string_view("\x08\x07\x06\x05\x04\x03\x02\x01", 8)));

    // 2. HMAC-SHA256 RFC 4231, constant-time equality, random bytes.
    const std::string key(20, '\x0b');
    const std::array<std::byte, 32> hmac_exp{std::byte{0xb0}, std::byte{0x34}, std::byte{0x4c}, std::byte{0x61}, std::byte{0xd8}, std::byte{0xdb}, std::byte{0x38}, std::byte{0x53}, std::byte{0x5c}, std::byte{0xa8}, std::byte{0xaf}, std::byte{0xce}, std::byte{0xaf}, std::byte{0x0b}, std::byte{0xf1}, std::byte{0x2b}, std::byte{0x88}, std::byte{0x1d}, std::byte{0xc2}, std::byte{0x00}, std::byte{0xc9}, std::byte{0x83}, std::byte{0x3d}, std::byte{0xa7}, std::byte{0x26}, std::byte{0xe9}, std::byte{0x37}, std::byte{0x6c}, std::byte{0x2e}, std::byte{0x32}, std::byte{0xcf}, std::byte{0xf7}};
    std::array<std::byte, ruvia::hmac_max_digest_size> out{};
    ASSERT_TRUE(ruvia::compute_hmac(ruvia::hmac_digest::sha256, key, "Hi There", out));
    EXPECT_TRUE(std::equal(hmac_exp.begin(), hmac_exp.end(), out.begin()));
    EXPECT_FALSE(ruvia::compute_hmac(ruvia::hmac_digest::sha256, key, "Hi There", std::span(out).first(31)));
    EXPECT_FALSE(ruvia::compute_hmac(static_cast<ruvia::hmac_digest>(255), key, "Hi There", out));

    const std::string_view bin("a\0b", 3);
    EXPECT_TRUE(ruvia::constant_time_bytes_equal(ruvia::byte_view{}, ruvia::byte_view{}) && ruvia::constant_time_bytes_equal(bin, bin) && !ruvia::constant_time_bytes_equal(bin, std::string_view("a\0c", 3)) && !ruvia::constant_time_bytes_equal(bin, "a"));
    std::array<std::byte, 32> rnd{};
    EXPECT_TRUE(ruvia::fill_random_bytes(ruvia::mutable_byte_view{}) && ruvia::fill_random_bytes(rnd));

    // 3. Unavailable OpenSSL provider leaves error queue clean.
    const std::unique_ptr<OSSL_LIB_CTX, decltype(&OSSL_LIB_CTX_free)> ctx(OSSL_LIB_CTX_new(), &OSSL_LIB_CTX_free);
    ASSERT_TRUE(ctx && EVP_set_default_properties(ctx.get(), "provider=ruvia_unavailable") == 1);
    struct restore_ctx final {
        OSSL_LIB_CTX* prev_;
        ~restore_ctx() {
            (void)OSSL_LIB_CTX_set0_default(prev_);
        }
    };
    const restore_ctx guard{OSSL_LIB_CTX_set0_default(ctx.get())};
    ASSERT_NE(guard.prev_, nullptr);
    ERR_clear_error();
    EXPECT_FALSE(ruvia::compute_sha256(ruvia::as_bytes(std::string_view("abc")), oneshot));
    EXPECT_EQ(ERR_peek_error(), 0UL);
    ruvia::sha256 fail_h;
    EXPECT_THROW(fail_h.update(std::string(1024, 'x')), std::runtime_error);
    EXPECT_EQ(ERR_peek_error(), 0UL);
    ERR_clear_error();
}

TEST(Ruvia, crypto_signed_cookies_and_session_cookie_policy) {
    constexpr std::string_view key_a = "super-secret-cookie-signing-key!";
    constexpr std::string_view key_b = "wrong-secret-cookie-signing-key!";
    const std::string sc = ruvia::sign_cookie_value(key_a, "sid", "payload-123");
    EXPECT_EQ(sc.size(), std::string_view("payload-123").size() + 1 + ruvia::cookie_signature_size);
    EXPECT_EQ(sc.find_first_of("+/="), std::string::npos);
    EXPECT_EQ(ruvia::verify_signed_cookie_value(key_a, "sid", sc), "payload-123");
    EXPECT_EQ(ruvia::verify_signed_cookie_value(key_b, "sid", sc, key_a), "payload-123");
    EXPECT_FALSE(ruvia::verify_signed_cookie_value(key_a, "other", sc).has_value());
    EXPECT_FALSE(ruvia::verify_signed_cookie_value(key_b, "sid", sc).has_value());
    EXPECT_THROW((void)ruvia::verify_signed_cookie_value(key_b, "sid", sc, "too-short"), std::invalid_argument);
    const std::string over_sc(ruvia::max_http_header_bytes + 1, 'x');
    EXPECT_FALSE(ruvia::verify_signed_cookie_value(key_a, "sid", over_sc).has_value());

    const std::string valid_sc = ruvia::sign_cookie_value(key_a, "sid", "val");
    for (const std::size_t len : {std::size_t{0}, std::size_t{1}, std::size_t{16}, ruvia::min_hmac_sha256_secret_bytes - 1}) {
        const std::string short_key(len, 'k');
        EXPECT_THROW((void)ruvia::verify_signed_cookie_value(short_key, "sid", valid_sc), std::invalid_argument);
        EXPECT_THROW((void)ruvia::sign_cookie_value(short_key, "sid", "val"), std::invalid_argument);
    }
    EXPECT_EQ(ruvia::generate_secret_bytes().size(), ruvia::min_hmac_sha256_secret_bytes);
    EXPECT_EQ(ruvia::session_config::generate_secret().size(), ruvia::min_hmac_sha256_secret_bytes);
    EXPECT_THROW((void)ruvia::generate_secret_bytes(0), std::invalid_argument);
    const std::string big_name(ruvia::max_http_header_bytes + 1, 'n');
    for (const std::string_view bad : {std::string_view{}, std::string_view("bad;name"), std::string_view("bad name"), std::string_view("bad=name"), std::string_view(big_name)}) {
        EXPECT_THROW((void)ruvia::verify_signed_cookie_value(key_a, bad, valid_sc), std::invalid_argument);
        EXPECT_THROW((void)ruvia::sign_cookie_value(key_a, bad, "val"), std::invalid_argument);
    }

    const std::string id(48, 'a');
    ruvia::session_cookie_policy pol({.cookie_name_ = "app_sid", .path_ = "/app", .domain_ = "example.com", .secret_ = "0123456789abcdef0123456789abcdef"});
    const std::string wire = pol.format_cookie_value(id);
    EXPECT_TRUE(wire != id && pol.verify_cookie_id(wire) == id && !pol.verify_cookie_id(id).has_value());
    std::string tamp = wire;
    tamp.back() = tamp.back() == 'A' ? 'B' : 'A';
    EXPECT_FALSE(pol.verify_cookie_id(tamp).has_value());
    for (const auto& bad : {std::string{}, std::string(8192, 'a'), std::string(48, 'z') + "." + std::string(43, 'A')}) {
        EXPECT_FALSE(pol.verify_cookie_id(bad).has_value());
    }
    const auto attrs = pol.cookie_attributes(ruvia::http_scheme::https);
    EXPECT_TRUE(attrs.http_only_ == ruvia::cookie_attribute_policy::emit && attrs.secure_ == ruvia::cookie_attribute_policy::emit && attrs.path_.view() == "/app" && attrs.domain_.view() == "example.com");
    const auto del = pol.deletion_cookie_attributes(ruvia::http_scheme::http);
    EXPECT_TRUE((del.max_age_ == std::chrono::seconds{0} || del.expires_ == ruvia::cookie_deletion_expires) && del.secure_ == ruvia::cookie_attribute_policy::omit);

    ruvia::session_cookie_policy long_pol({.cookie_name_ = std::string(1000, 'n'), .secret_ = std::string(1024, 'k')});
    const std::string lwire = long_pol.format_cookie_value(id);
    EXPECT_TRUE(long_pol.verify_cookie_id(lwire) == id && !pol.verify_cookie_id(lwire).has_value());

    ruvia::session_cookie_policy rotated_pol({.cookie_name_ = "app_sid", .secret_ = "fedcba9876543210fedcba9876543210", .previous_secret_ = "0123456789abcdef0123456789abcdef"});
    EXPECT_EQ(rotated_pol.verify_cookie_id(wire), id);
    const std::string new_wire = rotated_pol.format_cookie_value(id);
    EXPECT_NE(new_wire, wire);
    EXPECT_EQ(rotated_pol.verify_cookie_id(new_wire), id);
    EXPECT_THROW((void)ruvia::session_cookie_policy({.previous_secret_ = "0123456789abcdef0123456789abcdef"}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::session_cookie_policy({.secret_ = "0123456789abcdef0123456789abcdef", .previous_secret_ = "short"}), std::invalid_argument);
}

TEST(Ruvia, crypto_asymmetric_sign_verify_and_key_confusion_matrix) {
    using ruvia::as_bytes;
    using ruvia::asymmetric_crypto_error;
    using alg_t = ruvia::asymmetric_signature_algorithm;

    const auto rsa1 = export_pem(EVP_RSA_gen(2048)), rsa2 = export_pem(EVP_RSA_gen(2048));
    const auto ec1 = export_pem(EVP_EC_gen("P-256")), ec2 = export_pem(EVP_EC_gen("P-256"));
    const auto ed1 = export_pem(EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519")), ed2 = export_pem(EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519"));
    const std::string_view msg("asymmetric\0payload-bytes", 24);

    for (const auto& [alg, k1, k2, sz] : {std::tuple{alg_t::rs256, &rsa1, &rsa2, std::size_t{256}}, std::tuple{alg_t::es256, &ec1, &ec2, std::size_t{64}}, std::tuple{alg_t::eddsa, &ed1, &ed2, std::size_t{64}}}) {
        const auto sig = ruvia::sign_asymmetric(alg, k1->priv_, as_bytes(msg));
        ASSERT_EQ(sig.size(), sz);
        EXPECT_TRUE(ruvia::verify_asymmetric(alg, k1->pub_, as_bytes(msg), as_bytes(sig)).has_value());
        const auto esig = ruvia::sign_asymmetric(alg, k1->priv_, ruvia::byte_view{});
        EXPECT_TRUE(ruvia::verify_asymmetric(alg, k1->pub_, ruvia::byte_view{}, as_bytes(esig)).has_value());
        std::string tmsg(msg), tsig(sig);
        tmsg[0] ^= 0x01;
        tsig.back() = static_cast<char>(static_cast<unsigned char>(tsig.back()) ^ 0x01U);
        EXPECT_EQ(ruvia::verify_asymmetric(alg, k1->pub_, as_bytes(tmsg), as_bytes(sig)), tl::unexpected(asymmetric_crypto_error::verification_failed));
        EXPECT_EQ(ruvia::verify_asymmetric(alg, k1->pub_, as_bytes(msg), as_bytes(tsig)), tl::unexpected(asymmetric_crypto_error::verification_failed));
        EXPECT_EQ(ruvia::verify_asymmetric(alg, k2->pub_, as_bytes(msg), as_bytes(sig)), tl::unexpected(asymmetric_crypto_error::verification_failed));
        EXPECT_EQ(ruvia::verify_asymmetric(alg, k1->pub_, as_bytes(msg), ruvia::byte_view{}), tl::unexpected(asymmetric_crypto_error::invalid_signature));
    }

    // Cross-algorithm, P-384, weak 1024-bit RSA, and malformed PEM rejection.
    const std::string d64(64, '\x42'), d256(256, '\x42');
    const auto p384 = export_pem(EVP_EC_gen("P-384")), weak_rsa = export_pem(EVP_RSA_gen(1024));
    for (const auto& [alg, kp] : {std::pair{alg_t::rs256, &ec1}, std::pair{alg_t::rs256, &ed1}, std::pair{alg_t::rs256, &weak_rsa}, std::pair{alg_t::es256, &rsa1}, std::pair{alg_t::es256, &ed1}, std::pair{alg_t::es256, &p384}, std::pair{alg_t::eddsa, &rsa1}, std::pair{alg_t::eddsa, &ec1}}) {
        const auto& dsig = alg == alg_t::rs256 ? d256 : d64;
        EXPECT_THROW((void)ruvia::sign_asymmetric(alg, kp->priv_, as_bytes("msg")), std::invalid_argument);
        EXPECT_THROW((void)ruvia::verify_asymmetric(alg, kp->pub_, as_bytes("msg"), as_bytes(dsig)), std::invalid_argument);
    }
    for (const auto alg : {alg_t::rs256, alg_t::es256, alg_t::eddsa}) {
        const auto& dsig = alg == alg_t::rs256 ? d256 : d64;
        for (const std::string_view bad : {std::string_view{}, std::string_view("not-a-pem"), std::string_view("-----BEGIN PUBLIC KEY-----\ncorrupted\n-----END PUBLIC KEY-----\n")}) {
            EXPECT_THROW((void)ruvia::sign_asymmetric(alg, bad, as_bytes("msg")), std::invalid_argument);
            EXPECT_THROW((void)ruvia::verify_asymmetric(alg, bad, as_bytes("msg"), as_bytes(dsig)), std::invalid_argument);
        }
    }
}
