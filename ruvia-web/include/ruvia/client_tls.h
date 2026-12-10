#pragma once

#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

#include "ruvia/borrowed_text.h"
#include "ruvia/client_transport_config.h"
#include "ruvia/dns_resolver.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/tls_config.h"
#include "ruvia/worker_ref.h"

extern "C" {
struct ssl_st;
struct ssl_ctx_st;
struct crypto_ex_data_st;
struct x509_st;
struct stack_st_X509;
struct evp_pkey_st;
struct x509_store_st;
}

namespace ruvia {

struct client_tls_config_storage;

namespace detail {
[[nodiscard]] int tls_context_policy_index();
struct tls_trust_store_access;
}  // namespace detail

// The protocol policy of every client and server TLS context. Startup only.
void validate_tls_record_limit(std::uint64_t limit);
void apply_tls_protocol_policy(ssl_ctx_st& context, std::uint64_t record_limit);

// Native drivers accepting an explicit cipher list use the same preference order.
inline constexpr char tls_cipher_suites[] =
    "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256:"
    "ECDHE-ECDSA-AES256-GCM-SHA384:ECDHE-RSA-AES256-GCM-SHA384:"
    "ECDHE-ECDSA-CHACHA20-POLY1305:ECDHE-RSA-CHACHA20-POLY1305";

// The policy's SSL_CTX message callback, which enforces the outgoing record limit.
void count_tls_records(int writing, int version, int content_type, const void* bytes, std::size_t size, ssl_st* ssl, void* argument) noexcept;

// Enforces Ruvia's TLS security baseline (TLS 1.2+ AEAD ciphers, no renegotiation,
// outgoing record limit, and strict SAN host/IP verification) on SSL_CTX instances
// created synchronously inside native C libraries (such as libpq or libmariadb).
// A nonempty host must remain unchanged for the duration of the scope.
class native_tls_context_scope final {
public:
    native_tls_context_scope(borrowed_text host, std::uint64_t record_limit);
    native_tls_context_scope(borrowed_text host, const client_tls_config_storage& tls_config RUVIA_LIFETIMEBOUND);
    native_tls_context_scope(borrowed_text, const client_tls_config_storage&&) = delete;
    ~native_tls_context_scope();
    native_tls_context_scope(const native_tls_context_scope&) = delete;
    native_tls_context_scope& operator=(const native_tls_context_scope&) = delete;
    void rethrow_failure() const;

private:
    friend int detail::tls_context_policy_index();
    static void new_context(void* parent, void*, crypto_ex_data_st*, int index, long, void*) noexcept;
    static thread_local native_tls_context_scope* current_;
    std::string_view host_;
    std::uint64_t record_limit_;
    const client_tls_config_storage* tls_config_{nullptr};
    native_tls_context_scope* previous_;
    std::exception_ptr failure_;
};

// A certificate, its chain and private key, parsed from PEM once and
// installed into every SSL_CTX or server connection that presents them.
class tls_certificate final {
public:
    [[nodiscard]] static tls_certificate load(const char* certificate_chain_file, const char* private_key_file, std::string_view private_key_password);
    [[nodiscard]] static tls_certificate load_pem(std::string_view certificate_chain, std::string_view private_key, std::string_view private_key_password);

    tls_certificate(const tls_certificate& other);
    tls_certificate(tls_certificate&& other) noexcept;
    tls_certificate& operator=(tls_certificate&& other) noexcept;
    ~tls_certificate();

    void install(ssl_ctx_st& context) const;
    [[nodiscard]] bool present(ssl_st& connection) const noexcept;

private:
    struct certificate_deleter final {
        void operator()(x509_st* certificate) const noexcept;
    };
    struct chain_deleter final {
        void operator()(stack_st_X509* chain) const noexcept;
    };
    struct private_key_deleter final {
        void operator()(evp_pkey_st* private_key) const noexcept;
    };

    tls_certificate(x509_st* certificate, stack_st_X509* chain, evp_pkey_st* private_key);
    [[nodiscard]] static tls_certificate adopt_loaded(ssl_ctx_st& scratch);

    std::unique_ptr<x509_st, certificate_deleter> certificate_;
    std::unique_ptr<stack_st_X509, chain_deleter> chain_;
    std::unique_ptr<evp_pkey_st, private_key_deleter> private_key_;
};

// A certificate trust store parsed once at startup and shared read-only by
// every SSL_CTX that verifies peers against it.
class tls_trust_store final {
public:
    [[nodiscard]] static tls_trust_store load_file(const char* file);
    [[nodiscard]] static tls_trust_store load_pem(std::string_view pem);
    [[nodiscard]] static tls_trust_store load_default();

    tls_trust_store(const tls_trust_store& other);
    tls_trust_store(tls_trust_store&& other) noexcept;
    tls_trust_store& operator=(const tls_trust_store& other);
    tls_trust_store& operator=(tls_trust_store&& other) noexcept;
    ~tls_trust_store();

    void install(ssl_ctx_st& context) const noexcept;

private:
    friend struct detail::tls_trust_store_access;
    struct store_deleter final {
        void operator()(x509_store_st* store) const noexcept;
    };

    explicit tls_trust_store(x509_store_st* store) noexcept;

    std::unique_ptr<x509_store_st, store_deleter> store_;
};

using tls_file_name = std::string;

[[nodiscard]] inline tls_file_name make_tls_file_name(const std::filesystem::path& file) {
    if (file.empty()) {
        throw std::invalid_argument("TLS file paths must not be empty");
    }
    const auto u8 = file.u8string();
    tls_file_name name(u8.begin(), u8.end());
    if (name.find('\0') != tls_file_name::npos) {
        throw std::invalid_argument("TLS file paths must not contain NUL bytes");
    }
    return name;
}

[[nodiscard]] inline const char* tls_file_name_c_str(const tls_file_name& name RUVIA_LIFETIMEBOUND) noexcept {
    return name.c_str();
}
const char* tls_file_name_c_str(tls_file_name&&) = delete;

struct tls_identity_files final {
    tls_file_name certificate_chain_file_{};
    tls_file_name private_key_file_{};
};

[[nodiscard]] inline tls_identity_files make_tls_identity_files(const tls_identity_config& identity) {
    return {
        .certificate_chain_file_ = make_tls_file_name(identity.certificate_chain_file_),
        .private_key_file_ = make_tls_file_name(identity.private_key_file_),
    };
}

[[nodiscard]] inline tls_certificate load_tls_certificate(const tls_identity_files& files, std::string_view private_key_password) {
    return tls_certificate::load(tls_file_name_c_str(files.certificate_chain_file_), tls_file_name_c_str(files.private_key_file_), private_key_password);
}
[[nodiscard]] inline tls_trust_store load_tls_trust_store(const tls_file_name& ca_file) {
    return tls_trust_store::load_file(tls_file_name_c_str(ca_file));
}

// File paths are validated when the storage is built, before any file is read.
inline void validate_client_tls_config(const client_tls_config& config) {
    validate_tls_record_limit(config.max_outgoing_records_);
    if (config.mode_ != client_tls_mode::verify_identity && config.mode_ != client_tls_mode::disabled) {
        throw std::invalid_argument("invalid client TLS mode");
    }
    switch (config.minimum_version_) {
        case tls_version::tls_1_2:
        case tls_version::tls_1_3:
            break;
        default:
            throw std::invalid_argument("invalid client TLS minimum version");
    }
    if (config.server_name_.has_value()) {
        if (config.server_name_->find('\0') != std::string_view::npos) {
            throw std::invalid_argument("client TLS configuration must not contain NUL bytes");
        }
        validate_client_origin_host(*config.server_name_, "TLS server name must not be empty", "TLS server name is invalid");
    }
    if (config.ca_file_.has_value() && !config.ca_pem_.empty()) {
        throw std::invalid_argument("client TLS must not specify both CA file and CA PEM");
    }
    if (config.mode_ == client_tls_mode::disabled && (config.ca_file_.has_value() || !config.ca_pem_.empty() || config.identity_.has_value() || config.server_name_.has_value())) {
        throw std::invalid_argument("disabled TLS must not have TLS credentials or a server name");
    }
    if (config.identity_.has_value()) {
        const auto& identity = *config.identity_;
        if (!identity.ocsp_response_.empty()) {
            throw std::invalid_argument("client TLS identities must not carry an OCSP response");
        }
        const bool has_files = !identity.certificate_chain_file_.empty() || !identity.private_key_file_.empty();
        const bool has_pem = !identity.certificate_chain_pem_.empty() || !identity.private_key_pem_.empty();
        if (has_files && has_pem) {
            throw std::invalid_argument("client TLS identity must not mix file and PEM sources");
        }
        if (!has_files && !has_pem) {
            throw std::invalid_argument("client TLS identity must specify certificate chain and private key");
        }
        if (has_files && (identity.certificate_chain_file_.empty() || identity.private_key_file_.empty())) {
            throw std::invalid_argument("client TLS file identity requires both certificate chain and private key");
        }
        if (has_pem && (identity.certificate_chain_pem_.empty() || identity.private_key_pem_.empty())) {
            throw std::invalid_argument("client TLS PEM identity requires both certificate chain and private key");
        }
    }
}

namespace detail {
struct client_tls_material;
}  // namespace detail

// Owns validated paths and the password without reading files. Copies share
// preparation and its parsed credentials; secrets are wiped after parsing.
struct client_tls_config_storage final {
    explicit client_tls_config_storage(const client_tls_config& source_value);

    client_tls_config_storage(const client_tls_config_storage& source_value);
    client_tls_config_storage(client_tls_config_storage&&) noexcept = default;
    client_tls_config_storage& operator=(client_tls_config_storage&&) noexcept = default;

    [[nodiscard]] std::string_view tls_host(borrowed_text configured_host RUVIA_LIFETIMEBOUND) const& noexcept RUVIA_LIFETIMEBOUND {
        return server_name_.has_value() ? std::string_view(*server_name_) : configured_host.view();
    }
    std::string_view tls_host(borrowed_text) const&& = delete;

    [[nodiscard]] bool requires_filesystem_io() const noexcept;
    [[nodiscard]] std::uint64_t tls_profile_id() const noexcept {
        return profile_id_;
    }

    client_tls_mode mode_;
    tls_version minimum_version_;
    std::uint64_t max_outgoing_records_;
    std::optional<tls_file_name> ca_file_;
    std::optional<tls_identity_files> identity_;
    bool has_identity_{false};
    std::optional<std::string> server_name_;
    std::optional<tls_trust_store> trust_store_;
    std::optional<tls_certificate> certificate_;
    std::uint64_t profile_id_{0};

private:
    friend task<client_tls_config_storage> prepare_client_tls_config(worker_ref worker, client_tls_config_storage config, operation_options options);

    std::shared_ptr<detail::client_tls_material> material_;
};

[[nodiscard]] task<client_tls_config_storage> prepare_client_tls_config(worker_ref worker, client_tls_config_storage config, operation_options options);

enum class client_tls_setup_error : std::uint8_t {
    none,
    reset_failed,
    sni_failed,
    alpn_failed,
    peer_identity_failed,
};

enum class client_alpn : std::uint8_t {
    none,
    http11,
    http2,
    negotiate,
};
[[nodiscard]] std::span<const unsigned char> client_alpn_bytes(client_alpn mode) noexcept;

void configure_client_tls_context(ssl_ctx_st& context_value, const client_tls_config_storage& config);
[[nodiscard]] client_tls_setup_error prepare_client_tls_stream(ssl_st& ssl, std::string_view host, std::span<const unsigned char> protocols);
[[nodiscard]] std::error_code make_client_tls_setup_error_code(client_tls_setup_error error) noexcept;

}  // namespace ruvia
