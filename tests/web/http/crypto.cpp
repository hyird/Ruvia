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

#include <gtest/gtest.h>
#include <openssl/bio.h>
#include <openssl/crypto.h>
#include <openssl/ec.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>

#include "ruvia/http_header.h"
#include "ruvia/http_protocol.h"
#include "ruvia/session.h"

TEST(Ruvia, crypto_sha256_matches_known_vectors_and_streams_beyond_inline_storage) {
    const ruvia::sha256_digest expected{
        std::byte{0xba}, std::byte{0x78}, std::byte{0x16}, std::byte{0xbf}, std::byte{0x8f}, std::byte{0x01}, std::byte{0xcf}, std::byte{0xea},
        std::byte{0x41}, std::byte{0x41}, std::byte{0x40}, std::byte{0xde}, std::byte{0x5d}, std::byte{0xae}, std::byte{0x22}, std::byte{0x23},
        std::byte{0xb0}, std::byte{0x03}, std::byte{0x61}, std::byte{0xa3}, std::byte{0x96}, std::byte{0x17}, std::byte{0x7a}, std::byte{0x9c},
        std::byte{0xb4}, std::byte{0x10}, std::byte{0xff}, std::byte{0x61}, std::byte{0xf2}, std::byte{0x00}, std::byte{0x15}, std::byte{0xad}
    };
    EXPECT_EQ(ruvia::sha256_of("abc"), expected);
    ruvia::sha256 small;
    small.update("a");
    small.update(ruvia::byte_view{});
    small.update("bc");
    EXPECT_EQ(small.finish(), expected);

    const std::string source(2048, '\0');
    ruvia::sha256 streamed;
    streamed.update(std::string_view(source).substr(0, 511));
    streamed.update(std::string_view(source).substr(511, 2));
    streamed.update(std::string_view(source).substr(513));
    ruvia::sha256_digest one_shot;
    ASSERT_TRUE(ruvia::compute_sha256(ruvia::as_bytes(source), one_shot));
    EXPECT_EQ(streamed.finish(), one_shot);
}

TEST(Ruvia, crypto_hmac_matches_rfc4231_and_rejects_short_output) {
    const std::string key(20, '\x0b');
    const std::array<std::byte, 32> expected{
        std::byte{0xb0}, std::byte{0x34}, std::byte{0x4c}, std::byte{0x61}, std::byte{0xd8}, std::byte{0xdb}, std::byte{0x38}, std::byte{0x53},
        std::byte{0x5c}, std::byte{0xa8}, std::byte{0xaf}, std::byte{0xce}, std::byte{0xaf}, std::byte{0x0b}, std::byte{0xf1}, std::byte{0x2b},
        std::byte{0x88}, std::byte{0x1d}, std::byte{0xc2}, std::byte{0x00}, std::byte{0xc9}, std::byte{0x83}, std::byte{0x3d}, std::byte{0xa7},
        std::byte{0x26}, std::byte{0xe9}, std::byte{0x37}, std::byte{0x6c}, std::byte{0x2e}, std::byte{0x32}, std::byte{0xcf}, std::byte{0xf7}
    };
    std::array<std::byte, ruvia::hmac_max_digest_size> output{};
    ASSERT_TRUE(ruvia::compute_hmac(ruvia::hmac_digest::sha256, key, "Hi There", output));
    EXPECT_TRUE(std::equal(expected.begin(), expected.end(), output.begin()));
    EXPECT_FALSE(ruvia::compute_hmac(ruvia::hmac_digest::sha256, key, "Hi There", std::span(output).first(31)));
    EXPECT_FALSE(ruvia::compute_hmac(static_cast<ruvia::hmac_digest>(255), key, "Hi There", output));
}

TEST(Ruvia, crypto_comparison_and_random_bytes_accept_binary_and_empty_input) {
    const std::string_view binary("a\0b", 3);
    EXPECT_TRUE(ruvia::constant_time_bytes_equal(ruvia::byte_view{}, ruvia::byte_view{}));
    EXPECT_TRUE(ruvia::constant_time_bytes_equal(binary, binary));
    EXPECT_FALSE(ruvia::constant_time_bytes_equal(binary, std::string_view("a\0c", 3)));
    EXPECT_FALSE(ruvia::constant_time_bytes_equal(binary, "a"));
    EXPECT_TRUE(ruvia::fill_random_bytes(ruvia::mutable_byte_view{}));
    std::array<std::byte, 32> random{};
    EXPECT_TRUE(ruvia::fill_random_bytes(random));
}

TEST(Ruvia, crypto_sha256_enforces_state_guard_and_supports_reset_reuse) {
    ruvia::sha256 hasher;
    hasher.update("abc");
    const auto first = hasher.finish();
    EXPECT_EQ(first, ruvia::sha256_of("abc"));

    EXPECT_THROW(hasher.update("x"), std::logic_error);
    EXPECT_THROW(hasher.update_u64_le(1), std::logic_error);
    EXPECT_THROW((void)hasher.finish(), std::logic_error);

    hasher.reset();
    hasher.update("def");
    EXPECT_EQ(hasher.finish(), ruvia::sha256_of("def"));

    hasher.reset();
    const std::string large(1024, 'z');
    hasher.update(large);
    EXPECT_EQ(hasher.finish(), ruvia::sha256_of(large));
    EXPECT_THROW(hasher.update("tail"), std::logic_error);

    hasher.reset();
    hasher.update_u64_le(0x0102030405060708ULL);
    const auto le_digest = hasher.finish();
    const std::string expected_le_bytes("\x08\x07\x06\x05\x04\x03\x02\x01", 8);
    EXPECT_EQ(le_digest, ruvia::sha256_of(expected_le_bytes));
}

TEST(Ruvia, crypto_sha256_provider_failure_does_not_leave_openssl_errors) {
    const std::unique_ptr<OSSL_LIB_CTX, decltype(&OSSL_LIB_CTX_free)> context(OSSL_LIB_CTX_new(), &OSSL_LIB_CTX_free);
    ASSERT_TRUE(context);
    ASSERT_EQ(EVP_set_default_properties(context.get(), "provider=ruvia_unavailable"), 1);
    struct restore_default_context final {
        OSSL_LIB_CTX* previous_;
        ~restore_default_context() {
            (void)OSSL_LIB_CTX_set0_default(previous_);
        }
    };
    const restore_default_context restore{OSSL_LIB_CTX_set0_default(context.get())};
    ASSERT_NE(restore.previous_, nullptr);

    ERR_clear_error();
    ruvia::sha256_digest digest{};
    EXPECT_FALSE(ruvia::compute_sha256(ruvia::as_bytes(std::string_view("abc")), digest));
    EXPECT_EQ(ERR_peek_error(), 0UL);
    ERR_clear_error();

    ruvia::sha256 hasher;
    const std::string large(1024, 'x');
    EXPECT_THROW(hasher.update(large), std::runtime_error);
    EXPECT_EQ(ERR_peek_error(), 0UL);
    ERR_clear_error();
}

TEST(Ruvia, crypto_signed_cookie_values_bind_name_and_secret) {
    const std::string signed_cookie = ruvia::sign_cookie_value("super-secret-key", "sid", "payload-123");
    const auto verified = ruvia::verify_signed_cookie_value("super-secret-key", "sid", signed_cookie);
    ASSERT_TRUE(verified.has_value());
    EXPECT_EQ(*verified, "payload-123");
    EXPECT_FALSE(ruvia::verify_signed_cookie_value("super-secret-key", "other_name", signed_cookie).has_value());
    EXPECT_FALSE(ruvia::verify_signed_cookie_value("wrong-key", "sid", signed_cookie).has_value());
}

TEST(Ruvia, session_store_cookie_signing) {
    const std::string valid_id(48, 'a');
    ruvia::session_cookie_policy signed_store({
        .cookie_name_ = "app_sid",
        .path_ = "/app",
        .domain_ = "example.com",
        .secret_ = "0123456789abcdef0123456789abcdef",
    });

    const std::string wire_cookie = signed_store.format_cookie_value(valid_id);
    EXPECT_NE(wire_cookie, valid_id);
    const auto extracted = signed_store.verify_cookie_id(wire_cookie);
    ASSERT_TRUE(extracted.has_value());
    EXPECT_EQ(*extracted, valid_id);

    // Unsigned or tampered values are rejected when secret_ is set.
    EXPECT_FALSE(signed_store.verify_cookie_id(valid_id).has_value());
    std::string tampered = wire_cookie;
    tampered.back() = tampered.back() == 'A' ? 'B' : 'A';
    EXPECT_FALSE(signed_store.verify_cookie_id(tampered).has_value());

    const auto attrs = signed_store.cookie_attributes(ruvia::http_scheme::https);
    EXPECT_EQ(attrs.http_only_, ruvia::cookie_attribute_policy::emit);
    EXPECT_EQ(attrs.secure_, ruvia::cookie_attribute_policy::emit);
    EXPECT_EQ(attrs.path_.view(), "/app");
    EXPECT_EQ(attrs.domain_.view(), "example.com");

    const auto del_attrs = signed_store.deletion_cookie_attributes(ruvia::http_scheme::http);
    EXPECT_TRUE(del_attrs.max_age_ == std::chrono::seconds{0} || del_attrs.expires_ == ruvia::cookie_deletion_expires);
    EXPECT_EQ(del_attrs.secure_, ruvia::cookie_attribute_policy::omit);

    // Malformed or oversized values are rejected before any HMAC computation.
    const std::string oversized_cookie(8192, 'a');
    const std::string malformed_cookie = std::string(48, 'z') + "." + std::string(43, 'A');
    EXPECT_FALSE(signed_store.verify_cookie_id("").has_value());
    EXPECT_FALSE(signed_store.verify_cookie_id(oversized_cookie).has_value());
    EXPECT_FALSE(signed_store.verify_cookie_id(malformed_cookie).has_value());

    // A long cookie name and a long secret still round-trip.
    const std::string long_name(1000, 'n');
    ruvia::session_cookie_policy long_store({
        .cookie_name_ = long_name,
        .secret_ = std::string(1024, 'k'),
    });
    const std::string long_wire = long_store.format_cookie_value(valid_id);
    const auto long_verified = long_store.verify_cookie_id(long_wire);
    ASSERT_TRUE(long_verified.has_value());
    EXPECT_EQ(*long_verified, valid_id);
    EXPECT_FALSE(signed_store.verify_cookie_id(long_wire).has_value());
}

namespace {

struct pem_keypair final {
    std::string private_pem_;
    std::string public_pem_;
};

[[nodiscard]] std::string bio_to_string(BIO* bio) {
    char* data = nullptr;
    const long len = BIO_get_mem_data(bio, &data);
    if (len <= 0 || data == nullptr) {
        throw std::runtime_error("OpenSSL BIO_get_mem_data failed");
    }
    return std::string(data, static_cast<std::size_t>(len));
}

[[nodiscard]] pem_keypair export_pem_keypair(EVP_PKEY* raw_key) {
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(raw_key, &EVP_PKEY_free);
    if (!key) {
        throw std::runtime_error("OpenSSL EVP key generation failed");
    }
    std::unique_ptr<BIO, decltype(&BIO_free)> priv_bio(BIO_new(BIO_s_mem()), &BIO_free);
    std::unique_ptr<BIO, decltype(&BIO_free)> pub_bio(BIO_new(BIO_s_mem()), &BIO_free);
    if (!priv_bio || !pub_bio) {
        throw std::runtime_error("OpenSSL BIO_new failed");
    }
    if (PEM_write_bio_PrivateKey(priv_bio.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr) != 1) {
        throw std::runtime_error("PEM_write_bio_PrivateKey failed");
    }
    if (PEM_write_bio_PUBKEY(pub_bio.get(), key.get()) != 1) {
        throw std::runtime_error("PEM_write_bio_PUBKEY failed");
    }
    return {
        .private_pem_ = bio_to_string(priv_bio.get()),
        .public_pem_ = bio_to_string(pub_bio.get()),
    };
}

[[nodiscard]] pem_keypair generate_rsa_keypair(unsigned int bits) {
    return export_pem_keypair(EVP_RSA_gen(bits));
}

[[nodiscard]] pem_keypair generate_ec_keypair(const char* curve) {
    return export_pem_keypair(EVP_EC_gen(curve));
}

[[nodiscard]] pem_keypair generate_ed25519_keypair() {
    return export_pem_keypair(EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519"));
}

}  // namespace

TEST(Ruvia, crypto_asymmetric_sign_and_verify_roundtrip_and_tamper_resistance) {
    using ruvia::as_bytes;
    using ruvia::asymmetric_crypto_error;
    using ruvia::asymmetric_signature_algorithm;

    const auto rsa_1 = generate_rsa_keypair(2048);
    const auto rsa_2 = generate_rsa_keypair(2048);
    const auto ec_1 = generate_ec_keypair("P-256");
    const auto ec_2 = generate_ec_keypair("P-256");
    const auto ed_1 = generate_ed25519_keypair();
    const auto ed_2 = generate_ed25519_keypair();

    struct algorithm_case final {
        asymmetric_signature_algorithm algorithm_;
        const pem_keypair* primary_;
        const pem_keypair* secondary_;
        std::size_t expected_sig_bytes_;
    };

    const std::array<algorithm_case, 3> cases{{
        {asymmetric_signature_algorithm::rs256, &rsa_1, &rsa_2, 256},
        {asymmetric_signature_algorithm::es256, &ec_1, &ec_2, 64},
        {asymmetric_signature_algorithm::eddsa, &ed_1, &ed_2, 64},
    }};

    const std::string_view message("asymmetric\0payload-bytes", 24);
    for (const auto& entry : cases) {
        const auto sig = ruvia::sign_asymmetric(entry.algorithm_, entry.primary_->private_pem_, as_bytes(message));
        ASSERT_TRUE(sig.has_value());
        EXPECT_EQ(sig->size(), entry.expected_sig_bytes_);

        const auto verified = ruvia::verify_asymmetric(entry.algorithm_, entry.primary_->public_pem_, as_bytes(message), as_bytes(*sig));
        EXPECT_TRUE(verified.has_value());

        // Empty message roundtrip also succeeds.
        const auto empty_sig = ruvia::sign_asymmetric(entry.algorithm_, entry.primary_->private_pem_, ruvia::byte_view{});
        ASSERT_TRUE(empty_sig.has_value());
        EXPECT_TRUE(ruvia::verify_asymmetric(entry.algorithm_, entry.primary_->public_pem_, ruvia::byte_view{}, as_bytes(*empty_sig)).has_value());

        // Tamper message byte.
        std::string tampered_message(message);
        tampered_message[0] ^= 0x01;
        const auto bad_msg = ruvia::verify_asymmetric(entry.algorithm_, entry.primary_->public_pem_, as_bytes(tampered_message), as_bytes(*sig));
        ASSERT_FALSE(bad_msg.has_value());
        EXPECT_EQ(bad_msg.error(), asymmetric_crypto_error::verification_failed);

        // Tamper last signature byte.
        std::string tampered_sig(*sig);
        tampered_sig.back() = static_cast<char>(static_cast<unsigned char>(tampered_sig.back()) ^ 0x01U);
        const auto bad_sig = ruvia::verify_asymmetric(entry.algorithm_, entry.primary_->public_pem_, as_bytes(message), as_bytes(tampered_sig));
        ASSERT_FALSE(bad_sig.has_value());
        EXPECT_EQ(bad_sig.error(), asymmetric_crypto_error::verification_failed);

        // Cross-keypair verification with another valid key of the same algorithm.
        const auto wrong_key = ruvia::verify_asymmetric(entry.algorithm_, entry.secondary_->public_pem_, as_bytes(message), as_bytes(*sig));
        ASSERT_FALSE(wrong_key.has_value());
        EXPECT_EQ(wrong_key.error(), asymmetric_crypto_error::verification_failed);

        // Empty signature is rejected as invalid_signature.
        const auto empty_signature = ruvia::verify_asymmetric(entry.algorithm_, entry.primary_->public_pem_, as_bytes(message), ruvia::byte_view{});
        ASSERT_FALSE(empty_signature.has_value());
        EXPECT_EQ(empty_signature.error(), asymmetric_crypto_error::invalid_signature);
    }

    // Cross-algorithm / wrong key-type confusion must be rejected with invalid_key.
    const std::string dummy_sig_64(64, '\x42');
    const std::string dummy_sig_256(256, '\x42');
    EXPECT_EQ(ruvia::sign_asymmetric(asymmetric_signature_algorithm::rs256, ec_1.private_pem_, as_bytes("msg")).error(), asymmetric_crypto_error::invalid_key);
    EXPECT_EQ(ruvia::sign_asymmetric(asymmetric_signature_algorithm::rs256, ed_1.private_pem_, as_bytes("msg")).error(), asymmetric_crypto_error::invalid_key);
    EXPECT_EQ(ruvia::sign_asymmetric(asymmetric_signature_algorithm::es256, rsa_1.private_pem_, as_bytes("msg")).error(), asymmetric_crypto_error::invalid_key);
    EXPECT_EQ(ruvia::sign_asymmetric(asymmetric_signature_algorithm::es256, ed_1.private_pem_, as_bytes("msg")).error(), asymmetric_crypto_error::invalid_key);
    EXPECT_EQ(ruvia::sign_asymmetric(asymmetric_signature_algorithm::eddsa, rsa_1.private_pem_, as_bytes("msg")).error(), asymmetric_crypto_error::invalid_key);
    EXPECT_EQ(ruvia::sign_asymmetric(asymmetric_signature_algorithm::eddsa, ec_1.private_pem_, as_bytes("msg")).error(), asymmetric_crypto_error::invalid_key);

    EXPECT_EQ(ruvia::verify_asymmetric(asymmetric_signature_algorithm::rs256, ec_1.public_pem_, as_bytes("msg"), as_bytes(dummy_sig_256)).error(), asymmetric_crypto_error::invalid_key);
    EXPECT_EQ(ruvia::verify_asymmetric(asymmetric_signature_algorithm::rs256, ed_1.public_pem_, as_bytes("msg"), as_bytes(dummy_sig_256)).error(), asymmetric_crypto_error::invalid_key);
    EXPECT_EQ(ruvia::verify_asymmetric(asymmetric_signature_algorithm::es256, rsa_1.public_pem_, as_bytes("msg"), as_bytes(dummy_sig_64)).error(), asymmetric_crypto_error::invalid_key);
    EXPECT_EQ(ruvia::verify_asymmetric(asymmetric_signature_algorithm::es256, ed_1.public_pem_, as_bytes("msg"), as_bytes(dummy_sig_64)).error(), asymmetric_crypto_error::invalid_key);
    EXPECT_EQ(ruvia::verify_asymmetric(asymmetric_signature_algorithm::eddsa, rsa_1.public_pem_, as_bytes("msg"), as_bytes(dummy_sig_64)).error(), asymmetric_crypto_error::invalid_key);
    EXPECT_EQ(ruvia::verify_asymmetric(asymmetric_signature_algorithm::eddsa, ec_1.public_pem_, as_bytes("msg"), as_bytes(dummy_sig_64)).error(), asymmetric_crypto_error::invalid_key);

    // Wrong EC curve (P-384 passed to ES256), weak 1024-bit RSA, empty PEM, and corrupted PEM all return invalid_key.
    const auto p384 = generate_ec_keypair("P-384");
    EXPECT_EQ(ruvia::sign_asymmetric(asymmetric_signature_algorithm::es256, p384.private_pem_, as_bytes("msg")).error(), asymmetric_crypto_error::invalid_key);
    EXPECT_EQ(ruvia::verify_asymmetric(asymmetric_signature_algorithm::es256, p384.public_pem_, as_bytes("msg"), as_bytes(dummy_sig_64)).error(), asymmetric_crypto_error::invalid_key);

    const auto weak_rsa = generate_rsa_keypair(1024);
    EXPECT_EQ(ruvia::sign_asymmetric(asymmetric_signature_algorithm::rs256, weak_rsa.private_pem_, as_bytes("msg")).error(), asymmetric_crypto_error::invalid_key);
    EXPECT_EQ(ruvia::verify_asymmetric(asymmetric_signature_algorithm::rs256, weak_rsa.public_pem_, as_bytes("msg"), as_bytes(dummy_sig_256)).error(), asymmetric_crypto_error::invalid_key);

    for (const auto alg : {asymmetric_signature_algorithm::rs256, asymmetric_signature_algorithm::es256, asymmetric_signature_algorithm::eddsa}) {
        const auto& dummy_sig = alg == asymmetric_signature_algorithm::rs256 ? dummy_sig_256 : dummy_sig_64;
        for (const std::string_view bad_pem : {std::string_view{}, std::string_view("not-a-pem"), std::string_view("-----BEGIN PUBLIC KEY-----\ncorrupted\n-----END PUBLIC KEY-----\n")}) {
            EXPECT_EQ(ruvia::sign_asymmetric(alg, bad_pem, as_bytes("msg")).error(), asymmetric_crypto_error::invalid_key);
            EXPECT_EQ(ruvia::verify_asymmetric(alg, bad_pem, as_bytes("msg"), as_bytes(dummy_sig)).error(), asymmetric_crypto_error::invalid_key);
        }
    }
}

TEST(Ruvia, crypto_verify_signed_cookie_value_handles_oversized_wire_and_validates_inputs) {
    const std::string oversized_signed(ruvia::max_http_header_bytes + 1, 'x');
    EXPECT_FALSE(ruvia::verify_signed_cookie_value("cookie-secret-key", "sid", oversized_signed).has_value());

    const std::string valid_signed = ruvia::sign_cookie_value("cookie-secret-key", "sid", "val");
    EXPECT_THROW((void)ruvia::verify_signed_cookie_value("", "sid", valid_signed), std::invalid_argument);
    EXPECT_THROW((void)ruvia::sign_cookie_value("", "sid", "val"), std::invalid_argument);

    const std::string oversized_name(ruvia::max_http_header_bytes + 1, 'n');
    for (const std::string_view bad_name : {std::string_view{}, std::string_view("bad;name"), std::string_view("bad name"), std::string_view("bad=name"), std::string_view(oversized_name)}) {
        EXPECT_THROW((void)ruvia::verify_signed_cookie_value("cookie-secret-key", bad_name, valid_signed), std::invalid_argument);
        EXPECT_THROW((void)ruvia::sign_cookie_value("cookie-secret-key", bad_name, "val"), std::invalid_argument);
    }
}
