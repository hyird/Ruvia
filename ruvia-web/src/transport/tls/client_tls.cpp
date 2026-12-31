#include "ruvia/client_tls.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <exception>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include "ruvia/blocking_pool.h"
#include "ruvia/detail/fnv1a.h"
#include "ruvia/dns_resolver.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "transport/tls/tls.h"

namespace ruvia::detail {

// The credentials every copy of one storage shares, on every worker. Idle
// until a caller starts the one parse in flight; a parse that runs settles the
// material for good, with credentials or with the configuration's failure,
// while a flight that ends without running leaves it idle for the next caller.
struct client_tls_material final {
    ~client_tls_material() {
        erase_secrets();
    }
    void erase_secrets() noexcept {
        cleanse_secret_string(password_, true);
        cleanse_secret_string(private_key_pem_, true);
        cleanse_secret_string(certificate_chain_pem_, true);
        std::string{}.swap(ca_pem_);
    }

    [[nodiscard]] bool settled() const noexcept {
        return settled_.load(std::memory_order_acquire);
    }

    // Requested once the parse in flight ends; empty while idle or settled.
    [[nodiscard]] stop_token running_flight() {
        std::lock_guard lock(mutex_);
        return flight_ != nullptr ? flight_->token() : stop_token{};
    }

    // Makes `flight` the parse in flight of an idle material. Returns false,
    // keeping `flight`, once another caller started one or the material settled.
    [[nodiscard]] bool start_flight(std::unique_ptr<stop_source>& flight) {
        std::lock_guard lock(mutex_);
        if (flight_ != nullptr || settled_.load(std::memory_order_relaxed)) {
            return false;
        }
        flight_ = std::move(flight);
        return true;
    }

    // The one credential parse, on the pool thread of the flight's callable
    // (or directly when all inputs are in-memory PEM on a worker without a pool):
    // the flight alone reads secrets and writes credentials until settled_ is published.
    void parse(const client_tls_config_storage& config) noexcept {
        try {
            std::optional<tls_trust_store> trust;
            if (config.mode_ == client_tls_mode::verify_identity && !config.insecure_skip_verify_) {
                trust = config.ca_file_
                    ? load_tls_trust_store(*config.ca_file_)
                    : (!ca_pem_.empty() ? tls_trust_store::load_pem(ca_pem_) : tls_trust_store::load_default());
            }
            std::optional<tls_certificate> certificate;
            if (config.identity_) {
                certificate = load_tls_certificate(*config.identity_, password_);
            } else if (!certificate_chain_pem_.empty()) {
                certificate = tls_certificate::load_pem(certificate_chain_pem_, private_key_pem_, password_);
            }
            trust_store_ = std::move(trust);
            certificate_ = std::move(certificate);
        } catch (...) {
            failure_ = std::current_exception();
        }
        erase_secrets();
    }

    // Ends the flight, settling the material when it parsed, and wakes every
    // follower outside the lock.
    void end_flight(bool parsed) noexcept {
        std::unique_ptr<stop_source> ended;
        {
            std::lock_guard lock(mutex_);
            ended = std::move(flight_);
            if (parsed) {
                settled_.store(true, std::memory_order_release);
            }
        }
        ended->request_stop();
    }

    std::mutex mutex_;
    // Guarded by mutex_.
    std::unique_ptr<stop_source> flight_;
    std::atomic<bool> settled_{false};
    bool has_ca_pem_{false};
    std::string ca_pem_;
    std::string certificate_chain_pem_;
    std::string private_key_pem_;
    std::string password_;
    // Immutable once settled_ is published.
    std::optional<tls_trust_store> trust_store_;
    std::optional<tls_certificate> certificate_;
    std::exception_ptr failure_;
};

}  // namespace ruvia::detail

namespace ruvia {
namespace {

using detail::client_tls_material;

// The one hold on a started flight, owned by its blocking callable so the
// flight ends exactly once wherever that callable retires: its parse settles
// the material; a callable dropped without running (a full queue, a stopped
// pool, a worker without one) leaves it idle. Either end wakes the followers.
class client_tls_flight_lead final {
public:
    explicit client_tls_flight_lead(std::shared_ptr<client_tls_material> material) noexcept :
        material_(std::move(material)) {}
    client_tls_flight_lead(const client_tls_flight_lead&) = delete;
    client_tls_flight_lead& operator=(const client_tls_flight_lead&) = delete;
    client_tls_flight_lead(client_tls_flight_lead&&) noexcept = default;
    client_tls_flight_lead& operator=(client_tls_flight_lead&&) = delete;
    ~client_tls_flight_lead() {
        if (material_ != nullptr) {
            material_->end_flight(false);
        }
    }

    void parse(const client_tls_config_storage& config) noexcept {
        const auto material = std::move(material_);
        material->parse(config);
        material->end_flight(true);
    }

private:
    std::shared_ptr<client_tls_material> material_;
};

constexpr std::array<unsigned char, 9> http11_alpn = {8, 'h', 't', 't', 'p', '/', '1', '.', '1'};
constexpr std::array<unsigned char, 3> http2_alpn = {2, 'h', '2'};
constexpr std::array<unsigned char, 12> negotiated_http_alpn = {2, 'h', '2', 8, 'h', 't', 't', 'p', '/', '1', '.', '1'};

[[nodiscard]] bool configure_client_tls_peer_identity(SSL& connection, std::string_view host, bool ip_address) noexcept {
    X509_VERIFY_PARAM* const parameters = SSL_get0_param(&connection);
    if (ip_address) {
        return X509_VERIFY_PARAM_set1_host(parameters, nullptr, 0) == 1 && X509_VERIFY_PARAM_set1_ip_asc(parameters, host.data()) == 1;
    }
    // RFC 9110 §4.3.4 / RFC 9525 §6.3: DNS-ID only, never the subject Common
    // Name, and a wildcard only as the complete left-most label.
    X509_VERIFY_PARAM_set_hostflags(parameters, X509_CHECK_FLAG_NEVER_CHECK_SUBJECT | X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
    return X509_VERIFY_PARAM_set1_ip(parameters, nullptr, 0) == 1 && X509_VERIFY_PARAM_set1_host(parameters, host.data(), host.size()) == 1;
}

[[nodiscard]] std::string_view client_tls_setup_error_message(client_tls_setup_error error) noexcept {
    switch (error) {
        case client_tls_setup_error::none:
            return {};
        case client_tls_setup_error::reset_failed:
            return "failed to reset TLS stream";
        case client_tls_setup_error::sni_failed:
            return "failed to set TLS SNI host";
        case client_tls_setup_error::alpn_failed:
            return "failed to configure TLS ALPN";
        case client_tls_setup_error::peer_identity_failed:
            return "failed to configure TLS peer identity";
    }
    std::terminate();
}

class client_tls_setup_category_type final : public std::error_category {
public:
    [[nodiscard]] const char* name() const noexcept override {
        return "client TLS setup";
    }
    [[nodiscard]] std::string message(int value) const override {
        return std::string(client_tls_setup_error_message(static_cast<client_tls_setup_error>(value)));
    }
};

[[nodiscard]] std::uint64_t fnv1a_mix(std::uint64_t hash, std::string_view text) noexcept {
    return detail::fnv1a_accumulate_byte(detail::fnv1a_accumulate(hash, text), 0xFFU);
}

template <typename value_type>
[[nodiscard]] std::uint64_t fnv1a_mix_scalar(std::uint64_t hash, value_type value) noexcept {
    const auto bytes = std::bit_cast<std::array<std::uint8_t, sizeof(value_type)>>(value);
    return fnv1a_mix(hash, std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
}

template <typename tls_config_type>
[[nodiscard]] std::uint64_t compute_client_tls_profile_id(const tls_config_type& config, bool disabled, bool insecure_skip_verify, const std::optional<tls_file_name>& ca_file, const std::optional<tls_identity_files>& identity_files) noexcept {
    if (disabled) {
        return 0;
    }
    std::uint64_t hash = detail::fnv1a_offset_basis;
    hash = fnv1a_mix_scalar(hash, insecure_skip_verify);
    hash = fnv1a_mix_scalar(hash, config.minimum_version_);
    hash = fnv1a_mix_scalar(hash, config.ktls_);
    hash = fnv1a_mix_scalar(hash, config.max_outgoing_records_);
    hash = fnv1a_mix_scalar(hash, ca_file.has_value());
    if (ca_file.has_value()) {
        hash = fnv1a_mix(hash, std::string_view(tls_file_name_c_str(*ca_file), ca_file->size()));
    }
    hash = fnv1a_mix(hash, config.ca_pem_);
    hash = fnv1a_mix_scalar(hash, config.identity_.has_value());
    if (config.identity_.has_value()) {
        const auto& identity = *config.identity_;
        if (identity_files.has_value()) {
            hash = fnv1a_mix(hash, std::string_view(tls_file_name_c_str(identity_files->certificate_chain_file_), identity_files->certificate_chain_file_.size()));
            hash = fnv1a_mix(hash, std::string_view(tls_file_name_c_str(identity_files->private_key_file_), identity_files->private_key_file_.size()));
        }
        hash = fnv1a_mix(hash, identity.certificate_chain_pem_);
        hash = fnv1a_mix(hash, identity.private_key_pem_);
        hash = fnv1a_mix(hash, identity.private_key_password_);
    }
    hash = fnv1a_mix_scalar(hash, config.server_name_.has_value());
    if (config.server_name_.has_value()) {
        hash = fnv1a_mix(hash, *config.server_name_);
    }
    return hash == 0 ? 1ULL : hash;
}

template <typename tls_config_type>
void validate_client_tls_common(const tls_config_type& config, bool disabled, bool insecure_skip_verify) {
    validate_tls_record_limit(config.max_outgoing_records_);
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
    if (disabled && (config.ca_file_.has_value() || !config.ca_pem_.empty() || config.identity_.has_value() || config.server_name_.has_value())) {
        throw std::invalid_argument("disabled TLS must not have TLS credentials or a server name");
    }
    if (insecure_skip_verify && (config.ca_file_.has_value() || !config.ca_pem_.empty())) {
        throw std::invalid_argument("insecure_skip_verify TLS must not specify a CA bundle");
    }
    if (config.identity_.has_value()) {
        const auto& identity = *config.identity_;
        if (!identity.ocsp_response_.empty()) {
            throw std::invalid_argument("client TLS identities must not carry an OCSP response");
        }
        (void)detail::validate_tls_identity_source(identity);
    }
}

}  // namespace
[[nodiscard]] std::span<const unsigned char> client_alpn_bytes(client_alpn mode) noexcept {
    switch (mode) {
        case client_alpn::none:
            return {};
        case client_alpn::http11:
            return http11_alpn;
        case client_alpn::http2:
            return http2_alpn;
        case client_alpn::negotiate:
            return negotiated_http_alpn;
    }
    std::terminate();
}

void validate_client_tls_config(const client_tls_config& config) {
    if (config.mode_ != client_tls_mode::verify_identity && config.mode_ != client_tls_mode::disabled) {
        throw std::invalid_argument("invalid client TLS mode");
    }
    validate_client_tls_common(config, config.mode_ == client_tls_mode::disabled, false);
}

void validate_http_client_tls_config(const http_client_tls_config& config) {
    if (config.mode_ != http_client_tls_mode::verify_identity && config.mode_ != http_client_tls_mode::disabled && config.mode_ != http_client_tls_mode::insecure_skip_verify) {
        throw std::invalid_argument("invalid HTTP client TLS mode");
    }
    validate_client_tls_common(config, config.mode_ == http_client_tls_mode::disabled, config.mode_ == http_client_tls_mode::insecure_skip_verify);
}

client_tls_config_storage::client_tls_config_storage(const client_tls_config& source_value) :
    mode_(source_value.mode_),
    insecure_skip_verify_(false),
    minimum_version_(source_value.minimum_version_),
    ktls_(source_value.ktls_),
    max_outgoing_records_(source_value.max_outgoing_records_),
    has_identity_(source_value.identity_.has_value()) {
    validate_client_tls_config(source_value);
    if (source_value.ca_file_.has_value()) {
        ca_file_.emplace(make_tls_file_name(*source_value.ca_file_));
    }
    if (source_value.identity_.has_value() && source_value.identity_->certificate_chain_pem_.empty()) {
        identity_.emplace(make_tls_identity_files(*source_value.identity_));
    }
    if (source_value.server_name_.has_value()) {
        server_name_.emplace(*source_value.server_name_);
    }
    profile_id_ = compute_client_tls_profile_id(source_value, mode_ == client_tls_mode::disabled, false, ca_file_, identity_);
    if (mode_ != client_tls_mode::disabled) {
        material_ = std::make_shared<client_tls_material>();
        if (!source_value.ca_pem_.empty()) {
            material_->has_ca_pem_ = true;
            material_->ca_pem_.assign(source_value.ca_pem_);
        }
        if (source_value.identity_) {
            material_->certificate_chain_pem_.assign(source_value.identity_->certificate_chain_pem_);
            material_->private_key_pem_.assign(source_value.identity_->private_key_pem_);
            material_->password_.assign(source_value.identity_->private_key_password_);
        }
    }
}

client_tls_config_storage::client_tls_config_storage(const http_client_tls_config& source_value) :
    mode_(source_value.mode_ == http_client_tls_mode::disabled ? client_tls_mode::disabled : client_tls_mode::verify_identity),
    insecure_skip_verify_(source_value.mode_ == http_client_tls_mode::insecure_skip_verify),
    minimum_version_(source_value.minimum_version_),
    ktls_(source_value.ktls_),
    max_outgoing_records_(source_value.max_outgoing_records_),
    has_identity_(source_value.identity_.has_value()) {
    validate_http_client_tls_config(source_value);
    if (source_value.ca_file_.has_value()) {
        ca_file_.emplace(make_tls_file_name(*source_value.ca_file_));
    }
    if (source_value.identity_.has_value() && source_value.identity_->certificate_chain_pem_.empty()) {
        identity_.emplace(make_tls_identity_files(*source_value.identity_));
    }
    if (source_value.server_name_.has_value()) {
        server_name_.emplace(*source_value.server_name_);
    }
    profile_id_ = compute_client_tls_profile_id(source_value, mode_ == client_tls_mode::disabled, insecure_skip_verify_, ca_file_, identity_);
    if (mode_ != client_tls_mode::disabled) {
        material_ = std::make_shared<client_tls_material>();
        if (!source_value.ca_pem_.empty()) {
            material_->has_ca_pem_ = true;
            material_->ca_pem_.assign(source_value.ca_pem_);
        }
        if (source_value.identity_) {
            material_->certificate_chain_pem_.assign(source_value.identity_->certificate_chain_pem_);
            material_->private_key_pem_.assign(source_value.identity_->private_key_pem_);
            material_->password_.assign(source_value.identity_->private_key_password_);
        }
    }
}

bool client_tls_config_storage::requires_filesystem_io() const noexcept {
    if (mode_ == client_tls_mode::disabled || material_ == nullptr) {
        return false;
    }
    if (insecure_skip_verify_) {
        return identity_.has_value();
    }
    // File-backed CA, system trust directory walk (neither ca_file_ nor ca_pem_),
    // or file-backed identity requires filesystem I/O.
    return ca_file_.has_value() || !material_->has_ca_pem_ || identity_.has_value();
}

task<client_tls_config_storage> prepare_client_tls_config(worker_ref worker, client_tls_config_storage config, operation_options options) {
    const operation_deadline deadline(options.timeout_);
    const auto check = [&] {
        if (options.stop_token_.stop_requested()) {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled), "client TLS preparation cancelled");
        }
        if (deadline.expired()) {
            throw std::system_error(std::make_error_code(std::errc::timed_out), "client TLS preparation deadline expired");
        }
    };
    check();
    if (config.material_ == nullptr) {
        co_return std::move(config);
    }
    const auto material = config.material_;
    std::unique_ptr<stop_source> flight;
    bool leading = false;
    while (!leading && !material->settled()) {
        if (const auto running = material->running_flight(); running.has_state()) {
            // A follower holds no blocking-pool admission and owns no read, so
            // its own stop token and deadline end its wait.
            sleep_status woken{};
            {
                stop_group wake{options.stop_token_, running};
                woken = co_await sleep_until(worker, deadline.deadline().value_or((std::chrono::steady_clock::time_point::max)()), wake.token());
            }
            check();
            if (woken == sleep_status::worker_stopping && !running.stop_requested()) {
                // The worker's timers stopped with the read still in flight:
                // the status the leader's own offload reports for that.
                blocking_result<void>::from_status(blocking_status::worker_stopping).take_value();
            }
            continue;
        }
        if (flight == nullptr) {
            flight = std::make_unique<stop_source>();
        }
        leading = material->start_flight(flight);
    }
    if (leading) {
        // Always offload PEM parsing and file I/O to the blocking pool so
        // OpenSSL parsing never stalls the Worker event loop. Do not cancel
        // the blocking wait: OpenSSL cannot interrupt a file read, and
        // retiring the owner must join that read before reporting completion.
        // The read settles the material for every follower even if this caller
        // stopped meanwhile.
        auto result = co_await run_blocking_joined(std::move(worker), [config = std::move(config), lead = client_tls_flight_lead(material)]() mutable {
            lead.parse(config);
            return std::move(config);
        });
        check();
        config = std::move(result).take_value();
    }
    if (material->failure_) {
        std::rethrow_exception(material->failure_);
    }
    config.trust_store_ = material->trust_store_;
    if (material->certificate_) {
        config.certificate_.emplace(*material->certificate_);
    } else {
        config.certificate_.reset();
    }
    co_return std::move(config);
}

client_tls_config_storage::client_tls_config_storage(const client_tls_config_storage&) = default;

void configure_client_tls_context(SSL_CTX& context_value, const client_tls_config_storage& config) {
    if (config.mode_ == client_tls_mode::disabled) {
        throw std::invalid_argument("client TLS context requires TLS to be enabled");
    }
    apply_tls_protocol_policy(context_value, config.max_outgoing_records_);
#if defined(__linux__) && defined(SSL_OP_ENABLE_KTLS) && !defined(OPENSSL_NO_KTLS)
    if (config.ktls_) {
        SSL_CTX_set_options(&context_value, SSL_OP_ENABLE_KTLS);
    }
#endif
    if (SSL_CTX_set_min_proto_version(&context_value, static_cast<int>(config.minimum_version_)) != 1) {
        ERR_clear_error();
        throw std::runtime_error("failed to configure client TLS minimum version");
    }
    if (!config.insecure_skip_verify_) {
        SSL_CTX_set_verify(&context_value, SSL_VERIFY_PEER, nullptr);
        if (!config.trust_store_.has_value()) {
            throw std::logic_error("client TLS trust store was not parsed");
        }
        config.trust_store_->install(context_value);
    } else {
        SSL_CTX_set_verify(&context_value, SSL_VERIFY_NONE, nullptr);
    }
    if (!config.has_identity_) {
        return;
    }
    if (!config.certificate_.has_value()) {
        throw std::logic_error("client TLS certificate was not parsed");
    }
    config.certificate_->install(context_value);
}

client_tls_setup_error prepare_client_tls_stream(SSL& ssl, std::string_view host, std::span<const unsigned char> protocols) {
    const bool is_ip_address = is_client_ip_address(host);
    if (!is_ip_address && !is_valid_dns_host(host)) {
        return client_tls_setup_error::sni_failed;
    }
    if (!is_ip_address && host.ends_with('.')) {
        host.remove_suffix(1);
    }
    const auto fail_openssl = [](client_tls_setup_error error) noexcept {
        ERR_clear_error();
        return error;
    };
    if (SSL_clear(&ssl) != 1) {
        return fail_openssl(client_tls_setup_error::reset_failed);
    }
    // SNI is DNS-only. The SNI setter and OpenSSL's textual IP parser both
    // require a terminated string, unlike the DNS identity setter.
    std::array<char, 254> tls_host_buffer;
    std::ranges::copy(host, tls_host_buffer.begin());
    tls_host_buffer[host.size()] = '\0';
    if (!is_ip_address && SSL_set_tlsext_host_name(&ssl, tls_host_buffer.data()) != 1) {
        return fail_openssl(client_tls_setup_error::sni_failed);
    }
    if (SSL_get_verify_mode(&ssl) != SSL_VERIFY_NONE && !configure_client_tls_peer_identity(ssl, {tls_host_buffer.data(), host.size()}, is_ip_address)) {
        return fail_openssl(client_tls_setup_error::peer_identity_failed);
    }
    if (protocols.size() > 65535U || !std::in_range<unsigned int>(protocols.size())) {
        return client_tls_setup_error::alpn_failed;
    }
    if (SSL_set_alpn_protos(&ssl, protocols.empty() ? nullptr : protocols.data(), static_cast<unsigned int>(protocols.size())) != 0) {
        return fail_openssl(client_tls_setup_error::alpn_failed);
    }
    return client_tls_setup_error::none;
}

std::error_code make_client_tls_setup_error_code(client_tls_setup_error error) noexcept {
    static const client_tls_setup_category_type category;
    return {static_cast<int>(error), category};
}

}  // namespace ruvia
