#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <openssl/bio.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_target_origin.h"
#include "transport/tls/client_tls.h"
#include "transport/tls/openssl_raii.h"

namespace ruvia::detail {

// OpenSSL shares this selector with NPN, which supplies a fallback on no
// match. ALPN (RFC 7301 §3.2) must fail instead of publishing that fallback.
[[nodiscard]] inline int select_server_alpn(std::span<const unsigned char> protocols, const unsigned char** out, unsigned char* out_length, const unsigned char* offered, unsigned int offered_length) noexcept {
    unsigned char* selected = nullptr;
    unsigned char length = 0;
    if (SSL_select_next_proto(&selected, &length, protocols.data(), static_cast<unsigned int>(protocols.size()), offered, offered_length) != OPENSSL_NPN_NEGOTIATED) {
        return SSL_TLSEXT_ERR_ALERT_FATAL;
    }
    *out = selected;
    *out_length = length;
    return SSL_TLSEXT_ERR_OK;
}

[[nodiscard]] inline std::string_view tls_selected_alpn(SSL& ssl) noexcept {
    const unsigned char* selected = nullptr;
    unsigned int size = 0;
    SSL_get0_alpn_selected(&ssl, &selected, &size);
    return {reinterpret_cast<const char*>(selected), size};
}

[[nodiscard]] inline std::string_view tls_server_name(SSL& ssl) noexcept {
    const char* name = SSL_get_servername(&ssl, TLSEXT_NAMETYPE_host_name);
    return name == nullptr ? std::string_view{} : std::string_view(name);
}

inline std::optional<std::string_view> extract_tls_client_certificate(SSL* ssl, std::string& out) {
    out.clear();
    const X509* const certificate = SSL_get0_peer_certificate(ssl);
    if (certificate == nullptr) {
        return std::nullopt;
    }
    const X509_NAME* subject = X509_get_subject_name(certificate);
    if (subject == nullptr) {
        throw std::runtime_error("TLS client certificate has no subject");
    }
    const openssl_bio_ptr bio(BIO_new(BIO_s_mem()));
    if (bio == nullptr) {
        ERR_clear_error();
        throw std::runtime_error("TLS client certificate subject buffer could not be allocated");
    }
    if (X509_NAME_print_ex(bio.get(), subject, 0, XN_FLAG_RFC2253) < 0) {
        ERR_clear_error();
        throw std::runtime_error("TLS client certificate subject could not be rendered");
    }
    char* bytes = nullptr;
    const long length = BIO_get_mem_data(bio.get(), &bytes);
    if (length < 0 || (length > 0 && bytes == nullptr)) {
        ERR_clear_error();
        throw std::runtime_error("TLS client certificate subject could not be read");
    }
    if (length > 0) {
        out.assign(bytes, static_cast<std::size_t>(length));
    }
    return std::string_view(out);
}

class tls_served_certificate final {
public:
    explicit tls_served_certificate(X509* certificate) noexcept :
        certificate_(certificate) {}

    tls_served_certificate(const tls_served_certificate&) = delete;
    tls_served_certificate& operator=(const tls_served_certificate&) = delete;

    [[nodiscard]] bool covers(const http_target_origin& origin) noexcept;

private:
    static constexpr std::size_t cached_key_capacity = 253;
    static constexpr std::size_t key_storage_capacity = 256;
    static constexpr std::size_t cache_size = 4;

    struct cached_verdict final {
        std::uint8_t key_offset_{0};
        std::uint8_t key_size_{0};
        http_target_host_kind kind_{http_target_host_kind::dns_name};
        bool covered_{false};
    };

    [[nodiscard]] bool check(const http_target_origin& origin) const noexcept;

    X509* certificate_;
    std::array<char, key_storage_capacity> key_storage_{};
    std::array<cached_verdict, cache_size> cache_{};
    std::uint16_t key_used_{0};
    std::uint8_t cached_{0};
};

[[noreturn]] void throw_tls_credential_error(const char* operation);

class tls_certificate_snapshot final {
public:
    struct entry_type final {
        tls_certificate_id id_{};
        std::shared_ptr<const tls_certificate> certificate_;
    };

    [[nodiscard]] const tls_certificate* find(tls_certificate_id id) const noexcept {
        const auto it = std::ranges::lower_bound(entries_, id, {}, &entry_type::id_);
        return (it != entries_.end() && it->id_ == id) ? it->certificate_.get() : nullptr;
    }

    [[nodiscard]] bool contains(tls_certificate_id id) const noexcept {
        return find(id) != nullptr;
    }

    [[nodiscard]] std::size_t size() const noexcept {
        return entries_.size();
    }

    void insert_or_assign(tls_certificate_id id, std::shared_ptr<const tls_certificate> certificate) {
        const auto it = std::ranges::lower_bound(entries_, id, {}, &entry_type::id_);
        if (it != entries_.end() && it->id_ == id) {
            it->certificate_ = std::move(certificate);
        } else {
            entries_.insert(it, entry_type{id, std::move(certificate)});
        }
    }

    void erase(tls_certificate_id id) noexcept {
        const auto it = std::ranges::lower_bound(entries_, id, {}, &entry_type::id_);
        if (it != entries_.end() && it->id_ == id) {
            entries_.erase(it);
        }
    }

private:
    std::vector<entry_type> entries_;
};

struct tls_certificate_store_access final {
    [[nodiscard]] static std::shared_ptr<const tls_certificate_snapshot> snapshot(const tls_certificate_store& store) noexcept;
};

struct tls_trust_store_access final {
    [[nodiscard]] static x509_store_st* native_handle(const tls_trust_store& store) noexcept;
};

[[nodiscard]] tls_certificate load_server_tls_certificate(const tls_identity_config& identity);

void cleanse_secret_string(std::string& secret, bool release_capacity = false) noexcept;
void cleanse_tls_identity(tls_identity_config& identity) noexcept;

class tls_identity_cleanser final {
public:
    explicit tls_identity_cleanser(tls_identity_config& identity) noexcept :
        identity_(identity) {}
    ~tls_identity_cleanser() {
        cleanse_tls_identity(identity_);
    }

    tls_identity_cleanser(const tls_identity_cleanser&) = delete;
    tls_identity_cleanser& operator=(const tls_identity_cleanser&) = delete;
    tls_identity_cleanser(tls_identity_cleanser&&) = delete;
    tls_identity_cleanser& operator=(tls_identity_cleanser&&) = delete;

private:
    tls_identity_config& identity_;
};

enum class tls_identity_source_kind : std::uint8_t {
    files,
    pem,
};

[[nodiscard]] tls_identity_source_kind validate_tls_identity_source(const tls_identity_config& identity);

// Enforces max_outgoing_records_ for kernel TLS sends and sendfile, which
// bypass OpenSSL's user-space record framing and SSL3_RT_HEADER msg_callback.
[[nodiscard]] std::size_t remaining_ktls_write_bytes(SSL& ssl, std::size_t requested) noexcept;
[[nodiscard]] bool charge_ktls_outgoing_records(SSL& ssl, std::size_t records) noexcept;
[[nodiscard]] std::error_code make_tls_record_limit_error() noexcept;

}  // namespace ruvia::detail
