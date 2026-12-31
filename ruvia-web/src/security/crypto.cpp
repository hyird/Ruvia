#include "ruvia/crypto.h"

#include <array>
#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/decoder.h>
#include <openssl/ecdsa.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/pem.h>
#include <openssl/rand.h>

#include "context/inline_storage.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/cookie_signing.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_protocol.h"
#include "security/asymmetric_verifier.h"
#include "transport/tls/openssl_raii.h"

namespace ruvia {
namespace {

static_assert(cookie_signature_size == base64_encoded_size(hmac_digest_size(hmac_digest::sha256), base64_padding::forbidden));
inline constexpr unsigned char empty_openssl_byte = 0;

[[nodiscard]] const unsigned char* openssl_input_ptr(byte_view bytes) noexcept {
    return bytes.empty() ? &empty_openssl_byte : reinterpret_cast<const unsigned char*>(bytes.data());
}

[[nodiscard]] const EVP_MD* openssl_hmac_md(hmac_digest digest) noexcept {
    switch (digest) {
        case hmac_digest::sha256:
            return EVP_sha256();
        case hmac_digest::sha384:
            return EVP_sha384();
        case hmac_digest::sha512:
            return EVP_sha512();
    }
    return nullptr;
}

void validate_signed_cookie_secret(std::string_view secret, const char* label) {
    if (secret.size() < min_hmac_sha256_secret_bytes) {
        throw std::invalid_argument(std::string(label) + " must be at least 32 bytes");
    }
    if (secret.size() > hmac_max_input_size) {
        throw std::invalid_argument(std::string(label) + " exceeds maximum HMAC input size");
    }
}

void validate_signed_cookie_config(std::string_view secret, std::string_view name, std::string_view previous_secret = {}) {
    validate_signed_cookie_secret(secret, "signed cookie secret");
    if (!previous_secret.empty()) {
        validate_signed_cookie_secret(previous_secret, "signed cookie previous secret");
    }
    if (!is_valid_http_header_name(name) || name.size() > max_http_header_bytes) {
        throw std::invalid_argument("signed cookie name must be a valid HTTP token within max_http_header_bytes");
    }
}

}  // namespace

bool constant_time_bytes_equal(byte_view left, byte_view right) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    return left.empty() || CRYPTO_memcmp(left.data(), right.data(), left.size()) == 0;
}

bool compute_sha256(byte_view bytes, std::span<std::byte, sha256_digest_size> digest) noexcept {
    unsigned int size = 0;
    if (EVP_Digest(openssl_input_ptr(bytes), bytes.size(), reinterpret_cast<unsigned char*>(digest.data()), &size, EVP_sha256(), nullptr) != 1) {
        ERR_clear_error();
        return false;
    }
    return size == digest.size();
}

void sha256::context_deleter::operator()(::evp_md_ctx_st* context) const noexcept {
    EVP_MD_CTX_free(context);
}

sha256::~sha256() = default;

void sha256::update(byte_view bytes) {
    if (state_ != state_type::active) {
        throw std::logic_error("SHA-256 digest is no longer active");
    }
    if (bytes.empty()) {
        return;
    }
    if (context_ == nullptr) {
        if (bytes.size() <= buffer_.size() - buffered_) {
            std::memcpy(buffer_.data() + buffered_, bytes.data(), bytes.size());
            buffered_ += bytes.size();
            return;
        }
        context_.reset(EVP_MD_CTX_new());
        if (context_ == nullptr || EVP_DigestInit_ex(context_.get(), EVP_sha256(), nullptr) != 1 || (buffered_ != 0 && EVP_DigestUpdate(context_.get(), buffer_.data(), buffered_) != 1)) {
            ERR_clear_error();
            state_ = state_type::failed;
            throw_digest_failure();
        }
    }
    if (EVP_DigestUpdate(context_.get(), bytes.data(), bytes.size()) != 1) {
        ERR_clear_error();
        state_ = state_type::failed;
        throw_digest_failure();
    }
}

void sha256::update_u64_le(std::uint64_t value) {
    std::array<std::byte, 8> encoded{};
    for (unsigned index = 0; index < encoded.size(); ++index) {
        encoded[index] = static_cast<std::byte>((value >> (index * 8)) & 255U);
    }
    update(byte_view(encoded));
}

sha256_digest sha256::finish() {
    if (state_ != state_type::active) {
        throw std::logic_error("SHA-256 digest is no longer active");
    }
    sha256_digest digest{};
    if (context_ == nullptr) {
        if (!compute_sha256(byte_view(buffer_.data(), buffered_), digest)) {
            state_ = state_type::failed;
            throw_digest_failure();
        }
        state_ = state_type::finished;
        return digest;
    }
    unsigned int size = 0;
    if (EVP_DigestFinal_ex(context_.get(), reinterpret_cast<unsigned char*>(digest.data()), &size) != 1 || size != digest.size()) {
        ERR_clear_error();
        state_ = state_type::failed;
        throw_digest_failure();
    }
    state_ = state_type::finished;
    return digest;
}

void sha256::reset() noexcept {
    buffered_ = 0;
    state_ = state_type::active;
    if (context_ != nullptr) {
        if (EVP_MD_CTX_reset(context_.get()) != 1 || EVP_DigestInit_ex(context_.get(), EVP_sha256(), nullptr) != 1) {
            ERR_clear_error();
            context_.reset();
        }
    }
}

[[noreturn]] void sha256::throw_digest_failure() {
    throw std::runtime_error("SHA-256 digest failed");
}

sha256_digest sha256_of(byte_view bytes) {
    sha256 digest;
    digest.update(bytes);
    return digest.finish();
}

bool compute_hmac(hmac_digest digest, byte_view key, byte_view message, mutable_byte_view output) noexcept {
    const auto* const md = openssl_hmac_md(digest);
    const auto digest_size = hmac_digest_size(digest);
    if (md == nullptr || key.size() > hmac_max_input_size || message.size() > hmac_max_input_size || output.size() < digest_size) {
        return false;
    }
    unsigned int mac_size = 0;
    if (::HMAC(md, openssl_input_ptr(key), static_cast<int>(key.size()), openssl_input_ptr(message), message.size(), reinterpret_cast<unsigned char*>(output.data()), &mac_size) == nullptr) {
        ERR_clear_error();
        return false;
    }
    return mac_size == digest_size;
}

bool fill_random_bytes(mutable_byte_view bytes) noexcept {
    if (bytes.empty()) {
        return true;
    }
    if (RAND_bytes_ex(nullptr, reinterpret_cast<unsigned char*>(bytes.data()), bytes.size(), 0) != 1) {
        ERR_clear_error();
        return false;
    }
    return true;
}

std::string generate_secret_bytes(std::size_t count) {
    if (count == 0) {
        throw std::invalid_argument("generated secret size must be greater than zero");
    }
    std::string generated(count, '\0');
    if (!fill_random_bytes(std::as_writable_bytes(std::span(generated.data(), generated.size())))) {
        throw std::runtime_error("secure random secret generation failed");
    }
    return generated;
}

namespace {

void write_validated_cookie_signature(std::span<char, cookie_signature_size> output, std::string_view secret, std::string_view name, std::string_view value) {
    const auto name_len = static_cast<std::uint32_t>(name.size());
    const std::array<char, 4> name_len_bytes{
        static_cast<char>((name_len >> 24) & 0xFF),
        static_cast<char>((name_len >> 16) & 0xFF),
        static_cast<char>((name_len >> 8) & 0xFF),
        static_cast<char>(name_len & 0xFF),
    };
    if (name.size() > hmac_max_input_size - name_len_bytes.size() || value.size() > hmac_max_input_size - name_len_bytes.size() - name.size()) {
        throw std::invalid_argument("signed cookie message exceeds maximum HMAC input size");
    }
    const detail::inline_text_concat<512> message({std::string_view(name_len_bytes.data(), name_len_bytes.size()), name, value});

    std::array<std::byte, hmac_digest_size(hmac_digest::sha256)> mac{};
    if (!compute_hmac(hmac_digest::sha256, secret, message.view(), mac)) {
        throw std::runtime_error("signed cookie HMAC computation failed");
    }
    (void)base64_encode(output, mac, base64_charset::url_safe, base64_padding::forbidden);
}

}  // namespace

void write_cookie_signature(std::span<char, cookie_signature_size> output, std::string_view secret, std::string_view name, std::string_view value) {
    validate_signed_cookie_config(secret, name);
    write_validated_cookie_signature(output, secret, name, value);
}

std::string sign_cookie_value(std::string_view secret, std::string_view name, std::string_view value) {
    std::array<char, cookie_signature_size> signature{};
    write_cookie_signature(signature, secret, name, value);
    std::string out;
    out.reserve(value.size() + 1 + signature.size());
    out.append(value);
    out.push_back('.');
    out.append(signature.data(), signature.size());
    return out;
}

std::optional<std::string_view> verify_signed_cookie_value(std::string_view secret, std::string_view name, borrowed_text signed_value, std::string_view previous_secret) {
    validate_signed_cookie_config(secret, name, previous_secret);
    const auto wire = signed_value.view();
    if (wire.size() <= cookie_signature_size || wire.size() > max_http_header_bytes) {
        return std::nullopt;
    }
    const auto value_size = wire.size() - cookie_signature_size - 1;
    if (wire[value_size] != '.') {
        return std::nullopt;
    }
    const auto value = wire.substr(0, value_size);
    const auto provided_signature = wire.substr(value_size + 1);
    std::array<char, cookie_signature_size> expected{};
    write_validated_cookie_signature(expected, secret, name, value);
    if (constant_time_bytes_equal(provided_signature, std::string_view(expected.data(), expected.size()))) {
        return value;
    }
    if (!previous_secret.empty()) {
        write_validated_cookie_signature(expected, previous_secret, name, value);
        if (constant_time_bytes_equal(provided_signature, std::string_view(expected.data(), expected.size()))) {
            return value;
        }
    }
    return std::nullopt;
}

std::string_view generate_secure_token(std::span<char, secure_token_size> buffer) {
    std::array<std::byte, secure_token_size / 2> raw{};
    if (!fill_random_bytes(raw)) {
        throw std::runtime_error("secure random generation failed");
    }
    (void)encode_lower_hex(buffer, raw);
    return std::string_view(buffer.data(), buffer.size());
}

namespace {

using decoder_ctx_ptr = detail::openssl_ptr<OSSL_DECODER_CTX, &OSSL_DECODER_CTX_free>;
using ecdsa_sig_ptr = detail::openssl_ptr<ECDSA_SIG, &ECDSA_SIG_free>;
using bn_ptr = detail::openssl_ptr<BIGNUM, &BN_free>;

int reject_pem_passphrase(char*, int, int, void*) noexcept {
    return -1;
}

[[nodiscard]] bool matches_asymmetric_key_type(const EVP_PKEY* key, asymmetric_signature_algorithm algorithm) noexcept {
    if (key == nullptr) {
        return false;
    }
    switch (algorithm) {
        case asymmetric_signature_algorithm::rs256:
            return EVP_PKEY_is_a(key, "RSA") == 1 && EVP_PKEY_get_bits(key) >= 2048;
        case asymmetric_signature_algorithm::es256: {
            if (EVP_PKEY_is_a(key, "EC") != 1) {
                return false;
            }
            std::array<char, 64> group_name{};
            std::size_t group_len = 0;
            if (EVP_PKEY_get_utf8_string_param(key, OSSL_PKEY_PARAM_GROUP_NAME, group_name.data(), group_name.size(), &group_len) != 1) {
                ERR_clear_error();
                return false;
            }
            const std::string_view group(group_name.data(), group_len);
            return group == "prime256v1" || group == "P-256";
        }
        case asymmetric_signature_algorithm::eddsa:
            return EVP_PKEY_is_a(key, "ED25519") == 1;
    }
    return false;
}

[[nodiscard]] detail::openssl_pkey_ptr load_private_key_pem(asymmetric_signature_algorithm algorithm, std::string_view pem) {
    if (pem.empty() || !std::in_range<int>(pem.size())) {
        throw std::invalid_argument("invalid PEM private key for asymmetric signing");
    }
    const auto bio = detail::try_open_readonly_bio(pem);
    if (!bio) {
        ERR_clear_error();
        throw std::runtime_error("OpenSSL BIO creation failed");
    }
    detail::openssl_pkey_ptr key(PEM_read_bio_PrivateKey(bio.get(), nullptr, &reject_pem_passphrase, nullptr));
    if (!key) {
        ERR_clear_error();
        throw std::invalid_argument("invalid PEM private key for asymmetric signing");
    }
    if (!matches_asymmetric_key_type(key.get(), algorithm)) {
        throw std::invalid_argument("PEM private key does not match selected algorithm");
    }
    return key;
}

}  // namespace

detail::asymmetric_verifier detail::asymmetric_verifier::from_pem(asymmetric_signature_algorithm algorithm, std::string_view pem) {
    if (pem.empty() || !std::in_range<int>(pem.size())) {
        throw std::invalid_argument("invalid PEM public key for asymmetric verification");
    }
    const auto bio = detail::try_open_readonly_bio(pem);
    if (!bio) {
        ERR_clear_error();
        throw std::runtime_error("OpenSSL BIO creation failed");
    }
    EVP_PKEY* raw_key = nullptr;
    const decoder_ctx_ptr dctx(OSSL_DECODER_CTX_new_for_pkey(&raw_key, "PEM", nullptr, nullptr, EVP_PKEY_PUBLIC_KEY, nullptr, nullptr));
    if (!dctx) {
        ERR_clear_error();
        throw std::runtime_error("OpenSSL decoder context creation failed");
    }
    static_cast<void>(OSSL_DECODER_CTX_set_pem_password_cb(dctx.get(), &reject_pem_passphrase, nullptr));
    const int decoded = OSSL_DECODER_from_bio(dctx.get(), bio.get());
    detail::openssl_pkey_ptr key(raw_key);
    if (decoded != 1 || !key) {
        ERR_clear_error();
        throw std::invalid_argument("invalid PEM public key for asymmetric verification");
    }
    if (!matches_asymmetric_key_type(key.get(), algorithm)) {
        throw std::invalid_argument("PEM public key does not match selected algorithm");
    }
    return asymmetric_verifier(algorithm, std::move(key));
}

namespace {

[[nodiscard]] std::string encode_ecdsa_p1363(const unsigned char* der, std::size_t der_size) {
    if (der_size > static_cast<std::size_t>((std::numeric_limits<long>::max)())) {
        throw std::runtime_error("OpenSSL ECDSA signature exceeds DER length bounds");
    }
    const unsigned char* cursor = der;
    const ecdsa_sig_ptr sig(d2i_ECDSA_SIG(nullptr, &cursor, static_cast<long>(der_size)));
    if (!sig || cursor != der + der_size) {
        ERR_clear_error();
        throw std::runtime_error("OpenSSL produced malformed DER ECDSA signature");
    }
    const BIGNUM* r = nullptr;
    const BIGNUM* s = nullptr;
    ECDSA_SIG_get0(sig.get(), &r, &s);
    if (r == nullptr || s == nullptr || BN_num_bytes(r) > 32 || BN_num_bytes(s) > 32) {
        throw std::runtime_error("OpenSSL ECDSA signature component exceeds P-256 size");
    }
    std::string out(64, '\0');
    auto* const dest = reinterpret_cast<unsigned char*>(out.data());
    if (BN_bn2binpad(r, dest, 32) != 32 || BN_bn2binpad(s, dest + 32, 32) != 32) {
        ERR_clear_error();
        throw std::runtime_error("OpenSSL ECDSA P1363 encoding failed");
    }
    return out;
}

[[nodiscard]] tl::expected<std::pair<detail::openssl_bytes_ptr, int>, asymmetric_crypto_error> encode_ecdsa_der(byte_view p1363) {
    if (p1363.size() != 64) {
        return tl::unexpected(asymmetric_crypto_error::invalid_signature);
    }
    const auto* const raw = reinterpret_cast<const unsigned char*>(p1363.data());
    bn_ptr r(BN_bin2bn(raw, 32, nullptr));
    bn_ptr s(BN_bin2bn(raw + 32, 32, nullptr));
    const ecdsa_sig_ptr sig(ECDSA_SIG_new());
    if (!r || !s || !sig) {
        ERR_clear_error();
        throw std::runtime_error("OpenSSL ECDSA signature allocation failed");
    }
    if (ECDSA_SIG_set0(sig.get(), r.get(), s.get()) != 1) {
        ERR_clear_error();
        throw std::runtime_error("OpenSSL ECDSA signature assembly failed");
    }
    (void)r.release();
    (void)s.release();
    unsigned char* der = nullptr;
    const int der_len = i2d_ECDSA_SIG(sig.get(), &der);
    detail::openssl_bytes_ptr owned_der(der);
    if (der_len <= 0 || !owned_der) {
        ERR_clear_error();
        return tl::unexpected(asymmetric_crypto_error::invalid_signature);
    }
    return std::pair<detail::openssl_bytes_ptr, int>{std::move(owned_der), der_len};
}

}  // namespace

std::string sign_asymmetric(asymmetric_signature_algorithm algorithm, std::string_view private_key_pem, byte_view message) {
    auto key = load_private_key_pem(algorithm, private_key_pem);
    const detail::openssl_md_ctx_ptr ctx(EVP_MD_CTX_new());
    if (!ctx) {
        ERR_clear_error();
        throw std::runtime_error("OpenSSL digest context allocation failed");
    }
    const EVP_MD* const md = algorithm == asymmetric_signature_algorithm::eddsa ? nullptr : EVP_sha256();
    if (EVP_DigestSignInit(ctx.get(), nullptr, md, nullptr, key.get()) != 1) {
        ERR_clear_error();
        throw std::runtime_error("OpenSSL asymmetric sign initialization failed");
    }
    const auto* const msg_bytes = openssl_input_ptr(message);
    std::size_t sig_len = 0;
    if (EVP_DigestSign(ctx.get(), nullptr, &sig_len, msg_bytes, message.size()) != 1 || sig_len == 0) {
        ERR_clear_error();
        throw std::runtime_error("OpenSSL asymmetric sign sizing failed");
    }
    std::string raw_sig(sig_len, '\0');
    if (EVP_DigestSign(ctx.get(), reinterpret_cast<unsigned char*>(raw_sig.data()), &sig_len, msg_bytes, message.size()) != 1) {
        ERR_clear_error();
        throw std::runtime_error("OpenSSL asymmetric signing failed");
    }
    raw_sig.resize(sig_len);
    if (algorithm == asymmetric_signature_algorithm::es256) {
        return encode_ecdsa_p1363(reinterpret_cast<const unsigned char*>(raw_sig.data()), raw_sig.size());
    }
    if (algorithm == asymmetric_signature_algorithm::eddsa && raw_sig.size() != 64) {
        throw std::runtime_error("OpenSSL Ed25519 signature has unexpected size");
    }
    return raw_sig;
}

tl::expected<void, asymmetric_crypto_error> verify_asymmetric(asymmetric_signature_algorithm algorithm, std::string_view public_key_pem, byte_view message, byte_view signature) {
    auto verifier = detail::asymmetric_verifier::from_pem(algorithm, public_key_pem);
    if (signature.empty()) {
        return tl::unexpected(asymmetric_crypto_error::invalid_signature);
    }
    return verifier.verify(message, signature);
}

tl::expected<void, asymmetric_crypto_error> detail::asymmetric_verifier::verify(byte_view message, byte_view signature) const {
    detail::openssl_bytes_ptr der_storage;
    const unsigned char* sig_ptr = reinterpret_cast<const unsigned char*>(signature.data());
    std::size_t sig_len = signature.size();
    if (algorithm_ == asymmetric_signature_algorithm::es256) {
        auto encoded = encode_ecdsa_der(signature);
        if (!encoded) {
            return tl::unexpected(encoded.error());
        }
        der_storage = std::move(encoded->first);
        sig_ptr = der_storage.get();
        sig_len = static_cast<std::size_t>(encoded->second);
    } else if (algorithm_ == asymmetric_signature_algorithm::eddsa && signature.size() != 64) {
        return tl::unexpected(asymmetric_crypto_error::invalid_signature);
    }

    const detail::openssl_md_ctx_ptr ctx(EVP_MD_CTX_new());
    if (!ctx) {
        ERR_clear_error();
        throw std::runtime_error("OpenSSL digest context allocation failed");
    }
    const EVP_MD* const md = algorithm_ == asymmetric_signature_algorithm::eddsa ? nullptr : EVP_sha256();
    if (EVP_DigestVerifyInit(ctx.get(), nullptr, md, nullptr, key_.get()) != 1) {
        ERR_clear_error();
        throw std::runtime_error("OpenSSL asymmetric verify initialization failed");
    }
    const int verified = EVP_DigestVerify(ctx.get(), sig_ptr, sig_len, openssl_input_ptr(message), message.size());
    if (verified == 1) {
        return {};
    }
    ERR_clear_error();
    if (verified == 0) {
        return tl::unexpected(asymmetric_crypto_error::verification_failed);
    }
    throw std::runtime_error("OpenSSL asymmetric verification failed");
}

}  // namespace ruvia
