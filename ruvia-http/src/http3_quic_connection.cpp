#include "ruvia/http3_quic_connection.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include <ngtcp2/ngtcp2.h>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <sys/socket.h>
#endif

#include "http3_connection_impl.h"
#include "http_c_library_memory.h"

namespace ruvia {

static_assert(quic_version_v1 == NGTCP2_PROTO_VER_V1);
static_assert(quic_version_v2 == NGTCP2_PROTO_VER_V2);
static_assert(quic_max_cid_bytes == NGTCP2_MAX_CIDLEN);
static_assert(quic_min_initial_dcid_bytes == NGTCP2_MIN_INITIAL_DCIDLEN);
static_assert(quic_stateless_reset_token_bytes == NGTCP2_STATELESS_RESET_TOKENLEN);
static_assert(quic_min_stateless_reset_random_bytes == NGTCP2_MIN_STATELESS_RESET_RANDLEN);
static_assert(NGTCP2_ECN_NOT_ECT == 0);

namespace {

[[nodiscard]] ngtcp2_cid to_native_cid(const quic_cid& cid) noexcept {
    ngtcp2_cid native{};
    native.datalen = cid.size();
    if (native.datalen != 0) {
        std::memcpy(native.data, cid.data(), native.datalen);
    }
    return native;
}

[[nodiscard]] quic_cid from_native_cid(const ngtcp2_cid& cid) noexcept {
    return quic_cid::try_from_value(byte_view(reinterpret_cast<const std::byte*>(cid.data), cid.datalen)).value_or(quic_cid{});
}

[[nodiscard]] ngtcp2_duration to_native_timeout(std::optional<std::chrono::nanoseconds> value, ngtcp2_duration disabled_value) {
    if (!value.has_value()) {
        return disabled_value;
    }
    if (value->count() <= 0) {
        throw std::invalid_argument("QUIC timeout must be positive or std::nullopt");
    }
    return static_cast<ngtcp2_duration>(value->count());
}

[[nodiscard]] constexpr std::uint16_t convert_port_byte_order(std::uint16_t port) noexcept {
    static_assert(std::endian::native == std::endian::little || std::endian::native == std::endian::big);
    if constexpr (std::endian::native == std::endian::little) {
        return static_cast<std::uint16_t>((port << 8) | (port >> 8));
    } else {
        return port;
    }
}

struct native_path_buffer final {
    union endpoint_storage {
        sockaddr sa_;
        sockaddr_in in_;
        sockaddr_in6 in6_;
    };
    endpoint_storage local_storage_;
    endpoint_storage remote_storage_;
    ngtcp2_path path_;

    [[nodiscard]] static ngtcp2_socklen encode_endpoint(const ip_endpoint& endpoint, endpoint_storage& storage) noexcept {
        const auto addr = endpoint.address();
        const auto bytes = addr.bytes();
        if (addr.family() == ip_address_family::ipv4) {
            storage.in_ = {};
            storage.in_.sin_family = AF_INET;
            storage.in_.sin_port = convert_port_byte_order(endpoint.port().value());
            std::memcpy(&storage.in_.sin_addr, bytes.data(), 4);
            return static_cast<ngtcp2_socklen>(sizeof(sockaddr_in));
        }
        storage.in6_ = {};
        storage.in6_.sin6_family = AF_INET6;
        storage.in6_.sin6_port = convert_port_byte_order(endpoint.port().value());
        storage.in6_.sin6_scope_id = addr.scope_id();
        std::memcpy(&storage.in6_.sin6_addr, bytes.data(), 16);
        return static_cast<ngtcp2_socklen>(sizeof(sockaddr_in6));
    }

    explicit native_path_buffer(const http3_quic_path& path) noexcept {
        const auto local_len = encode_endpoint(path.local_, local_storage_);
        const auto remote_len = encode_endpoint(path.remote_, remote_storage_);
        path_.local.addr = &local_storage_.sa_;
        path_.local.addrlen = local_len;
        path_.remote.addr = &remote_storage_.sa_;
        path_.remote.addrlen = remote_len;
        path_.user_data = reinterpret_cast<void*>(path.user_data_);
    }
};

[[nodiscard]] ip_endpoint decode_native_endpoint(const ngtcp2_addr& address) noexcept {
    if (address.addr == nullptr || address.addrlen == 0) {
        return {};
    }
    if (address.addr->sa_family == AF_INET && address.addrlen >= sizeof(sockaddr_in)) {
        sockaddr_in sin{};
        std::memcpy(&sin, address.addr, sizeof(sin));
        std::array<std::uint8_t, 4> octets{};
        std::memcpy(octets.data(), &sin.sin_addr, octets.size());
        return ip_endpoint{ip_address::ipv4(octets), port_number{convert_port_byte_order(sin.sin_port)}};
    }
    if (address.addr->sa_family == AF_INET6 && address.addrlen >= sizeof(sockaddr_in6)) {
        sockaddr_in6 sin6{};
        std::memcpy(&sin6, address.addr, sizeof(sin6));
        std::array<std::uint8_t, 16> octets{};
        std::memcpy(octets.data(), &sin6.sin6_addr, octets.size());
        return ip_endpoint{ip_address::ipv6(octets, sin6.sin6_scope_id), port_number{convert_port_byte_order(sin6.sin6_port)}};
    }
    return {};
}

[[nodiscard]] http3_quic_path from_native_path(const ngtcp2_path& path) noexcept {
    return {
        .local_ = decode_native_endpoint(path.local),
        .remote_ = decode_native_endpoint(path.remote),
        .user_data_ = reinterpret_cast<std::uintptr_t>(path.user_data),
    };
}

[[nodiscard]] constexpr std::optional<std::int64_t> try_quic_stream_id(http_stream_id stream_id) noexcept {
    constexpr std::uint64_t max_quic_stream_id = (std::uint64_t{1} << 62) - 1;
    if (stream_id > max_quic_stream_id || !std::in_range<std::int64_t>(stream_id)) {
        return std::nullopt;
    }
    return static_cast<std::int64_t>(stream_id);
}

}  // namespace

struct http3_quic_connection::engine_options final {
    http3_quic_configure_crypto_callbacks configure_crypto_callbacks_{nullptr};
    http3_quic_owner_callbacks owner_callbacks_{};
    quic_cid source_connection_id_{};
    quic_cid destination_connection_id_{};
    std::optional<quic_cid> original_destination_connection_id_{};
    std::optional<quic_cid> retry_source_connection_id_{};
    byte_view retry_token_{};
    std::optional<http3_quic_stateless_reset_token> stateless_reset_token_{};
    bool disable_active_migration_{false};
    http3_quic_path initial_path_{};
    std::uint32_t version_{quic_version_v1};
    quic_timestamp initial_timestamp_{0};
    std::optional<std::chrono::nanoseconds> handshake_timeout_{std::chrono::seconds{30}};
    std::optional<std::chrono::nanoseconds> idle_timeout_{std::chrono::seconds{30}};
    std::uint64_t initial_max_data_{16 * 1024 * 1024};
    std::uint64_t initial_max_stream_data_{1024 * 1024};
    std::uint64_t initial_max_streams_bidi_{100};
    std::uint64_t initial_max_streams_uni_{16};
    std::uint64_t active_connection_id_limit_{4};
    std::size_t max_udp_payload_size_{1350};
    std::size_t max_pending_datagram_bytes_{64 * 1024};
    void* callback_context_{nullptr};
    detail::http3_engine_options http3_{};
    http_codec_memory* memory_{nullptr};
    std::size_t max_native_memory_bytes_{(std::numeric_limits<std::size_t>::max)()};
};

namespace {

[[nodiscard]] constexpr http3_quic_datagram_result to_datagram_result(const http3_quic_result& result) noexcept {
    return {
        .status_ = result.status_,
        .written_bytes_ = 0,
        .path_ = {},
        .ecn_ = 0,
        .transport_error_code_ = result.transport_error_code_,
        .application_error_code_ = result.application_error_code_,
    };
}

}  // namespace

class http3_quic_connection::impl final {
public:
    [[nodiscard]] static detail::http3_engine_options resolve_http3_options(const engine_options& options, http3_received_data_credit_sink sink, void* context) {
        constexpr auto max_stream_count = std::uint64_t{1} << 60;  // RFC 9000 §4.6
        if (options.initial_max_streams_bidi_ > max_stream_count || options.initial_max_streams_uni_ > max_stream_count ||
            options.initial_max_data_ > NGTCP2_MAX_VARINT || options.initial_max_stream_data_ > NGTCP2_MAX_VARINT ||
            options.active_connection_id_limit_ < 2 || options.active_connection_id_limit_ > NGTCP2_MAX_VARINT ||
            options.max_udp_payload_size_ < NGTCP2_MAX_UDP_PAYLOAD_SIZE || options.max_udp_payload_size_ > NGTCP2_MAX_TX_UDP_PAYLOAD_SIZE) {
            throw std::invalid_argument("invalid QUIC transport limits");
        }
        if (options.max_native_memory_bytes_ == 0) {
            throw std::invalid_argument("invalid QUIC native memory budget");
        }
        auto http_options = options.http3_;
        http_options.own_data_events_ = true;
        http_options.memory_ = options.memory_;
        http_options.max_native_memory_bytes_ = options.max_native_memory_bytes_;
        http_options.received_data_credit_sink_ = sink;
        http_options.received_data_credit_context_ = context;
        return http_options;
    }

    enum class close_state : std::uint8_t {
        open,
        close_pending,
        closing,
        draining,
    };
    struct queued_datagram final {
        http_stream_id stream_id_;
        std::vector<std::byte> bytes_;
    };

    impl(http_connection_role role, const engine_options& options) :
        role_(role),
        callback_context_(options.callback_context_),
        max_udp_payload_size_(options.max_udp_payload_size_),
        max_pending_datagram_bytes_(options.max_pending_datagram_bytes_),
        memory_(options.max_native_memory_bytes_, false, options.memory_),
        memory_table_(detail::make_c_library_mem_table<ngtcp2_mem>(memory_)),
        http3_options_(resolve_http3_options(options, return_received_data_credit, this)),
        http3_(role, http3_options_, options.initial_max_streams_bidi_, &memory_) {
        ngtcp2_ccerr_default(&close_error_);
        const bool server = role == http_connection_role::server;
        const auto native_handshake_timeout = to_native_timeout(options.handshake_timeout_, (std::numeric_limits<ngtcp2_duration>::max)());
        const auto native_idle_timeout = to_native_timeout(options.idle_timeout_, 0);
        if (options.max_pending_datagram_bytes_ == 0 || options.source_connection_id_.empty() || (!server && options.destination_connection_id_.size() < quic_min_initial_dcid_bytes)) {
            throw std::invalid_argument("invalid HTTP/3 QUIC connection options");
        }
        if (server && (!options.original_destination_connection_id_.has_value() || options.original_destination_connection_id_->empty())) {
            throw std::invalid_argument("QUIC server original destination connection ID is required");
        }
        if (server && (options.retry_source_connection_id_.has_value() != !options.retry_token_.empty() || (options.retry_source_connection_id_.has_value() && options.retry_source_connection_id_->empty()))) {
            throw std::invalid_argument("invalid HTTP/3 QUIC connection options");
        }
        if (options.configure_crypto_callbacks_ != nullptr) {
            options.configure_crypto_callbacks_(callbacks_);
        }
        owner_callbacks_ = options.owner_callbacks_;
        callbacks_.get_new_connection_id2 = owner_callbacks_.get_new_connection_id_ != nullptr ? +[](ngtcp2_conn*, ngtcp2_cid* cid, ngtcp2_stateless_reset_token* token, std::size_t cidlen, void* u) noexcept -> int {
            auto& v = self(u);
            quic_cid issued;
            http3_quic_stateless_reset_token reset_token{};
            if (!v.owner_callbacks_.get_new_connection_id_(issued, reset_token, cidlen, v.callback_context_) || issued.size() != cidlen) {
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
            *cid = to_native_cid(issued);
            std::memcpy(token->data, reset_token.data(), reset_token.size());
            return 0;
        }                                                                                   : nullptr;
        callbacks_.remove_connection_id = owner_callbacks_.remove_connection_id_ != nullptr ? +[](ngtcp2_conn*, const ngtcp2_cid* cid, void* u) noexcept -> int {
            auto& v = self(u);
            const auto converted = from_native_cid(*cid);
            return v.owner_callbacks_.remove_connection_id_(converted, v.callback_context_) ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
        }                                                                                 : nullptr;
        callbacks_.handshake_completed = owner_callbacks_.handshake_completed_ != nullptr ? +[](ngtcp2_conn*, void* u) noexcept -> int {
            auto& v = self(u);
            return v.owner_callbacks_.handshake_completed_(v.callback_context_) ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
        }                                                                                 : nullptr;
        callbacks_.handshake_confirmed = owner_callbacks_.handshake_confirmed_ != nullptr ? +[](ngtcp2_conn*, void* u) noexcept -> int {
            auto& v = self(u);
            return v.owner_callbacks_.handshake_confirmed_(v.callback_context_) ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
        } : nullptr;
        callbacks_.recv_stateless_reset2 = recv_stateless_reset_callback;
        callbacks_.recv_stream_data = recv_stream_data_callback;
        callbacks_.acked_stream_data_offset = acked_stream_data_callback;
        callbacks_.extend_max_stream_data = extend_max_stream_data_callback;
        callbacks_.extend_max_remote_streams_bidi = extend_max_remote_streams_bidi_callback;
        callbacks_.stream_reset = stream_reset_callback;
        callbacks_.recv_stop_sending = stream_stop_sending_callback;
        callbacks_.stream_close2 = stream_close_callback;
        callbacks_.recv_datagram = recv_datagram_callback;
        callbacks_.tls_early_data_rejected = early_data_rejected_callback;

        if ((server ? callbacks_.recv_client_initial == nullptr : callbacks_.client_initial == nullptr || callbacks_.recv_retry == nullptr) ||
            callbacks_.recv_crypto_data == nullptr || callbacks_.encrypt == nullptr || callbacks_.decrypt == nullptr || callbacks_.hp_mask == nullptr ||
            callbacks_.rand == nullptr || callbacks_.update_key == nullptr || callbacks_.version_negotiation == nullptr ||
            callbacks_.delete_crypto_aead_ctx == nullptr || callbacks_.delete_crypto_cipher_ctx == nullptr ||
            (callbacks_.get_new_connection_id == nullptr && callbacks_.get_new_connection_id2 == nullptr) ||
            (callbacks_.get_path_challenge_data == nullptr && callbacks_.get_path_challenge_data2 == nullptr)) {
            throw std::invalid_argument("missing required QUIC connection callbacks");
        }

        ngtcp2_settings settings;
        ngtcp2_settings_default(&settings);
        settings.initial_ts = options.initial_timestamp_;
        settings.handshake_timeout = native_handshake_timeout;
        settings.max_tx_udp_payload_size = options.max_udp_payload_size_;

        ngtcp2_transport_params transport_params;
        ngtcp2_transport_params_default(&transport_params);
        transport_params.initial_max_data = options.initial_max_data_;
        transport_params.initial_max_stream_data_bidi_local = options.initial_max_stream_data_;
        transport_params.initial_max_stream_data_bidi_remote = options.initial_max_stream_data_;
        transport_params.initial_max_stream_data_uni = options.initial_max_stream_data_;
        transport_params.initial_max_streams_bidi = options.initial_max_streams_bidi_;
        transport_params.initial_max_streams_uni = options.initial_max_streams_uni_;
        transport_params.max_idle_timeout = native_idle_timeout;
        transport_params.active_connection_id_limit = options.active_connection_id_limit_;
        transport_params.max_datagram_frame_size = options.http3_.enable_h3_datagram_ ? options.max_udp_payload_size_ : 0;
        if (server) {
            transport_params.original_dcid = to_native_cid(*options.original_destination_connection_id_);
            transport_params.original_dcid_present = 1;
            if (options.retry_source_connection_id_) {
                transport_params.retry_scid = to_native_cid(*options.retry_source_connection_id_);
                transport_params.retry_scid_present = 1;
                settings.token = reinterpret_cast<const std::uint8_t*>(options.retry_token_.data());
                settings.tokenlen = options.retry_token_.size();
                settings.token_type = NGTCP2_TOKEN_TYPE_RETRY;
            }
            if (options.stateless_reset_token_) {
                std::memcpy(transport_params.stateless_reset_token, options.stateless_reset_token_->data(), options.stateless_reset_token_->size());
                transport_params.stateless_reset_token_present = 1;
            }
            transport_params.disable_active_migration = options.disable_active_migration_ ? 1 : 0;
        }

        const auto native_scid = to_native_cid(options.source_connection_id_);
        const auto native_dcid = to_native_cid(options.destination_connection_id_);
        const native_path_buffer initial_path(options.initial_path_);
        ngtcp2_conn* raw_connection = nullptr;
        const int result = server ? ngtcp2_conn_server_new(&raw_connection, &native_dcid, &native_scid, &initial_path.path_, options.version_, &callbacks_, &settings, &transport_params, &memory_table_, this) : ngtcp2_conn_client_new(&raw_connection, &native_dcid, &native_scid, &initial_path.path_, options.version_, &callbacks_, &settings, &transport_params, &memory_table_, this);
        if (result != 0) {
            if (result == NGTCP2_ERR_NOMEM) {
                memory_.rethrow_allocation_failure();
            }
            memory_.rethrow_if_failed();
            throw std::invalid_argument("ngtcp2 rejected HTTP/3 connection options");
        }
        connection_.reset(raw_connection);
    }

    ~impl() {
        connection_.reset();
    }

    void extend_receive_windows(http_stream_id stream_id, std::size_t bytes) noexcept {
        const auto native_id = try_quic_stream_id(stream_id);
        if (bytes == 0 || !native_id || state_ != close_state::open || connection_ == nullptr) {
            return;
        }
        ngtcp2_conn_extend_max_stream_offset(connection_.get(), *native_id, bytes);
        ngtcp2_conn_extend_max_offset(connection_.get(), bytes);
    }

    static void return_received_data_credit(void* context, http_stream_id stream_id, std::size_t bytes) noexcept {
        static_cast<impl*>(context)->extend_receive_windows(stream_id, bytes);
    }

    impl(const impl&) = delete;
    impl& operator=(const impl&) = delete;

    [[nodiscard]] http3_quic_result error_result() const noexcept {
        return {.status_ = application_error_ ? http3_quic_status::application_error : http3_quic_status::transport_error, .transport_error_code_ = transport_error_, .application_error_code_ = application_error_};
    }

    http3_quic_result fail_transport(int error) noexcept {
        if (state_ == close_state::close_pending) {
            return error_result();
        }
        if (state_ != close_state::open) {
            return closed_result();
        }
        if (error == NGTCP2_ERR_CRYPTO) {
            ngtcp2_ccerr_set_tls_alert(&close_error_, ngtcp2_conn_get_tls_alert2(connection_.get()), nullptr, 0);
        } else {
            ngtcp2_ccerr_set_liberr(&close_error_, error, nullptr, 0);
        }
        transport_error_ = close_error_.error_code;
        state_ = close_state::close_pending;
        return error_result();
    }

    http3_quic_result fail_application(http3_error_code error) noexcept {
        if (state_ == close_state::close_pending) {
            return error_result();
        }
        if (state_ != close_state::open) {
            return closed_result();
        }
        application_error_ = error;
        ngtcp2_ccerr_set_application_error(&close_error_, static_cast<std::uint64_t>(error), nullptr, 0);
        state_ = close_state::close_pending;
        return error_result();
    }

    http3_quic_result enter_draining() noexcept {
        state_ = close_state::draining;
        return closed_result();
    }

    http3_quic_result enter_peer_draining() noexcept {
        if (!transport_error_ && !application_error_ && !stateless_reset_received_) {
            const auto* received = ngtcp2_conn_get_ccerr2(connection_.get());
            if (received->type == NGTCP2_CCERR_TYPE_APPLICATION) {
                application_error_ = static_cast<http3_error_code>(received->error_code);
            } else if (received->type == NGTCP2_CCERR_TYPE_TRANSPORT) {
                transport_error_ = received->error_code;
            }
        }
        return enter_draining();
    }

    [[nodiscard]] http3_quic_result closed_result() const noexcept {
        return {.status_ = http3_quic_status::closed, .transport_error_code_ = transport_error_, .application_error_code_ = application_error_};
    }
    void rethrow_if_failed(int result = 0) {
        if (callback_error_) {
            if (state_ == close_state::open) {
                (void)fail_application(http3_error_code::internal_error);
            }
            auto error = std::exchange(callback_error_, {});
            std::rethrow_exception(error);
        }
        try {
            http3_.rethrow_if_failed();
        } catch (...) {
            if (state_ == close_state::open) {
                (void)fail_application(http3_error_code::internal_error);
            }
            throw;
        }
        if (result == NGTCP2_ERR_NOMEM) {
            if (state_ == close_state::open) {
                (void)fail_transport(NGTCP2_ERR_NOMEM);
            }
            memory_.rethrow_allocation_failure();
        }
        if (memory_.failed()) {
            if (state_ == close_state::open) {
                (void)fail_transport(NGTCP2_ERR_NOMEM);
            }
            memory_.rethrow_if_failed();
        }
    }

    void record_stream_shutdown_error(int result) noexcept {
        if (result == NGTCP2_ERR_NOMEM) {
            if (!memory_.failed() && !callback_error_) {
                callback_error_ = std::make_exception_ptr(std::bad_alloc{});
            }
        } else {
            memory_.clear_allocation_failure();
        }
        (void)fail_transport(result);
    }

    [[nodiscard]] static impl& self(void* user_data) noexcept {
        return *static_cast<impl*>(user_data);
    }
    [[nodiscard]] std::optional<http3_quic_result> check_open() const noexcept {
        if (state_ == close_state::close_pending) {
            return error_result();
        }
        if (state_ != close_state::open) {
            return closed_result();
        }
        return std::nullopt;
    }

    static int recv_stateless_reset_callback(ngtcp2_conn*, const ngtcp2_pkt_stateless_reset2* reset, void* user_data) noexcept {
        auto& value = self(user_data);
        value.stateless_reset_received_ = true;
        if (value.owner_callbacks_.recv_stateless_reset_ == nullptr) {
            return 0;
        }
        http3_quic_stateless_reset_token token{};
        std::memcpy(token.data(), reset->token.data, token.size());
        return value.owner_callbacks_.recv_stateless_reset_(token, value.callback_context_) ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
    }

    void discard_early_http3() {
        if (!early_http3_) {
            return;
        }
        http3_connection replacement(http_connection_role::client, http3_options_, 0, &memory_);
        if (packet_input_) {
            replacement.begin_packet_input();
        }
        replacement.impl_->progress_.mark_wake_all();
        http3_ = std::move(replacement);
        control_stream_count_ = 0;
        http3_started_ = false;
        early_http3_ = false;
        datagrams_.reset();
        pending_datagram_bytes_ = 0;
    }

    // An exception cannot cross ngtcp2 or a noexcept stream command: it is
    // kept for rethrow_if_failed() and the connection closes with
    // internal_error. Call only from a catch handler.
    void keep_current_failure() noexcept {
        callback_error_ = std::current_exception();
        (void)fail_application(http3_error_code::internal_error);
    }

    template <typename function_type>
    static int callback_guard(impl& value, function_type&& function) noexcept {
        try {
            return function();
        } catch (...) {
            value.keep_current_failure();
            return NGTCP2_ERR_CALLBACK_FAILURE;
        }
    }

    static int early_data_rejected_callback(ngtcp2_conn*, void* user_data) noexcept {
        auto& value = self(user_data);
        return callback_guard(value, [&value] {
            value.discard_early_http3();
            return value.owner_callbacks_.tls_early_data_rejected_ == nullptr || value.owner_callbacks_.tls_early_data_rejected_(value.callback_context_) ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
        });
    }

    static int recv_stream_data_callback(ngtcp2_conn* connection, std::uint32_t flags, std::int64_t stream_id, std::uint64_t, const std::uint8_t* data, std::size_t size, void* user_data, void*) noexcept {
        auto& value = self(user_data);
        return callback_guard(value, [&] {
            const auto public_stream_id = static_cast<http_stream_id>(stream_id);
            if (value.role_ == http_connection_role::server && (stream_id & 3) == 0 && (flags & NGTCP2_STREAM_DATA_FLAG_0RTT) != 0) {
                value.http3_.mark_early_data(public_stream_id);
            }
            const auto result = value.http3_.read_stream(public_stream_id, {reinterpret_cast<const std::byte*>(data), size}, (flags & NGTCP2_STREAM_DATA_FLAG_FIN) != 0 ? http_stream_end::end_stream : http_stream_end::keep_open, ngtcp2_conn_get_timestamp(connection));
            if (result.status_ != http3_transport_status::accepted) {
                value.fail_application(result.error_code_.value_or(http3_error_code::internal_error));
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
            ngtcp2_conn_extend_max_stream_offset(connection, stream_id, result.credit_bytes_);
            ngtcp2_conn_extend_max_offset(connection, result.credit_bytes_);
            return 0;
        });
    }

    static int recv_datagram_callback(ngtcp2_conn*, std::uint32_t, const std::uint8_t* data, std::size_t size, void* user_data) noexcept {
        auto& value = self(user_data);
        return callback_guard(value, [&] {
            const auto result = value.http3_.read_datagram({reinterpret_cast<const std::byte*>(data), size});
            if (result.status_ != http3_transport_status::accepted) {
                value.fail_application(result.error_code_.value_or(http3_error_code::internal_error));
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
            return 0;
        });
    }

    int fail_from_http3() noexcept {
        fail_application(http3_.connection_error().value_or(http3_error_code::internal_error));
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }

    static int acked_stream_data_callback(ngtcp2_conn*, std::int64_t stream_id, std::uint64_t, std::uint64_t size, void* user_data, void*) noexcept {
        auto& value = self(user_data);
        return callback_guard(value, [&] {
            return value.http3_.acknowledge_output(static_cast<http_stream_id>(stream_id), size) == http3_transport_status::accepted ? 0 : value.fail_from_http3();
        });
    }

    static int extend_max_stream_data_callback(ngtcp2_conn*, std::int64_t stream_id, std::uint64_t, void* user_data, void*) noexcept {
        auto& value = self(user_data);
        return callback_guard(value, [&] {
            return value.http3_.unblock_stream(static_cast<http_stream_id>(stream_id)) == http3_transport_status::accepted ? 0 : value.fail_from_http3();
        });
    }

    static int extend_max_remote_streams_bidi_callback(ngtcp2_conn*, std::uint64_t max_streams, void* user_data) noexcept {
        self(user_data).http3_.set_max_client_streams_bidi(max_streams);
        return 0;
    }

    static int stream_reset_callback(ngtcp2_conn*, std::int64_t stream_id, std::uint64_t, std::uint64_t app_error_code, void* user_data, void*) noexcept {
        auto& value = self(user_data);
        return callback_guard(value, [&] {
            return value.http3_.shutdown_stream_read(static_cast<http_stream_id>(stream_id), static_cast<http3_error_code>(app_error_code)) == http3_transport_status::accepted ? 0 : value.fail_from_http3();
        });
    }

    static int stream_stop_sending_callback(ngtcp2_conn* connection, std::int64_t stream_id, std::uint64_t app_error_code, void* user_data, void*) noexcept {
        auto& value = self(user_data);
        const int result = ngtcp2_conn_shutdown_stream_write(connection, 0, stream_id, app_error_code);
        if (result != 0 && result != NGTCP2_ERR_STREAM_NOT_FOUND) {
            value.fail_transport(result);
            return NGTCP2_ERR_CALLBACK_FAILURE;
        }
        return callback_guard(value, [&] {
            return value.http3_.shutdown_stream_write(static_cast<http_stream_id>(stream_id), static_cast<http3_error_code>(app_error_code)) == http3_transport_status::accepted ? 0 : value.fail_from_http3();
        });
    }

    static int stream_close_callback(ngtcp2_conn* connection, std::uint32_t flags, std::int64_t stream_id, std::uint64_t receive_error, std::uint64_t send_error, void* user_data, void*) noexcept {
        auto& value = self(user_data);
        return callback_guard(value, [&] {
            const auto status = value.http3_.close_stream(static_cast<http_stream_id>(stream_id), (flags & NGTCP2_STREAM_CLOSE2_FLAG_RX_APP_ERROR_CODE_SET) != 0 ? std::optional{static_cast<http3_error_code>(receive_error)} : std::nullopt, (flags & NGTCP2_STREAM_CLOSE2_FLAG_TX_APP_ERROR_CODE_SET) != 0 ? std::optional{static_cast<http3_error_code>(send_error)} : std::nullopt);
            if (status != http3_transport_status::accepted) {
                return value.fail_from_http3();
            }
            if (value.role_ == http_connection_role::server && ngtcp2_is_bidi_stream(stream_id) != 0 && ngtcp2_conn_is_local_stream2(connection, stream_id) == 0) {
                ngtcp2_conn_extend_max_streams_bidi(connection, 1);
            }
            return 0;
        });
    }

    struct conn_deleter final {
        void operator()(ngtcp2_conn* conn) const noexcept {
            ngtcp2_conn_del(conn);
        }
    };

    http_connection_role role_;
    void* callback_context_;
    std::size_t max_udp_payload_size_;
    std::size_t max_pending_datagram_bytes_;
    detail::http_c_library_memory memory_;
    ngtcp2_mem memory_table_;
    ngtcp2_callbacks callbacks_{};
    http3_quic_owner_callbacks owner_callbacks_{};
    std::unique_ptr<ngtcp2_conn, conn_deleter> connection_;
    ngtcp2_ccerr close_error_{};
    detail::http3_engine_options http3_options_;
    http3_connection http3_;
    std::optional<std::deque<queued_datagram>> datagrams_;
    std::size_t pending_datagram_bytes_{0};
    bool datagram_turn_{true};
    bool early_http3_{false};
    bool packet_input_{false};
    bool stateless_reset_received_{false};
    std::array<std::int64_t, 3> control_stream_ids_{};
    std::size_t control_stream_count_{0};
    bool http3_started_{false};
    std::optional<std::uint64_t> transport_error_;
    std::optional<http3_error_code> application_error_;
    close_state state_{close_state::open};
    std::exception_ptr callback_error_;
};

http3_quic_connection::http3_quic_connection(http_connection_role role, const engine_options& options) :
    impl_(std::make_unique<impl>(role, options)) {}

http3_quic_connection http3_quic_connection::client(const http3_quic_client_options& options) {
    return http3_quic_connection(http_connection_role::client,
        engine_options{
            .configure_crypto_callbacks_ = options.configure_crypto_callbacks_,
            .owner_callbacks_ = options.owner_callbacks_,
            .source_connection_id_ = options.source_connection_id_,
            .destination_connection_id_ = options.destination_connection_id_,
            .initial_path_ = options.initial_path_,
            .version_ = options.version_,
            .initial_timestamp_ = options.initial_timestamp_,
            .handshake_timeout_ = options.handshake_timeout_,
            .idle_timeout_ = options.idle_timeout_,
            .initial_max_data_ = options.initial_max_data_,
            .initial_max_stream_data_ = options.initial_max_stream_data_,
            .initial_max_streams_bidi_ = options.initial_max_streams_bidi_,
            .initial_max_streams_uni_ = options.initial_max_streams_uni_,
            .active_connection_id_limit_ = options.active_connection_id_limit_,
            .max_udp_payload_size_ = options.max_udp_payload_size_,
            .max_pending_datagram_bytes_ = options.max_pending_datagram_bytes_,
            .callback_context_ = options.callback_context_,
            .http3_ = {
                .max_field_section_size_ = options.http3_.max_field_section_size_,
                .max_concurrent_streams_ = options.http3_.max_concurrent_streams_,
                .qpack_max_dtable_capacity_ = options.http3_.qpack_max_dtable_capacity_,
                .qpack_blocked_streams_ = options.http3_.qpack_blocked_streams_,
                .max_stream_output_bytes_ = options.http3_.max_stream_output_bytes_,
                .enable_connect_protocol_ = false,
                .enable_h3_datagram_ = options.http3_.enable_h3_datagram_,
                .frame_observer_ = options.http3_.frame_observer_,
                .field_observer_ = options.http3_.field_observer_,
                .observer_context_ = options.http3_.observer_context_,
                .request_target_policy_ = options.http3_.request_target_policy_,
            },
            .memory_ = options.memory_,
            .max_native_memory_bytes_ = options.max_native_memory_bytes_,
        });
}

http3_quic_connection http3_quic_connection::server(const http3_quic_server_options& options) {
    return http3_quic_connection(http_connection_role::server,
        engine_options{
            .configure_crypto_callbacks_ = options.configure_crypto_callbacks_,
            .owner_callbacks_ = options.owner_callbacks_,
            .source_connection_id_ = options.source_connection_id_,
            .destination_connection_id_ = options.destination_connection_id_,
            .original_destination_connection_id_ = options.original_destination_connection_id_,
            .retry_source_connection_id_ = options.retry_source_connection_id_,
            .retry_token_ = options.retry_token_.view(),
            .stateless_reset_token_ = options.stateless_reset_token_,
            .disable_active_migration_ = options.disable_active_migration_,
            .initial_path_ = options.initial_path_,
            .version_ = options.version_,
            .initial_timestamp_ = options.initial_timestamp_,
            .handshake_timeout_ = options.handshake_timeout_,
            .idle_timeout_ = options.idle_timeout_,
            .initial_max_data_ = options.initial_max_data_,
            .initial_max_stream_data_ = options.initial_max_stream_data_,
            .initial_max_streams_bidi_ = options.initial_max_streams_bidi_,
            .initial_max_streams_uni_ = options.initial_max_streams_uni_,
            .active_connection_id_limit_ = options.active_connection_id_limit_,
            .max_udp_payload_size_ = options.max_udp_payload_size_,
            .max_pending_datagram_bytes_ = options.max_pending_datagram_bytes_,
            .callback_context_ = options.callback_context_,
            .http3_ = {
                .max_field_section_size_ = options.http3_.max_field_section_size_,
                .max_concurrent_streams_ = options.http3_.max_concurrent_streams_,
                .qpack_max_dtable_capacity_ = options.http3_.qpack_max_dtable_capacity_,
                .qpack_blocked_streams_ = options.http3_.qpack_blocked_streams_,
                .max_stream_output_bytes_ = options.http3_.max_stream_output_bytes_,
                .enable_connect_protocol_ = options.http3_.enable_connect_protocol_,
                .enable_h3_datagram_ = options.http3_.enable_h3_datagram_,
                .origins_ = options.http3_.origins_.view(),
                .frame_observer_ = options.http3_.frame_observer_,
                .field_observer_ = options.http3_.field_observer_,
                .observer_context_ = options.http3_.observer_context_,
                .request_target_policy_ = options.http3_.request_target_policy_,
            },
            .memory_ = options.memory_,
            .max_native_memory_bytes_ = options.max_native_memory_bytes_,
        });
}

http3_quic_connection::~http3_quic_connection() = default;
http3_quic_connection::http3_quic_connection(http3_quic_connection&&) noexcept = default;
http3_quic_connection& http3_quic_connection::operator=(http3_quic_connection&&) noexcept = default;

http_connection_role http3_quic_connection::role() const noexcept {
    return impl_->role_;
}

ngtcp2_conn* http3_quic_connection::native() & noexcept {
    return impl_->connection_.get();
}

const ngtcp2_conn* http3_quic_connection::native() const& noexcept {
    return impl_->connection_.get();
}

void* http3_quic_connection::callback_context() const noexcept {
    return impl_->callback_context_;
}

void http3_quic_connection::set_tls_session(void* tls_session) noexcept {
    ngtcp2_conn_set_tls_native_handle(impl_->connection_.get(), tls_session);
}

bool http3_quic_connection::handshake_completed() const noexcept {
    return ngtcp2_conn_get_handshake_completed2(impl_->connection_.get()) != 0;
}

bool http3_quic_connection::after_retry() const noexcept {
    return ngtcp2_conn_after_retry2(impl_->connection_.get()) != 0;
}

bool http3_quic_connection::stateless_reset_received() const noexcept {
    return impl_->stateless_reset_received_;
}

http3_quic_status http3_quic_connection::start_http3() {
    if (impl_->state_ != impl::close_state::open) {
        return http3_quic_status::closed;
    }
    if (impl_->http3_started_) {
        return http3_quic_status::accepted;
    }
    const auto needed = impl_->control_stream_ids_.size() - impl_->control_stream_count_;
    if (ngtcp2_conn_get_streams_uni_left2(impl_->connection_.get()) < needed) {
        return http3_quic_status::would_block;
    }
    while (impl_->control_stream_count_ < impl_->control_stream_ids_.size()) {
        auto& stream_id = impl_->control_stream_ids_[impl_->control_stream_count_];
        const int result = ngtcp2_conn_open_uni_stream(impl_->connection_.get(), &stream_id, nullptr);
        if (result != 0) {
            impl_->rethrow_if_failed(result);
            impl_->fail_transport(result);
            return http3_quic_status::transport_error;
        }
        ++impl_->control_stream_count_;
    }
    const auto status = impl_->http3_.bind_control_streams(static_cast<http_stream_id>(impl_->control_stream_ids_[0]), static_cast<http_stream_id>(impl_->control_stream_ids_[1]), static_cast<http_stream_id>(impl_->control_stream_ids_[2]));
    if (status != http3_transport_status::accepted) {
        impl_->fail_application(impl_->http3_.connection_error().value_or(http3_error_code::internal_error));
        return http3_quic_status::application_error;
    }
    impl_->http3_started_ = true;
    return http3_quic_status::accepted;
}

bool http3_quic_connection::http3_started() const noexcept {
    return impl_->http3_started_;
}

std::optional<http_stream_id> http3_quic_connection::open_request_stream() {
    if (impl_->role_ != http_connection_role::client || !impl_->http3_started_ || impl_->state_ != impl::close_state::open || impl_->http3_.draining() || ngtcp2_conn_get_streams_bidi_left2(impl_->connection_.get()) == 0) {
        return std::nullopt;
    }
    std::int64_t stream_id = -1;
    const int result = ngtcp2_conn_open_bidi_stream(impl_->connection_.get(), &stream_id, nullptr);
    if (result == NGTCP2_ERR_STREAM_ID_BLOCKED) {
        return std::nullopt;
    }
    if (result != 0) {
        impl_->rethrow_if_failed(result);
        (void)impl_->fail_transport(result);
        return std::nullopt;
    }
    return static_cast<http_stream_id>(stream_id);
}

http3_quic_status http3_quic_connection::start_early_http3(byte_view transport_parameters, http3_peer_settings settings) {
    if (impl_->role_ != http_connection_role::client || impl_->http3_started_ || handshake_completed() || impl_->state_ != impl::close_state::open || transport_parameters.empty()) {
        return http3_quic_status::invalid_state;
    }
    const auto result = ngtcp2_conn_decode_and_set_0rtt_transport_params(impl_->connection_.get(), reinterpret_cast<const std::uint8_t*>(transport_parameters.data()), transport_parameters.size());
    if (result != 0) {
        impl_->rethrow_if_failed(result);
        return http3_quic_status::invalid_state;
    }
    const auto status = start_http3();
    if (status == http3_quic_status::accepted) {
        impl_->http3_.remember_peer_settings(settings);
        impl_->early_http3_ = true;
    }
    return status;
}

http3_quic_status http3_quic_connection::reject_early_data() {
    if (impl_->role_ != http_connection_role::client || impl_->state_ != impl::close_state::open) {
        return http3_quic_status::invalid_state;
    }
    if (!impl_->early_http3_) {
        return http3_quic_status::accepted;
    }
    if (!ngtcp2_conn_get_tls_early_data_rejected2(impl_->connection_.get())) {
        const auto result = ngtcp2_conn_tls_early_data_rejected(impl_->connection_.get());
        if (result == NGTCP2_ERR_INVALID_STATE) {
            return http3_quic_status::invalid_state;
        }
        if (result != 0) {
            impl_->rethrow_if_failed(result);
            return impl_->fail_transport(result).status_;
        }
    }
    impl_->discard_early_http3();
    return http3_quic_status::accepted;
}

bool http3_quic_connection::early_data_rejected() const noexcept {
    return ngtcp2_conn_get_tls_early_data_rejected2(impl_->connection_.get()) != 0;
}

std::optional<std::size_t> http3_quic_connection::encode_early_transport_parameters(mutable_byte_view output) const noexcept {
    if (impl_->role_ == http_connection_role::client && ngtcp2_conn_get_remote_transport_params2(impl_->connection_.get()) == nullptr) {
        return std::nullopt;
    }
    const auto size = ngtcp2_conn_encode_0rtt_transport_params2(impl_->connection_.get(), reinterpret_cast<std::uint8_t*>(output.data()), output.size());
    if (size < 0) {
        return std::nullopt;
    }
    return static_cast<std::size_t>(size);
}

http3_quic_path http3_quic_connection::current_path() const noexcept {
    return from_native_path(*ngtcp2_conn_get_path2(impl_->connection_.get()));
}

http3_quic_result http3_quic_connection::migrate(const http3_quic_path& path, quic_timestamp timestamp) {
    if (impl_->role_ != http_connection_role::client || impl_->state_ != impl::close_state::open) {
        return {.status_ = http3_quic_status::invalid_state};
    }
    const native_path_buffer native_path(path);
    const auto result = ngtcp2_conn_initiate_migration(impl_->connection_.get(), &native_path.path_, timestamp);
    impl_->rethrow_if_failed(result);
    if (result == 0) {
        return {};
    }
    if (result == NGTCP2_ERR_CONN_ID_BLOCKED) {
        return {.status_ = http3_quic_status::would_block};
    }
    if (result == NGTCP2_ERR_INVALID_STATE || result == NGTCP2_ERR_INVALID_ARGUMENT) {
        return {.status_ = http3_quic_status::invalid_state};
    }
    return impl_->fail_transport(result);
}

std::size_t http3_quic_connection::max_datagram_payload_size(http_stream_id stream_id) const noexcept {
    const auto prefix = impl_->http3_.datagram_prefix(stream_id);
    const auto* remote = ngtcp2_conn_get_remote_transport_params2(impl_->connection_.get());
    constexpr std::size_t packet_overhead = 96;
    constexpr std::uint64_t frame_overhead = 9;
    if (!prefix || remote == nullptr || impl_->state_ != impl::close_state::open || impl_->max_udp_payload_size_ <= packet_overhead + prefix->size_ || remote->max_datagram_frame_size <= frame_overhead + prefix->size_) {
        return 0;
    }
    return static_cast<std::size_t>((std::min)(static_cast<std::uint64_t>(impl_->max_udp_payload_size_ - packet_overhead - prefix->size_), remote->max_datagram_frame_size - frame_overhead - prefix->size_));
}

http3_quic_status http3_quic_connection::submit_datagram(http_stream_id stream_id, byte_view payload) {
    if (impl_->state_ != impl::close_state::open) {
        return http3_quic_status::closed;
    }
    const auto maximum = max_datagram_payload_size(stream_id);
    if (maximum == 0 || payload.size() > maximum) {
        return http3_quic_status::invalid_state;
    }
    const auto prefix = *impl_->http3_.datagram_prefix(stream_id);
    const auto bytes = prefix.size_ + payload.size();
    if ((impl_->datagrams_ && impl_->datagrams_->size() >= 64) || bytes > impl_->max_pending_datagram_bytes_ - impl_->pending_datagram_bytes_) {
        return http3_quic_status::would_block;
    }
    if (!impl_->datagrams_) {
        impl_->datagrams_.emplace();
    }
    std::vector<std::byte> owned;
    owned.reserve(bytes);
    owned.insert(owned.end(), prefix.bytes().begin(), prefix.bytes().end());
    owned.insert(owned.end(), payload.begin(), payload.end());
    impl_->datagrams_->push_back({stream_id, std::move(owned)});
    impl_->pending_datagram_bytes_ += bytes;
    return http3_quic_status::accepted;
}

http3_quic_result http3_quic_connection::receive_datagram(const http3_quic_path& path, std::uint32_t ecn, byte_view bytes, quic_timestamp timestamp) {
    impl_->rethrow_if_failed();
    if (const auto closed = impl_->check_open()) {
        return *closed;
    }
    if (ecn > NGTCP2_ECN_MASK || impl_->http3_.events_pending()) {
        return {.status_ = http3_quic_status::invalid_state};
    }
    const native_path_buffer native_path(path);
    ngtcp2_pkt_info packet_info{};
    packet_info.ecn = static_cast<std::uint8_t>(ecn);
    impl_->packet_input_ = true;
    impl_->http3_.begin_packet_input();
    const int result = ngtcp2_conn_read_pkt(impl_->connection_.get(), &native_path.path_, &packet_info, reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size(), timestamp);
    impl_->http3_.end_packet_input();
    impl_->packet_input_ = false;
    impl_->rethrow_if_failed(result);
    switch (result) {
        case 0:
            if (const auto settings = impl_->http3_.peer_settings(); settings && settings->h3_datagram_) {
                const auto* params = ngtcp2_conn_get_remote_transport_params2(impl_->connection_.get());
                if (params == nullptr || params->max_datagram_frame_size == 0) {
                    return impl_->fail_application(http3_error_code::settings_error);
                }
            }
            return {};
        case NGTCP2_ERR_DRAINING:
            return impl_->enter_peer_draining();
        case NGTCP2_ERR_CLOSING:
        case NGTCP2_ERR_DROP_CONN:
            return impl_->enter_draining();
        default:
            break;
    }
    return impl_->fail_transport(result);
}

http3_quic_datagram_result http3_quic_connection::next_datagram(std::span<std::byte> buffer, quic_timestamp timestamp) {
    const std::size_t capacity = (std::min)(buffer.size(), impl_->max_udp_payload_size_);
    if (capacity == 0) {
        return {.status_ = http3_quic_status::invalid_state};
    }

    if (impl_->state_ == impl::close_state::closing || impl_->state_ == impl::close_state::draining) {
        return to_datagram_result(impl_->closed_result());
    }
    ngtcp2_path_storage path_storage;
    ngtcp2_path_storage_zero(&path_storage);
    auto* const packet_buf = reinterpret_cast<std::uint8_t*>(buffer.data());

    if (impl_->state_ == impl::close_state::close_pending) {
        ngtcp2_pkt_info packet_info{};
        const auto written = ngtcp2_conn_write_connection_close(impl_->connection_.get(), &path_storage.path, &packet_info, packet_buf, capacity, &impl_->close_error_, timestamp);
        impl_->state_ = impl::close_state::closing;
        impl_->rethrow_if_failed(written < 0 ? static_cast<int>(written) : 0);
        if (written <= 0) {
            return to_datagram_result(impl_->closed_result());
        }
        return {
            .status_ = http3_quic_status::accepted,
            .written_bytes_ = static_cast<std::size_t>(written),
            .path_ = from_native_path(path_storage.path),
            .ecn_ = packet_info.ecn,
            .transport_error_code_ = impl_->transport_error_,
            .application_error_code_ = impl_->application_error_,
        };
    }

    const auto fail_transport_pkt = [&](int error) noexcept {
        return to_datagram_result(impl_->fail_transport(error));
    };
    const auto fail_app_pkt = [&](std::optional<http3_error_code> error = std::nullopt) noexcept {
        return to_datagram_result(impl_->fail_application(error.value_or(impl_->http3_.connection_error().value_or(http3_error_code::internal_error))));
    };

    for (;;) {
        http3_stream_output stream_output;
        const auto pending = impl_->http3_started_ ? impl_->http3_.peek_output(capacity, stream_output) : http3_transport_result{.status_ = http3_transport_status::would_block};
        ngtcp2_pkt_info packet_info{};
        ngtcp2_ssize written = 0;

        if (impl_->http3_started_) {
            while (impl_->datagrams_ && !impl_->datagrams_->empty() && !impl_->http3_.datagram_prefix(impl_->datagrams_->front().stream_id_)) {
                impl_->pending_datagram_bytes_ -= impl_->datagrams_->front().bytes_.size();
                impl_->datagrams_->pop_front();
            }
        }
        if (impl_->http3_started_ && impl_->datagrams_ && !impl_->datagrams_->empty() && (impl_->datagram_turn_ || pending.status_ == http3_transport_status::would_block)) {
            auto& datagram = impl_->datagrams_->front().bytes_;
            const ngtcp2_vec vector{reinterpret_cast<std::uint8_t*>(datagram.data()), datagram.size()};
            int accepted = 0;
            written = ngtcp2_conn_writev_datagram(impl_->connection_.get(), &path_storage.path, &packet_info, packet_buf, capacity, &accepted, NGTCP2_WRITE_DATAGRAM_FLAG_NONE, 0, &vector, 1, timestamp);
            if (accepted != 0) {
                impl_->pending_datagram_bytes_ -= datagram.size();
                impl_->datagrams_->pop_front();
            }
            impl_->datagram_turn_ = false;
            impl_->rethrow_if_failed(written < 0 ? static_cast<int>(written) : 0);
            if (written < 0) {
                return fail_transport_pkt(static_cast<int>(written));
            }
            if (written > 0) {
                ngtcp2_conn_update_pkt_tx_time(impl_->connection_.get(), timestamp);
                return {
                    .status_ = http3_quic_status::accepted,
                    .written_bytes_ = static_cast<std::size_t>(written),
                    .path_ = from_native_path(path_storage.path),
                    .ecn_ = packet_info.ecn,
                };
            }
        }
        impl_->datagram_turn_ = true;
        if (pending.status_ == http3_transport_status::accepted) {
            std::array<ngtcp2_vec, 16> vectors{};
            for (std::size_t index = 0; index < stream_output.buffer_count_; ++index) {
                vectors[index] = {
                    const_cast<std::uint8_t*>(reinterpret_cast<const std::uint8_t*>(stream_output.buffers_[index].data())),
                    stream_output.buffers_[index].size(),
                };
            }
            const auto native_stream_id = try_quic_stream_id(stream_output.stream_id_);
            if (!native_stream_id) {
                return fail_app_pkt();
            }
            ngtcp2_ssize accepted = -1;
            const std::uint32_t flags = stream_output.fin_ ? NGTCP2_WRITE_STREAM_FLAG_FIN : NGTCP2_WRITE_STREAM_FLAG_NONE;
            written = ngtcp2_conn_writev_stream(impl_->connection_.get(), &path_storage.path, &packet_info, packet_buf, capacity, &accepted, flags, *native_stream_id, vectors.data(), stream_output.buffer_count_, timestamp);
            impl_->rethrow_if_failed(written < 0 ? static_cast<int>(written) : 0);
            if (written == NGTCP2_ERR_STREAM_DATA_BLOCKED) {
                if (impl_->http3_.block_stream(stream_output.stream_id_) != http3_transport_status::accepted) {
                    return fail_app_pkt();
                }
                continue;
            }
            if (written == NGTCP2_ERR_STREAM_SHUT_WR || written == NGTCP2_ERR_STREAM_NOT_FOUND) {
                if (impl_->http3_.shutdown_stream_write(stream_output.stream_id_) != http3_transport_status::accepted) {
                    return fail_app_pkt();
                }
                continue;
            }
            if (written < 0) {
                return fail_transport_pkt(static_cast<int>(written));
            }
            if (accepted >= 0 && impl_->http3_.commit_output(stream_output.stream_id_, static_cast<std::size_t>(accepted)) != http3_transport_status::accepted) {
                return fail_app_pkt();
            }
        } else if (pending.status_ == http3_transport_status::would_block) {
            written = ngtcp2_conn_write_pkt(impl_->connection_.get(), &path_storage.path, &packet_info, packet_buf, capacity, timestamp);
            impl_->rethrow_if_failed(written < 0 ? static_cast<int>(written) : 0);
            if (written < 0) {
                return fail_transport_pkt(static_cast<int>(written));
            }
        } else {
            return fail_app_pkt(pending.error_code_);
        }

        if (written == 0) {
            return {.status_ = http3_quic_status::would_block};
        }
        ngtcp2_conn_update_pkt_tx_time(impl_->connection_.get(), timestamp);
        return {
            .status_ = http3_quic_status::accepted,
            .written_bytes_ = static_cast<std::size_t>(written),
            .path_ = from_native_path(path_storage.path),
            .ecn_ = packet_info.ecn,
        };
    }
}

http3_quic_result http3_quic_connection::expire_timers(quic_timestamp timestamp) {
    impl_->rethrow_if_failed();
    if (const auto closed = impl_->check_open()) {
        return *closed;
    }
    const int result = ngtcp2_conn_handle_expiry(impl_->connection_.get(), timestamp);
    impl_->rethrow_if_failed(result);
    if (result == 0) {
        return {};
    }
    if (result == NGTCP2_ERR_IDLE_CLOSE || result == NGTCP2_ERR_HANDSHAKE_TIMEOUT) {
        return impl_->enter_draining();
    }
    return impl_->fail_transport(result);
}

quic_timestamp http3_quic_connection::expiry() const noexcept {
    return ngtcp2_conn_get_expiry(impl_->connection_.get());
}

void http3_quic_connection::reset_stream(http_stream_id stream_id, http3_error_code error) noexcept {
    if (impl_->state_ != impl::close_state::open) {
        return;
    }
    const auto native_id = try_quic_stream_id(stream_id);
    if (!native_id) {
        return;
    }
    const int result = ngtcp2_conn_shutdown_stream(impl_->connection_.get(), 0, *native_id, static_cast<std::uint64_t>(error));
    if (result != 0 && result != NGTCP2_ERR_STREAM_NOT_FOUND) {
        impl_->record_stream_shutdown_error(result);
        return;
    }
    try {
        (void)impl_->http3_.shutdown_stream_write(stream_id);
        (void)impl_->http3_.shutdown_stream_read(stream_id);
    } catch (...) {
        impl_->keep_current_failure();
    }
}

void http3_quic_connection::reset_send_stream(http_stream_id stream_id, http3_error_code error) noexcept {
    if (impl_->state_ != impl::close_state::open) {
        return;
    }
    const auto native_id = try_quic_stream_id(stream_id);
    if (!native_id) {
        return;
    }
    const int result = ngtcp2_conn_shutdown_stream_write(impl_->connection_.get(), 0, *native_id, static_cast<std::uint64_t>(error));
    if (result != 0 && result != NGTCP2_ERR_STREAM_NOT_FOUND) {
        impl_->record_stream_shutdown_error(result);
        return;
    }
    try {
        (void)impl_->http3_.shutdown_stream_write(stream_id);
    } catch (...) {
        impl_->keep_current_failure();
    }
}

void http3_quic_connection::stop_receiving(http_stream_id stream_id, http3_error_code error) noexcept {
    if (impl_->state_ != impl::close_state::open) {
        return;
    }
    const auto native_id = try_quic_stream_id(stream_id);
    if (!native_id) {
        return;
    }
    const int result = ngtcp2_conn_shutdown_stream_read(impl_->connection_.get(), 0, *native_id, static_cast<std::uint64_t>(error));
    if (result != 0 && result != NGTCP2_ERR_STREAM_NOT_FOUND) {
        impl_->record_stream_shutdown_error(result);
        return;
    }
    try {
        (void)impl_->http3_.shutdown_stream_read(stream_id);
    } catch (...) {
        impl_->keep_current_failure();
    }
}

void http3_quic_connection::close(http3_error_code error) noexcept {
    if (impl_->state_ != impl::close_state::open) {
        return;
    }
    impl_->application_error_ = error;
    ngtcp2_ccerr_set_application_error(&impl_->close_error_, static_cast<std::uint64_t>(error), nullptr, 0);
    impl_->state_ = impl::close_state::close_pending;
}

bool http3_quic_connection::closed() const noexcept {
    return impl_->state_ != impl::close_state::open;
}

std::chrono::nanoseconds http3_quic_connection::close_period() const noexcept {
    const auto pto = ngtcp2_conn_get_pto2(impl_->connection_.get());
    const auto clamped = pto > UINT64_MAX / 3 ? UINT64_MAX : 3 * pto;
    return std::chrono::nanoseconds(static_cast<std::int64_t>((std::min)(clamped, static_cast<ngtcp2_duration>(INT64_MAX))));
}

std::optional<http3_event> http3_quic_connection::next_event() & {
    for (;;) {
        auto event = impl_->http3_.next_event();
        if (!event) {
            return std::nullopt;
        }
        if (const auto* deferred = event->deferred_consume()) {
            impl_->extend_receive_windows(deferred->stream_id(), deferred->consumed_bytes());
            continue;
        }
        if (const auto* action = event->transport_action(); action != nullptr && action->origin() == http3_transport_action_origin::local) {
            if (const auto native_id = try_quic_stream_id(action->stream_id())) {
                const auto error = static_cast<std::uint64_t>(action->error());
                const int result = action->action() == http3_transport_action::stop_sending ? ngtcp2_conn_shutdown_stream_read(impl_->connection_.get(), 0, *native_id, error) : ngtcp2_conn_shutdown_stream_write(impl_->connection_.get(), 0, *native_id, error);
                impl_->rethrow_if_failed(result);
                if (result != 0 && result != NGTCP2_ERR_STREAM_NOT_FOUND) {
                    impl_->fail_transport(result);
                }
            }
        }
        return event;
    }
}

http3_connection& http3_quic_connection::http3() & noexcept {
    return impl_->http3_;
}

const http3_connection& http3_quic_connection::http3() const& noexcept {
    return impl_->http3_;
}

std::optional<http3_error_code> http3_quic_connection::application_error() const noexcept {
    if (impl_->application_error_) {
        return impl_->application_error_;
    }
    return impl_->http3_.connection_error();
}

std::optional<std::uint64_t> http3_quic_connection::transport_error() const noexcept {
    return impl_->transport_error_;
}

std::size_t http3_quic_connection::live_native_memory_bytes() const noexcept {
    return impl_->memory_.live_bytes();
}

quic_packet_version_cid decode_quic_packet_version_cid(byte_view packet, std::size_t short_dcid_size) noexcept {
    if (packet.empty() || ((std::to_integer<unsigned int>(packet.front()) & 0x80U) == 0 && short_dcid_size > quic_max_cid_bytes)) {
        return {};
    }
    ngtcp2_version_cid header{};
    const auto decoded = ngtcp2_pkt_decode_version_cid(&header, reinterpret_cast<const std::uint8_t*>(packet.data()), packet.size(), short_dcid_size);
    if (decoded != 0 && decoded != NGTCP2_ERR_VERSION_NEGOTIATION) {
        return {};
    }
    // Unsupported versions and Version Negotiation use the version-independent
    // one-byte CID length, not the 20-byte limit of QUIC v1 and v2.
    if (decoded == 0 && header.version != 0 && (header.dcidlen > quic_max_cid_bytes || header.scidlen > quic_max_cid_bytes)) {
        return {};
    }
    return {
        .status_ = decoded == NGTCP2_ERR_VERSION_NEGOTIATION ? quic_packet_version_status::version_negotiation : quic_packet_version_status::ok,
        .version_ = header.version,
        .dcid_ = byte_view(reinterpret_cast<const std::byte*>(header.dcid), header.dcidlen),
        .scid_ = byte_view(reinterpret_cast<const std::byte*>(header.scid), header.scidlen),
    };
}

std::optional<quic_initial_packet_header> decode_quic_initial_packet(byte_view packet) noexcept {
    ngtcp2_pkt_hd header{};
    if (ngtcp2_accept(&header, reinterpret_cast<const std::uint8_t*>(packet.data()), packet.size()) != 0) {
        return std::nullopt;
    }
    return quic_initial_packet_header{
        .version_ = header.version,
        .dcid_ = from_native_cid(header.dcid),
        .scid_ = from_native_cid(header.scid),
        .token_ = header.token != nullptr ? byte_view(reinterpret_cast<const std::byte*>(header.token), header.tokenlen) : byte_view{},
    };
}

std::size_t write_quic_version_negotiation_packet(mutable_byte_view output, std::uint8_t unused_random, byte_view dcid, byte_view scid, argument_list<std::uint32_t> supported_versions) noexcept {
    constexpr auto max_cid_length = (std::numeric_limits<std::uint8_t>::max)();
    const auto versions = supported_versions.span();
    if (dcid.size() > max_cid_length || scid.size() > max_cid_length || versions.empty()) {
        return 0;
    }
    const auto header_bytes = 7 + dcid.size() + scid.size();
    if (output.size() < header_bytes || versions.size() > (output.size() - header_bytes) / sizeof(std::uint32_t)) {
        return 0;
    }
    const auto written = ngtcp2_pkt_write_version_negotiation(reinterpret_cast<std::uint8_t*>(output.data()), output.size(), unused_random, reinterpret_cast<const std::uint8_t*>(dcid.data()), dcid.size(), reinterpret_cast<const std::uint8_t*>(scid.data()), scid.size(), versions.data(), versions.size());
    return written > 0 ? static_cast<std::size_t>(written) : 0;
}

std::size_t write_http3_quic_stateless_reset(const http3_quic_stateless_reset_token& token, byte_view random_bytes, mutable_byte_view output, std::size_t max_packet_bytes) noexcept {
    constexpr std::size_t min_packet_bytes = 1 + NGTCP2_MIN_STATELESS_RESET_RANDLEN + NGTCP2_STATELESS_RESET_TOKENLEN;
    const std::size_t bound = (std::min)(output.size(), max_packet_bytes);
    if (bound < min_packet_bytes || random_bytes.size() < NGTCP2_MIN_STATELESS_RESET_RANDLEN) {
        return 0;
    }
    const std::size_t random_len = (std::min)(random_bytes.size(), bound - 1 - NGTCP2_STATELESS_RESET_TOKENLEN);
    if (random_len < NGTCP2_MIN_STATELESS_RESET_RANDLEN) {
        return 0;
    }
    ngtcp2_stateless_reset_token native_token{};
    std::memcpy(native_token.data, token.data(), token.size());
    const auto written = ngtcp2_pkt_write_stateless_reset2(reinterpret_cast<std::uint8_t*>(output.data()), bound, &native_token, reinterpret_cast<const std::uint8_t*>(random_bytes.data()), random_len);
    return written > 0 ? static_cast<std::size_t>(written) : 0;
}

}  // namespace ruvia
