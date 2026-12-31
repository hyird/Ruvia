#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include <asio/ip/address.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ip/udp.hpp>
#include <asio/ssl/context.hpp>

#include "ruvia/crypto.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_server.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/tls_config.h"
#include "ruvia/worker_ref.h"
#include "server/connection/connection_lifecycle.h"
#include "server/server_options.h"
#include "transport/tls/tls.h"
#include "transport/tls/tls_server.h"

// Listener configuration validated once at startup: inherited sockets,
// listener definitions and their prepared per-worker sessions and TLS
// contexts, and the TLS secret handling of listen configs.
namespace ruvia::detail {

#if defined(_WIN32)
// INVALID_SOCKET.
inline constexpr native_socket invalid_native_socket = ~native_socket{0};
#else
inline constexpr native_socket invalid_native_socket = -1;
#endif

// Closes a socket the server owns; an invalid handle is ignored.
void close_native_socket(native_socket socket) noexcept;

// Owns a native handle until an Asio socket, a connection or the caller
// actually takes it. In particular assign() can fail without taking custody.
class socket_owner final {
public:
    socket_owner() noexcept = default;
    explicit socket_owner(native_socket socket) noexcept :
        socket_(socket) {}
    socket_owner(socket_owner&& other) noexcept :
        socket_(other.release()) {}
    socket_owner& operator=(socket_owner&& other) noexcept {
        if (this != &other) {
            close_native_socket(std::exchange(socket_, other.release()));
        }
        return *this;
    }
    socket_owner(const socket_owner&) = delete;
    socket_owner& operator=(const socket_owner&) = delete;
    ~socket_owner() {
        close_native_socket(socket_);
    }
    [[nodiscard]] native_socket get() const noexcept {
        return socket_;
    }
    [[nodiscard]] native_socket release() noexcept {
        return std::exchange(socket_, invalid_native_socket);
    }
    template <typename socket_type>
    void assign_to(socket_type& destination, const typename socket_type::protocol_type& protocol, const char* message) && {
        std::error_code error;
        destination.assign(protocol, socket_, error);
        if (error) {
            throw std::system_error(error, message);
        }
        (void)release();
    }

private:
    native_socket socket_{invalid_native_socket};
};

// Not associated with an IOCP until assigned on its owner.
[[nodiscard]] socket_owner bind_tcp_listener(const asio::ip::tcp::endpoint& endpoint, std::optional<bool> ipv6_only);

[[nodiscard]] bool tcp_socket_listening(native_socket socket) noexcept;

// listen_config::inherited_sockets_ adoption: checks that `socket` is a
// listening TCP socket bound to exactly `endpoint` (std::invalid_argument
// with `message` otherwise), then marks it close-on-exec (non-inheritable on
// Windows).
void adopt_inherited_tcp_socket(native_socket socket, const asio::ip::tcp::endpoint& endpoint, const char* message, std::optional<bool> ipv6_only);
// The same for a UDP socket bound to exactly `endpoint`.
void adopt_inherited_udp_socket(native_socket socket, const asio::ip::udp::endpoint& endpoint, const char* message, std::optional<bool> ipv6_only);

#if !defined(_WIN32)
enum class socket_duplication : std::uint8_t {
    internal,
    export_for_exec,
};
[[nodiscard]] socket_owner duplicate_native_socket(native_socket socket, socket_duplication purpose);
#endif

// The adopted sockets of one listener: its TCP service's and, for a TLS
// listener, its HTTP/3 service's, in worker order on POSIX and one each on
// Windows. Shared by the listener's definition and its clones until the run
// that prepares the listener claims them; whatever is still unclaimed closes
// with the last owner.
class inherited_listener_sockets final {
public:
    inherited_listener_sockets(std::vector<native_socket> tcp, std::vector<native_socket> udp) noexcept :
        tcp_(std::move(tcp)),
        udp_(std::move(udp)) {}
    ~inherited_listener_sockets();

    inherited_listener_sockets(const inherited_listener_sockets&) = delete;
    inherited_listener_sockets& operator=(const inherited_listener_sockets&) = delete;
    inherited_listener_sockets(inherited_listener_sockets&&) = delete;
    inherited_listener_sockets& operator=(inherited_listener_sockets&&) = delete;

    [[nodiscard]] std::span<const native_socket> tcp() const& noexcept RUVIA_LIFETIMEBOUND {
        return tcp_;
    }
    std::span<const native_socket> tcp() const&& = delete;
    [[nodiscard]] std::span<const native_socket> udp() const& noexcept RUVIA_LIFETIMEBOUND {
        return udp_;
    }
    std::span<const native_socket> udp() const&& = delete;

#if defined(__APPLE__)
    void try_accept(asio::ip::tcp::acceptor& listener, asio::ip::tcp::socket& socket, std::error_code& error);
    void prepare_shared_tcp(const asio::ip::tcp::endpoint& endpoint, std::optional<bool> ipv6_only, std::size_t workers);
#endif

    // Takes TCP socket `index` (invalid when none): on POSIX on the thread of
    // worker `index`, so distinct indices are claimed concurrently; on
    // Windows on the acceptor's.
    [[nodiscard]] native_socket claim_tcp(std::size_t index) noexcept {
        return index < tcp_.size() ? std::exchange(tcp_[index], invalid_native_socket) : invalid_native_socket;
    }
    // Takes every UDP socket at once, for the one opener of the HTTP/3 service.
    [[nodiscard]] std::vector<native_socket> claim_udp() noexcept {
        std::vector<native_socket> claimed(udp_.get_allocator());
        claimed.swap(udp_);
        return claimed;
    }

private:
#if defined(__APPLE__)
    std::once_flag tcp_ready_;
    std::mutex accept_mutex_;
#endif
    std::vector<native_socket> tcp_;
    std::vector<native_socket> udp_;
};

// A server-chosen QUIC connection ID carries its owning worker's index in two
// bytes, so packets can be steered to that worker.
inline constexpr std::size_t http3_max_worker_count = 65536;

struct http_server_listener_definition final {
    // Every TLS member is loaded when the listener is configured: no identity
    // file name, in-memory PEM or private-key password survives in a
    // definition or its clones.
    using tls_client_ca_identity = std::variant<tls_system_trust, tls_file_name, sha256_digest>;

    struct tls_client_certificate_policy final {
        tls_client_certificate_requirement requirement_{tls_client_certificate_requirement::optional};
        tls_trust_store client_ca_;
        // Normalized trust source identity, only so replace_tls_identities()
        // can recognize the unchanged policy it requires.
        tls_client_ca_identity ca_identity_;
    };

    struct redirect_http_to_https final {
        std::uint16_t https_port_;
    };

    // A mixed listener still owns exactly one TLS configuration and one TCP
    // socket. The worker chooses the stream type before parsing any HTTP.
    enum class tls_tcp_mode : std::uint8_t {
        tls_only,
        detect_plain_or_tls,
    };

    struct tls final {
        explicit tls(std::shared_ptr<const http_server_tls_identities> identities) noexcept :
            identities_(std::move(identities)) {}

        // Never null. A worker's copy is the set its handshakes select from
        // now; only that worker replaces it, between handshakes.
        std::shared_ptr<const http_server_tls_identities> identities_;
        tls_version minimum_version_{tls_version::tls_1_2};
        std::uint64_t max_outgoing_records_{max_outgoing_tls_records};
        bool ktls_{true};
        std::optional<tls_client_certificate_policy> client_certificates_;
        // Created once by server configuration validation and shared by every
        // worker, which copies its keys into its own TLS contexts' key set.
        std::shared_ptr<tls_session_ticket_key_ring> session_ticket_keys_;
        tls_tcp_mode tcp_mode_{tls_tcp_mode::tls_only};
        // Applies only after the accepted stream was identified as plaintext.
        std::optional<redirect_http_to_https> plaintext_redirect_;
    };

    struct plain_http final {};

    // The HTTP/3 service of a TLS listener: a QUIC endpoint on the same
    // address and UDP port_, serving the listener's TLS identities.
    struct http3_service final {
        std::uint16_t port_;
        std::chrono::seconds alt_svc_max_age_;
        bool early_data_{false};
        bool retry_{false};
        // Created once by server configuration validation and shared by every
        // worker: the quic_endpoint_secret that keys the connection IDs that
        // steer packets between workers, Retry tokens and stateless reset
        // tokens (RFC 9000 §10.3.2).
        std::shared_ptr<const std::array<std::byte, 32>> secret_;
    };

    // connection_service: the host's connection_ callback serves every
    // connection. A TLS listener offers alpn_ (connection_tls::alpn_ or its
    // default) in server preference, encoded as an RFC 7301 §3.1
    // ProtocolNameList without its length prefix; empty for a cleartext one.
    struct connection_dispatch final {
        std::string alpn_;
    };

    using transport_type = std::variant<plain_http, tls, redirect_http_to_https>;

    http_server_listener_definition(asio::ip::tcp::endpoint configured_endpoint, transport_type configured_transport = plain_http{}, std::optional<http3_service> configured_http3 = std::nullopt) :
        endpoint_(std::move(configured_endpoint)),
        transport_(std::move(configured_transport)),
        http3_(std::move(configured_http3)) {}

    [[nodiscard]] http_server_listener_definition clone() const;

    asio::ip::tcp::endpoint endpoint_;
    std::optional<bool> ipv6_only_;
    bool proxy_protocol_{false};
    // listen_config::inherited_sockets_ of this listener, shared by its
    // clones. Darwin also shares the bound TCP listener here. Each run claims
    // them; the stored definition drops them once a run took them.
    std::shared_ptr<inherited_listener_sockets> inherited_sockets_;
    transport_type transport_;
    // Only a TLS listener carries one.
    std::optional<http3_service> http3_;
    // Present only for a connection_service.
    std::optional<connection_dispatch> connection_;
    // http_dispatch::request_stream: the host's request_stream_ callback serves
    // every request, on this listener and on its HTTP/3 service.
    bool request_stream_{false};
};

[[nodiscard]] inline bool listener_uses_routes(const http_server_listener_definition& definition) noexcept {
    return !definition.connection_.has_value() && !definition.request_stream_ && !std::holds_alternative<http_server_listener_definition::redirect_http_to_https>(definition.transport_);
}

// Only used while preparing a replacement. TCP and UDP can be reused
// independently (including by different entries of a mixed service).
struct listener_socket_sources final {
    std::optional<std::size_t> tcp_{};
    std::optional<std::size_t> udp_{};
};

struct listener_entry final {
    http_server_listener_definition definition_;
    std::size_t slot_{};
    std::optional<std::size_t> http3_slot_{};
    bool external_{};
    listener_socket_sources sources_{};

    void reuse_sockets_from(const listener_entry& previous) noexcept;
    // Only the worker sessions retain run-specific key material after opening.
    void release_run_resources() noexcept;
};

// Only validated configurations carry a key ring; an unvalidated definition
// must never reach a serving TLS context.
[[nodiscard]] inline tls_session_ticket_key_ring& tls_session_ticket_keys(const http_server_listener_definition::tls& tls) {
    if (tls.session_ticket_keys_ == nullptr) {
        throw std::logic_error("TLS listener session ticket keys were not generated");
    }
    return *tls.session_ticket_keys_;
}

class http_server_session_config final {
public:
    explicit http_server_session_config(const http_server_listener_definition& definition);

    http_server_session_config(const http_server_session_config&) = delete;
    http_server_session_config& operator=(const http_server_session_config&) = delete;
    http_server_session_config(http_server_session_config&&) = delete;
    http_server_session_config& operator=(http_server_session_config&&) = delete;

    [[nodiscard]] const http_server_listener_definition::tls* tls() const& noexcept {
        return std::get_if<http_server_listener_definition::tls>(&transport_);
    }
    const http_server_listener_definition::tls* tls() const&& = delete;

    [[nodiscard]] bool accepts_plaintext() const noexcept {
        const auto* configured = tls();
        return configured != nullptr && configured->tcp_mode_ == http_server_listener_definition::tls_tcp_mode::detect_plain_or_tls;
    }

    [[nodiscard]] const http_server_listener_definition::redirect_http_to_https* redirect() const& noexcept {
        if (const auto* configured = tls(); configured != nullptr) {
            return configured->plaintext_redirect_ ? &*configured->plaintext_redirect_ : nullptr;
        }
        return std::get_if<http_server_listener_definition::redirect_http_to_https>(&transport_);
    }
    const http_server_listener_definition::redirect_http_to_https* redirect() const&& = delete;

    // Worker thread, between handshakes: every ClientHello this listener (TLS
    // over TCP and its HTTP/3 service) processes later selects from
    // `identities`. Handshakes keep only the identity they selected, so the
    // previous set may be released here.
    void adopt_tls_identities(std::shared_ptr<const http_server_tls_identities> identities) noexcept;

    http_server_listener_definition::transport_type transport_;
    std::optional<bool> ipv6_only_;
    bool proxy_protocol_{false};
    std::optional<http_server_listener_definition::http3_service> http3_;
    // Stable for the session's lifetime: the TLS contexts' ALPN selection
    // borrows connection_->alpn_.
    std::optional<http_server_listener_definition::connection_dispatch> connection_;
    bool request_stream_{false};
    // The Alt-Svc field value advertising http3_ (RFC 7838 §3), sent on every
    // response of this TLS listener; empty without an HTTP/3 service.
    std::string alternative_service_;
    // This worker's copy of the listener's ticket keys, refreshed on the
    // worker thread once per key epoch. The TLS contexts below point at it, so
    // it is declared before them and outlives them.
    std::optional<tls_session_ticket_key_set> ticket_keys_;
    // One context per family for the worker's whole run, carrying no
    // identity: replacing identities keeps its session cache and ticket keys,
    // and every handshake installs the identity it selects on its own SSL.
    // TLS over TCP:
    std::optional<asio::ssl::context> tls_context_;
    // TLS 1.3 with ALPN h3 for the HTTP/3 service:
    std::optional<asio::ssl::context> quic_tls_context_;
};

// The existing listener transaction stays alive across the public prepare/commit
// boundary, retaining its serialization lease and rollback state.
class prepared_listener_state;

struct prepared_listener_access final {
    [[nodiscard]] static task<void> add(task<prepared_listener> preparation);
    [[nodiscard]] static std::shared_ptr<prepared_listener_state> make(worker_ref caller);
    [[nodiscard]] static task<prepared_listener> launch(std::shared_ptr<prepared_listener_state> state, task<void> operation);
    [[nodiscard]] static task<void> checkpoint(prepared_listener_state& state, stop_token stopping);
    [[nodiscard]] static task<void> finish(prepared_listener owner, bool activate);
};

enum class listener_stage : std::uint8_t {
    append,
    replace,
};
using listen_config_source = std::variant<std::reference_wrapper<listen_config>, std::span<const listen_config>>;
using listener_socket_lookup = function_ref<bool(native_socket) const noexcept>;

// 端口已经通过非零校验；0 表示没有该服务。混合监听只占一个 TCP 端口。
struct listener_endpoints final {
    asio::ip::address address_;
    std::array<std::uint16_t, 2> tcp_;
    std::uint16_t udp_;
};

// 每个声明编译一次。绑定仅消费已经规范化的传输、分派和凭据来源。
struct listener_plan final {
    listener_endpoints endpoints_{};
    std::optional<bool> ipv6_only_;
    bool proxy_protocol_{};
    bool dispatch_explicit_{false};
    std::variant<http_dispatch, http_server_listener_definition::connection_dispatch> dispatch_;
    std::optional<http_server_tls_plan> tls_;
    http_server_listener_definition::tls_tcp_mode tcp_mode_{http_server_listener_definition::tls_tcp_mode::tls_only};
    std::optional<http_server_listener_definition::redirect_http_to_https> redirect_;
    std::optional<http_server_listener_definition::http3_service> http3_;
};

// 在构造冷任务前接管整批 socket，并将借用地址解析为值。
// load() 将全部 socket 一次性交给唯一 loader；任何失败只关闭每个句柄一次。
class owned_listen_configs final {
public:
    owned_listen_configs() noexcept = default;
    owned_listen_configs(owned_listen_configs&& other) noexcept :
        configs_(std::move(other.configs_)),
        plans_(std::move(other.plans_)),
        inherited_owned_(std::exchange(other.inherited_owned_, false)) {}
    owned_listen_configs(const owned_listen_configs&) = delete;
    owned_listen_configs& operator=(const owned_listen_configs&) = delete;
    owned_listen_configs& operator=(owned_listen_configs&&) = delete;
    ~owned_listen_configs();

    // Counts inherited sockets in `source` so callers can pre-reserve storage
    // outside a host lock.
    [[nodiscard]] static std::size_t count_inherited_sockets(listen_config_source source) noexcept;
    // Scans `source` under the caller's host lock without allocating or closing
    // sockets. Appends sockets not matched by `owns_socket` into `unowned`
    // (which the caller pre-reserved) and returns true if any socket in
    // `source` is already owned by `owns_socket`.
    [[nodiscard]] static bool scan_inherited_sockets(listen_config_source source, listener_socket_lookup owns_socket, std::vector<native_socket>& unowned) noexcept;
    // Closes deduplicated `unowned` sockets and cleanses secrets of a movable
    // `source` outside any host lock when a call rejects `source` before
    // acquire_unowned().
    static void discard_rejected_source(listen_config_source source, std::span<const native_socket> unowned) noexcept;
    // Acquires input into an empty owner after custody has been verified,
    // performing all copying, address normalization, and socket validation
    // outside any host lock.
    void acquire_unowned(listen_config_source source, http_dispatch default_dispatch);
    [[nodiscard]] std::span<const listener_plan> plans() const& noexcept {
        return plans_;
    }
    // Returns true if any socket owned here matches `owns_socket`.
    [[nodiscard]] bool has_matching_socket(listener_socket_lookup owns_socket) const noexcept;
    // Clears any inherited socket matched by `owns_socket` so destruction of a
    // rolled-back owner never closes a socket now owned by the host.
    void disown_matching_sockets(listener_socket_lookup owns_socket) noexcept;
    // Resolves any plan whose HTTP dispatch was omitted (std::nullopt) to `fallback`.
    void resolve_default_dispatch(http_dispatch fallback) noexcept;
    [[nodiscard]] std::vector<listener_entry> load();
    [[nodiscard]] bool owns_socket(native_socket socket) const noexcept;
    [[nodiscard]] bool needs_tls_preparation() const noexcept;

private:
    // plans_ 中的 TLS 来源借用 configs_，编译后不再增长或移动其元素。
    std::vector<listen_config> configs_;
    std::vector<listener_plan> plans_;
    bool inherited_owned_{};
};

[[nodiscard]] asio::ip::address normalize_listen_address(std::string_view address);

// The one resolver of a listener_endpoint every listener control uses. Port 0
// never names a served endpoint (listen_config rejects it), so it is rejected
// here like a non-numeric address.
[[nodiscard]] asio::ip::tcp::endpoint listener_target(const listener_endpoint& endpoint);

// replace_tls_identities() owns its server_tls_config from the call on; the
// passwords and PEM copies are cleansed when the control completes or is dropped.
struct owned_tls_config final {
    explicit owned_tls_config(server_tls_config config) :
        config_(std::move(config)) {}
    owned_tls_config(owned_tls_config&&) noexcept = default;
    owned_tls_config(const owned_tls_config&) = delete;
    owned_tls_config& operator=(const owned_tls_config&) = delete;
    owned_tls_config& operator=(owned_tls_config&&) = delete;
    ~owned_tls_config();
    server_tls_config config_;
};

// The one runtime-control contract behind listener_controls: application and
// http_server_group implement it. Every input is owned and every endpoint
// resolved before the call; a returned cold task never borrows the backend
// object (each implementation pins its state by shared_ptr).
class listener_backend final {
public:
    struct operations final {
        owned_listen_configs (*own_)(void*, listen_config_source);
        task<void> (*add_)(void*, worker_ref, owned_listen_configs, std::shared_ptr<prepared_listener_state>);
        task<void> (*remove_)(void*, worker_ref, asio::ip::tcp::endpoint, listener_remove_options);
        task<void> (*replace_)(void*, worker_ref, asio::ip::tcp::endpoint, owned_listen_configs, listener_remove_options);
        task<void> (*wait_connections_)(void*, worker_ref, asio::ip::tcp::endpoint, operation_options);
        task<void> (*replace_tls_)(void*, worker_ref, asio::ip::tcp::endpoint, owned_tls_config);
        task<bool> (*close_connection_)(void*, worker_ref, std::uint64_t);
#ifndef _WIN32
        task<listener_sockets> (*duplicate_)(void*, worker_ref, asio::ip::tcp::endpoint);
#endif
        http_server_stats (*stats_)(const void*);
    };

    listener_backend(std::shared_ptr<void> target, const operations& ops) noexcept :
        target_(std::move(target)),
        ops_(&ops) {}
    listener_backend(const listener_backend&) = delete;
    listener_backend& operator=(const listener_backend&) = delete;

    [[nodiscard]] owned_listen_configs own(listen_config_source source) {
        return ops_->own_(target_.get(), source);
    }
    [[nodiscard]] task<void> add(worker_ref caller, owned_listen_configs input, std::shared_ptr<prepared_listener_state> transaction) {
        return ops_->add_(target_.get(), std::move(caller), std::move(input), std::move(transaction));
    }
    [[nodiscard]] task<void> remove(worker_ref caller, asio::ip::tcp::endpoint target, listener_remove_options options) {
        return ops_->remove_(target_.get(), std::move(caller), std::move(target), options);
    }
    [[nodiscard]] task<void> replace(worker_ref caller, asio::ip::tcp::endpoint target, owned_listen_configs input, listener_remove_options options) {
        return ops_->replace_(target_.get(), std::move(caller), std::move(target), std::move(input), options);
    }
    [[nodiscard]] task<void> wait_connections(worker_ref caller, asio::ip::tcp::endpoint target, operation_options options) {
        return ops_->wait_connections_(target_.get(), std::move(caller), std::move(target), std::move(options));
    }
    [[nodiscard]] task<void> replace_tls(worker_ref caller, asio::ip::tcp::endpoint target, owned_tls_config config) {
        return ops_->replace_tls_(target_.get(), std::move(caller), std::move(target), std::move(config));
    }
    [[nodiscard]] task<bool> close_connection(worker_ref caller, std::uint64_t connection_id) {
        return ops_->close_connection_(target_.get(), std::move(caller), connection_id);
    }
#ifndef _WIN32
    [[nodiscard]] task<listener_sockets> duplicate(worker_ref caller, asio::ip::tcp::endpoint target) {
        return ops_->duplicate_(target_.get(), std::move(caller), std::move(target));
    }
#endif
    [[nodiscard]] http_server_stats stats() const {
        return ops_->stats_(target_.get());
    }

private:
    std::shared_ptr<void> target_;
    const operations* ops_;
};

// Binds a validated plan; parses each identity (primary, SNI and local-address identities) from
// its PEM files or in-memory PEM, and the client CA bundle, exactly once.
// Invalid settings throw std::invalid_argument; unreadable, mismatched or
// invalid credentials throw asio::system_error. File names reach OpenSSL as
// UTF-8, which its file BIOs decode (on Windows into _wfopen), so no path is
// narrowed through the ANSI code page. Passwords and PEM text are only
// borrowed while their identity is parsed and are never copied; an empty
// password uses the noninteractive default and terminal prompting is disabled.
[[nodiscard]] http_server_listener_definition::tls load_http_server_tls(http_server_tls_plan&& plan);

// The identities of `config` alone, validated then parsed as by
// load_http_server_tls(); for application::replace_tls_identities().
[[nodiscard]] std::shared_ptr<const http_server_tls_identities> load_http_server_tls_identities(const server_tls_config& config);

// Throws std::invalid_argument unless `config` keeps the client certificate
// policy (the same CA source and requirement), minimum version, kTLS policy,
// and outgoing record limit `current` was loaded with: replacing identities
// never changes them.
void ensure_same_http_server_tls_policy(const http_server_listener_definition::tls& current, const server_tls_config& config);

// Installs client-certificate verification into a worker's TLS context.
// Never touches the file system.
void configure_http_server_client_certificates(SSL_CTX& context_value, const std::optional<http_server_listener_definition::tls_client_certificate_policy>& client_certificates);

// Rejects collisions in their separate TCP and HTTP/3 UDP endpoint namespaces.
void check_listener_endpoint_conflict(const listener_endpoints& existing, const listener_endpoints& candidate);
void check_listener_endpoint_conflict(std::span<const std::unique_ptr<owned_listen_configs>> existing, const owned_listen_configs& added);

// Verifies socket custody under `mutex` without allocating or closing sockets
// under the lock, then takes ownership of `source` outside `mutex`.
[[nodiscard]] owned_listen_configs own_listener_configs(std::mutex& mutex, listen_config_source source, listener_socket_lookup owns_socket, http_dispatch default_dispatch);

// The control gate is the sole reader/writer while serving. A runtime pin
// keeps the application from retiring the catalog during a suspended control.
// Only committed entries survive; TCP and HTTP/3 IDs are never reused until
// the next run, even when a reserved batch is rolled back.
class listener_catalog final {
public:
    [[nodiscard]] std::span<const listener_entry> entries() const& noexcept {
        return entries_;
    }
    std::span<const listener_entry> entries() const&& = delete;
    [[nodiscard]] std::size_t http3_slot_count() const noexcept {
        return next_http3_;
    }
    [[nodiscard]] bool uses_routes() const noexcept;
    void check_conflict(const owned_listen_configs& input, const listener_entry* replacing = nullptr) const;
    void load_staged(std::vector<std::unique_ptr<owned_listen_configs>> inputs);
    void release_inherited_sockets() noexcept;
    void swap(listener_catalog& other) noexcept;

    void allocate(std::span<listener_entry> batch, const listener_entry* replacing = nullptr);
    void commit(std::vector<listener_entry>& batch, std::optional<std::size_t> retired_slot = {}) noexcept;
    // allocate() may grow the catalog; keep only stable slots across it.
    using position = std::vector<listener_entry>::const_iterator;
    [[nodiscard]] position find(const asio::ip::tcp::endpoint& target) const&;
    [[nodiscard]] position validate_replace_tls(const asio::ip::tcp::endpoint& target, const server_tls_config& config) const&;
    void replace_tls(position entry, std::shared_ptr<const http_server_tls_identities> identities) noexcept;
    void remove(position entry) noexcept;

private:
    void assign_slots(std::span<listener_entry> batch) noexcept;

    std::vector<listener_entry> entries_;
    std::size_t next_slot_{};
    std::size_t next_http3_{};
};

struct listener_staging_target final {
    std::mutex& mutex_;
    std::vector<std::unique_ptr<owned_listen_configs>>& staged_;
    listener_catalog* loaded_{nullptr};
    listener_socket_lookup owns_socket_;
    // Runs under mutex_; returns nullptr when staging is allowed, or the
    // std::logic_error message rejecting staging.
    function_ref<const char*() const noexcept> check_stageable_;
    http_dispatch default_dispatch_;
};

// Shared pre-start listener staging used by application and http_server_group.
// All socket ownership checks, address normalization, and vector growth happen
// without allocating or freeing memory while holding `target.mutex_`.
void stage_listeners(listener_staging_target target, listen_config_source source, listener_stage operation);

struct app_state;
// Requires app_state::mutex_; only the stopped app's owners are available here.
[[nodiscard]] bool owns_stopped_app_listener_socket(const app_state& state, native_socket socket) noexcept;

struct listener_validation_options final {
    std::size_t worker_count_;
    bool connection_;
    bool request_stream_;
};

// Reject listeners the run cannot serve, then generate the ticket key ring
// at the common key origin and the HTTP/3 connection ID secret in place.
void validate_run_listener(http_server_listener_definition& listener, listener_validation_options options, std::chrono::steady_clock::time_point key_origin);

class validated_http_server_configuration final {
public:
    validated_http_server_configuration(const validated_http_server_configuration&) = delete;
    validated_http_server_configuration& operator=(const validated_http_server_configuration&) = delete;
    validated_http_server_configuration(validated_http_server_configuration&&) noexcept = default;
    validated_http_server_configuration& operator=(validated_http_server_configuration&&) noexcept = default;

    [[nodiscard]] std::span<const http_server_listener_definition> listeners() const& noexcept RUVIA_LIFETIMEBOUND {
        return listeners_;
    }
    std::span<const http_server_listener_definition> listeners() const&& = delete;

    [[nodiscard]] const http_server_options& options() const& noexcept RUVIA_LIFETIMEBOUND {
        return options_;
    }
    const http_server_options& options() const&& = delete;

    // Where the ticket key epochs of every TLS listener of the run start,
    // including listeners added while it runs.
    [[nodiscard]] std::chrono::steady_clock::time_point tls_key_origin() const noexcept {
        return tls_key_origin_;
    }

private:
    validated_http_server_configuration(const listener_catalog& listeners, http_server_options&& options);

    friend validated_http_server_configuration validate_http_server_configuration(const listener_catalog& listeners, http_server_options&& options);

    std::vector<http_server_listener_definition> listeners_;
    http_server_options options_;
    std::chrono::steady_clock::time_point tls_key_origin_;
};

[[nodiscard]] validated_http_server_configuration validate_http_server_configuration(const listener_catalog& listeners, http_server_options&& options);

// Builds one worker's TLS contexts of a listener at startup, from its loaded
// definition: the TCP context (TLS 1.2..1.3, ALPN h2,
// http/1.1, http/1.0, or connection dispatch's custom ALPN) and, with an
// HTTP/3 service, the QUIC context (TLS 1.3 only, ALPN h3 only, opt-in early
// data). Neither carries an identity: each
// handshake selects one from the identity set the session holds when its
// server_name is known (exact SNI, wildcard SNI, the local address bound by
// bind_tls_local_address(), else the primary) and installs it on its own SSL.
// Both bind resumption to the offered server_name and share the worker's copy
// of the listener's ticket keys. Replacing identities never rebuilds them, so
// their session caches and ticket keys survive it. observe_client_hello
// installs the message callback that delivers each connection's ClientHello
// to its observe_tls_client_hello() observation; without it no observation
// branch is installed. A listener without TLS keeps no context.
void configure_http_server_tls_contexts(http_server_session_config& session, bool observe_client_hello);

using prepared_http_server_session = std::unique_ptr<http_server_session_config>;

using http_server_listener_sessions = std::vector<prepared_http_server_session>;
struct listener_candidate final {
    std::vector<listener_entry> entries_;
    std::vector<http_server_listener_sessions> sessions_;
};

// Plaintext listeners use the worker's inline session, with no TLS matrix.
[[nodiscard]] std::vector<http_server_listener_sessions> prepare_listener_sessions(std::span<const listener_entry> entries, std::size_t worker_count, bool observe_client_hello);

// Builds a stable-address candidate off the owner loop. Its contexts borrow
// only its own fields; move the owning pointer, never the session itself.
[[nodiscard]] prepared_http_server_session prepare_http_server_session_config(const http_server_listener_definition& definition, bool observe_client_hello);

// A selector needs the same stable endpoint/connection binding as an observer,
// even when no observer is registered. Does not install message observation.
[[nodiscard]] bool tls_certificate_selection_enabled(const http_server_session_config& session) noexcept;
}  // namespace ruvia::detail
