#pragma once

#include <memory>
#include <string_view>
#include <utility>

#include <openssl/bio.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509_vfy.h>

namespace ruvia::detail {

// Intentionally non-final so std::unique_ptr can apply EBO (sizeof == sizeof(void*)).
template <typename t_type, auto free_fn>
struct openssl_deleter {
    void operator()(t_type* ptr) const noexcept {
        static_cast<void>(free_fn(ptr));
    }
};

template <typename t_type, auto free_fn>
using openssl_ptr = std::unique_ptr<t_type, openssl_deleter<t_type, free_fn>>;

inline void openssl_free_bytes(void* ptr) noexcept {
    OPENSSL_free(ptr);
}

using openssl_bio_ptr = openssl_ptr<BIO, &BIO_free>;
using openssl_pkey_ptr = openssl_ptr<EVP_PKEY, &EVP_PKEY_free>;
using openssl_md_ctx_ptr = openssl_ptr<EVP_MD_CTX, &EVP_MD_CTX_free>;
using openssl_x509_ptr = openssl_ptr<X509, &X509_free>;
using openssl_x509_store_ptr = openssl_ptr<X509_STORE, &X509_STORE_free>;
using openssl_ssl_ctx_ptr = openssl_ptr<SSL_CTX, &SSL_CTX_free>;
using openssl_ssl_ptr = openssl_ptr<SSL, &SSL_free>;
using openssl_bytes_ptr = openssl_ptr<unsigned char, &openssl_free_bytes>;

static_assert(sizeof(openssl_bio_ptr) == sizeof(void*));

// Creates a read-only memory BIO over caller-owned bytes without copying.
[[nodiscard]] inline openssl_bio_ptr try_open_readonly_bio(std::string_view text) noexcept {
    if (!std::in_range<int>(text.size())) {
        return nullptr;
    }
    return openssl_bio_ptr(BIO_new_mem_buf(text.data(), static_cast<int>(text.size())));
}

}  // namespace ruvia::detail
