#include "transport/tls/tls.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <asio/ssl/error.hpp>
#include <asio/system_error.hpp>
#include <openssl/bio.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509_vfy.h>
#include <openssl/x509err.h>
#include <openssl/x509v3.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "ruvia/borrowed_text.h"
#include "ruvia/http_request.h"
#include "transport/dns/dns_resolver.h"
#include "transport/tls/openssl_raii.h"

namespace ruvia::detail {
namespace {

#ifdef _WIN32
[[nodiscard]] std::wstring utf8_to_wide_checked(std::string_view text, const char* invalid_message, const char* failed_message) {
    const int wide_size = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (wide_size <= 0) {
        throw std::invalid_argument(invalid_message);
    }
    std::wstring wide(static_cast<std::size_t>(wide_size), L'\0');
    if (::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), wide.data(), wide_size) != wide_size) {
        throw std::invalid_argument(failed_message);
    }
    return wide;
}
#endif

// Reads OpenSSL trust-path environment overrides (SSL_CERT_FILE / SSL_CERT_DIR)
// during startup or blocking_pool trust-store preparation while process
// environment variables are stable. On POSIX, std::getenv assumes no concurrent
// setenv/unsetenv mutations.
std::optional<std::string> tls_environment_variable(const char* name) {
#ifdef _WIN32
    if (name == nullptr || *name == '\0') {
        return std::nullopt;
    }
    const std::string_view name_view(name);
    if (!std::in_range<int>(name_view.size())) {
        throw std::length_error("TLS environment variable name is too large");
    }
    const auto wide_name = utf8_to_wide_checked(name_view, "TLS environment variable name is not valid UTF-8", "TLS environment variable name conversion failed");
    wchar_t* buffer = nullptr;
    std::size_t size = 0;
    const auto error = ::_wdupenv_s(&buffer, &size, wide_name.c_str());
    const std::unique_ptr<wchar_t, decltype(&std::free)> value(buffer, &std::free);
    if (error != 0) {
        throw std::system_error(error, std::generic_category(), "reading TLS environment variable");
    }
    if (!value) {
        return std::nullopt;
    }
    const std::wstring_view wide_value(value.get());
    if (wide_value.empty()) {
        return std::string{};
    }
    if (!std::in_range<int>(wide_value.size())) {
        throw std::length_error("TLS environment variable value is too large");
    }
    const int utf8_size = ::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide_value.data(), static_cast<int>(wide_value.size()), nullptr, 0, nullptr, nullptr);
    if (utf8_size <= 0) {
        throw std::invalid_argument("TLS environment variable value is not valid UTF-16");
    }
    std::string utf8(static_cast<std::size_t>(utf8_size), '\0');
    if (::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide_value.data(), static_cast<int>(wide_value.size()), utf8.data(), utf8_size, nullptr, nullptr) != utf8_size) {
        throw std::invalid_argument("TLS environment variable value conversion failed");
    }
    return utf8;
#else
    const char* value = std::getenv(name);
    return value ? std::optional<std::string>(value) : std::nullopt;
#endif
}

[[nodiscard]] std::filesystem::path tls_directory_path(std::string_view directory) {
    if (!std::in_range<int>(directory.size())) {
        throw std::length_error("TLS trust directory path is too large");
    }
    if (directory.find('\0') != std::string_view::npos) {
        throw std::invalid_argument("TLS trust directory path must not contain NUL bytes");
    }
#ifdef _WIN32
    return std::filesystem::path(utf8_to_wide_checked(directory, "TLS trust directory path is not valid UTF-8", "TLS trust directory path conversion failed"));
#else
    return std::filesystem::path(directory);
#endif
}

using security_callback = int (*)(const SSL*, const SSL_CTX*, int, int, int, void*, void*);

int enforce_security(const SSL*, const SSL_CTX*, int, int, int, void*, void*) noexcept;
void guard_native_handshake(const SSL*, int, int) noexcept;

struct tls_context_policy final {
    tls_context_policy(SSL_CTX& context, std::string_view host, std::uint64_t limit, tls_version minimum_version = tls_version::tls_1_2, const client_tls_config_storage* tls_config = nullptr) :
        host_(host),
        record_limit_(limit),
        has_tls_config_(tls_config != nullptr),
        ktls_(tls_config != nullptr && tls_config->ktls_),
        minimum_version_(tls_config != nullptr ? tls_config->minimum_version_ : minimum_version),
        trust_store_(tls_config != nullptr ? tls_config->trust_store_ : std::nullopt),
        certificate_(tls_config != nullptr ? tls_config->certificate_ : std::nullopt),
        original_security_(SSL_CTX_get_security_callback(&context)),
        original_security_data_(SSL_CTX_get0_security_ex_data(&context)),
        original_info_(SSL_CTX_get_info_callback(&context)) {
        if (original_security_ == enforce_security) {
            const auto* previous = static_cast<const tls_context_policy*>(original_security_data_);
            original_security_ = previous->original_security_;
            original_security_data_ = previous->original_security_data_;
            if (original_info_ == guard_native_handshake) {
                original_info_ = previous->original_info_;
            }
        }
    }
    std::string host_;
    std::uint64_t record_limit_;
    bool has_tls_config_{false};
    bool ktls_{false};
    tls_version minimum_version_{tls_version::tls_1_2};
    std::optional<tls_trust_store> trust_store_;
    std::optional<tls_certificate> certificate_;
    std::atomic<bool> failed_{false};
    security_callback original_security_;
    void* original_security_data_;
    void (*original_info_)(const SSL*, int, int);
};

int enforce_security(const SSL* ssl, const SSL_CTX* context, int operation, int bits, int nid, void* other, void* opaque) noexcept {
    const auto& policy = *static_cast<const tls_context_policy*>(opaque);
    const int required_version = policy.minimum_version_ == tls_version::tls_1_3 ? TLS1_3_VERSION : TLS1_2_VERSION;
    if (operation == SSL_SECOP_VERSION && nid < required_version) {
        return 0;
    }
    if (operation == SSL_SECOP_COMPRESSION) {
        return 0;
    }
    if (operation == SSL_SECOP_CIPHER_SUPPORTED || operation == SSL_SECOP_CIPHER_SHARED || operation == SSL_SECOP_CIPHER_CHECK) {
        const auto* cipher = static_cast<const SSL_CIPHER*>(other);
        switch (SSL_CIPHER_get_id(cipher)) {
            case TLS1_CK_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256:
            case TLS1_CK_ECDHE_RSA_WITH_AES_128_GCM_SHA256:
            case TLS1_CK_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384:
            case TLS1_CK_ECDHE_RSA_WITH_AES_256_GCM_SHA384:
            case TLS1_CK_ECDHE_ECDSA_WITH_CHACHA20_POLY1305:
            case TLS1_CK_ECDHE_RSA_WITH_CHACHA20_POLY1305:
                break;
            default:
                if (std::string_view(SSL_CIPHER_get_version(cipher)) != "TLSv1.3") {
                    return 0;
                }
        }
    }
    return policy.original_security_ && policy.original_security_(ssl, context, operation, bits, nid, other, policy.original_security_data_);
}

int deny_security(const SSL*, const SSL_CTX*, int, int, int, void*, void*) noexcept {
    return 0;
}

struct tls_record_state final {
    std::uint64_t limit_;
    std::uint64_t records_{0};
    bool blocked_{false};
};

void free_context_policy(void*, void* value, CRYPTO_EX_DATA*, int, long, void*) noexcept {
    const std::unique_ptr<tls_context_policy> owner(static_cast<tls_context_policy*>(value));
}

void free_record_state(void*, void* value, CRYPTO_EX_DATA*, int, long, void*) noexcept {
    const std::unique_ptr<tls_record_state> owner(static_cast<tls_record_state*>(value));
}

int copy_record_state(CRYPTO_EX_DATA*, const CRYPTO_EX_DATA*, void** value, int, long, void*) noexcept {
    try {
        if (*value) {
            *value = std::make_unique<tls_record_state>(*static_cast<tls_record_state*>(*value)).release();
        }
        return 1;
    } catch (...) {
        return 0;
    }
}

int tls_record_state_index() {
    static const int index = [] {
        const int allocated = SSL_get_ex_new_index(0, nullptr, nullptr, copy_record_state, free_record_state);
        if (allocated < 0) {
            ERR_clear_error();
            throw std::runtime_error("failed to register TLS record storage");
        }
        return allocated;
    }();
    return index;
}

long deny_output(BIO* bio, int operation, const char*, std::size_t, int, long, int result, std::size_t* processed) noexcept {
    if (operation == BIO_CB_WRITE) {
        ERR_raise_data(ERR_LIB_SSL, ERR_R_OPERATION_FAIL, "TLS outgoing record limit or policy allocation failure");
        BIO_clear_retry_flags(bio);
        if (processed) {
            *processed = 0;
        }
        return 0;
    }
    return result;
}

void block_ssl_write_bio(SSL* ssl) noexcept {
    if (auto* bio = SSL_get_wbio(ssl)) {
        BIO_set_callback_ex(bio, deny_output);
    }
}

void deny_native_handshake(SSL* ssl, tls_context_policy* policy) noexcept {
    ERR_raise_data(ERR_LIB_SSL, ERR_R_OPERATION_FAIL, "failed to apply client TLS policy");
    if (policy != nullptr) {
        policy->failed_.store(true, std::memory_order_release);
    }
    SSL_set_verify(ssl, SSL_VERIFY_PEER, nullptr);
    block_ssl_write_bio(ssl);
}

void guard_native_handshake(const SSL* ssl, int where, int result) noexcept {
    auto* const policy = static_cast<tls_context_policy*>(SSL_CTX_get_ex_data(SSL_get_SSL_CTX(ssl), tls_context_policy_index()));
    if ((where & SSL_CB_HANDSHAKE_START) != 0) {
        // Unlike SSL_new's ex_data notification, this runs only after the
        // connection is initialized and before any handshake is processed.
        auto* const mutable_ssl = const_cast<SSL*>(ssl);
        SSL_set_options(mutable_ssl, SSL_OP_NO_RENEGOTIATION | SSL_OP_NO_COMPRESSION);
        if (policy != nullptr && policy->has_tls_config_) {
#if defined(__linux__) && defined(SSL_OP_ENABLE_KTLS) && !defined(OPENSSL_NO_KTLS)
            if (policy->ktls_) {
                SSL_set_options(mutable_ssl, SSL_OP_ENABLE_KTLS);
            }
#endif
            bool ok = SSL_set_min_proto_version(mutable_ssl, static_cast<int>(policy->minimum_version_)) == 1 && SSL_set_max_proto_version(mutable_ssl, 0) == 1 && SSL_set_cipher_list(mutable_ssl, tls_cipher_suites) == 1;
            SSL_set_verify(mutable_ssl, SSL_VERIFY_PEER, nullptr);
            if (ok && !policy->host_.empty() && !is_client_ip_address(policy->host_)) {
                ok = SSL_set_tlsext_host_name(mutable_ssl, policy->host_.c_str()) == 1;
            }
            if (ok) {
                X509_STORE* const store = policy->trust_store_.has_value() ? tls_trust_store_access::native_handle(*policy->trust_store_) : nullptr;
                ok = store != nullptr && SSL_set1_verify_cert_store(mutable_ssl, store) == 1;
            }
            if (ok && policy->certificate_.has_value()) {
                ok = policy->certificate_->present(*mutable_ssl);
            }
            if (!ok) {
                deny_native_handshake(mutable_ssl, policy);
            }
        }
    }
    if (policy && policy->original_info_) {
        policy->original_info_(ssl, where, result);
    }
}

void block_messages(int writing, int, int, const void*, std::size_t, SSL* ssl, void*) noexcept {
    if (writing) {
        block_ssl_write_bio(ssl);
    }
}

}  // namespace
}  // namespace ruvia::detail

namespace ruvia {
void count_tls_records(int writing, int, int content_type, const void*, std::size_t, SSL* ssl, void*) noexcept {
    using namespace detail;
    if (!writing || content_type != SSL3_RT_HEADER) {
        return;
    }
    try {
        const int index = tls_record_state_index();
        auto* state = static_cast<tls_record_state*>(SSL_get_ex_data(ssl, index));
        if (!state) {
            const auto* policy = static_cast<const tls_context_policy*>(SSL_CTX_get_ex_data(SSL_get_SSL_CTX(ssl), tls_context_policy_index()));
            if (!policy) {
                block_ssl_write_bio(ssl);
                return;
            }
            auto owner = std::make_unique<tls_record_state>(tls_record_state{policy->record_limit_});
            if (SSL_set_ex_data(ssl, index, owner.get()) != 1) {
                throw std::bad_alloc();
            }
            state = owner.release();
        }
        if (!state->blocked_ && state->records_ < state->limit_) {
            ++state->records_;
            return;
        }
        state->blocked_ = true;
        block_ssl_write_bio(ssl);
    } catch (...) {
        ERR_raise(ERR_LIB_SSL, ERR_R_MALLOC_FAILURE);
        block_ssl_write_bio(ssl);
    }
}

namespace detail {

namespace {

[[nodiscard]] tls_record_state* ensure_tls_record_state(SSL& ssl) noexcept {
    try {
        const int index = tls_record_state_index();
        auto* state = static_cast<tls_record_state*>(SSL_get_ex_data(&ssl, index));
        if (state != nullptr) {
            return state;
        }
        const auto* policy = static_cast<const tls_context_policy*>(SSL_CTX_get_ex_data(SSL_get_SSL_CTX(&ssl), tls_context_policy_index()));
        if (policy == nullptr) {
            block_ssl_write_bio(&ssl);
            return nullptr;
        }
        auto owner = std::make_unique<tls_record_state>(tls_record_state{policy->record_limit_});
        if (SSL_set_ex_data(&ssl, index, owner.get()) != 1) {
            ERR_clear_error();
            block_ssl_write_bio(&ssl);
            return nullptr;
        }
        return owner.release();
    } catch (...) {
        block_ssl_write_bio(&ssl);
        return nullptr;
    }
}

}  // namespace

std::size_t remaining_ktls_write_bytes(SSL& ssl, std::size_t requested) noexcept {
    if (requested == 0) {
        return 0;
    }
    auto* const state = ensure_tls_record_state(ssl);
    if (state == nullptr || state->blocked_ || state->records_ >= state->limit_) {
        if (state != nullptr) {
            state->blocked_ = true;
        }
        block_ssl_write_bio(&ssl);
        return 0;
    }
    constexpr std::size_t max_record_bytes = SSL3_RT_MAX_PLAIN_LENGTH;
    const std::uint64_t remaining_records = state->limit_ - state->records_;
    if (remaining_records >= (std::numeric_limits<std::size_t>::max)() / max_record_bytes) {
        return requested;
    }
    const auto allowed = static_cast<std::size_t>(remaining_records) * max_record_bytes;
    return (std::min)(requested, allowed);
}

bool charge_ktls_outgoing_records(SSL& ssl, std::size_t records) noexcept {
    if (records == 0) {
        return true;
    }
    auto* const state = ensure_tls_record_state(ssl);
    if (state == nullptr || state->blocked_ || records > state->limit_ - state->records_) {
        if (state != nullptr) {
            state->blocked_ = true;
        }
        block_ssl_write_bio(&ssl);
        return false;
    }
    state->records_ += records;
    return true;
}

std::error_code make_tls_record_limit_error() noexcept {
    return {static_cast<int>(ERR_PACK(ERR_LIB_SSL, 0, ERR_R_OPERATION_FAIL)), asio::error::get_ssl_category()};
}

}  // namespace detail

namespace detail {
namespace {

int accept_verified_chain(int valid, X509_STORE_CTX*) noexcept {
    return valid;
}

int deny_certificate(X509_STORE_CTX*, void*) noexcept {
    return 0;
}

int verify_native_certificate(X509_STORE_CTX* store, void* opaque) noexcept {
    const auto& policy = *static_cast<const tls_context_policy*>(opaque);
    if (policy.failed_.load(std::memory_order_acquire)) {
        X509_STORE_CTX_set_error(store, X509_V_ERR_APPLICATION_VERIFICATION);
        return 0;
    }
    // MariaDB 的默认回调会延迟并容忍部分错误；这里在握手内完成严格校验。
    X509_STORE_CTX_set_verify_cb(store, accept_verified_chain);
    if (X509_verify_cert(store) != 1) {
        return 0;
    }
    auto* leaf = X509_STORE_CTX_get0_cert(store);
    if (!leaf) {
        X509_STORE_CTX_set_error(store, X509_V_ERR_APPLICATION_VERIFICATION);
        return 0;
    }
    const bool ip = is_client_ip_address(policy.host_);
    const auto matched = ip ? X509_check_ip_asc(leaf, policy.host_.c_str(), 0) : X509_check_host(leaf, policy.host_.c_str(), policy.host_.size(), X509_CHECK_FLAG_NEVER_CHECK_SUBJECT | X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS, nullptr);
    if (matched == 1) {
        return 1;
    }
    X509_STORE_CTX_set_error(store, matched == 0 ? (ip ? X509_V_ERR_IP_ADDRESS_MISMATCH : X509_V_ERR_HOSTNAME_MISMATCH) : X509_V_ERR_APPLICATION_VERIFICATION);
    return 0;
}

void install_context_callbacks(SSL_CTX& context, tls_context_policy* policy) noexcept {
    SSL_CTX_set0_security_ex_data(&context, policy);
    SSL_CTX_set_security_callback(&context, enforce_security);
    SSL_CTX_set_msg_callback(&context, count_tls_records);
    SSL_CTX_set_msg_callback_arg(&context, nullptr);
    if (!policy->host_.empty()) {
        SSL_CTX_set_cert_verify_callback(&context, verify_native_certificate, policy);
        SSL_CTX_set_info_callback(&context, guard_native_handshake);
    }
}

}  // namespace

int tls_context_policy_index() {
    static const int index = [] {
        const int allocated = SSL_CTX_get_ex_new_index(0, nullptr, native_tls_context_scope::new_context, nullptr, free_context_policy);
        if (allocated < 0) {
            ERR_clear_error();
            throw std::runtime_error("failed to register TLS context policy storage");
        }
        return allocated;
    }();
    return index;
}

}  // namespace detail

thread_local native_tls_context_scope* native_tls_context_scope::current_ = nullptr;

native_tls_context_scope::native_tls_context_scope(borrowed_text host, std::uint64_t record_limit) :
    host_(host.view()),
    record_limit_(record_limit),
    previous_(current_) {
    validate_tls_record_limit(record_limit_);
    if (!host_.empty()) {
        validate_client_origin_host(host_, "TLS host must not be empty", "TLS host is invalid");
        if (host_.ends_with('.')) {
            host_.remove_suffix(1);
        }
    }
    // 构造通知只安装回调和 ex_data；不查询未初始化的 context 参数或 SSL 状态。
    (void)detail::tls_record_state_index();
    (void)detail::tls_context_policy_index();
    current_ = host_.empty() ? nullptr : this;
}

native_tls_context_scope::native_tls_context_scope(borrowed_text host, const client_tls_config_storage& tls_config) :
    host_(tls_config.verifies_peer() ? tls_config.tls_host(host.view()) : std::string_view{}),
    record_limit_(tls_config.max_outgoing_records_),
    tls_config_(tls_config.verifies_peer() ? &tls_config : nullptr),
    previous_(current_) {
    validate_tls_record_limit(record_limit_);
    if (tls_config_ == nullptr) {
        current_ = nullptr;
        return;
    }
    validate_client_origin_host(host_, "TLS host must not be empty", "TLS host is invalid");
    if (host_.ends_with('.')) {
        host_.remove_suffix(1);
    }
    if (!tls_config.trust_store_.has_value()) {
        throw std::logic_error("client TLS trust store was not parsed");
    }
    if (tls_config.has_identity_ && !tls_config.certificate_.has_value()) {
        throw std::logic_error("client TLS certificate was not parsed");
    }
    (void)detail::tls_record_state_index();
    (void)detail::tls_context_policy_index();
    current_ = this;
}

native_tls_context_scope::~native_tls_context_scope() {
    current_ = previous_;
}

void native_tls_context_scope::rethrow_failure() const {
    if (failure_) {
        std::rethrow_exception(failure_);
    }
}

void native_tls_context_scope::new_context(void* parent, void*, CRYPTO_EX_DATA* storage, int index, long, void*) noexcept {
    using namespace detail;
    if (!current_) {
        return;
    }
    auto* context = static_cast<SSL_CTX*>(parent);
    try {
        auto owner = std::make_unique<tls_context_policy>(*context, current_->host_, current_->record_limit_, tls_version::tls_1_2, current_->tls_config_);
        if (CRYPTO_set_ex_data(storage, index, owner.get()) != 1) {
            ERR_clear_error();
            throw std::bad_alloc();
        }
        install_context_callbacks(*context, owner.release());
    } catch (...) {
        current_->failure_ = std::current_exception();
        SSL_CTX_set_security_callback(context, deny_security);
        SSL_CTX_set_cert_verify_callback(context, deny_certificate, nullptr);
        SSL_CTX_set_msg_callback(context, block_messages);
    }
}

void validate_tls_record_limit(std::uint64_t limit) {
    if (limit == 0 || limit > max_outgoing_tls_records) {
        throw std::invalid_argument("TLS outgoing record limit must be in 1..2^23");
    }
}

void apply_tls_protocol_policy(SSL_CTX& context, std::uint64_t record_limit, tls_version minimum_version) {
    using namespace detail;
    validate_tls_record_limit(record_limit);
    if (minimum_version != tls_version::tls_1_2 && minimum_version != tls_version::tls_1_3) {
        throw std::invalid_argument("invalid TLS minimum version");
    }
    (void)tls_record_state_index();
    const int index = tls_context_policy_index();
    auto owner = std::make_unique<tls_context_policy>(context, std::string_view{}, record_limit, minimum_version);
    auto* previous = static_cast<tls_context_policy*>(SSL_CTX_get_ex_data(&context, index));
    if (SSL_CTX_set_ex_data(&context, index, owner.get()) != 1) {
        ERR_clear_error();
        throw std::bad_alloc();
    }
    const std::unique_ptr<tls_context_policy> previous_owner(previous);
    auto* policy = owner.release();
    install_context_callbacks(context, policy);
    if (SSL_CTX_set_min_proto_version(&context, static_cast<int>(minimum_version)) != 1 || SSL_CTX_set_max_proto_version(&context, 0) != 1) {
        ERR_clear_error();
        throw std::runtime_error("failed to configure TLS versions");
    }
    SSL_CTX_set_options(&context, SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION);
    if (SSL_CTX_set_cipher_list(&context, tls_cipher_suites) != 1) {
        ERR_clear_error();
        throw std::runtime_error("failed to configure TLS cipher suites");
    }
}

namespace detail {
namespace {

[[nodiscard]] std::string_view origin_key(const http_target_origin& origin) noexcept {
    if (origin.host_kind() == http_target_host_kind::dns_name) {
        return origin.host();
    }
    const auto address = origin.address();
    return {reinterpret_cast<const char*>(address.data()), address.size()};
}

}  // namespace

bool tls_served_certificate::covers(const http_target_origin& origin) noexcept {
    if (origin.action() != http_target_origin_action::verify_certificate) {
        return false;
    }
    const auto key = origin_key(origin);
    if (key.empty()) {
        return false;
    }
    const bool dns_name = origin.host_kind() == http_target_host_kind::dns_name;
    for (std::size_t i = 0; i < cached_; ++i) {
        const auto& entry = cache_[i];
        if (entry.kind_ != origin.host_kind() || entry.key_size_ != key.size()) {
            continue;
        }
        const std::string_view cached_key(key_storage_.data() + entry.key_offset_, entry.key_size_);
        if (dns_name ? http_ascii_equals_ignore_case(cached_key, key) : cached_key == key) {
            return entry.covered_;
        }
    }
    const bool covered = check(origin);
    if (key.size() <= cached_key_capacity) {
        if (cached_ == cache_size || key.size() > key_storage_capacity - key_used_) {
            cached_ = 0;
            key_used_ = 0;
        }
        auto& entry = cache_[cached_++];
        entry.key_offset_ = static_cast<std::uint8_t>(key_used_);
        entry.key_size_ = static_cast<std::uint8_t>(key.size());
        entry.kind_ = origin.host_kind();
        entry.covered_ = covered;
        std::copy_n(key.data(), key.size(), key_storage_.data() + key_used_);
        key_used_ = static_cast<std::uint16_t>(key_used_ + key.size());
    }
    return covered;
}

bool tls_served_certificate::check(const http_target_origin& origin) const noexcept {
    if (certificate_ == nullptr) {
        return false;
    }
    int matched = 0;
    if (origin.host_kind() == http_target_host_kind::dns_name) {
        const auto host = origin.host();
        matched = X509_check_host(certificate_, host.data(), host.size(), X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS | X509_CHECK_FLAG_NEVER_CHECK_SUBJECT, nullptr);
    } else {
        const auto address = origin.address();
        matched = X509_check_ip(certificate_, address.data(), address.size(), 0);
    }
    if (matched < 0) {
        ERR_clear_error();
    }
    return matched == 1;
}

namespace {

// A read-only BIO over caller-owned PEM text, which it never copies.
[[nodiscard]] openssl_bio_ptr open_pem_text(std::string_view text) {
    if (!std::in_range<int>(text.size())) {
        throw std::invalid_argument("TLS PEM text is too large");
    }
    ::ERR_clear_error();
    auto input = try_open_readonly_bio(text);
    if (input == nullptr) {
        throw_tls_credential_error("BIO_new_mem_buf");
    }
    return input;
}

// SSL_CTX_use_certificate_chain_file() over memory: the first certificate is
// the leaf, every later one joins its chain, and only the end of the text
// ends the chain.
void use_certificate_chain_pem(SSL_CTX& context, std::string_view text) {
    const auto input = open_pem_text(text);
    auto* const password_callback = SSL_CTX_get_default_passwd_cb(&context);
    auto* const password_userdata = SSL_CTX_get_default_passwd_cb_userdata(&context);
    const openssl_x509_ptr leaf(PEM_read_bio_X509_AUX(input.get(), nullptr, password_callback, password_userdata));
    if (leaf == nullptr || SSL_CTX_use_certificate(&context, leaf.get()) != 1) {
        throw_tls_credential_error("use_certificate_chain_pem");
    }
    for (;;) {
        openssl_x509_ptr issuer(PEM_read_bio_X509(input.get(), nullptr, password_callback, password_userdata));
        if (issuer == nullptr) {
            break;
        }
        if (SSL_CTX_add0_chain_cert(&context, issuer.get()) != 1) {
            throw_tls_credential_error("use_certificate_chain_pem");
        }
        // The context owns it now.
        (void)issuer.release();
    }
    const auto error = ::ERR_peek_last_error();
    if (ERR_GET_LIB(error) != ERR_LIB_PEM || ERR_GET_REASON(error) != PEM_R_NO_START_LINE) {
        throw_tls_credential_error("use_certificate_chain_pem");
    }
    ::ERR_clear_error();
}

void use_private_key_pem(SSL_CTX& context, std::string_view text) {
    const auto input = open_pem_text(text);
    const openssl_pkey_ptr private_key(PEM_read_bio_PrivateKey(input.get(), nullptr, SSL_CTX_get_default_passwd_cb(&context), SSL_CTX_get_default_passwd_cb_userdata(&context)));
    if (private_key == nullptr || SSL_CTX_use_PrivateKey(&context, private_key.get()) != 1) {
        throw_tls_credential_error("use_private_key_pem");
    }
}

// Borrow the configured password only during synchronous credential loading.
// An absent password uses a caller provider, or an empty noninteractive default.
class tls_password_scope final {
public:
    tls_password_scope(SSL_CTX& context_value, std::string_view password) noexcept :
        context_(&context_value),
        password_(password),
        previous_callback_(SSL_CTX_get_default_passwd_cb(&context_value)),
        previous_userdata_(SSL_CTX_get_default_passwd_cb_userdata(&context_value)) {
        const bool default_source = previous_userdata_ == nullptr && (previous_callback_ == nullptr || previous_callback_ == PEM_def_callback);
        if (!password.empty() || default_source) {
            SSL_CTX_set_default_passwd_cb(context_, &copy_password);
            SSL_CTX_set_default_passwd_cb_userdata(context_, this);
        }
    }

    ~tls_password_scope() {
        // The caller may own its userdata: Asio deletes its callback object.
        SSL_CTX_set_default_passwd_cb(context_, previous_callback_);
        SSL_CTX_set_default_passwd_cb_userdata(context_, previous_userdata_);
    }

    tls_password_scope(const tls_password_scope&) = delete;
    tls_password_scope& operator=(const tls_password_scope&) = delete;
    tls_password_scope(tls_password_scope&&) = delete;
    tls_password_scope& operator=(tls_password_scope&&) = delete;

private:
    static int copy_password(char* buffer, int size, int, void* userdata) noexcept {
        if (buffer == nullptr || size <= 0 || userdata == nullptr) {
            return -1;
        }
        const auto password = static_cast<const tls_password_scope*>(userdata)->password_;
        if (password.size() > static_cast<std::size_t>(size)) {
            return -1;
        }
        if (!password.empty()) {
            std::memcpy(buffer, password.data(), password.size());
        }
        return static_cast<int>(password.size());
    }

    SSL_CTX* context_;
    std::string_view password_;
    pem_password_cb* previous_callback_;
    void* previous_userdata_;
};

// OpenSSL's PEM loaders resolve the full chain and the (possibly encrypted)
// key into a scratch context, which keeps that one authoritative parser.
[[nodiscard]] openssl_ssl_ctx_ptr make_scratch_context() {
    ::ERR_clear_error();
    openssl_ssl_ctx_ptr scratch(SSL_CTX_new(TLS_method()));
    if (scratch == nullptr) {
        throw_tls_credential_error("SSL_CTX_new");
    }
    return scratch;
}

template <typename add_fn, typename object_type>
void add_trust_store_object(add_fn add, X509_STORE& target, object_type* object, const char* operation) {
    if (add(&target, object) == 1) {
        return;
    }
    const auto err = ::ERR_peek_last_error();
    if (ERR_GET_LIB(err) != ERR_LIB_X509 || ERR_GET_REASON(err) != X509_R_CERT_ALREADY_IN_HASH_TABLE) {
        throw_tls_credential_error(operation);
    }
    ::ERR_clear_error();
}

[[nodiscard]] openssl_x509_store_ptr make_x509_store() {
    ::ERR_clear_error();
    openssl_x509_store_ptr store(X509_STORE_new());
    if (store == nullptr) {
        throw_tls_credential_error("X509_STORE_new");
    }
    return store;
}

void require_tls_credential_ok(int result, const char* operation) {
    if (result != 1) {
        throw_tls_credential_error(operation);
    }
}

void require_openssl_ref_ok(bool ok) {
    if (!ok) {
        ERR_clear_error();
        throw std::bad_alloc();
    }
}

}  // namespace

void throw_tls_credential_error(const char* operation) {
    const auto code = ::ERR_get_error();
    ::ERR_clear_error();
    const auto error = ERR_SYSTEM_ERROR(code) ? std::error_code(ERR_GET_REASON(code), asio::error::get_system_category()) : std::error_code(static_cast<int>(code), asio::error::get_ssl_category());
    throw asio::system_error(error, operation);
}

}  // namespace detail

tls_certificate tls_certificate::load(const char* certificate_chain_file, const char* private_key_file, std::string_view private_key_password) {
    using namespace detail;
    const auto scratch = make_scratch_context();
    {
        const tls_password_scope password_scope(*scratch, private_key_password);
        ::ERR_clear_error();
        require_tls_credential_ok(::SSL_CTX_use_certificate_chain_file(scratch.get(), certificate_chain_file), "use_certificate_chain_file");
        ::ERR_clear_error();
        require_tls_credential_ok(::SSL_CTX_use_PrivateKey_file(scratch.get(), private_key_file, SSL_FILETYPE_PEM), "use_private_key_file");
    }
    return adopt_loaded(*scratch);
}

tls_certificate tls_certificate::load_pem(std::string_view certificate_chain, std::string_view private_key, std::string_view private_key_password) {
    using namespace detail;
    const auto scratch = make_scratch_context();
    {
        const tls_password_scope password_scope(*scratch, private_key_password);
        use_certificate_chain_pem(*scratch, certificate_chain);
        use_private_key_pem(*scratch, private_key);
    }
    return adopt_loaded(*scratch);
}

tls_certificate tls_certificate::adopt_loaded(SSL_CTX& scratch) {
    using namespace detail;
    ::ERR_clear_error();
    require_tls_credential_ok(::SSL_CTX_check_private_key(&scratch), "check_private_key");
    STACK_OF(X509)* chain = nullptr;
    require_tls_credential_ok(SSL_CTX_get0_chain_certs(&scratch, &chain), "get0_chain_certs");
    return tls_certificate(SSL_CTX_get0_certificate(&scratch), chain, SSL_CTX_get0_privatekey(&scratch));
}

void tls_certificate::certificate_deleter::operator()(x509_st* certificate) const noexcept {
    X509_free(certificate);
}

void tls_certificate::chain_deleter::operator()(stack_st_X509* chain) const noexcept {
    OSSL_STACK_OF_X509_free(chain);
}

void tls_certificate::private_key_deleter::operator()(evp_pkey_st* private_key) const noexcept {
    EVP_PKEY_free(private_key);
}

tls_certificate::tls_certificate(X509* certificate, STACK_OF(X509) * chain, EVP_PKEY* private_key) {
    if (certificate == nullptr || private_key == nullptr) {
        throw std::invalid_argument("TLS certificate and private key must not be null");
    }
    if (chain != nullptr) {
        chain_.reset(X509_chain_up_ref(chain));
        detail::require_openssl_ref_ok(chain_ != nullptr);
    }
    detail::require_openssl_ref_ok(X509_up_ref(certificate) == 1);
    certificate_.reset(certificate);
    detail::require_openssl_ref_ok(EVP_PKEY_up_ref(private_key) == 1);
    private_key_.reset(private_key);
}

tls_certificate::tls_certificate(const tls_certificate& other) :
    tls_certificate(other.certificate_.get(), other.chain_.get(), other.private_key_.get()) {}

tls_certificate::tls_certificate(tls_certificate&& other) noexcept = default;

tls_certificate& tls_certificate::operator=(tls_certificate&& other) noexcept = default;

tls_certificate::~tls_certificate() = default;

void tls_certificate::install(SSL_CTX& context) const {
    using namespace detail;
    ::ERR_clear_error();
    require_tls_credential_ok(::SSL_CTX_use_certificate(&context, certificate_.get()), "use_certificate");
    ::ERR_clear_error();
    require_tls_credential_ok(::SSL_CTX_use_PrivateKey(&context, private_key_.get()), "use_private_key");
    ::ERR_clear_error();
    if (chain_ != nullptr) {
        require_tls_credential_ok(SSL_CTX_set1_chain(&context, chain_.get()), "set1_chain");
    }
    ::ERR_clear_error();
    require_tls_credential_ok(::SSL_CTX_check_private_key(&context), "check_private_key");
}

bool tls_certificate::present(SSL& connection) const noexcept {
    // Override the whole slot: an absent chain_ clears any earlier chain.
    if (::SSL_use_cert_and_key(&connection, certificate_.get(), private_key_.get(), chain_.get(), 1) != 1) {
        ERR_clear_error();
        return false;
    }
    return true;
}

tls_trust_store tls_trust_store::load_file(const char* file) {
    using namespace detail;
    auto store = make_x509_store();
    require_tls_credential_ok(X509_STORE_load_file(store.get(), file), "load_verify_file");
    return tls_trust_store(store.release());
}

tls_trust_store tls_trust_store::load_pem(std::string_view pem) {
    using namespace detail;
    struct x509_info_stack_deleter final {
        void operator()(STACK_OF(X509_INFO) * infos) const noexcept {
            sk_X509_INFO_pop_free(infos, X509_INFO_free);
        }
    };
    const auto input = open_pem_text(pem);
    auto store = make_x509_store();
    char empty_password[] = "";
    const std::unique_ptr<STACK_OF(X509_INFO), x509_info_stack_deleter> infos(
        PEM_X509_INFO_read_bio(input.get(), nullptr, nullptr, empty_password));
    if (infos == nullptr) {
        throw_tls_credential_error("load_verify_pem");
    }
    std::size_t added = 0;
    for (int i = 0; i < sk_X509_INFO_num(infos.get()); ++i) {
        const auto* info = sk_X509_INFO_value(infos.get(), i);
        if (info->x509 != nullptr) {
            add_trust_store_object(&X509_STORE_add_cert, *store, info->x509, "load_verify_pem");
            ++added;
        }
        if (info->crl != nullptr) {
            add_trust_store_object(&X509_STORE_add_crl, *store, info->crl, "load_verify_pem");
            ++added;
        }
    }
    if (added == 0) {
        ERR_raise(ERR_LIB_X509, X509_R_NO_CERTIFICATE_OR_CRL_FOUND);
        throw_tls_credential_error("load_verify_pem");
    }
    return tls_trust_store(store.release());
}

namespace {

struct hashed_trust_entry final {
    unsigned long expected_hash_{0};
    unsigned long sequence_{0};
    bool crl_{false};
};

[[nodiscard]] std::optional<hashed_trust_entry> parse_hashed_trust_filename(const std::filesystem::path& filename_path, std::array<char, 32>& ascii_name) noexcept {
    const auto& native_name = filename_path.native();
    if (native_name.size() < 10 || native_name.size() > ascii_name.size()) {
        return std::nullopt;
    }
    for (std::size_t pos = 0; pos < native_name.size(); ++pos) {
        const auto unit = native_name[pos];
        if (unit < 0x21 || unit > 0x7e) {
            return std::nullopt;
        }
        ascii_name[pos] = static_cast<char>(unit);
    }
    const std::string_view name(ascii_name.data(), native_name.size());
    if (name[8] != '.') {
        return std::nullopt;
    }
    unsigned long expected_hash{};
    for (std::size_t pos = 0; pos < 8; ++pos) {
        const char value = name[pos];
        if (value >= '0' && value <= '9') {
            expected_hash = (expected_hash << 4) | static_cast<unsigned long>(value - '0');
        } else if (value >= 'a' && value <= 'f') {
            expected_hash = (expected_hash << 4) | static_cast<unsigned long>(value - 'a' + 10);
        } else {
            return std::nullopt;
        }
    }
    std::string_view suffix(name.data() + 9, name.size() - 9);
    const bool crl = suffix.starts_with('r');
    if (crl) {
        suffix.remove_prefix(1);
    }
    if (suffix.size() > 1 && suffix.front() == '0') {
        return std::nullopt;
    }
    unsigned long sequence{};
    const char* const sequence_end = suffix.data() + suffix.size();
    const auto [parsed_end, parse_error] = std::from_chars(suffix.data(), sequence_end, sequence);
    if (parse_error != std::errc{} || parsed_end != sequence_end) {
        return std::nullopt;
    }
    return hashed_trust_entry{.expected_hash_ = expected_hash, .sequence_ = sequence, .crl_ = crl};
}

[[nodiscard]] bool hashed_trust_siblings_exist(const std::filesystem::path& directory_path, std::string_view hash_prefix, const hashed_trust_entry& parsed) {
    for (unsigned long previous = 0; previous < parsed.sequence_; ++previous) {
        std::array<char, 32> sibling{};
        std::memcpy(sibling.data(), hash_prefix.data(), 9);
        std::size_t sibling_size = 9;
        if (parsed.crl_) {
            sibling[sibling_size++] = 'r';
        }
        const auto [digits_end, digits_error] = std::to_chars(sibling.data() + sibling_size, sibling.data() + sibling.size(), previous);
        if (digits_error != std::errc{}) {
            return false;
        }
        sibling_size = static_cast<std::size_t>(digits_end - sibling.data());
        std::error_code sibling_error;
        if (!std::filesystem::exists(directory_path / std::string_view(sibling.data(), sibling_size), sibling_error) || sibling_error) {
            return false;
        }
    }
    return true;
}

void load_hashed_trust_entry(X509_STORE& store, const std::filesystem::path& entry_path, const hashed_trust_entry& parsed) {
    const auto file = make_tls_file_name(entry_path);
    detail::openssl_x509_store_ptr candidate(X509_STORE_new());
    if (candidate == nullptr || X509_STORE_load_file(candidate.get(), tls_file_name_c_str(file)) != 1) {
        detail::throw_tls_credential_error("load system TLS trust entry");
    }
    const auto* objects = X509_STORE_get0_objects(candidate.get());
    // Legacy MD5 hash links may coexist with current SHA-1 links.
    // Only matching current indexes contribute trust objects.
    for (int index = 0; index < sk_X509_OBJECT_num(objects); ++index) {
        const auto* object = sk_X509_OBJECT_value(objects, index);
        const auto type = X509_OBJECT_get_type(object);
        auto* const certificate = !parsed.crl_ && type == X509_LU_X509 ? X509_OBJECT_get0_X509(object) : nullptr;
        auto* const revocations = parsed.crl_ && type == X509_LU_CRL ? X509_OBJECT_get0_X509_CRL(object) : nullptr;
        if (certificate == nullptr && revocations == nullptr) {
            continue;
        }
        const auto* subject_or_issuer = parsed.crl_ ? X509_CRL_get_issuer(revocations) : X509_get_subject_name(certificate);
        int hashed = 0;
        const auto hash = X509_NAME_hash_ex(subject_or_issuer, nullptr, nullptr, &hashed);
        if (hashed != 1) {
            ERR_clear_error();
            continue;
        }
        if (hash != parsed.expected_hash_) {
            continue;
        }
        if (parsed.crl_) {
            detail::add_trust_store_object(&X509_STORE_add_crl, store, revocations, "copy system TLS trust CRL");
        } else {
            detail::add_trust_store_object(&X509_STORE_add_cert, store, certificate, "copy system TLS trust certificate");
        }
    }
}

void materialize_trust_directory(X509_STORE& store, std::string_view directory, bool configured_directory) {
    const auto path = detail::tls_directory_path(directory);
    std::error_code error;
    std::filesystem::directory_iterator entries(path, error);
    if (error && (configured_directory || error != std::errc::no_such_file_or_directory)) {
        throw std::system_error(error, "reading system TLS trust directory");
    }
    for (const std::filesystem::directory_iterator end_entries; !error && entries != end_entries; entries.increment(error)) {
        const auto entry_path = entries->path();
        std::array<char, 32> ascii_name{};
        const auto parsed = parse_hashed_trust_filename(entry_path.filename(), ascii_name);
        if (!parsed || !hashed_trust_siblings_exist(path, std::string_view(ascii_name.data(), 9), *parsed)) {
            continue;
        }
        load_hashed_trust_entry(store, entry_path, *parsed);
    }
    if (error && (configured_directory || error != std::errc::no_such_file_or_directory)) {
        throw std::system_error(error, "reading system TLS trust directory");
    }
}

[[nodiscard]] detail::openssl_x509_store_ptr clone_trust_store_snapshot(X509_STORE& source) {
    auto snapshot = detail::make_x509_store();
    detail::require_tls_credential_ok(X509_VERIFY_PARAM_set1(X509_STORE_get0_param(snapshot.get()), X509_STORE_get0_param(&source)), "copy system TLS trust parameters");
    const auto* objects = X509_STORE_get0_objects(&source);
    for (int index = 0; index < sk_X509_OBJECT_num(objects); ++index) {
        const auto* object = sk_X509_OBJECT_value(objects, index);
        const auto type = X509_OBJECT_get_type(object);
        if ((type == X509_LU_X509 && X509_STORE_add_cert(snapshot.get(), X509_OBJECT_get0_X509(object)) != 1) || (type == X509_LU_CRL && X509_STORE_add_crl(snapshot.get(), X509_OBJECT_get0_X509_CRL(object)) != 1)) {
            detail::throw_tls_credential_error("copy system TLS trust");
        }
    }
    return snapshot;
}

}  // namespace

tls_trust_store tls_trust_store::load_default() {
    using namespace detail;
    auto store = make_x509_store();
    require_tls_credential_ok(X509_STORE_set_default_paths(store.get()), "set_default_verify_paths");
    const bool use_environment = OPENSSL_issetugid() == 0;
    const auto configured_file = use_environment ? tls_environment_variable(X509_get_default_cert_file_env()) : std::nullopt;
    if (configured_file) {
        require_tls_credential_ok(X509_STORE_load_file(store.get(), configured_file->c_str()), "load configured system TLS trust file");
    }
    // OpenSSL's default hash-directory lookup otherwise reads certificates
    // during peer verification. Materialize those entries now, then retain
    // only objects in a store without filesystem lookup methods.
    const auto configured_directories = use_environment ? tls_environment_variable(X509_get_default_cert_dir_env()) : std::nullopt;
    const bool configured_directory = configured_directories.has_value();
    std::string_view remaining = configured_directories ? std::string_view(*configured_directories) : X509_get_default_cert_dir();
#ifdef _WIN32
    constexpr char separator = ';';
#else
    constexpr char separator = ':';
#endif
    while (!remaining.empty()) {
        const auto end = remaining.find(separator);
        const auto directory = end < remaining.size() ? remaining.substr(0, end) : remaining;
        remaining = end < remaining.size() ? remaining.substr(end + 1) : std::string_view{};
        if (!directory.empty()) {
            materialize_trust_directory(*store, directory, configured_directory);
        }
    }
    return tls_trust_store(clone_trust_store_snapshot(*store).release());
}

void tls_trust_store::store_deleter::operator()(x509_store_st* store) const noexcept {
    X509_STORE_free(store);
}

tls_trust_store::tls_trust_store(x509_store_st* store) noexcept :
    store_(store) {}

tls_trust_store::tls_trust_store(const tls_trust_store& other) {
    if (other.store_ != nullptr) {
        detail::require_openssl_ref_ok(X509_STORE_up_ref(other.store_.get()) == 1);
        store_.reset(other.store_.get());
    }
}

tls_trust_store::tls_trust_store(tls_trust_store&& other) noexcept = default;

tls_trust_store& tls_trust_store::operator=(const tls_trust_store& other) {
    if (this != &other) {
        *this = tls_trust_store(other);
    }
    return *this;
}

tls_trust_store& tls_trust_store::operator=(tls_trust_store&& other) noexcept = default;

tls_trust_store::~tls_trust_store() = default;

void tls_trust_store::install(SSL_CTX& context) const noexcept {
    SSL_CTX_set1_cert_store(&context, store_.get());
}

x509_store_st* detail::tls_trust_store_access::native_handle(const tls_trust_store& store) noexcept {
    return store.store_.get();
}

void detail::cleanse_secret_string(std::string& secret, bool release_capacity) noexcept {
    if (!secret.empty()) {
        OPENSSL_cleanse(secret.data(), secret.size());
    }
    if (release_capacity) {
        std::string{}.swap(secret);
    } else {
        secret.clear();
    }
}

void detail::cleanse_tls_identity(tls_identity_config& identity) noexcept {
    cleanse_secret_string(identity.private_key_password_);
    if (auto* pem = std::get_if<tls_identity_pem>(&identity.source_)) {
        cleanse_secret_string(pem->private_key_pem_);
        cleanse_secret_string(pem->certificate_chain_pem_);
    }
}

detail::tls_identity_source_kind detail::validate_tls_identity_source(const tls_identity_config& identity) {
    if (const auto* files = std::get_if<tls_identity_files>(&identity.source_)) {
        if (files->certificate_chain_file_.empty() || files->private_key_file_.empty()) {
            throw std::invalid_argument("TLS file identity requires both certificate chain and private key");
        }
        (void)make_tls_file_name(files->certificate_chain_file_);
        (void)make_tls_file_name(files->private_key_file_);
        return tls_identity_source_kind::files;
    }
    const auto& pem = std::get<tls_identity_pem>(identity.source_);
    if (pem.certificate_chain_pem_.empty() || pem.private_key_pem_.empty()) {
        throw std::invalid_argument("in-memory TLS identity requires both certificate chain and private key PEM");
    }
    return tls_identity_source_kind::pem;
}

}  // namespace ruvia
