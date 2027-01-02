// QUIC v1 + HTTP/3 connection bridge backed by ngtcp2 and http3_connection.

#include "transport/quic/http3_quic_connection.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include <variant>

#include <ngtcp2/ngtcp2.h>

#include "ruvia/detail/http_multiplexed_stream_access.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/quic_varint.h"
#include "transport/quic/http3_quic_memory.h"
#include "transport/quic/http3_quic_path.h"

namespace ruvia {

static_assert(quic_version_v1 == NGTCP2_PROTO_VER_V1);
static_assert(quic_version_v2 == NGTCP2_PROTO_VER_V2);
static_assert(quic_max_cid_bytes == NGTCP2_MAX_CIDLEN);
static_assert(quic_min_initial_dcid_bytes == NGTCP2_MIN_INITIAL_DCIDLEN);
static_assert(quic_stateless_reset_token_bytes == NGTCP2_STATELESS_RESET_TOKENLEN);
static_assert(quic_min_stateless_reset_random_bytes == NGTCP2_MIN_STATELESS_RESET_RANDLEN);
static_assert(NGTCP2_ECN_NOT_ECT == 0);

namespace {

inline constexpr std::uint64_t max_quic_stream_id = (std::uint64_t{1} << 62) - 1;

[[nodiscard]] constexpr std::optional<std::int64_t> try_quic_stream_id(http_stream_id stream_id) noexcept {
    if (stream_id > max_quic_stream_id) {
        return std::nullopt;
    }
    return static_cast<std::int64_t>(stream_id);
}

// Flat FIFO datagram queue backed by a single http_io_buffer and fixed 64-slot
// metadata ring, eliminating per-datagram std::string heap allocations.
class quic_outbound_datagram_queue final {
    static constexpr unsigned max_count = 64;

public:
    struct front_view final {
        http_stream_id stream_id_;
        byte_view bytes_;
    };

    quic_outbound_datagram_queue() noexcept = default;
    quic_outbound_datagram_queue(const quic_outbound_datagram_queue&) = delete;
    quic_outbound_datagram_queue& operator=(const quic_outbound_datagram_queue&) = delete;

    [[nodiscard]] bool can_push(std::size_t bytes, std::size_t limit) const noexcept {
        return count_ < max_count && bytes <= limit && payload_bytes_.size() <= limit - bytes;
    }

    void push(http_stream_id stream_id, byte_view prefix, byte_view payload) {
        const auto total = prefix.size() + payload.size();
        auto dst = payload_bytes_.prepare_bytes(total);
        if (!prefix.empty()) {
            std::memcpy(dst.data(), prefix.data(), prefix.size());
        }
        if (!payload.empty()) {
            std::memcpy(dst.data() + prefix.size(), payload.data(), payload.size());
        }
        payload_bytes_.commit(total);
        entries_[(head_ + count_) & (max_count - 1)] = {stream_id, static_cast<std::uint32_t>(total)};
        ++count_;
    }

    [[nodiscard]] std::optional<front_view> front() const& noexcept {
        if (count_ == 0) {
            return std::nullopt;
        }
        const auto& entry = entries_[head_];
        return front_view{entry.stream_id_, payload_bytes_.bytes().first(entry.size_)};
    }

    [[nodiscard]] bool contains(http_stream_id stream_id) const noexcept {
        for (unsigned i = 0; i < count_; ++i) {
            if (entries_[(head_ + i) & (max_count - 1)].stream_id_ == stream_id) {
                return true;
            }
        }
        return false;
    }

    void pop_front(detail::http3_quic_output_access::packet_write* write) noexcept {
        if (write) {
            write->datagram_released_ = true;
        }
        const auto size = entries_[head_].size_;
        payload_bytes_.consume(size);
        head_ = (head_ + 1) & (max_count - 1);
        if (--count_ == 0) {
            payload_bytes_.clear_retaining_small();
        }
    }

    void clear() noexcept {
        payload_bytes_.clear_retaining_small();
        head_ = 0;
        count_ = 0;
    }

private:
    struct entry final {
        http_stream_id stream_id_{0};
        std::uint32_t size_{0};
    };

    http_io_buffer payload_bytes_;
    std::array<entry, max_count> entries_{};
    unsigned head_{0};
    unsigned count_{0};
};

// Explicit H3 startup phase: control streams are tracked only while unstarted.
struct h3_startup_unstarted final {
    std::array<std::int64_t, 3> control_stream_ids_{};
    std::size_t opened_count_{0};
};
struct h3_startup_early final {};
struct h3_startup_started final {};
using h3_startup_state = std::variant<h3_startup_unstarted, h3_startup_early, h3_startup_started>;

// Explicit QUIC close lifecycle: ngtcp2_ccerr exists only while close_pending.
struct quic_lifecycle_open final {};
struct quic_lifecycle_close_pending final {
    ngtcp2_ccerr error_{};
};
struct quic_lifecycle_closing final {};
struct quic_lifecycle_draining final {};
using quic_lifecycle_state = std::variant<quic_lifecycle_open, quic_lifecycle_close_pending, quic_lifecycle_closing, quic_lifecycle_draining>;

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
    [[nodiscard]] http3_codec_options codec_options() noexcept {
        return {
            .own_data_events_ = true,
            .received_data_credit_sink_ = return_received_data_credit,
            .received_data_credit_context_ = this,
            .memory_ = memory_.http3_memory_options(),
        };
    }

    [[nodiscard]] bool is_open() const noexcept {
        return std::holds_alternative<quic_lifecycle_open>(lifecycle_);
    }

    [[nodiscard]] bool is_close_pending() const noexcept {
        return std::holds_alternative<quic_lifecycle_close_pending>(lifecycle_);
    }

    [[nodiscard]] bool is_http3_started() const noexcept {
        return !std::holds_alternative<h3_startup_unstarted>(h3_startup_);
    }

    [[nodiscard]] bool is_early_http3() const noexcept {
        return std::holds_alternative<h3_startup_early>(h3_startup_);
    }

    [[nodiscard]] http_submit_status request_stream_status(http_stream_id stream_id) const noexcept {
        if (!is_open() || http3_.draining() || http3_.connection_error()) {
            return http_submit_status::closed;
        }
        // An unallocated stream must not acquire an HTTP request and then
        // send PRIORITY_UPDATE or Datagrams ahead of QUIC stream credit.
        const auto id = try_quic_stream_id(stream_id);
        if (!id || ngtcp2_conn_get_stream_user_data2(connection_.get(), *id) == nullptr) {
            return http_submit_status::invalid_state;
        }
        return http_submit_status::accepted;
    }

    // QUIC Datagram Data budget, including the HTTP/3 Quarter Stream ID.
    [[nodiscard]] std::size_t datagram_payload_limit() const noexcept {
        // RFC 9221 §3: this limit is directional. A peer can exchange
        // H3_DATAGRAM settings but only send QUIC DATAGRAMs, not receive
        // them. In that direction the tunnel can still use Capsules.
        const auto* remote = ngtcp2_conn_get_remote_transport_params2(connection_.get());
        if (!remote || remote->max_datagram_frame_size <= 2) {
            return 0;
        }
        // RFC 9221 §§3,5: the entire frame must fit both the advertised
        // frame limit and one packet on the current path. Reserve the largest
        // header, packet number and tag (RFC 9000 §17, RFC 9001 §5.3).
        constexpr std::size_t short_overhead = 1 + quic_max_cid_bytes + 4 + 16;
        constexpr std::size_t long_overhead = short_overhead + 4 + 2 + quic_max_cid_bytes + 8;
        const auto overhead = ngtcp2_conn_get_handshake_completed2(connection_.get()) ? short_overhead : long_overhead;
        const auto path = ngtcp2_conn_get_path_max_tx_udp_payload_size2(connection_.get());
        const auto packet = (std::min<std::uint64_t>)({max_udp_payload_size_, remote->max_udp_payload_size, path});
        const auto frame = static_cast<std::size_t>((std::min)(remote->max_datagram_frame_size, packet - overhead));

        // ngtcp2 emits DATAGRAM_LEN (0x31). Start with a one-byte length;
        // at a varint boundary another byte need not buy more data.
        auto data = frame - 2;
        while (1 + quic_varint_size(data) + data > frame) {
            --data;
        }
        // Even an empty queue must fit the entire datagram. Only transient
        // occupancy can be relieved by waiting for the packet writer.
        return (std::min)(data, max_pending_datagram_bytes_);
    }

    impl(const http3_quic_client_options& options) :
        role_(http_connection_role::client),
        callback_context_(options.transport_.callback_context_),
        max_udp_payload_size_(options.transport_.max_udp_payload_size_),
        max_pending_datagram_bytes_(options.transport_.max_pending_datagram_bytes_),
        client_http3_options_(options.http3_),
        memory_(options.transport_.memory_),
        memory_table_(memory_.ngtcp2_table()),
        http3_(http3_connection::client(options.http3_, codec_options())) {
        initialize_quic(options.transport_, options.http3_.settings_.enable_h3_datagram_, nullptr);
    }

    impl(const http3_quic_server_options& options) :
        role_(http_connection_role::server),
        callback_context_(options.transport_.callback_context_),
        max_udp_payload_size_(options.transport_.max_udp_payload_size_),
        max_pending_datagram_bytes_(options.transport_.max_pending_datagram_bytes_),
        memory_(options.transport_.memory_),
        memory_table_(memory_.ngtcp2_table()),
        http3_(detail::http3_transport_access::make_server(options.http3_, options.transport_.initial_max_streams_bidi_, codec_options())) {
        initialize_quic(options.transport_, options.http3_.settings_.enable_h3_datagram_, &options);
    }

    void initialize_quic(const http3_quic_transport_options& options, bool enable_h3_datagram, const http3_quic_server_options* server) {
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
            *cid = detail::to_native_quic_cid(issued);
            std::memcpy(token->data, reset_token.data(), reset_token.size());
            return 0;
        }                                                                                   : nullptr;
        callbacks_.remove_connection_id = owner_callbacks_.remove_connection_id_ != nullptr ? +[](ngtcp2_conn*, const ngtcp2_cid* cid, void* u) noexcept -> int {
            auto& v = self(u);
            const auto converted = detail::from_native_quic_cid(*cid);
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
        // A peer can open a stream before sending any STREAM data (RFC 9000 §3.2).
        callbacks_.stream_open = role_ == http_connection_role::client ? +[](ngtcp2_conn*, std::int64_t stream_id, void* u) noexcept -> int {
            auto& value = self(u);
            return detail::http3_transport_access::accept_peer_stream(value.http3_, static_cast<http_stream_id>(stream_id)) ? 0 : value.fail_from_http3();
        } : nullptr;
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
        settings.handshake_timeout = detail::to_native_quic_timeout(options.handshake_timeout_, (std::numeric_limits<ngtcp2_duration>::max)());
        settings.max_tx_udp_payload_size = options.max_udp_payload_size_;

        ngtcp2_transport_params transport_params;
        ngtcp2_transport_params_default(&transport_params);
        transport_params.initial_max_data = options.initial_max_data_;
        transport_params.initial_max_stream_data_bidi_local = options.initial_max_stream_data_;
        transport_params.initial_max_stream_data_bidi_remote = options.initial_max_stream_data_;
        transport_params.initial_max_stream_data_uni = options.initial_max_stream_data_;
        transport_params.initial_max_streams_bidi = options.initial_max_streams_bidi_;
        transport_params.initial_max_streams_uni = options.initial_max_streams_uni_;
        // RFC 9000 §§10.1, 18.2: advertise the same integral milliseconds
        // we enforce locally. Truncating a positive sub-ms value signals 0.
        const auto idle = detail::to_native_quic_timeout(options.idle_timeout_, 0);
        transport_params.max_idle_timeout = ((idle + NGTCP2_MILLISECONDS - 1) / NGTCP2_MILLISECONDS) * NGTCP2_MILLISECONDS;
        transport_params.active_connection_id_limit = options.active_connection_id_limit_;
        transport_params.max_datagram_frame_size = enable_h3_datagram ? options.max_udp_payload_size_ : 0;
        if (server != nullptr) {
            transport_params.original_dcid = detail::to_native_quic_cid(server->original_destination_connection_id_);
            transport_params.original_dcid_present = 1;
            if (server->retry_source_connection_id_) {
                transport_params.retry_scid = detail::to_native_quic_cid(*server->retry_source_connection_id_);
                transport_params.retry_scid_present = 1;
                const auto token = server->retry_token_.view();
                settings.token = reinterpret_cast<const std::uint8_t*>(token.data());
                settings.tokenlen = token.size();
                settings.token_type = NGTCP2_TOKEN_TYPE_RETRY;
            }
            if (server->stateless_reset_token_) {
                std::memcpy(transport_params.stateless_reset_token, server->stateless_reset_token_->data(), server->stateless_reset_token_->size());
                transport_params.stateless_reset_token_present = 1;
            }
            transport_params.disable_active_migration = server->disable_active_migration_ ? 1 : 0;
        }

        const auto native_scid = detail::to_native_quic_cid(options.source_connection_id_);
        const auto native_dcid = detail::to_native_quic_cid(options.destination_connection_id_);
        ngtcp2_path_storage initial_path{};
        detail::encode_native_quic_path(options.initial_path_, initial_path);
        ngtcp2_conn* raw_connection = nullptr;
        const int result = server ? ngtcp2_conn_server_new(&raw_connection, &native_dcid, &native_scid, &initial_path.path, options.version_, &callbacks_, &settings, &transport_params, &memory_table_, this) : ngtcp2_conn_client_new(&raw_connection, &native_dcid, &native_scid, &initial_path.path, options.version_, &callbacks_, &settings, &transport_params, &memory_table_, this);
        if (result != 0) {
            memory_.throw_if_nomem(result, NGTCP2_ERR_NOMEM);
            memory_.rethrow_if_failed();
            throw std::invalid_argument("ngtcp2 rejected HTTP/3 connection options");
        }
        connection_.reset(raw_connection);
    }

    ~impl() {
        connection_.reset();
    }

    impl(const impl&) = delete;
    impl& operator=(const impl&) = delete;

    void extend_receive_windows(http_stream_id stream_id, std::size_t bytes) noexcept {
        if (bytes == 0 || !is_open() || connection_ == nullptr) {
            return;
        }
        ngtcp2_conn_extend_max_stream_offset(connection_.get(), static_cast<std::int64_t>(stream_id), bytes);
        ngtcp2_conn_extend_max_offset(connection_.get(), bytes);
    }

    static void return_received_data_credit(void* context, http_stream_id stream_id, std::size_t bytes) noexcept {
        static_cast<impl*>(context)->extend_receive_windows(stream_id, bytes);
    }

    [[nodiscard]] http3_quic_result error_result() const noexcept {
        return {.status_ = application_error_ ? http3_quic_status::application_error : http3_quic_status::transport_error, .transport_error_code_ = transport_error_, .application_error_code_ = application_error_};
    }

    http3_quic_result fail_transport(int error) noexcept {
        if (is_close_pending()) {
            return error_result();
        }
        if (!is_open()) {
            return closed_result();
        }
        ngtcp2_ccerr close_error{};
        ngtcp2_ccerr_default(&close_error);
        if (error == NGTCP2_ERR_CRYPTO) {
            ngtcp2_ccerr_set_tls_alert(&close_error, ngtcp2_conn_get_tls_alert2(connection_.get()), nullptr, 0);
        } else {
            ngtcp2_ccerr_set_liberr(&close_error, error, nullptr, 0);
        }
        transport_error_ = close_error.error_code;
        lifecycle_ = quic_lifecycle_close_pending{.error_ = close_error};
        return error_result();
    }

    http3_quic_result fail_application(http3_error_code error) noexcept {
        if (is_close_pending()) {
            return error_result();
        }
        if (!is_open()) {
            return closed_result();
        }
        application_error_ = error;
        ngtcp2_ccerr close_error{};
        ngtcp2_ccerr_default(&close_error);
        ngtcp2_ccerr_set_application_error(&close_error, static_cast<std::uint64_t>(error), nullptr, 0);
        lifecycle_ = quic_lifecycle_close_pending{.error_ = close_error};
        return error_result();
    }

    http3_quic_result enter_draining() noexcept {
        lifecycle_ = quic_lifecycle_draining{};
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
        if (callback_error_.has_failure()) {
            if (is_open()) {
                (void)fail_application(http3_error_code::internal_error);
            }
            callback_error_.rethrow_if_failed();
        }
        try {
            detail::http3_transport_access::rethrow_if_failed(http3_);
        } catch (...) {
            if (is_open()) {
                (void)fail_application(http3_error_code::internal_error);
            }
            throw;
        }
        if (result == NGTCP2_ERR_NOMEM || memory_.failed()) {
            if (is_open()) {
                (void)fail_transport(NGTCP2_ERR_NOMEM);
            }
            memory_.throw_if_nomem(result, NGTCP2_ERR_NOMEM);
            memory_.rethrow_if_failed();
        }
    }

    enum class shutdown_side : std::uint8_t { both,
        send,
        receive };

    void shutdown_stream(http_stream_id stream_id, http3_error_code error, shutdown_side side) noexcept {
        const auto native_id = try_quic_stream_id(stream_id);
        if (!is_open() || !native_id) {
            return;
        }
        const auto code = static_cast<std::uint64_t>(error);
        const int result = side == shutdown_side::send
            ? ngtcp2_conn_shutdown_stream_write(connection_.get(), 0, *native_id, code)
            : side == shutdown_side::receive
            ? ngtcp2_conn_shutdown_stream_read(connection_.get(), 0, *native_id, code)
            : ngtcp2_conn_shutdown_stream(connection_.get(), 0, *native_id, code);
        if (result != 0 && result != NGTCP2_ERR_STREAM_NOT_FOUND) {
            record_stream_shutdown_error(result);
            return;
        }
        try {
            if (side != shutdown_side::receive) {
                if (role_ == http_connection_role::client && (*native_id & 3) == 0) {
                    (void)ngtcp2_conn_set_stream_user_data(connection_.get(), *native_id, nullptr);
                }
                (void)http3_.shutdown_stream_write(stream_id);
            }
            if (side != shutdown_side::send) {
                (void)http3_.shutdown_stream_read(stream_id);
            }
            if (const auto failure = http3_.connection_error()) {
                (void)fail_application(*failure);
            }
        } catch (...) {
            keep_current_failure();
        }
    }

    void record_stream_shutdown_error(int result) noexcept {
        if (result == NGTCP2_ERR_NOMEM) {
            if (!memory_.failed()) {
                callback_error_.record(std::make_exception_ptr(std::bad_alloc{}));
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
        if (is_close_pending()) {
            return error_result();
        }
        if (!is_open()) {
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
        if (!is_early_http3()) {
            return;
        }
        // Rebuild from the stored client options (pure values, no retained views).
        auto replacement = http3_connection::client(client_http3_options_, codec_options());
        if (packet_input_) {
            detail::http3_transport_access::begin_packet_input(replacement);
        }
        detail::http3_transport_access::mark_progress_wake_all(replacement);
        http3_ = std::move(replacement);
        h3_startup_ = h3_startup_unstarted{};
        datagrams_.clear();
    }

    void keep_current_failure() noexcept {
        callback_error_.record_current();
        (void)fail_application(http3_error_code::internal_error);
    }

    template <typename function_type>
    static int callback_guard(impl& value, function_type&& function) noexcept {
        return value.callback_error_.guard(
            NGTCP2_ERR_CALLBACK_FAILURE,
            std::forward<function_type>(function),
            [&value]() noexcept {
            (void)value.fail_application(http3_error_code::internal_error);
        });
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
                detail::http3_transport_access::mark_early_data(value.http3_, public_stream_id);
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
        if (value.role_ == http_connection_role::client && (stream_id & 3) == 0) {
            (void)ngtcp2_conn_set_stream_user_data(connection, stream_id, nullptr);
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

    [[nodiscard]] http3_quic_datagram_result accepted_packet(std::size_t written, const ngtcp2_path& path, const ngtcp2_pkt_info& packet_info, quic_timestamp timestamp) noexcept {
        ngtcp2_conn_update_pkt_tx_time(connection_.get(), timestamp);
        return {
            .status_ = http3_quic_status::accepted,
            .written_bytes_ = written,
            .path_ = detail::decode_native_quic_path(path),
            .ecn_ = packet_info.ecn,
        };
    }

    [[nodiscard]] http3_quic_datagram_result fail_transport_packet(int error) noexcept {
        return to_datagram_result(fail_transport(error));
    }

    [[nodiscard]] http3_quic_datagram_result fail_application_packet(std::optional<http3_error_code> error = std::nullopt) noexcept {
        return to_datagram_result(fail_application(error.value_or(http3_.connection_error().value_or(http3_error_code::internal_error))));
    }

    [[nodiscard]] http3_quic_datagram_result write_close_packet(std::uint8_t* packet_buf, std::size_t capacity, ngtcp2_path_storage& path_storage, quic_timestamp timestamp) {
        const auto close_error = std::get<quic_lifecycle_close_pending>(lifecycle_).error_;
        ngtcp2_pkt_info packet_info{};
        const auto written = ngtcp2_conn_write_connection_close(connection_.get(), &path_storage.path, &packet_info, packet_buf, capacity, &close_error, timestamp);
        lifecycle_ = quic_lifecycle_closing{};
        rethrow_if_failed(written < 0 ? static_cast<int>(written) : 0);
        if (written <= 0) {
            return to_datagram_result(closed_result());
        }
        return {
            .status_ = http3_quic_status::accepted,
            .written_bytes_ = static_cast<std::size_t>(written),
            .path_ = detail::decode_native_quic_path(path_storage.path),
            .ecn_ = packet_info.ecn,
            .transport_error_code_ = transport_error_,
            .application_error_code_ = application_error_,
        };
    }

    [[nodiscard]] std::optional<http3_quic_datagram_result> try_write_queued_datagram(std::uint8_t* packet_buf, std::size_t capacity, ngtcp2_path_storage& path_storage, quic_timestamp timestamp, const http3_stream_output* output, detail::http3_quic_output_access::packet_write* write) {
        auto queued = is_http3_started() ? datagrams_.front() : std::nullopt;
        // A path change can strand an unfragmentable datagram ahead of FIN.
        // Recheck the path limit, not the caller's transient buffer capacity.
        const auto maximum = queued ? datagram_payload_limit() : 0;
        while (queued && (queued->bytes_.size() > maximum || !detail::http3_transport_access::can_flush_datagram(http3_, queued->stream_id_))) {
            datagrams_.pop_front(write);
            queued = datagrams_.front();
        }
        if (!queued) {
            return std::nullopt;
        }
        // RFC 9297 §2.1: the peer must discard datagrams after FIN. Keep
        // FIFO order and defer only a FIN that would overtake its datagrams.
        const bool before_fin = output && output->fin_ && datagrams_.contains(output->stream_id_);
        if (output && !datagram_turn_ && !before_fin) {
            return std::nullopt;
        }
        const ngtcp2_vec vector{const_cast<std::uint8_t*>(reinterpret_cast<const std::uint8_t*>(queued->bytes_.data())), queued->bytes_.size()};
        ngtcp2_pkt_info packet_info{};
        int accepted = 0;
        const auto written = ngtcp2_conn_writev_datagram(connection_.get(), &path_storage.path, &packet_info, packet_buf, capacity, &accepted, NGTCP2_WRITE_DATAGRAM_FLAG_NONE, 0, &vector, 1, timestamp);
        if (accepted != 0) {
            datagrams_.pop_front(write);
        }
        datagram_turn_ = false;
        rethrow_if_failed(written < 0 ? static_cast<int>(written) : 0);
        if (written < 0) {
            return fail_transport_packet(static_cast<int>(written));
        }
        if (written > 0) {
            return accepted_packet(static_cast<std::size_t>(written), path_storage.path, packet_info, timestamp);
        }
        if (before_fin) {
            return http3_quic_datagram_result{.status_ = http3_quic_status::would_block};
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<http3_quic_datagram_result> try_write_stream_or_empty_packet(std::uint8_t* packet_buf, std::size_t capacity, ngtcp2_path_storage& path_storage, quic_timestamp timestamp, const http3_transport_result& pending, const http3_stream_output& stream_output, detail::http3_quic_output_access::packet_write* write) {
        ngtcp2_pkt_info packet_info{};
        ngtcp2_ssize written = 0;
        if (pending.status_ == http3_transport_status::accepted) {
            std::array<ngtcp2_vec, 16> vectors;
            for (std::size_t index = 0; index < stream_output.buffer_count_; ++index) {
                vectors[index] = {
                    const_cast<std::uint8_t*>(reinterpret_cast<const std::uint8_t*>(stream_output.buffers_[index].data())),
                    stream_output.buffers_[index].size(),
                };
            }
            const auto native_stream_id = static_cast<std::int64_t>(stream_output.stream_id_);
            ngtcp2_ssize accepted = -1;
            const std::uint32_t flags = stream_output.fin_ ? NGTCP2_WRITE_STREAM_FLAG_FIN : NGTCP2_WRITE_STREAM_FLAG_NONE;
            written = ngtcp2_conn_writev_stream(connection_.get(), &path_storage.path, &packet_info, packet_buf, capacity, &accepted, flags, native_stream_id, vectors.data(), stream_output.buffer_count_, timestamp);
            rethrow_if_failed(written < 0 ? static_cast<int>(written) : 0);
            if (written == NGTCP2_ERR_STREAM_DATA_BLOCKED) {
                if (http3_.block_stream(stream_output.stream_id_) != http3_transport_status::accepted) {
                    return fail_application_packet();
                }
                return std::nullopt;
            }
            if (written == NGTCP2_ERR_STREAM_SHUT_WR || written == NGTCP2_ERR_STREAM_NOT_FOUND) {
                if (http3_.shutdown_stream_write(stream_output.stream_id_) != http3_transport_status::accepted) {
                    return fail_application_packet();
                }
                if (write != nullptr) {
                    write->rejected_(write->context_, stream_output.stream_id_);
                }
                return std::nullopt;
            }
            if (written < 0) {
                return fail_transport_packet(static_cast<int>(written));
            }
            if (accepted >= 0) {
                const auto bytes = static_cast<std::size_t>(accepted);
                if (write != nullptr && written > 0) {
                    write->data_bytes_ = detail::http3_transport_access::count_accepted_data(http3_, stream_output, bytes);
                }
                if (http3_.commit_output(stream_output.stream_id_, bytes) != http3_transport_status::accepted) {
                    return fail_application_packet();
                }
                if (write != nullptr && written > 0) {
                    write->stream_ = stream_output.stream_id_;
                    write->fin_ = stream_output.fin_ && bytes == stream_output.byte_size();
                }
            }
        } else if (pending.status_ == http3_transport_status::would_block) {
            written = ngtcp2_conn_write_pkt(connection_.get(), &path_storage.path, &packet_info, packet_buf, capacity, timestamp);
            rethrow_if_failed(written < 0 ? static_cast<int>(written) : 0);
            if (written < 0) {
                return fail_transport_packet(static_cast<int>(written));
            }
        } else {
            return fail_application_packet(pending.error_code_);
        }
        if (written == 0) {
            return http3_quic_datagram_result{.status_ = http3_quic_status::would_block};
        }
        return accepted_packet(static_cast<std::size_t>(written), path_storage.path, packet_info, timestamp);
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
    http3_client_options client_http3_options_{};
    detail::quic_native_memory memory_;
    ngtcp2_mem memory_table_;
    ngtcp2_callbacks callbacks_{};
    http3_quic_owner_callbacks owner_callbacks_{};
    std::unique_ptr<ngtcp2_conn, conn_deleter> connection_;
    http3_connection http3_;
    quic_outbound_datagram_queue datagrams_;
    h3_startup_state h3_startup_{h3_startup_unstarted{}};
    quic_lifecycle_state lifecycle_{quic_lifecycle_open{}};
    std::optional<std::uint64_t> transport_error_;
    std::optional<http3_error_code> application_error_;
    detail::quic_callback_failure_slot callback_error_;
    bool datagram_turn_{true};
    bool packet_input_{false};
    bool stateless_reset_received_{false};
};

namespace {

void validate_quic_transport(const http3_quic_transport_options& options, http_connection_role role) {
    // RFC 9000 §§6.3, 15: a client may exercise Version Negotiation
    // with a reserved version, but a server cannot select it.
    if (!ngtcp2_is_supported_version(options.version_) && !(role == http_connection_role::client && ngtcp2_is_reserved_version(options.version_))) {
        throw std::invalid_argument("unsupported QUIC connection version");
    }
    constexpr auto max_stream_count = std::uint64_t{1} << 60;  // RFC 9000 §4.6
    // RFC 9114 §6.2: reserve credit for control and both QPACK streams.
    if (options.initial_max_streams_bidi_ > max_stream_count || options.initial_max_streams_uni_ < 3 || options.initial_max_streams_uni_ > max_stream_count ||
        options.initial_max_data_ > NGTCP2_MAX_VARINT || options.initial_max_stream_data_ > NGTCP2_MAX_VARINT ||
        options.active_connection_id_limit_ < 2 || options.active_connection_id_limit_ > NGTCP2_MAX_VARINT ||
        options.max_udp_payload_size_ < NGTCP2_MAX_UDP_PAYLOAD_SIZE || options.max_udp_payload_size_ > NGTCP2_MAX_TX_UDP_PAYLOAD_SIZE ||
        options.max_pending_datagram_bytes_ == 0 || options.source_connection_id_.empty()) {
        throw std::invalid_argument("invalid QUIC transport limits");
    }
}

}  // namespace

http3_quic_connection::http3_quic_connection(std::unique_ptr<impl> connection) noexcept :
    impl_(std::move(connection)) {}

http3_quic_connection http3_quic_connection::client(const http3_quic_client_options& options) {
    validate_quic_transport(options.transport_, http_connection_role::client);
    if (options.transport_.destination_connection_id_.size() < quic_min_initial_dcid_bytes) {
        throw std::invalid_argument("invalid QUIC initial destination connection ID");
    }
    return http3_quic_connection(std::make_unique<impl>(options));
}

http3_quic_connection http3_quic_connection::server(const http3_quic_server_options& options) {
    validate_quic_transport(options.transport_, http_connection_role::server);
    // RFC 9000 §§7.2, 7.3, 17.2.5.1: only the original client-chosen
    // DCID has the eight-byte minimum. Retry must supply a different ID.
    if (options.original_destination_connection_id_.size() < quic_min_initial_dcid_bytes) {
        throw std::invalid_argument("invalid QUIC original destination connection ID");
    }
    const auto& retry = options.retry_source_connection_id_;
    if (retry.has_value() != !options.retry_token_.view().empty() || (retry && (retry->empty() || *retry == options.original_destination_connection_id_))) {
        throw std::invalid_argument("invalid QUIC Retry options");
    }
    return http3_quic_connection(std::make_unique<impl>(options));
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
    if (!impl_->is_open()) {
        return http3_quic_status::closed;
    }
    auto* unstarted = std::get_if<h3_startup_unstarted>(&impl_->h3_startup_);
    if (unstarted == nullptr) {
        return http3_quic_status::accepted;
    }
    const auto needed = unstarted->control_stream_ids_.size() - unstarted->opened_count_;
    if (ngtcp2_conn_get_streams_uni_left2(impl_->connection_.get()) < needed) {
        return http3_quic_status::would_block;
    }
    while (unstarted->opened_count_ < unstarted->control_stream_ids_.size()) {
        auto& stream_id = unstarted->control_stream_ids_[unstarted->opened_count_];
        const int result = ngtcp2_conn_open_uni_stream(impl_->connection_.get(), &stream_id, nullptr);
        if (result != 0) {
            impl_->rethrow_if_failed(result);
            impl_->fail_transport(result);
            return http3_quic_status::transport_error;
        }
        ++unstarted->opened_count_;
    }
    const auto status = impl_->http3_.bind_control_streams(static_cast<http_stream_id>(unstarted->control_stream_ids_[0]), static_cast<http_stream_id>(unstarted->control_stream_ids_[1]), static_cast<http_stream_id>(unstarted->control_stream_ids_[2]));
    if (status != http3_transport_status::accepted) {
        impl_->fail_application(impl_->http3_.connection_error().value_or(http3_error_code::internal_error));
        return http3_quic_status::application_error;
    }
    impl_->h3_startup_ = h3_startup_started{};
    return http3_quic_status::accepted;
}

bool http3_quic_connection::http3_started() const noexcept {
    return impl_->is_http3_started();
}

std::optional<http_stream_id> http3_quic_connection::open_request_stream() {
    if (impl_->role_ != http_connection_role::client || !impl_->is_http3_started() || !impl_->is_open() || impl_->http3_.draining() || ngtcp2_conn_get_streams_bidi_left2(impl_->connection_.get()) == 0) {
        return std::nullopt;
    }
    std::int64_t stream_id = -1;
    // Use the stable owner as a non-null marker until send shutdown or retirement.
    const int result = ngtcp2_conn_open_bidi_stream(impl_->connection_.get(), &stream_id, impl_.get());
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

http3_quic_status http3_quic_connection::start_early_http3(byte_view transport_parameters, http3_wire_settings settings) {
    if (impl_->role_ != http_connection_role::client || impl_->is_http3_started() || handshake_completed() || !impl_->is_open() || transport_parameters.empty()) {
        return http3_quic_status::invalid_state;
    }
    const auto result = ngtcp2_conn_decode_and_set_0rtt_transport_params(impl_->connection_.get(), reinterpret_cast<const std::uint8_t*>(transport_parameters.data()), transport_parameters.size());
    if (result != 0) {
        impl_->rethrow_if_failed(result);
        return http3_quic_status::invalid_state;
    }
    const auto status = start_http3();
    if (status == http3_quic_status::accepted) {
        detail::http3_transport_access::remember_peer_settings(impl_->http3_, settings);
        impl_->h3_startup_ = h3_startup_early{};
    }
    return status;
}

http3_quic_status http3_quic_connection::reject_early_data() {
    if (impl_->role_ != http_connection_role::client || !impl_->is_open()) {
        return http3_quic_status::invalid_state;
    }
    if (!impl_->is_early_http3()) {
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
    return detail::decode_native_quic_path(*ngtcp2_conn_get_path2(impl_->connection_.get()));
}

http3_quic_result http3_quic_connection::migrate(const http3_quic_path& path, quic_timestamp timestamp) {
    if (impl_->role_ != http_connection_role::client || !impl_->is_open()) {
        return {.status_ = http3_quic_status::invalid_state};
    }
    ngtcp2_path_storage native_path{};
    detail::encode_native_quic_path(path, native_path);
    const auto result = ngtcp2_conn_initiate_migration(impl_->connection_.get(), &native_path.path, timestamp);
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
    if (!impl_->is_open() || !detail::http3_transport_access::can_send_datagram(impl_->http3_, stream_id)) {
        return 0;
    }
    const auto maximum = impl_->datagram_payload_limit();
    const auto prefix = quic_varint_size(stream_id / 4);
    return maximum > prefix ? maximum - prefix : 0;
}

http3_quic_status http3_quic_connection::submit_datagram(http_stream_id stream_id, byte_view payload) {
    if (!impl_->is_open()) {
        return http3_quic_status::closed;
    }
    const auto prefix = impl_->http3_.datagram_prefix(stream_id);
    const auto maximum = prefix ? impl_->datagram_payload_limit() : 0;
    if (!prefix || maximum < prefix->size_ || payload.size() > maximum - prefix->size_) {
        return http3_quic_status::invalid_state;
    }
    const auto bytes = prefix->size_ + payload.size();
    if (!impl_->datagrams_.can_push(bytes, impl_->max_pending_datagram_bytes_)) {
        return http3_quic_status::would_block;
    }
    impl_->datagrams_.push(stream_id, prefix->bytes(), payload);
    return http3_quic_status::accepted;
}

http3_quic_result http3_quic_connection::receive_datagram(const http3_quic_path& path, std::uint32_t ecn, byte_view bytes, quic_timestamp timestamp) {
    impl_->rethrow_if_failed();
    if (const auto closed = impl_->check_open()) {
        return *closed;
    }
    if (ecn > NGTCP2_ECN_MASK || detail::http3_transport_access::events_pending(impl_->http3_)) {
        return {.status_ = http3_quic_status::invalid_state};
    }
    ngtcp2_path_storage native_path{};
    detail::encode_native_quic_path(path, native_path);
    ngtcp2_pkt_info packet_info{};
    packet_info.ecn = static_cast<std::uint8_t>(ecn);
    struct packet_input_scope final {
        bool& active_;
        http3_connection& http3_;
        packet_input_scope(bool& active, http3_connection& http3) noexcept :
            active_(active),
            http3_(http3) {
            active_ = true;
            detail::http3_transport_access::begin_packet_input(http3_);
        }
        ~packet_input_scope() {
            detail::http3_transport_access::end_packet_input(http3_);
            active_ = false;
        }
    };
    int result = 0;
    {
        const packet_input_scope scope(impl_->packet_input_, impl_->http3_);
        result = ngtcp2_conn_read_pkt(impl_->connection_.get(), &native_path.path, &packet_info, reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size(), timestamp);
    }
    impl_->rethrow_if_failed(result);
    switch (result) {
        case 0:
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
    return detail::http3_quic_output_access::next_datagram(*this, buffer, timestamp, nullptr);
}

http3_quic_datagram_result detail::http3_quic_output_access::next_datagram(http3_quic_connection& connection, std::span<std::byte> buffer, quic_timestamp timestamp, packet_write* write) {
    auto& engine = *connection.impl_;
    const std::size_t capacity = (std::min)(buffer.size(), engine.max_udp_payload_size_);
    // ngtcp2 packet writers require room for a minimum-sized Initial
    // datagram (RFC 9000 §14.1), even when other output is pending.
    if (capacity < NGTCP2_MAX_UDP_PAYLOAD_SIZE) {
        return {.status_ = http3_quic_status::invalid_state};
    }
    if (std::holds_alternative<quic_lifecycle_closing>(engine.lifecycle_) || std::holds_alternative<quic_lifecycle_draining>(engine.lifecycle_)) {
        return to_datagram_result(engine.closed_result());
    }
    ngtcp2_path_storage path_storage;
    ngtcp2_path_storage_zero(&path_storage);
    auto* const packet_buf = reinterpret_cast<std::uint8_t*>(buffer.data());

    if (engine.is_close_pending()) {
        return engine.write_close_packet(packet_buf, capacity, path_storage, timestamp);
    }

    for (;;) {
        http3_stream_output stream_output;
        const auto pending = engine.is_http3_started() ? engine.http3_.peek_output(capacity, stream_output) : http3_transport_result{.status_ = http3_transport_status::would_block};
        if (auto datagram = engine.try_write_queued_datagram(packet_buf, capacity, path_storage, timestamp, pending.status_ == http3_transport_status::accepted ? &stream_output : nullptr, write)) {
            return *datagram;
        }
        engine.datagram_turn_ = true;
        if (auto packet = engine.try_write_stream_or_empty_packet(packet_buf, capacity, path_storage, timestamp, pending, stream_output, write)) {
            return *packet;
        }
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
    impl_->shutdown_stream(stream_id, error, impl::shutdown_side::both);
}

void http3_quic_connection::reset_send_stream(http_stream_id stream_id, http3_error_code error) noexcept {
    impl_->shutdown_stream(stream_id, error, impl::shutdown_side::send);
}

void http3_quic_connection::stop_receiving(http_stream_id stream_id, http3_error_code error) noexcept {
    impl_->shutdown_stream(stream_id, error, impl::shutdown_side::receive);
}

void http3_quic_connection::close(http3_error_code error) noexcept {
    if (!impl_->is_open()) {
        return;
    }
    (void)impl_->fail_application(error);
}

bool http3_quic_connection::closed() const noexcept {
    return !impl_->is_open();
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
            const auto native_id = static_cast<std::int64_t>(action->stream_id());
            const auto error = static_cast<std::uint64_t>(action->received_error());
            const int result = action->action() == http3_transport_action::stop_sending ? ngtcp2_conn_shutdown_stream_read(impl_->connection_.get(), 0, native_id, error) : ngtcp2_conn_shutdown_stream_write(impl_->connection_.get(), 0, native_id, error);
            impl_->rethrow_if_failed(result);
            if (result != 0 && result != NGTCP2_ERR_STREAM_NOT_FOUND) {
                impl_->fail_transport(result);
            }
        }
        return event;
    }
}

const http3_connection& http3_quic_connection::http3() const& noexcept {
    return impl_->http3_;
}

http_submit_status http3_quic_connection::submit_request_head(http_stream_id stream_id, const http_request_head_view& request) {
    if (const auto status = impl_->request_stream_status(stream_id); status != http_submit_status::accepted) {
        return status;
    }
    return impl_->http3_.submit_request_head(stream_id, request);
}

http_submit_status http3_quic_connection::submit_websocket_request_head(http_stream_id stream_id, const websocket_client_negotiation& negotiation, std::string_view scheme, std::string_view authority, std::string_view target, borrowed_http_headers headers, http_request_field_source source) {
    if (const auto status = impl_->request_stream_status(stream_id); status != http_submit_status::accepted) {
        return status;
    }
    return impl_->http3_.submit_websocket_request_head(stream_id, negotiation, scheme, authority, target, headers, source);
}

http_data_submit_result http3_quic_connection::submit_data(http_stream_id stream_id, std::string_view bytes, http_stream_end end_stream) {
    return impl_->http3_.submit_data(stream_id, bytes, end_stream);
}

http_data_submit_result http3_quic_connection::submit_data_owned(http_stream_id stream_id, outbound_bytes&& bytes, http_stream_end end_stream) {
    return impl_->http3_.submit_data(stream_id, std::move(bytes), end_stream);
}

http_request_content_release_status http3_quic_connection::release_request_content(http_stream_id stream_id) noexcept {
    return impl_->http3_.release_request_content(stream_id);
}

http_finish_status http3_quic_connection::finish_stream(http_stream_id stream_id) {
    return impl_->http3_.finish_stream(stream_id);
}

http_finish_status http3_quic_connection::finish_request(http_stream_id stream_id, argument_list<http_header_view> trailers) {
    return impl_->http3_.finish_request(stream_id, trailers.span());
}

tl::expected<http_buffered_response_write_plan, http_response_head_error> http3_quic_connection::submit_response_head(http_stream_id stream_id, const http_response& response, std::optional<std::time_t> generated_date) {
    return impl_->http3_.submit_response_head(stream_id, response, generated_date);
}

tl::expected<http_response_stream_commit_plan, http_response_head_error> http3_quic_connection::submit_streaming_response_head(http_stream_id stream_id, http_response response, http_response_trailer_intent trailer_intent, std::optional<std::time_t> generated_date) {
    return impl_->http3_.submit_streaming_response_head(stream_id, std::move(response), trailer_intent, generated_date);
}

tl::expected<void, http_response_head_error> http3_quic_connection::submit_interim_response_head(http_stream_id stream_id, const http_interim_response_head& response) {
    return impl_->http3_.submit_interim_response_head(stream_id, response);
}

http_finish_status http3_quic_connection::finish_response(http_stream_id stream_id, const http_response_trailer_section& trailers) {
    return impl_->http3_.finish_response(stream_id, trailers);
}

tl::expected<void, http_response_head_error> http3_quic_connection::submit_connect_response_head(http_stream_id stream_id, const http_response& response, std::optional<std::time_t> generated_date) {
    return impl_->http3_.submit_connect_response_head(stream_id, response, generated_date);
}

tl::expected<websocket_extended_connect_negotiation, http_response_head_error> http3_quic_connection::submit_websocket_handshake(http_stream_id stream_id, const http_request& request, const websocket_handshake_validation_result& validation, websocket_server_handshake_options options, std::optional<std::time_t> generated_date) {
    return impl_->http3_.submit_websocket_handshake(stream_id, request, validation, options, generated_date);
}

http_submit_status http3_quic_connection::submit_origin_advertisement(argument_list<std::string_view> origins) {
    return impl_->http3_.submit_origin_advertisement(origins.span());
}

http_submit_status http3_quic_connection::submit_priority_update(http_stream_id stream_id, http_priority_fields fields) {
    return impl_->http3_.submit_priority_update(stream_id, fields);
}

http_submit_status http3_quic_connection::begin_drain() {
    return impl_->http3_.begin_drain();
}

http_submit_status http3_quic_connection::finish_drain() {
    return impl_->http3_.finish_drain();
}

detail::http_multiplex_progress_view http3_quic_connection::peek_progress() const& noexcept {
    return detail::http_multiplex_progress_access::peek(impl_->http3_);
}

void http3_quic_connection::clear_progress() noexcept {
    detail::http_multiplex_progress_access::clear(impl_->http3_);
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
    return impl_->memory_.live_bytes() + impl_->http3_.live_native_memory_bytes();
}

}  // namespace ruvia
