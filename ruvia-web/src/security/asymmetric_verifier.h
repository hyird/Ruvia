#pragma once

#include <string_view>
#include <utility>

#include <tl/expected.hpp>

#include "ruvia/byte_view.h"
#include "ruvia/crypto.h"
#include "transport/tls/openssl_raii.h"

namespace ruvia::detail {

// The key type and curve/size are checked once when the PEM is decoded.
// Verification creates a fresh digest context; the key remains immutable.
class asymmetric_verifier final {
public:
    [[nodiscard]] static tl::expected<asymmetric_verifier, asymmetric_crypto_error> from_pem(asymmetric_signature_algorithm algorithm, std::string_view pem) noexcept;
    [[nodiscard]] tl::expected<void, asymmetric_crypto_error> verify(byte_view message, byte_view signature) const;

private:
    asymmetric_verifier(asymmetric_signature_algorithm algorithm, openssl_pkey_ptr key) noexcept :
        algorithm_(algorithm),
        key_(std::move(key)) {}

    asymmetric_signature_algorithm algorithm_;
    openssl_pkey_ptr key_;
};

}  // namespace ruvia::detail
