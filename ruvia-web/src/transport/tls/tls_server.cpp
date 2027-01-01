#include "transport/tls/tls_server.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <asio/ip/address.hpp>
#include <asio/ssl/context.hpp>
#include <asio/ssl/verify_mode.hpp>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ocsp.h>
#include <openssl/params.h>
#include <openssl/ssl.h>

#include "atomic_snapshot.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/async_semaphore.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/crypto.h"
#include "ruvia/http_client_types.h"
#include "ruvia/ip_address.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"
#include "server/listener/server_listener.h"
#include "server/server_options.h"
#include "transport/asio_ip_endpoint.h"
#include "transport/dns/dns_resolver.h"
#include "transport/tls/openssl_raii.h"
#include "transport/tls/tls.h"
#include "transport/tls/tls_client_hello_wire.h"
#if defined(RUVIA_ENABLE_HTTP3)
#include "transport/quic/http3_quic_tls.h"
#endif

namespace ruvia {
namespace {

// Never move a secret-bearing config between coroutine/lambda frames: an SSO
// move may leave bytes in its source. One stable, process-owned payload crosses
// the pool boundary, and every incoming/partially populated copy is cleansed.
struct owned_identity final {
    tls_identity_config value_;
    ~owned_identity() {
        detail::cleanse_tls_identity(value_);
    }
};

using owned_identity_pointer = std::unique_ptr<owned_identity>;

void require_writer(const worker_ref& caller, const wait_result<async_semaphore::permit>& lease) {
    if (!lease.has_value() || !caller.accepting()) {
        throw std::runtime_error("TLS certificate mutation caller is stopping");
    }
}

}  // namespace

struct tls_certificate_store::state final {
    async_semaphore writer_{1};
    detail::atomic_snapshot<detail::tls_certificate_snapshot> snapshot_{std::make_shared<const detail::tls_certificate_snapshot>()};

    [[nodiscard]] static task<void> insert_or_assign(std::shared_ptr<state> owner, worker_ref caller, tls_certificate_id id, owned_identity_pointer identity) {
        const auto lease = co_await owner->writer_.acquire(caller);
        require_writer(caller, lease);
        auto prepared = co_await run_blocking_joined(caller, [current = owner->snapshot_.load(), id, identity = std::move(identity)]() mutable {
            auto certificate = std::make_shared<const tls_certificate>(detail::load_server_tls_certificate(identity->value_));
            identity.reset();
            auto next = std::make_shared<detail::tls_certificate_snapshot>(*current);
            next->insert_or_assign(id, std::move(certificate));
            return next;
        });
        auto next = std::move(prepared).take_value();
        require_writer(caller, lease);
        owner->snapshot_.store(std::move(next));
    }

    [[nodiscard]] static task<bool> erase(std::shared_ptr<state> owner, worker_ref caller, tls_certificate_id id) {
        const auto lease = co_await owner->writer_.acquire(caller);
        require_writer(caller, lease);
        auto current = owner->snapshot_.load();
        if (!current->contains(id)) {
            co_return false;
        }
        // Copying an arbitrarily large immutable map is real preparation, not
        // a synchronous erase disguised by posting a closure to the caller.
        auto prepared = co_await run_blocking_joined(caller, [current = std::move(current), id] {
            auto next = std::make_shared<detail::tls_certificate_snapshot>(*current);
            next->erase(id);
            return next;
        });
        auto next = std::move(prepared).take_value();
        require_writer(caller, lease);
        owner->snapshot_.store(std::move(next));
        co_return true;
    }
};

tls_certificate_store::tls_certificate_store() :
    state_(std::make_shared<state>()) {}
tls_certificate_store::~tls_certificate_store() = default;

task<void> tls_certificate_store::insert_or_assign(worker_ref caller, tls_certificate_id id, tls_identity_config identity) {
    const detail::tls_identity_cleanser cleanse{identity};
    auto owner = state_;
    if (id == 0) {
        throw std::invalid_argument("TLS certificate ID zero is reserved");
    }
    auto owned = std::make_unique<owned_identity>();
    if (auto* files = std::get_if<tls_identity_files>(&identity.source_)) {
        owned->value_.source_ = tls_identity_files{
            .certificate_chain_file_ = std::move(files->certificate_chain_file_),
            .private_key_file_ = std::move(files->private_key_file_),
        };
    } else {
        const auto& pem = std::get<tls_identity_pem>(identity.source_);
        owned->value_.source_ = tls_identity_pem{
            .certificate_chain_pem_ = std::string(pem.certificate_chain_pem_),
            .private_key_pem_ = std::string(pem.private_key_pem_),
        };
    }
    owned->value_.private_key_password_.assign(identity.private_key_password_);
    return state::insert_or_assign(std::move(owner), std::move(caller), id, std::move(owned));
}

task<bool> tls_certificate_store::erase(worker_ref caller, tls_certificate_id id) {
    return state::erase(state_, std::move(caller), id);
}

bool tls_certificate_store::contains(tls_certificate_id id) const noexcept {
    return state_->snapshot_.load()->contains(id);
}

std::size_t tls_certificate_store::size() const noexcept {
    return state_->snapshot_.load()->size();
}

bool tls_certificate_selection::offers_signature_algorithm(std::uint16_t algorithm) const noexcept {
    return std::ranges::find(signature_algorithms_, algorithm) != signature_algorithms_.end();
}

std::shared_ptr<const detail::tls_certificate_snapshot> detail::tls_certificate_store_access::snapshot(const tls_certificate_store& store) noexcept {
    return store.state_->snapshot_.load();
}

}  // namespace ruvia

namespace ruvia::detail {
namespace {

constexpr auto ticket_epoch_length = std::chrono::duration_cast<std::chrono::steady_clock::duration>(tls_session_lifetime);

[[nodiscard]] std::uint64_t ticket_elapsed_ticks(std::chrono::steady_clock::time_point origin, std::chrono::steady_clock::time_point now) noexcept {
    // Across the clock's epoch the elapsed ticks may not fit a signed duration.
    return now <= origin ? 0 : static_cast<std::uint64_t>(now.time_since_epoch().count()) - static_cast<std::uint64_t>(origin.time_since_epoch().count());
}

[[nodiscard]] std::optional<tls_session_ticket_key> generate_ticket_key() noexcept {
    tls_session_ticket_key key;
    if (!fill_random_bytes(std::as_writable_bytes(std::span(key.name_))) || !fill_random_bytes(std::as_writable_bytes(std::span(key.hmac_key_))) || !fill_random_bytes(std::as_writable_bytes(std::span(key.aes_key_)))) {
        return std::nullopt;
    }
    return key;
}

// The ex_data slot that points every TLS context of a listener at its
// worker's key set. Allocated by the first install(), at startup.
[[nodiscard]] int ticket_key_set_index() noexcept {
    static const int index = SSL_CTX_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
    return index;
}

[[nodiscard]] bool set_ticket_mac_key(EVP_MAC_CTX& mac, const tls_session_ticket_key& key) noexcept {
    char digest_name[] = "SHA256";
    const OSSL_PARAM parameters[] = {
        OSSL_PARAM_construct_octet_string(OSSL_MAC_PARAM_KEY, const_cast<unsigned char*>(key.hmac_key_.data()), key.hmac_key_.size()),
        OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST, digest_name, 0),
        OSSL_PARAM_construct_end(),
    };
    return EVP_MAC_CTX_set_params(&mac, parameters) == 1;
}

[[nodiscard]] bool names_key(const std::optional<tls_session_ticket_key>& key, const unsigned char* name) noexcept {
    return key.has_value() && constant_time_bytes_equal(std::string_view(reinterpret_cast<const char*>(key->name_.data()), key->name_.size()), std::string_view(reinterpret_cast<const char*>(name), key->name_.size()));
}

}  // namespace

tls_session_ticket_key::~tls_session_ticket_key() {
    OPENSSL_cleanse(name_.data(), name_.size());
    OPENSSL_cleanse(hmac_key_.data(), hmac_key_.size());
    OPENSSL_cleanse(aes_key_.data(), aes_key_.size());
}

tls_session_ticket_key_ring::tls_session_ticket_key_ring(std::chrono::steady_clock::time_point origin) :
    origin_(origin),
    current_(generate_ticket_key()) {
    if (!current_.has_value()) {
        throw std::runtime_error("failed to generate TLS session ticket keys");
    }
}

std::uint64_t tls_session_ticket_key_ring::epoch_at(std::chrono::steady_clock::time_point now) const noexcept {
    return ticket_elapsed_ticks(origin_, now) / static_cast<std::uint64_t>(ticket_epoch_length.count());
}

std::chrono::steady_clock::time_point tls_session_ticket_key_ring::next_rotation(std::chrono::steady_clock::time_point now) const noexcept {
    using duration = std::chrono::steady_clock::duration;
    const auto offset = ticket_elapsed_ticks(origin_, now) % static_cast<std::uint64_t>(ticket_epoch_length.count());
    return deadline_after((std::max)(now, origin_), ticket_epoch_length - duration(static_cast<duration::rep>(offset)));
}

bool tls_session_ticket_key_ring::copy_to(std::chrono::steady_clock::time_point now, tls_session_ticket_key_set& target) {
    std::optional<tls_session_ticket_key> retired_previous;
    std::optional<tls_session_ticket_key> retired_current;
    std::optional<tls_session_ticket_key> retired_target_current;
    std::optional<tls_session_ticket_key> retired_target_previous;
    std::optional<tls_session_ticket_key> next_current;
    std::optional<tls_session_ticket_key> next_previous;
    std::optional<tls_session_ticket_key> candidate;
    bool needs_generation = false;
    bool has_current = false;
    {
        const std::lock_guard lock(mutex_);
        const auto epoch = epoch_at(now);
        needs_generation = epoch > epoch_ || !current_.has_value();
        if (!needs_generation) {
            next_current = current_;
            next_previous = previous_;
            has_current = current_.has_value();
        }
    }
    if (!needs_generation) {
        retired_target_current = std::exchange(target.current_, std::move(next_current));
        retired_target_previous = std::exchange(target.previous_, std::move(next_previous));
        return has_current;
    }
    candidate = generate_ticket_key();
    {
        const std::lock_guard lock(mutex_);
        const auto epoch = epoch_at(now);
        if (epoch > epoch_) {
            // The previous key's validity ended with the old epoch; the current
            // key stays valid for decryption through exactly one more epoch.
            retired_previous.swap(previous_);
            if (epoch == epoch_ + 1) {
                previous_ = current_;
            }
            retired_current.swap(current_);
            epoch_ = epoch;
        }
        if (!current_.has_value() && candidate.has_value()) {
            current_.swap(candidate);
        }
        next_current = current_;
        next_previous = previous_;
        has_current = current_.has_value();
    }
    retired_target_current = std::exchange(target.current_, std::move(next_current));
    retired_target_previous = std::exchange(target.previous_, std::move(next_previous));
    return has_current;
}

tls_session_ticket_key_set::tls_session_ticket_key_set() :
    aes_256_cbc_(EVP_CIPHER_fetch(nullptr, "AES-256-CBC", nullptr)) {
    if (aes_256_cbc_ == nullptr) {
        ERR_clear_error();
        throw std::runtime_error("failed to fetch the TLS session ticket cipher");
    }
}

tls_session_ticket_key_set::~tls_session_ticket_key_set() {
    EVP_CIPHER_free(aes_256_cbc_);
}

void tls_session_ticket_key_set::install(SSL_CTX& context) {
    const int index = ticket_key_set_index();
    if (index < 0 || SSL_CTX_set_ex_data(&context, index, this) != 1 || SSL_CTX_set_tlsext_ticket_key_evp_cb(&context, &tls_session_ticket_key_set::protect_ticket) != 1) {
        ERR_clear_error();
        throw std::runtime_error("failed to install TLS session ticket keys");
    }
    (void)SSL_CTX_set_timeout(&context, static_cast<long>(tls_session_lifetime.count()));
}

// SSL_CTX_set_tlsext_ticket_key_evp_cb(3): returns 1 when the key is set up,
// 2 when it is set up and the resumed session gets a new ticket, 0 when no
// ticket is issued or the key name is unknown (full handshake), -1 on error.
// A ticket decrypted with the previous key is renewed. So is every TLS 1.3
// ticket, as OpenSSL does with its own keys: RFC 9846 §C.4 recommends against
// ticket reuse, so clients that consume tickets need a new one to keep
// resuming successive connections.
int tls_session_ticket_key_set::protect_ticket(SSL* ssl, unsigned char* key_name, unsigned char* iv, EVP_CIPHER_CTX* cipher, EVP_MAC_CTX* mac, int encrypt) noexcept {
    // OpenSSL calls the callback of the connection's initial context, but an
    // SNI switch may already have replaced the context; every context of the
    // listener points at the same set.
    const auto* keys = static_cast<const tls_session_ticket_key_set*>(SSL_CTX_get_ex_data(SSL_get_SSL_CTX(ssl), ticket_key_set_index()));
    if (keys == nullptr || cipher == nullptr || mac == nullptr) {
        return -1;
    }
    if (encrypt != 0) {
        if (!keys->current_.has_value()) {
            return 0;
        }
        const auto& key = *keys->current_;
        std::ranges::copy(key.name_, key_name);
        const int iv_size = EVP_CIPHER_get_iv_length(keys->aes_256_cbc_);
        if (iv_size <= 0 || iv_size > EVP_MAX_IV_LENGTH || !fill_random_bytes(std::as_writable_bytes(std::span<unsigned char>(iv, static_cast<std::size_t>(iv_size)))) || EVP_EncryptInit_ex2(cipher, keys->aes_256_cbc_, key.aes_key_.data(), iv, nullptr) != 1 || !set_ticket_mac_key(*mac, key)) {
            return -1;
        }
        return 1;
    }
    const bool current = names_key(keys->current_, key_name);
    if (!current && !names_key(keys->previous_, key_name)) {
        return 0;
    }
    const auto& key = current ? *keys->current_ : *keys->previous_;
    if (!set_ticket_mac_key(*mac, key) || EVP_DecryptInit_ex2(cipher, keys->aes_256_cbc_, key.aes_key_.data(), iv, nullptr) != 1) {
        return -1;
    }
    return current && SSL_version(ssl) != TLS1_3_VERSION ? 1 : 2;
}

namespace {

int client_hello_observation_index() noexcept {
    static const int index = SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
    return index;
}

int local_address_index() noexcept {
    static const int index = SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
    return index;
}

int http2_disabled_index() noexcept {
    static const int index = SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
    return index;
}

bool select_handshake_certificate(SSL* ssl, http_server_session_config& session, std::string_view server_name, int* alert) noexcept;

// OpenSSL reports each inbound handshake message once it is reassembled and
// before it processes it, so a ClientHello reaches the observer before the
// client hello, server_name and certificate callbacks run.
void deliver_client_hello(int writing, int content_type, const void* bytes, std::size_t size, SSL* ssl) noexcept {
    // msg_type and the 3-byte length (RFC 9846 §4) precede every body.
    if (writing != 0 || content_type != SSL3_RT_HANDSHAKE || size < 4 || *static_cast<const unsigned char*>(bytes) != SSL3_MT_CLIENT_HELLO) {
        return;
    }
    const auto* observation = static_cast<const tls_client_hello_observation*>(SSL_get_ex_data(ssl, client_hello_observation_index()));
    if (observation == nullptr || !observation->callback_) {
        return;
    }
    auto fields = observation->fields_;
    fields.message_ = std::span(static_cast<const std::byte*>(bytes), size);
    observation->callback_(server_observation_access::tls_client_hello(fields));
}

// TLS over TCP keeps the protocol policy's outgoing record count.
void observe_tcp_messages(int writing, int version, int content_type, const void* bytes, std::size_t size, SSL* ssl, void* argument) noexcept {
    count_tls_records(writing, version, content_type, bytes, size, ssl, argument);
    deliver_client_hello(writing, content_type, bytes, size, ssl);
}

// QUIC protects its own packets (RFC 9001 §4): there are no TLS records to count.
void observe_quic_messages(int writing, int, int content_type, const void* bytes, std::size_t size, SSL* ssl, void*) noexcept {
    deliver_client_hello(writing, content_type, bytes, size, ssl);
}

// Both HTTP and raw TLS listeners use server preference. The selector can
// remove h2 for this handshake without changing the listener's protocol list.
int select_tcp_alpn_protocol(SSL* ssl, const unsigned char** out, unsigned char* out_length, const unsigned char* in, unsigned int in_length, void* argument) noexcept {
    static constexpr std::string_view http_protocols =
#if defined(RUVIA_ENABLE_HTTP2)
        "\x02h2"
#endif
        "\x08http/1.1\x08http/1.0";
    const auto protocols = argument ? std::string_view(*static_cast<const std::string*>(argument)) : http_protocols;
    const auto wire = std::span(reinterpret_cast<const unsigned char*>(protocols.data()), protocols.size());
    if (SSL_get_ex_data(ssl, http2_disabled_index()) == nullptr) {
        return select_server_alpn(wire, out, out_length, in, in_length);
    }
    // Names are opaque: skip whole length-prefixed entries, including repeated
    // h2 entries, and keep the selected bytes in the original stable buffer.
    std::size_t offset = 0;
    int result = SSL_TLSEXT_ERR_ALERT_FATAL;
    const bool valid = for_each_tls_alpn(std::as_bytes(wire), [&](std::string_view protocol) {
        const auto size = protocol.size() + 1;
        if (result != SSL_TLSEXT_ERR_OK && protocol != "h2") {
            result = select_server_alpn(wire.subspan(offset, size), out, out_length, in, in_length);
        }
        offset += size;
    });
    return valid ? result : SSL_TLSEXT_ERR_ALERT_FATAL;
}

// RFC 6066 §3: a session never resumes under a server_name other than the one
// it was established with. Each connection's session ID context names its
// offered server_name (ASCII case-insensitively), and OpenSSL resumes a
// session -- TLS 1.2 by ticket or session ID, TLS 1.3 by PSK -- only when the
// contexts match, so any other name, or none, gets a full handshake (RFC 9846
// §4.7.1 permits declining such a PSK). Names longer than a context are bound
// by their SHA-256 digest.
int bind_session_to_server_name(SSL* ssl, int* alert, void* argument) noexcept {
    // Without server_name: one NUL byte, which no host name contains.
    std::array<unsigned char, SSL_MAX_SID_CTX_LENGTH> context{};
    std::size_t context_size = 1;
    const unsigned char* extension = nullptr;
    std::size_t extension_size = 0;
    auto& session = *static_cast<http_server_session_config*>(argument);
    // OpenSSL skips the ALPN selector entirely when the extension is absent.
    // QUIC must reject that ClientHello before resumption or 0-RTT (RFC 9001 §8.1).
    if (session.quic_tls_context_ && SSL_get_SSL_CTX(ssl) == session.quic_tls_context_->native_handle() && SSL_client_hello_get0_ext(ssl, TLSEXT_TYPE_application_layer_protocol_negotiation, &extension, &extension_size) != 1) {
        *alert = SSL_AD_NO_APPLICATION_PROTOCOL;
        return SSL_CLIENT_HELLO_ERROR;
    }
    std::string_view server_name;
    if (SSL_client_hello_get0_ext(ssl, TLSEXT_TYPE_server_name, &extension, &extension_size) == 1) {
        // One non-empty host_name entry: any other ServerNameList shape fails
        // the handshake before OpenSSL could resume a session under it.
        if (!parse_tls_server_name_extension(std::as_bytes(std::span<const unsigned char>(extension, extension_size)), true, TLSEXT_MAXLEN_host_name, server_name)) {
            *alert = SSL_AD_DECODE_ERROR;
            return SSL_CLIENT_HELLO_ERROR;
        }
        const auto name_size = server_name.size();
        if (name_size <= context.size()) {
            for (std::size_t i = 0; i < name_size; ++i) {
                context[i] = http_ascii_to_lower(static_cast<unsigned char>(server_name[i]));
            }
            context_size = name_size;
        } else {
            std::array<unsigned char, TLSEXT_MAXLEN_host_name> name;
            for (std::size_t i = 0; i < name_size; ++i) {
                name[i] = http_ascii_to_lower(static_cast<unsigned char>(server_name[i]));
            }
            if (!compute_sha256(std::as_bytes(std::span<const unsigned char>(name.data(), name_size)), std::span<std::byte, sha256_digest_size>(reinterpret_cast<std::byte*>(context.data()), sha256_digest_size))) {
                *alert = SSL_AD_INTERNAL_ERROR;
                return SSL_CLIENT_HELLO_ERROR;
            }
            context_size = sha256_digest_size;
        }
    }
    if (SSL_set_session_id_context(ssl, context.data(), static_cast<unsigned int>(context_size)) != 1) {
        *alert = SSL_AD_INTERNAL_ERROR;
        return SSL_CLIENT_HELLO_ERROR;
    }
    if (!select_handshake_certificate(ssl, session, server_name, alert)) {
        return SSL_CLIENT_HELLO_ERROR;
    }
    return SSL_CLIENT_HELLO_SUCCESS;
}

std::optional<std::span<const std::byte>> client_hello_list(SSL* ssl, unsigned int type, std::size_t prefix) noexcept {
    const unsigned char* bytes = nullptr;
    std::size_t size = 0;
    if (SSL_client_hello_get0_ext(ssl, type, &bytes, &size) != 1) {
        return std::span<const std::byte>{};
    }
    // Each requested extension contains at least one uint16 or one
    // nonempty, length-prefixed ALPN name. Only absence means no entries.
    return parse_tls_length_prefixed_list(std::as_bytes(std::span<const unsigned char>(bytes, size)), prefix, 2U);
}

template <typename t_type, std::size_t inline_capacity>
class inline_decoded_list final {
public:
    void reserve(std::size_t count) {
        if (count > inline_capacity) {
            heap_.reserve(count);
            using_heap_ = true;
        }
    }

    void push_back(t_type value) {
        emplace_back(std::move(value));
    }

    template <typename... arg_types>
    void emplace_back(arg_types&&... args) {
        if (!using_heap_) {
            if (inline_size_ < inline_capacity) {
                inline_[inline_size_++] = t_type(std::forward<arg_types>(args)...);
                return;
            }
            heap_.assign(inline_.begin(), inline_.begin() + inline_size_);
            using_heap_ = true;
        }
        heap_.emplace_back(std::forward<arg_types>(args)...);
    }

    [[nodiscard]] std::span<const t_type> span() const noexcept {
        return using_heap_ ? std::span<const t_type>(heap_) : std::span<const t_type>(inline_.data(), inline_size_);
    }

private:
    std::array<t_type, inline_capacity> inline_{};
    std::size_t inline_size_{0};
    bool using_heap_{false};
    std::vector<t_type> heap_{};
};

template <std::size_t inline_capacity>
[[nodiscard]] bool decode_u16_list(std::optional<std::span<const std::byte>> raw, inline_decoded_list<std::uint16_t, inline_capacity>& out) {
    if (!raw || (raw->size() % 2U) != 0U) {
        return false;
    }
    out.reserve(raw->size() / 2U);
    return for_each_tls_u16(*raw, [&out](std::uint16_t value) {
        out.push_back(value);
    });
}

template <std::size_t inline_capacity>
[[nodiscard]] bool decode_alpn_list(std::optional<std::span<const std::byte>> raw, inline_decoded_list<std::string_view, inline_capacity>& out) {
    if (!raw) {
        return false;
    }
    return for_each_tls_alpn(*raw, [&out](std::string_view proto) {
        out.emplace_back(proto);
    });
}

// ClientHello precedes OpenSSL's status_request parsing. Give this SSL its
// own requested staple so replacement cannot invalidate its selected pair.
bool present_fixed_identity(SSL& ssl, const http_server_tls_identities::identity& identity) noexcept {
    if (!identity.certificate_.present(ssl)) {
        return false;
    }
    const unsigned char* extension = nullptr;
    std::size_t size = 0;
    if (identity.ocsp_response_.empty() || SSL_client_hello_get0_ext(&ssl, TLSEXT_TYPE_status_request, &extension, &size) != 1 || size == 0 || extension[0] != TLSEXT_STATUSTYPE_ocsp) {
        return true;
    }
    openssl_bytes_ptr response(static_cast<unsigned char*>(OPENSSL_memdup(identity.ocsp_response_.data(), identity.ocsp_response_.size())));
    if (!response) {
        return false;
    }
    if (SSL_set_tlsext_status_ocsp_resp(&ssl, response.get(), static_cast<int>(identity.ocsp_response_.size())) != 1) {
        return false;
    }
    (void)response.release();
    return true;
}

int staple_ocsp_response(SSL* ssl, void*) noexcept {
    const unsigned char* response = nullptr;
    return SSL_get_tlsext_status_ocsp_resp(ssl, &response) > 0 ? SSL_TLSEXT_ERR_OK : SSL_TLSEXT_ERR_NOACK;
}

// Runs before session lookup, so neither resumption nor missing SNI bypasses a
// selector rejection. A HelloRetryRequest retains the first selected identity.
bool select_handshake_certificate(SSL* ssl, http_server_session_config& session, std::string_view server_name, int* alert) noexcept {
    if (SSL_get_certificate(ssl) != nullptr) {
        return true;
    }
    const auto& identities = *session.tls()->identities_;
    const auto* local = static_cast<const asio::ip::address*>(SSL_get_ex_data(ssl, local_address_index()));
    try {
        if (!identities.certificate_store_) {
            if (present_fixed_identity(*ssl, identities.select(server_name, local))) {
                return true;
            }
        } else {
            // Capture before calling user code: even a concurrent replacement
            // or a mutation made inside the callback cannot change this choice.
            const auto snapshot = tls_certificate_store_access::snapshot(*identities.certificate_store_);
            std::optional<tls_certificate_selection_result> selected;
            if (identities.default_certificate_ != 0) {
                selected.emplace(identities.default_certificate_);
            }
            if (identities.select_certificate_) {
                const auto* binding = static_cast<const tls_client_hello_observation*>(SSL_get_ex_data(ssl, client_hello_observation_index()));
                if (!binding || binding->fields_.endpoints_.connection_id() == 0 || local == nullptr) {
                    throw std::logic_error("TLS certificate selector requires connection metadata");
                }
                const unsigned char* ciphers = nullptr;
                const auto cipher_size = SSL_client_hello_get0_ciphers(ssl, &ciphers);
                inline_decoded_list<std::uint16_t, 64> cipher_suites;
                inline_decoded_list<std::uint16_t, 32> signature_algorithms;
                inline_decoded_list<std::uint16_t, 8> supported_versions;
                inline_decoded_list<std::uint16_t, 16> supported_groups;
                inline_decoded_list<std::string_view, 8> alpn;
                if (!decode_u16_list(std::span<const std::byte>{reinterpret_cast<const std::byte*>(ciphers), cipher_size}, cipher_suites) || !decode_u16_list(client_hello_list(ssl, TLSEXT_TYPE_signature_algorithms, 2), signature_algorithms) || !decode_u16_list(client_hello_list(ssl, TLSEXT_TYPE_supported_versions, 1), supported_versions) || !decode_u16_list(client_hello_list(ssl, TLSEXT_TYPE_supported_groups, 2), supported_groups) || !decode_alpn_list(client_hello_list(ssl, TLSEXT_TYPE_application_layer_protocol_negotiation, 2), alpn)) {
                    *alert = SSL_AD_DECODE_ERROR;
                    return false;
                }
                const auto& endpoints = binding->fields_.endpoints_;
                const tls_certificate_selection input{.connection_id_ = endpoints.connection_id(), .remote_address_ = endpoints.remote().address(), .remote_port_ = endpoints.remote().port(), .server_name_ = server_name, .local_address_ = local ? std::optional(to_ip_address(*local)) : std::nullopt, .local_port_ = endpoints.local().port(), .carrier_ = binding->fields_.carrier_, .legacy_version_ = static_cast<std::uint16_t>(SSL_client_hello_get0_legacy_version(ssl)), .cipher_suites_ = cipher_suites.span(), .signature_algorithms_ = signature_algorithms.span(), .supported_versions_ = supported_versions.span(), .supported_groups_ = supported_groups.span(), .alpn_ = alpn.span()};
                selected = (*identities.select_certificate_)(input);
                if (selected && binding->fields_.carrier_ == connection_carrier::tcp) {
                    if (selected->minimum_version_.has_value()) {
                        const auto minimum = *selected->minimum_version_;
                        if ((minimum != tls_version::tls_1_2 && minimum != tls_version::tls_1_3) || SSL_set_min_proto_version(ssl, static_cast<int>(minimum)) != 1) {
                            *alert = SSL_AD_INTERNAL_ERROR;
                            return false;
                        }
                    }
                    if (selected->allow_http2_ == false) {
                        const int index = http2_disabled_index();
                        if (index < 0 || SSL_set_ex_data(ssl, index, ssl) != 1) {
                            *alert = SSL_AD_INTERNAL_ERROR;
                            return false;
                        }
                    }
                }
            }
            if (selected) {
                if (const auto* cert = snapshot->find(selected->certificate_id_); cert != nullptr && cert->present(*ssl)) {
                    return true;
                }
            }
        }
    } catch (...) {
        *alert = SSL_AD_INTERNAL_ERROR;
        return false;
    }
    *alert = SSL_AD_ACCESS_DENIED;
    return false;
}

int acknowledge_server_name(SSL*, int*, void*) noexcept {
    return SSL_TLSEXT_ERR_OK;
}

enum class tls_context_family : unsigned char {
    tcp,
    quic,
};

void configure_family(http_server_session_config& session, tls_context_family family, bool observe_client_hello) {
    const auto* tls = session.tls();
    const bool quic = family == tls_context_family::quic;
    auto& context_value = (quic ? session.quic_tls_context_ : session.tls_context_).emplace(asio::ssl::context::tls_server);
    auto* native = context_value.native_handle();
    if (quic) {
#if defined(RUVIA_ENABLE_HTTP3)
        configure_http3_server_tls_context(*native, session.http3_->early_data_ ? http3_quic_early_data::enabled : http3_quic_early_data::disabled);
#endif
    } else {
        context_value.set_options(asio::ssl::context::default_workarounds | asio::ssl::context::no_sslv2 | asio::ssl::context::no_sslv3 | asio::ssl::context::no_tlsv1 | asio::ssl::context::single_dh_use);
        apply_tls_protocol_policy(*native, tls->max_outgoing_records_, tls->minimum_version_);
#if defined(__linux__) && defined(SSL_OP_ENABLE_KTLS) && !defined(OPENSSL_NO_KTLS)
        if (tls->ktls_) {
            SSL_CTX_set_options(native, SSL_OP_ENABLE_KTLS);
        }
#endif
        SSL_CTX_set_alpn_select_cb(native, select_tcp_alpn_protocol, session.connection_ ? &session.connection_->alpn_ : nullptr);
    }
    if (observe_client_hello) {
        SSL_CTX_set_msg_callback(native, quic ? observe_quic_messages : observe_tcp_messages);
    }
    // RFC 9325 §4.2.1: the server's order decides, whatever the client prefers.
    SSL_CTX_set_options(native, SSL_OP_CIPHER_SERVER_PREFERENCE);
    configure_http_server_client_certificates(*native, tls->client_certificates_);
    session.ticket_keys_->install(*native);
    // The client hello callback runs before OpenSSL looks up the offered
    // session, which the server_name callback would be too late for.
    SSL_CTX_set_client_hello_cb(native, &bind_session_to_server_name, &session);
    // The session outlives every SSL of its contexts, which its worker joins
    // before retiring them.
    SSL_CTX_set_tlsext_servername_callback(native, &acknowledge_server_name);
    SSL_CTX_set_tlsext_servername_arg(native, &session);
    SSL_CTX_set_tlsext_status_cb(native, &staple_ocsp_response);
}

}  // namespace

void configure_http_server_tls_contexts(http_server_session_config& session, bool observe_client_hello) {
    session.tls_context_.reset();
    session.quic_tls_context_.reset();
    session.ticket_keys_.reset();
    const auto* tls = session.tls();
    if (tls == nullptr) {
        return;
    }
    auto& ticket_keys = session.ticket_keys_.emplace();
    if (!tls_session_ticket_keys(*tls).copy_to(std::chrono::steady_clock::now(), ticket_keys)) {
        throw std::runtime_error("failed to generate TLS session ticket keys");
    }
    configure_family(session, tls_context_family::tcp, observe_client_hello);
#if defined(RUVIA_ENABLE_HTTP3)
    if (session.http3_.has_value()) {
        configure_family(session, tls_context_family::quic, observe_client_hello);
    }
#endif
}

prepared_http_server_session prepare_http_server_session_config(const http_server_listener_definition& definition, bool observe_client_hello) {
    auto session = std::make_unique<http_server_session_config>(definition);
    configure_http_server_tls_contexts(*session, observe_client_hello);
    return session;
}

namespace {

void attach_ssl_ex_data(SSL& tls, int index, const void* value, const char* error_message) {
    // OpenSSL's ex_data stores a mutable pointer; callbacks only read it.
    if (index < 0 || SSL_set_ex_data(&tls, index, const_cast<void*>(value)) != 1) {
        ERR_clear_error();
        throw std::runtime_error(error_message);
    }
}

}  // namespace

void bind_tls_local_address(SSL& tls, const asio::ip::address& local_address) {
    attach_ssl_ex_data(tls, local_address_index(), &local_address, "failed to attach the TLS connection's local address");
}

bool tls_certificate_selection_enabled(const http_server_session_config& session) noexcept {
    const auto* tls = session.tls();
    return tls != nullptr && static_cast<bool>(tls->identities_->select_certificate_);
}

void observe_tls_client_hello(SSL& tls, const tls_client_hello_observation& observation) {
    attach_ssl_ex_data(tls, client_hello_observation_index(), &observation, "failed to attach the TLS ClientHello observer");
}

namespace {

void validate_ocsp_response(std::span<const std::byte> bytes) {
    if (bytes.empty()) {
        return;
    }
    if (bytes.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
        throw std::invalid_argument("TLS OCSP response is too large");
    }
    ERR_clear_error();
    const auto* cursor = reinterpret_cast<const unsigned char*>(bytes.data());
    const auto* const end = cursor + bytes.size();
    const openssl_ptr<OCSP_RESPONSE, &OCSP_RESPONSE_free> response(d2i_OCSP_RESPONSE(nullptr, &cursor, static_cast<long>(bytes.size())));
    if (!response) {
        const auto error = ERR_peek_last_error();
        ERR_clear_error();
        if (ERR_GET_REASON(error) == ERR_R_MALLOC_FAILURE) {
            throw std::bad_alloc();
        }
        throw std::invalid_argument("TLS OCSP response must be a DER OCSPResponse");
    }
    const auto size = i2d_OCSP_RESPONSE(response.get(), nullptr);
    if (cursor != end || size <= 0 || static_cast<std::size_t>(size) != bytes.size()) {
        ERR_clear_error();
        throw std::invalid_argument("TLS OCSP response must be a DER OCSPResponse");
    }
    // d2i also accepts BER; require the canonical DER encoding we advertise.
    std::vector<std::byte> canonical(bytes.size());
    auto* output = reinterpret_cast<unsigned char*>(canonical.data());
    if (i2d_OCSP_RESPONSE(response.get(), &output) != size || !std::equal(bytes.begin(), bytes.end(), canonical.begin())) {
        ERR_clear_error();
        throw std::invalid_argument("TLS OCSP response must be a DER OCSPResponse");
    }
}

[[nodiscard]] tls_identity_source_view make_tls_identity_source(const tls_identity_config& identity, std::span<const std::byte> ocsp_response = {}) {
    validate_ocsp_response(ocsp_response);
    if (validate_tls_identity_source(identity) == tls_identity_source_kind::files) {
        const auto& files = std::get<tls_identity_files>(identity.source_);
        return {.location_ = make_tls_identity_files(files), .private_key_password_ = identity.private_key_password_, .ocsp_response_ = ocsp_response};
    }
    const auto& pem = std::get<tls_identity_pem>(identity.source_);
    return {.location_ = tls_identity_pem_view{.certificate_chain_ = pem.certificate_chain_pem_, .private_key_ = pem.private_key_pem_}, .private_key_password_ = identity.private_key_password_, .ocsp_response_ = ocsp_response};
}

[[nodiscard]] tls_identity_source_view make_server_tls_identity_source(const tls_server_identity_config& identity) {
    return make_tls_identity_source(identity.identity_, identity.ocsp_response_);
}

[[nodiscard]] tls_certificate load_tls_identity(const tls_identity_source_view& source) {
    if (const auto* files = std::get_if<validated_tls_identity_files>(&source.location_)) {
        return load_tls_certificate(*files, source.private_key_password_);
    }
    const auto& pem = std::get<tls_identity_pem_view>(source.location_);
    return tls_certificate::load_pem(pem.certificate_chain_, pem.private_key_, source.private_key_password_);
}

[[nodiscard]] http_server_tls_identities::identity load_fixed_tls_identity(const tls_identity_source_view& source) {
    return {load_tls_identity(source), source.ocsp_response_};
}

// RFC 6066 §3 HostName: an ASCII DNS name, without the trailing dot.
[[nodiscard]] bool is_valid_sni_host(std::string_view host) noexcept {
    return !host.empty() && !host.ends_with('.') && is_valid_dns_host(host);
}

// A connection reaching an IPv4 address through a dual-stack socket reports
// its IPv4-mapped IPv6 form; both name the same local address.
[[nodiscard]] asio::ip::address canonical_local_address(const asio::ip::address& address) noexcept {
    if (address.is_v6()) {
        if (const auto v6 = address.to_v6(); v6.is_v4_mapped()) {
            return asio::ip::make_address_v4(asio::ip::v4_mapped, v6);
        }
    }
    return address;
}

[[nodiscard]] asio::ip::address make_tls_local_address(std::string_view text) {
    if (text.empty()) {
        throw std::invalid_argument("TLS local address must not be empty");
    }
    const auto parsed = ruvia::try_parse_asio_ip_address(text);
    if (!parsed) {
        throw std::invalid_argument("TLS local address must be a numeric IP address");
    }
    const auto address = canonical_local_address(*parsed);
    // No connection arrives at an unspecified address.
    if (address.is_unspecified()) {
        throw std::invalid_argument("TLS local address must not be unspecified");
    }
    return address;
}

}  // namespace

tls_identity_plan::tls_identity_plan(const server_tls_config& config) {
    if (const auto* stored = std::get_if<tls_stored_identity>(&config.identities_)) {
        if (!stored->store_) {
            throw std::invalid_argument("TLS stored identity requires a certificate library");
        }
        if (stored->id_ == 0) {
            throw std::invalid_argument("TLS stored identity requires a nonzero certificate ID");
        }
        store_ = stored->store_;
        default_certificate_ = stored->id_;
        return;
    }
    if (const auto* selected = std::get_if<tls_selected_identities>(&config.identities_)) {
        if (!selected->store_) {
            throw std::invalid_argument("TLS certificate selection requires a certificate library");
        }
        if (!selected->select_) {
            throw std::invalid_argument("TLS certificate selection requires a selector");
        }
        store_ = selected->store_;
        selector_ = selected->select_;
        return;
    }
    const auto& fixed = std::get<tls_fixed_identities>(config.identities_);
    primary_.emplace(make_server_tls_identity_source(fixed.primary_));
    names_.reserve(fixed.sni_.size());
    for (const auto& sni : fixed.sni_) {
        if (sni.host_.empty()) {
            throw std::invalid_argument("SNI host must not be empty");
        }
        // RFC 9525 §6.3: a wildcard is the whole left-most label.
        const bool wildcard = sni.host_.starts_with("*.");
        const auto host = std::string_view(sni.host_).substr(wildcard ? 2 : 0);
        if (!is_valid_sni_host(host)) {
            throw std::invalid_argument("SNI host is invalid");
        }
        std::string name(host);
        for (auto& byte : name) {
            byte = static_cast<char>(http_ascii_to_lower(static_cast<unsigned char>(byte)));
        }
        for (const auto& existing : names_) {
            if (existing.wildcard_ == wildcard && existing.name_ == name) {
                throw std::invalid_argument("SNI hosts must be unique");
            }
        }
        names_.push_back(named_source{
            .name_ = std::move(name),
            .wildcard_ = wildcard,
            .source_ = make_server_tls_identity_source(sni.identity_),
        });
    }
    addresses_.reserve(fixed.local_addresses_.size());
    for (const auto& local : fixed.local_addresses_) {
        const auto address = make_tls_local_address(local.address_);
        for (const auto& existing : addresses_) {
            if (existing.address_ == address) {
                throw std::invalid_argument("TLS local addresses must be unique");
            }
        }
        addresses_.push_back(addressed_source{
            .address_ = address,
            .source_ = make_server_tls_identity_source(local.identity_),
        });
    }
}

std::shared_ptr<const http_server_tls_identities> tls_identity_plan::load() const {
    if (store_) {
        auto identities = std::make_shared<http_server_tls_identities>();
        identities->certificate_store_ = store_;
        identities->select_certificate_ = selector_;
        identities->default_certificate_ = default_certificate_;
        return identities;
    }
    auto identities = std::make_shared<http_server_tls_identities>(load_fixed_tls_identity(*primary_));
    for (const auto& named : names_) {
        auto& target = named.wildcard_ ? identities->wildcard_names_ : identities->exact_names_;
        target.emplace_back(named.name_, load_fixed_tls_identity(named.source_));
    }
    identities->local_addresses_.reserve(addresses_.size());
    for (const auto& addressed : addresses_) {
        identities->local_addresses_.push_back(http_server_tls_identities::addressed_identity{
            .address_ = addressed.address_,
            .value_ = load_fixed_tls_identity(addressed.source_),
        });
    }
    return identities;
}

namespace {

[[nodiscard]] asio::ssl::verify_mode http_server_tls_verify_mode(tls_client_certificate_requirement requirement) noexcept {
    auto mode = asio::ssl::verify_peer;
    if (requirement == tls_client_certificate_requirement::required) {
        mode |= asio::ssl::verify_fail_if_no_peer_cert;
    }
    return mode;
}

[[nodiscard]] std::optional<tls_client_ca_plan> make_client_ca_plan(const server_tls_config& config) {
    const auto& client = config.client_certificates_;
    if (!client.ca_.has_value() && client.requirement_ == tls_client_certificate_requirement::optional) {
        return std::nullopt;
    }
    switch (client.requirement_) {
        case tls_client_certificate_requirement::optional:
        case tls_client_certificate_requirement::required:
            break;
        default:
            throw std::invalid_argument("TLS client certificate requirement is invalid");
    }
    if (!client.ca_.has_value()) {
        throw std::invalid_argument("TLS client certificates require a CA bundle");
    }
    if (std::holds_alternative<tls_system_trust>(*client.ca_)) {
        return tls_client_ca_plan(tls_system_trust{});
    }
    if (const auto* file = std::get_if<tls_ca_file>(&*client.ca_)) {
        return tls_client_ca_plan(make_tls_file_name(file->path_));
    }
    const auto& pem = std::get<tls_ca_pem>(*client.ca_);
    if (pem.pem_.empty()) {
        throw std::invalid_argument("TLS client CA PEM must not be empty");
    }
    return tls_client_ca_plan(std::string_view(pem.pem_));
}

[[nodiscard]] http_server_listener_definition::tls_client_ca_identity make_client_ca_identity(const tls_client_ca_plan& plan) {
    if (std::holds_alternative<tls_system_trust>(plan)) {
        return tls_system_trust{};
    }
    if (const auto* file = std::get_if<tls_file_name>(&plan)) {
        return *file;
    }
    return sha256_of(std::get<std::string_view>(plan));
}

[[nodiscard]] tls_trust_store load_client_ca_trust_store(const tls_client_ca_plan& plan) {
    if (std::holds_alternative<tls_system_trust>(plan)) {
        return tls_trust_store::load_default();
    }
    if (const auto* file = std::get_if<tls_file_name>(&plan)) {
        return load_tls_trust_store(*file);
    }
    return tls_trust_store::load_pem(std::get<std::string_view>(plan));
}

}  // namespace

tls_certificate load_server_tls_certificate(const tls_identity_config& identity) {
    return load_tls_identity(make_tls_identity_source(identity));
}

const http_server_tls_identities::identity& http_server_tls_identities::select(std::string_view server_name, const asio::ip::address* local_address) const noexcept {
    if (!server_name.empty()) {
        for (const auto& named : exact_names_) {
            if (http_ascii_equals_ignore_case(named.name_, server_name)) {
                return named.value_;
            }
        }
        // RFC 9525 §6.3: "*" stands for exactly one non-empty label.
        if (const auto dot = server_name.find('.'); dot != std::string_view::npos && dot != 0) {
            const auto parent = server_name.substr(dot + 1);
            for (const auto& named : wildcard_names_) {
                if (http_ascii_equals_ignore_case(named.name_, parent)) {
                    return named.value_;
                }
            }
        }
    }
    if (local_address != nullptr && !local_addresses_.empty()) {
        const auto address = canonical_local_address(*local_address);
        for (const auto& addressed : local_addresses_) {
            if (addressed.address_ == address) {
                return addressed.value_;
            }
        }
    }
    return *primary_;
}

http_server_tls_plan::http_server_tls_plan(const server_tls_config& config) :
    identities_(config),
    client_ca_(make_client_ca_plan(config)),
    requirement_(config.client_certificates_.requirement_),
    minimum_version_(config.minimum_version_),
    max_outgoing_records_(config.max_outgoing_records_),
    ktls_(config.ktls_) {
    validate_tls_record_limit(max_outgoing_records_);
    if (minimum_version_ != tls_version::tls_1_2 && minimum_version_ != tls_version::tls_1_3) {
        throw std::invalid_argument("invalid server TLS minimum version");
    }
}

http_server_listener_definition::tls load_http_server_tls(http_server_tls_plan&& plan) {
    http_server_listener_definition::tls tls(plan.identities_.load());
    tls.minimum_version_ = plan.minimum_version_;
    tls.max_outgoing_records_ = plan.max_outgoing_records_;
    tls.ktls_ = plan.ktls_;
    if (plan.client_ca_) {
        auto trust_store = load_client_ca_trust_store(*plan.client_ca_);
        auto ca_identity = make_client_ca_identity(*plan.client_ca_);
        tls.client_certificates_.emplace(http_server_listener_definition::tls_client_certificate_policy{
            .requirement_ = plan.requirement_,
            .client_ca_ = std::move(trust_store),
            .ca_identity_ = std::move(ca_identity),
        });
    }
    return tls;
}

std::shared_ptr<const http_server_tls_identities> load_http_server_tls_identities(const server_tls_config& config) {
    return tls_identity_plan(config).load();
}

void ensure_same_http_server_tls_policy(const http_server_listener_definition::tls& current, const server_tls_config& config) {
    if (config.minimum_version_ != current.minimum_version_) {
        throw std::invalid_argument("replacing TLS identities must keep the listener's minimum TLS version");
    }
    if (config.max_outgoing_records_ != current.max_outgoing_records_) {
        throw std::invalid_argument("replacing TLS identities must keep the listener's outgoing record limit");
    }
    if (config.ktls_ != current.ktls_) {
        throw std::invalid_argument("replacing TLS identities must keep the listener's kTLS policy");
    }
    const auto& client = config.client_certificates_;
    const auto& policy = current.client_certificates_;
    const auto incoming_ca = make_client_ca_plan(config);
    const bool same = policy.has_value()
        ? client.requirement_ == policy->requirement_ && incoming_ca.has_value() && make_client_ca_identity(*incoming_ca) == policy->ca_identity_
        : client.requirement_ == tls_client_certificate_requirement::optional && !incoming_ca.has_value();
    if (!same) {
        throw std::invalid_argument("replacing TLS identities must keep the listener's client certificate policy");
    }
}

void configure_http_server_client_certificates(SSL_CTX& context_value, const std::optional<http_server_listener_definition::tls_client_certificate_policy>& client_certificates) {
    if (!client_certificates.has_value()) {
        return;
    }
    client_certificates->client_ca_.install(context_value);
    // A server that verifies peers without a session ID context turns every
    // resumption attempt into a fatal handshake error (SSL_CTX_set_session_id_context(3)).
    static constexpr unsigned char session_id_context[] = {'r', 'u', 'v', 'i', 'a'};
    ::ERR_clear_error();
    if (::SSL_CTX_set_session_id_context(&context_value, session_id_context, sizeof(session_id_context)) != 1) {
        throw_tls_credential_error("set_session_id_context");
    }
    SSL_CTX_set_verify(&context_value, static_cast<int>(http_server_tls_verify_mode(client_certificates->requirement_)), nullptr);
}

}  // namespace ruvia::detail
