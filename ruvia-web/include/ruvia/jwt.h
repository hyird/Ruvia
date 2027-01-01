#pragma once

#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <tl/expected.hpp>

#include "ruvia/borrowed_text.h"
#include "ruvia/crypto.h"
#include "ruvia/middleware.h"
#include "ruvia/task.h"
#include "ruvia/validation_issue.h"

namespace ruvia {

class buffered_context;
class context;
class stream_context;
class upgraded_context;

namespace detail {
struct jwt_payload_access;
}  // namespace detail

enum class jwt_expiration_claim_policy : std::uint8_t {
    require,
    allow_missing,
};

enum class jwt_error_code : std::uint8_t {
    malformed_token,
    invalid_header,
    invalid_payload,
    signature_mismatch,
    algorithm_mismatch,
    expired,
    not_yet_valid,
    missing_claim,
    claim_mismatch,
    unknown_key_id,
};

class jwt_error final {
public:
    constexpr explicit jwt_error(jwt_error_code code) noexcept :
        code_(code) {}
    jwt_error(jwt_error_code code, std::string message, std::vector<validation_issue> issues = {}) noexcept :
        code_(code),
        message_(std::move(message)),
        issues_(std::move(issues)) {}

    [[nodiscard]] constexpr jwt_error_code code() const noexcept {
        return code_;
    }
    [[nodiscard]] std::string_view message() const& noexcept RUVIA_LIFETIMEBOUND {
        return message_;
    }
    std::string_view message() const&& = delete;

    [[nodiscard]] std::span<const validation_issue> issues() const& noexcept RUVIA_LIFETIMEBOUND {
        return issues_;
    }
    std::span<const validation_issue> issues() const&& = delete;
    [[nodiscard]] std::vector<validation_issue> take_issues() && noexcept {
        return std::exchange(issues_, {});
    }

    [[nodiscard]] friend bool operator==(const jwt_error& left, const jwt_error& right) noexcept = default;
    [[nodiscard]] friend bool operator==(const jwt_error& left, jwt_error_code right) noexcept {
        return left.code_ == right;
    }

private:
    jwt_error_code code_;
    std::string message_{};
    std::vector<validation_issue> issues_{};
};

struct jwt_claim_view final {
    borrowed_text name_{};
    borrowed_text value_{};
};

class jwt_claim final {
public:
    jwt_claim(const jwt_claim&) = delete;
    jwt_claim& operator=(const jwt_claim&) = delete;
    jwt_claim(jwt_claim&&) noexcept = default;
    jwt_claim& operator=(jwt_claim&& other) noexcept;

    [[nodiscard]] std::string_view name() const& noexcept RUVIA_LIFETIMEBOUND {
        return name_;
    }
    [[nodiscard]] std::string_view name() const&& = delete;
    [[nodiscard]] std::string take_name() && noexcept {
        return std::exchange(name_, {});
    }

    [[nodiscard]] std::string_view value() const& noexcept RUVIA_LIFETIMEBOUND {
        return value_;
    }
    [[nodiscard]] std::string_view value() const&& = delete;
    [[nodiscard]] std::string take_value() && noexcept {
        return std::exchange(value_, {});
    }

private:
    friend struct detail::jwt_payload_access;

    jwt_claim(std::string name, std::string value) noexcept :
        name_(std::move(name)),
        value_(std::move(value)) {}

    std::string name_;
    std::string value_;
};

// Raw HMAC secret bound to SHA-256 (HS256, >= 32B), SHA-384 (HS384, >= 48B),
// or SHA-512 (HS512, >= 64B).
struct jwt_hmac_key final {
    hmac_digest algorithm_{hmac_digest::sha256};
    borrowed_text secret_{};
};

// PEM-encoded private key bound to RS256 (RSA >= 2048b), ES256 (P-256), or EdDSA (Ed25519).
struct jwt_asymmetric_private_key final {
    asymmetric_signature_algorithm algorithm_{asymmetric_signature_algorithm::rs256};
    borrowed_text private_key_pem_{};
};

// PEM-encoded public key bound to RS256 (RSA >= 2048b), ES256 (P-256), or EdDSA (Ed25519).
struct jwt_asymmetric_public_key final {
    asymmetric_signature_algorithm algorithm_{asymmetric_signature_algorithm::rs256};
    borrowed_text public_key_pem_{};
};

// Closed signing credential: either an HMAC secret or an asymmetric private key PEM.
class jwt_signing_key final {
public:
    using credential_type = std::variant<jwt_hmac_key, jwt_asymmetric_private_key>;

    constexpr jwt_signing_key() noexcept = default;
    constexpr jwt_signing_key(jwt_hmac_key key) noexcept :
        credential_(key) {}
    constexpr jwt_signing_key(jwt_asymmetric_private_key key) noexcept :
        credential_(key) {}

    [[nodiscard]] static constexpr jwt_signing_key hs256(borrowed_text secret) noexcept {
        return jwt_signing_key(jwt_hmac_key{.algorithm_ = hmac_digest::sha256, .secret_ = secret});
    }
    [[nodiscard]] static constexpr jwt_signing_key hs384(borrowed_text secret) noexcept {
        return jwt_signing_key(jwt_hmac_key{.algorithm_ = hmac_digest::sha384, .secret_ = secret});
    }
    [[nodiscard]] static constexpr jwt_signing_key hs512(borrowed_text secret) noexcept {
        return jwt_signing_key(jwt_hmac_key{.algorithm_ = hmac_digest::sha512, .secret_ = secret});
    }
    [[nodiscard]] static constexpr jwt_signing_key rs256(borrowed_text private_key_pem) noexcept {
        return jwt_signing_key(jwt_asymmetric_private_key{.algorithm_ = asymmetric_signature_algorithm::rs256, .private_key_pem_ = private_key_pem});
    }
    [[nodiscard]] static constexpr jwt_signing_key es256(borrowed_text private_key_pem) noexcept {
        return jwt_signing_key(jwt_asymmetric_private_key{.algorithm_ = asymmetric_signature_algorithm::es256, .private_key_pem_ = private_key_pem});
    }
    [[nodiscard]] static constexpr jwt_signing_key eddsa(borrowed_text private_key_pem) noexcept {
        return jwt_signing_key(jwt_asymmetric_private_key{.algorithm_ = asymmetric_signature_algorithm::eddsa, .private_key_pem_ = private_key_pem});
    }
    [[nodiscard]] static constexpr jwt_signing_key hmac(hmac_digest algorithm, borrowed_text secret) noexcept {
        return jwt_signing_key(jwt_hmac_key{.algorithm_ = algorithm, .secret_ = secret});
    }
    [[nodiscard]] static constexpr jwt_signing_key asymmetric(asymmetric_signature_algorithm algorithm, borrowed_text private_key_pem) noexcept {
        return jwt_signing_key(jwt_asymmetric_private_key{.algorithm_ = algorithm, .private_key_pem_ = private_key_pem});
    }

    [[nodiscard]] constexpr const credential_type& credential() const& noexcept RUVIA_LIFETIMEBOUND {
        return credential_;
    }
    const credential_type& credential() const&& = delete;

private:
    credential_type credential_{jwt_hmac_key{}};
};

// Owning named or keyless verification credential bound to its explicit
// algorithm to prevent algorithm-confusion attacks across multi-key sets and
// JWT authentication middleware.
class jwt_verification_key final {
public:
    struct hmac_credential final {
        hmac_digest algorithm_{hmac_digest::sha256};
        std::string secret_{};
    };

    struct public_key_credential final {
        asymmetric_signature_algorithm algorithm_{asymmetric_signature_algorithm::rs256};
        std::string public_key_pem_{};
    };

    using credential_type = std::variant<hmac_credential, public_key_credential>;

    jwt_verification_key() noexcept = default;
    jwt_verification_key(credential_type credential, std::string key_id = {}) noexcept :
        key_id_(std::move(key_id)),
        credential_(std::move(credential)) {}

    [[nodiscard]] static jwt_verification_key hs256(std::string_view secret, std::string_view key_id = {}) {
        return jwt_verification_key(hmac_credential{.algorithm_ = hmac_digest::sha256, .secret_ = std::string(secret)}, std::string(key_id));
    }
    [[nodiscard]] static jwt_verification_key hs384(std::string_view secret, std::string_view key_id = {}) {
        return jwt_verification_key(hmac_credential{.algorithm_ = hmac_digest::sha384, .secret_ = std::string(secret)}, std::string(key_id));
    }
    [[nodiscard]] static jwt_verification_key hs512(std::string_view secret, std::string_view key_id = {}) {
        return jwt_verification_key(hmac_credential{.algorithm_ = hmac_digest::sha512, .secret_ = std::string(secret)}, std::string(key_id));
    }
    [[nodiscard]] static jwt_verification_key rs256(std::string_view public_key_pem, std::string_view key_id = {}) {
        return jwt_verification_key(public_key_credential{.algorithm_ = asymmetric_signature_algorithm::rs256, .public_key_pem_ = std::string(public_key_pem)}, std::string(key_id));
    }
    [[nodiscard]] static jwt_verification_key es256(std::string_view public_key_pem, std::string_view key_id = {}) {
        return jwt_verification_key(public_key_credential{.algorithm_ = asymmetric_signature_algorithm::es256, .public_key_pem_ = std::string(public_key_pem)}, std::string(key_id));
    }
    [[nodiscard]] static jwt_verification_key eddsa(std::string_view public_key_pem, std::string_view key_id = {}) {
        return jwt_verification_key(public_key_credential{.algorithm_ = asymmetric_signature_algorithm::eddsa, .public_key_pem_ = std::string(public_key_pem)}, std::string(key_id));
    }
    [[nodiscard]] static jwt_verification_key hmac(hmac_digest algorithm, std::string_view secret, std::string_view key_id = {}) {
        return jwt_verification_key(hmac_credential{.algorithm_ = algorithm, .secret_ = std::string(secret)}, std::string(key_id));
    }
    [[nodiscard]] static jwt_verification_key asymmetric(asymmetric_signature_algorithm algorithm, std::string_view public_key_pem, std::string_view key_id = {}) {
        return jwt_verification_key(public_key_credential{.algorithm_ = algorithm, .public_key_pem_ = std::string(public_key_pem)}, std::string(key_id));
    }

    [[nodiscard]] std::string_view key_id() const& noexcept RUVIA_LIFETIMEBOUND {
        return key_id_;
    }
    std::string_view key_id() const&& = delete;

    [[nodiscard]] const credential_type& credential() const& noexcept RUVIA_LIFETIMEBOUND {
        return credential_;
    }
    const credential_type& credential() const&& = delete;

    [[nodiscard]] credential_type& mutable_credential() & noexcept RUVIA_LIFETIMEBOUND {
        return credential_;
    }

private:
    std::string key_id_{};
    credential_type credential_{hmac_credential{}};
};

// Closed verification credential: a single HMAC secret, a single asymmetric
// public key PEM, or a multi-key set routed by JOSE Header "kid".
class jwt_verifier final {
public:
    using credential_type = std::variant<jwt_hmac_key, jwt_asymmetric_public_key, borrowed_span<jwt_verification_key>>;

    constexpr jwt_verifier() noexcept = default;
    constexpr jwt_verifier(jwt_hmac_key key) noexcept :
        credential_(key) {}
    constexpr jwt_verifier(jwt_asymmetric_public_key key) noexcept :
        credential_(key) {}
    constexpr jwt_verifier(borrowed_span<jwt_verification_key> keys) noexcept :
        credential_(keys) {}

    [[nodiscard]] static constexpr jwt_verifier hs256(borrowed_text secret) noexcept {
        return jwt_verifier(jwt_hmac_key{.algorithm_ = hmac_digest::sha256, .secret_ = secret});
    }
    [[nodiscard]] static constexpr jwt_verifier hs384(borrowed_text secret) noexcept {
        return jwt_verifier(jwt_hmac_key{.algorithm_ = hmac_digest::sha384, .secret_ = secret});
    }
    [[nodiscard]] static constexpr jwt_verifier hs512(borrowed_text secret) noexcept {
        return jwt_verifier(jwt_hmac_key{.algorithm_ = hmac_digest::sha512, .secret_ = secret});
    }
    [[nodiscard]] static constexpr jwt_verifier rs256(borrowed_text public_key_pem) noexcept {
        return jwt_verifier(jwt_asymmetric_public_key{.algorithm_ = asymmetric_signature_algorithm::rs256, .public_key_pem_ = public_key_pem});
    }
    [[nodiscard]] static constexpr jwt_verifier es256(borrowed_text public_key_pem) noexcept {
        return jwt_verifier(jwt_asymmetric_public_key{.algorithm_ = asymmetric_signature_algorithm::es256, .public_key_pem_ = public_key_pem});
    }
    [[nodiscard]] static constexpr jwt_verifier eddsa(borrowed_text public_key_pem) noexcept {
        return jwt_verifier(jwt_asymmetric_public_key{.algorithm_ = asymmetric_signature_algorithm::eddsa, .public_key_pem_ = public_key_pem});
    }
    [[nodiscard]] static constexpr jwt_verifier hmac(hmac_digest algorithm, borrowed_text secret) noexcept {
        return jwt_verifier(jwt_hmac_key{.algorithm_ = algorithm, .secret_ = secret});
    }
    [[nodiscard]] static constexpr jwt_verifier asymmetric(asymmetric_signature_algorithm algorithm, borrowed_text public_key_pem) noexcept {
        return jwt_verifier(jwt_asymmetric_public_key{.algorithm_ = algorithm, .public_key_pem_ = public_key_pem});
    }
    [[nodiscard]] static constexpr jwt_verifier key_set(borrowed_span<jwt_verification_key> keys) noexcept {
        return jwt_verifier(keys);
    }

    [[nodiscard]] constexpr const credential_type& credential() const& noexcept RUVIA_LIFETIMEBOUND {
        return credential_;
    }
    const credential_type& credential() const&& = delete;

private:
    credential_type credential_{jwt_hmac_key{}};
};

inline constexpr std::size_t default_max_jwt_token_bytes = std::size_t{16} * 1024;
inline constexpr std::size_t max_jwt_header_bytes = std::size_t{4} * 1024;

struct jwt_sign_options final {
    jwt_signing_key key_{};
    // Optional JOSE Header Key ID ("kid").
    borrowed_text key_id_{};
    borrowed_text issuer_{};
    borrowed_text subject_{};
    borrowed_text audience_{};
    // Multi-audience "aud" array (RFC 7519 §4.1.3). Mutually exclusive with audience_.
    borrowed_span<borrowed_text> audiences_{};
    borrowed_text id_{};
    std::optional<std::chrono::seconds> expires_in_{std::chrono::hours(1)};
    std::optional<std::chrono::seconds> not_before_delay_{};
    borrowed_span<jwt_claim_view> claims_{};
};

struct jwt_verify_options final {
    borrowed_text token_{};
    jwt_verifier key_{};
    borrowed_text issuer_{};
    borrowed_text subject_{};
    // The audience(s) this verifier identifies itself with. A token that carries
    // "aud" is rejected unless at least one accepted audience matches (RFC 7519
    // §4.1.3); when both audience_ and audiences_ are empty, any token carrying
    // "aud" is rejected. audience_ and audiences_ are mutually exclusive.
    borrowed_text audience_{};
    borrowed_span<borrowed_text> audiences_{};
    std::chrono::seconds leeway_{0};
    jwt_expiration_claim_policy expiration_claim_{jwt_expiration_claim_policy::require};
    // Pre-verification wire size ceiling; 0 throws std::invalid_argument.
    std::size_t max_token_bytes_{default_max_jwt_token_bytes};
};

// JWT NumericDate 的精确十进制表示，不受宿主时钟范围或浮点精度限制。
// 移动后源值为 0。
class jwt_numeric_date final {
public:
    jwt_numeric_date(const jwt_numeric_date&) = delete;
    jwt_numeric_date& operator=(const jwt_numeric_date&) = delete;
    jwt_numeric_date(jwt_numeric_date&& other) noexcept;
    jwt_numeric_date& operator=(jwt_numeric_date&& other) noexcept;

    [[nodiscard]] std::string_view text() const& noexcept RUVIA_LIFETIMEBOUND;
    std::string_view text() const&& = delete;
    // 仅在范围及小数精度都能被宿主时钟精确表示时转换；否则返回 nullopt。
    // JWT 验证直接比较 NumericDate，不依赖此转换。
    [[nodiscard]] std::optional<std::chrono::system_clock::time_point> to_time_point() const noexcept;

private:
    friend struct detail::jwt_payload_access;
    explicit jwt_numeric_date(std::string_view text);
    std::string text_;
};

class jwt_payload final {
public:
    jwt_payload(const jwt_payload&) = delete;
    jwt_payload& operator=(const jwt_payload&) = delete;
    jwt_payload(jwt_payload&&) noexcept = default;
    jwt_payload& operator=(jwt_payload&& other) noexcept;
    [[nodiscard]] std::string_view algorithm() const& noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::string_view algorithm() const&& = delete;
    [[nodiscard]] std::string take_algorithm() && noexcept {
        return std::exchange(algorithm_, {});
    }
    [[nodiscard]] std::string_view key_id() const& noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::string_view key_id() const&& = delete;
    [[nodiscard]] std::string take_key_id() && noexcept {
        return std::exchange(key_id_, {});
    }
    [[nodiscard]] std::string_view issuer() const& noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::string_view issuer() const&& = delete;
    [[nodiscard]] std::string take_issuer() && noexcept {
        return std::exchange(issuer_, {});
    }
    [[nodiscard]] std::string_view subject() const& noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::string_view subject() const&& = delete;
    [[nodiscard]] std::string take_subject() && noexcept {
        return std::exchange(subject_, {});
    }
    // The first "aud" value, or empty if none. A JWT may carry multiple audiences
    // (RFC 7519 §4.1.3); use has_audience to test membership across all of them.
    [[nodiscard]] std::string_view audience() const& noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::string_view audience() const&& = delete;
    [[nodiscard]] std::span<const std::string> audiences() const& noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::span<const std::string> audiences() const&& = delete;
    [[nodiscard]] std::vector<std::string> take_audiences() && noexcept {
        return std::exchange(audiences_, {});
    }
    [[nodiscard]] bool has_audience(std::string_view audience) const noexcept;
    [[nodiscard]] std::string_view id() const& noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::string_view id() const&& = delete;
    [[nodiscard]] std::string take_id() && noexcept {
        return std::exchange(id_, {});
    }
    // nullptr 表示声明缺失。返回值及 text() 是借用，payload 移动或销毁前须结束使用。
    [[nodiscard]] const jwt_numeric_date* expires_at() const& noexcept RUVIA_LIFETIMEBOUND;
    const jwt_numeric_date* expires_at() const&& = delete;
    [[nodiscard]] const jwt_numeric_date* not_before() const& noexcept RUVIA_LIFETIMEBOUND;
    const jwt_numeric_date* not_before() const&& = delete;
    [[nodiscard]] const jwt_numeric_date* issued_at() const& noexcept RUVIA_LIFETIMEBOUND;
    const jwt_numeric_date* issued_at() const&& = delete;
    // String-valued custom claims, decoded. A claim value may be any JSON
    // value (RFC 7519 §2) and unknown claims are ignored (§4): custom claims
    // holding numbers, booleans, null, arrays or objects are syntax- and
    // uniqueness-checked with the rest of the payload, then not exposed here.
    [[nodiscard]] std::span<const jwt_claim> claims() const& noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::span<const jwt_claim> claims() const&& = delete;
    [[nodiscard]] std::vector<jwt_claim> take_claims() && noexcept {
        return std::exchange(claims_, {});
    }
    [[nodiscard]] std::optional<std::string_view> claim(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::optional<std::string_view> claim(std::string_view name) const&& = delete;

private:
    friend struct detail::jwt_payload_access;

    jwt_payload() noexcept = default;

    std::string algorithm_;
    std::string key_id_;
    std::string issuer_;
    std::string subject_;
    std::vector<std::string> audiences_;
    std::string id_;
    std::optional<jwt_numeric_date> expires_at_;
    std::optional<jwt_numeric_date> not_before_;
    std::optional<jwt_numeric_date> issued_at_;
    std::vector<jwt_claim> claims_;
};

struct jwt_auth_config final {
    std::vector<jwt_verification_key> keys_{};
    std::string issuer_{};
    std::string subject_{};
    std::string audience_{};
    std::vector<std::string> audiences_{};
    std::chrono::seconds leeway_{0};
    jwt_expiration_claim_policy expiration_claim_{jwt_expiration_claim_policy::require};
    std::size_t max_token_bytes_{default_max_jwt_token_bytes};
    std::string header_name_{"Authorization"};
    std::string scheme_{"Bearer"};
    std::string realm_{};
    bool allow_query_token_{false};
    std::string query_param_name_{"access_token"};
};

namespace detail {
using verified_jwt = tl::expected<std::pair<jwt_payload, std::string>, jwt_error>;
struct jwt_auth_state;

[[nodiscard]] bool jwt_is_reserved_claim(std::string_view name) noexcept;
[[nodiscard]] std::string sign_jwt_with_custom_members(std::string_view custom_members, std::span<const std::string_view> custom_member_names, const jwt_sign_options& options);
[[nodiscard]] verified_jwt verify_jwt_with_raw_payload(const jwt_verify_options& options);
[[nodiscard]] std::shared_ptr<const jwt_auth_state> prepare_jwt_auth(jwt_auth_config config);
enum class jwt_auth_failure : std::uint8_t { missing,
    invalid_request,
    invalid_token };
using jwt_auth_result = tl::expected<verified_jwt::value_type, jwt_auth_failure>;
[[nodiscard]] jwt_auth_result verify_jwt_request(const jwt_auth_state& state, const context& c);
[[nodiscard]] task<void> reject_jwt_request(const jwt_auth_state& state, context& c, jwt_auth_failure failure);
}  // namespace detail

// Signs a JWT. Throws std::invalid_argument on invalid keys/options or
// std::runtime_error on an OpenSSL cryptographic failure.
[[nodiscard]] std::string sign_jwt(const jwt_sign_options& options);
// Verifies a JWT. Throws std::invalid_argument on invalid local keys/options
// or std::runtime_error on an OpenSSL failure; returns jwt_error only for
// remote token validation failures.
[[nodiscard]] tl::expected<jwt_payload, jwt_error> verify_jwt(const jwt_verify_options& options);
// Decodes and validates the three-part token structure, JOSE header (requiring
// a non-empty "alg" string and rejecting duplicate keys / "crit" / "b64"), and
// payload claims WITHOUT authenticating the signature or checking time claims.
// `max_token_bytes == 0` throws std::invalid_argument.
// The returned claims are untrusted and must never authorize a request.
[[nodiscard]] tl::expected<jwt_payload, jwt_error> decode_jwt_unverified(borrowed_text token, std::size_t max_token_bytes = default_max_jwt_token_bytes);
// Returns the b64token of an "Authorization: Bearer <token>" field value
// (RFC 6750 §2.1: 1*( ALPHA / DIGIT / "-" / "." / "_" / "~" / "+" / "/" )
// *"="), or nullopt for another scheme or a malformed token. The scheme name
// is case-insensitive and is followed by one or more SP.
[[nodiscard]] std::optional<std::string_view> extract_bearer_token(borrowed_text authorization RUVIA_LIFETIMEBOUND) noexcept;

// Reusable Bearer JWT authentication middleware. Include `ruvia/jwt.h` for
// `jwt_auth_middleware<>` / `jwt_auth_middleware<void>` (binds `jwt_payload`),
// or `ruvia/jwt_model.h` for typed `RUVIA_MODEL` claims.
template <typename claims_type = void>
class jwt_auth_middleware;

template <>
class jwt_auth_middleware<void> final {
public:
    explicit jwt_auth_middleware(jwt_auth_config config);

    jwt_auth_middleware(const jwt_auth_middleware&) = default;
    jwt_auth_middleware(jwt_auth_middleware&&) noexcept = default;
    jwt_auth_middleware& operator=(const jwt_auth_middleware&) = delete;
    jwt_auth_middleware& operator=(jwt_auth_middleware&&) = delete;

    [[nodiscard]] task<void> invoke(context& c, next& next_value) const;

private:
    std::shared_ptr<const detail::jwt_auth_state> state_;
};

[[nodiscard]] const jwt_payload* try_jwt_payload(const context& c RUVIA_LIFETIMEBOUND) noexcept;
[[nodiscard]] const jwt_payload* try_jwt_payload(const buffered_context& c RUVIA_LIFETIMEBOUND) noexcept;
[[nodiscard]] const jwt_payload* try_jwt_payload(const stream_context& c RUVIA_LIFETIMEBOUND) noexcept;
[[nodiscard]] const jwt_payload* try_jwt_payload(const upgraded_context& c RUVIA_LIFETIMEBOUND) noexcept;
const jwt_payload* try_jwt_payload(const context&&) = delete;
const jwt_payload* try_jwt_payload(const buffered_context&&) = delete;
const jwt_payload* try_jwt_payload(const stream_context&&) = delete;
const jwt_payload* try_jwt_payload(const upgraded_context&&) = delete;

}  // namespace ruvia
