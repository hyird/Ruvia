#include "server/http3/http3_session.h"

#if defined(RUVIA_ENABLE_HTTP3)

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>

#include <asio/error.hpp>
#include <asio/ip/udp.hpp>
#include <openssl/ssl.h>

#include "capability/worker_capabilities.h"
#include "context/context_access.h"
#include "context/http_request_admission.h"
#include "context/response_coding_policy.h"
#include "file/response_file.h"
#include "ruvia/detail/http3_quic_output_access.h"
#include "ruvia/detail/http_multiplexed_stream_access.h"
#include "ruvia/detail/http_validated_trailers_access.h"
#include "ruvia/http3_quic_connection.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/request_stream.h"
#include "ruvia/server_observation.h"
#include "ruvia/websocket_handshake_common.h"
#include "ruvia/worker_ref.h"
#include "server/connection/connection_lifecycle.h"
#include "server/connection/connection_scanner.h"
#include "server/http3/http3_endpoint.h"
#include "server/http3/http3_session_internal.h"
#include "server/listener/server_listener.h"
#include "server/multiplexed/multiplexed_session_dispatch.h"
#include "server/multiplexed/multiplexed_stream_state.h"
#include "server/server_options.h"
#include "transport/tls/tls.h"
#include "transport/tls/tls_server.h"

namespace ruvia::detail {
namespace {

// Datagrams one flush writes before yielding the worker to other connections.
constexpr std::size_t http3_flush_burst = 32;
// Upper bound of a request stream's receive window. A streamed request body
// holds at most this much unconsumed content (credit returns only as the
// handler reads), so it is also capped at max_buffered_body_bytes_.
constexpr std::uint64_t http3_max_stream_receive_window = 1024 * 1024;
constexpr std::uint64_t http3_max_connection_receive_window = 16 * 1024 * 1024;
constexpr std::uint64_t http3_max_concurrent_requests = 100;

// The QUIC max_idle_timeout this server advertises. The HTTP idle timeout is
// the authority: the scanner notices it at most two scan intervals late, and
// its drain (shutdown GOAWAY, final GOAWAY after at most
// http3_drain_round_trip_bound, CONNECTION_CLOSE) ends by the close request's
// connection_close_grace at the latest, so the transport timeout only
// backstops a peer that vanished. A peer advertising less still wins (RFC
// 9000 §10.1: each endpoint uses the minimum of both values). Zero disables
// the QUIC idle timeout, as an absent idle_timeout_ disables the HTTP one.
[[nodiscard]] std::optional<std::chrono::nanoseconds> http3_transport_idle_timeout(const server_config& server) noexcept {
    static_assert(multiplexed_drain_round_trip_bound <= connection_close_grace);
    if (!server.idle_timeout_.has_value()) {
        return std::nullopt;
    }
    const auto saturating_add = [](std::chrono::nanoseconds left, std::chrono::nanoseconds right) noexcept {
        constexpr auto max_ns = (std::chrono::nanoseconds::max)();
        return left > max_ns - right ? max_ns : left + right;
    };
    const auto scan_interval = http3_quic_duration(server.connection_scan_interval_);
    const auto slack = saturating_add(saturating_add(scan_interval, scan_interval), http3_quic_duration(timeout_duration(connection_close_grace)));
    return saturating_add(http3_quic_duration(*server.idle_timeout_), slack);
}

[[nodiscard]] bool reject_early_request(const http_stream_request_head_event& head) noexcept {
    return head.early_data() && !is_http_method_safe(head.method());
}

struct interim_target final {
    http3_session& session_;
    http_stream_id stream_id_;
};

ssl_ctx_st& quic_tls_context(http3_endpoint& endpoint) {
    auto& context = endpoint.session_config().quic_tls_context_;
    if (!context.has_value()) {
        throw std::logic_error("HTTP/3 listener has no QUIC TLS context");
    }
    return *context->native_handle();
}

}  // namespace

http3_session::http3_session(http3_endpoint& endpoint, connection_slot slot, const ngtcp2_pkt_hd& initial, const asio::ip::udp::endpoint& remote, const ngtcp2_cid& original_dcid, std::optional<ngtcp2_cid> retry_scid, std::span<const std::uint8_t> retry_token, connection_lifecycle lifecycle) :
    endpoint_(endpoint),
    services_(endpoint.services()),
    slot_(std::move(slot)),
    connection_lifecycle_(std::move(lifecycle)),
    connection_id_(connection_lifecycle_.connection_id()),
    local_(to_asio_udp_endpoint(connection_lifecycle_.local())),
    tls_local_address_(local_.address()),
    remote_(remote),
    path_remote_(remote),
    path_local_(local_),
    path_interface_index_(connection_lifecycle_.interface_index()),
    remote_address_(),
    connection_ids_(),
    tls_(http3_quic_tls_session::server(quic_tls_context(endpoint))),
    datagram_bytes_{},
    client_certificate_(),
    inbound_buffers_(*services_.options_.inbound_budget_, services_.options_.server_.max_inbound_buffer_bytes_per_connection_),
    admission_policy_(http_request_admission_policy::server(services_.options_)),
    write_signal_(services_.worker_),
    handler_finished_(services_.worker_),
    streams_(),
    buffered_response_writer_(*this, response_file_io{.worker_ = services_.worker_, .stop_ = services_.stop_token_, .timeout_ = services_.options_.server_.write_timeout_}) {
    assign_peer_address(remote_address_, remote.address());
    bind_tls_local_address(tls_.native(), tls_local_address_);
    if (const auto callback = services_.options_.tls_client_hello_; callback || tls_certificate_selection_enabled(endpoint.session_config())) {
        client_hello_.emplace(tls_client_hello_observation{.callback_ = callback, .fields_ = {.endpoints_ = connection_lifecycle_.endpoint_snapshot(), .carrier_ = connection_carrier::quic, .message_ = {}}});
        observe_tls_client_hello(tls_.native(), *client_hello_);
    }

    const auto source = make_routed_quic_cid(endpoint.secret(), services_.placement_.worker_index_);
    const auto reset_token = source ? make_quic_stateless_reset_token(endpoint.secret(), source->bytes()) : std::nullopt;
    if (!reset_token) {
        throw std::runtime_error("failed to issue a QUIC connection ID");
    }
    const auto& server = services_.options_.server_;
    const auto handshake_timeout = http3_quic_duration(server.header_completion_timeout_);
    const http3_quic_server_http_options http3_options{.max_concurrent_streams_ = static_cast<std::size_t>(http3_max_concurrent_requests), .max_stream_output_bytes_ = http3_stream_output_bytes, .enable_connect_protocol_ = true, .enable_h3_datagram_ = true, .frame_observer_ = services_.options_.http3_frame_ ? +[](void* target, const http3_frame_metadata& metadata) noexcept {
        const auto& self = *static_cast<http3_session*>(target);
        self.services_.options_.http3_frame_(server_observation_access::http3_frame(self.connection_id_, metadata));
    } : nullptr, .field_observer_ = services_.options_.http3_field_ ? +[](void* target, const http3_field_metadata& metadata) noexcept {
        const auto& self = *static_cast<http3_session*>(target);
        self.services_.options_.http3_field_(server_observation_access::http3_field(self.connection_id_, metadata));
    } : nullptr, .observer_context_ = this, .request_target_policy_ = server.request_target_policy_};
    connection_.emplace(http3_quic_connection::server({
        .configure_crypto_callbacks_ = install_http3_quic_server_crypto_callbacks,
        .owner_callbacks_ = {.get_new_connection_id_ = new_connection_id, .remove_connection_id_ = remove_connection_id},
        .source_connection_id_ = *source,
        .destination_connection_id_ = to_quic_cid(initial.scid),
        .original_destination_connection_id_ = to_quic_cid(original_dcid),
        .retry_source_connection_id_ = retry_scid ? std::optional{to_quic_cid(*retry_scid)} : std::nullopt,
        .retry_token_ = std::as_bytes(retry_token),
        .stateless_reset_token_ = *reset_token,
        .initial_path_ = path(remote_),
        .version_ = initial.version,
        .initial_timestamp_ = now(),
        .handshake_timeout_ = handshake_timeout,
        .idle_timeout_ = http3_transport_idle_timeout(server),
        .initial_max_data_ = (std::min)(http3_max_connection_receive_window, static_cast<std::uint64_t>(server.max_inbound_buffer_bytes_per_connection_)),
        .initial_max_stream_data_ = (std::min)(http3_max_stream_receive_window, static_cast<std::uint64_t>((std::max)(server.max_buffered_body_bytes_, std::size_t{1}))),
        .initial_max_streams_bidi_ = http3_max_concurrent_requests,
        .max_udp_payload_size_ = http3_max_datagram_bytes,
        .callback_context_ = this,
        .http3_ = http3_options,
    }));
    tls_.bind(*connection_);
    tls_.bind_server_resumption(initial.version, http3_options, endpoint.session_config().http3_->early_data_ ? http3_quic_early_data::enabled : http3_quic_early_data::disabled);

    const connection_transport transport(this, [](void* target) noexcept {
        static_cast<http3_session*>(target)->close_now();
    }, [](void* target) noexcept {
        static_cast<http3_session*>(target)->request_drain();
    });
    connection_lifecycle_.bind_transport(transport);
    scanner_entry_.bind_lifecycle(&connection_lifecycle_);
    scanner_guard_.emplace(services_.scanner_, scanner_entry_, transport);
    scanner_entry_.register_periodic_check(scanner_checks_, this, [](void* target, std::int64_t now_ms) noexcept {
        static_cast<http3_session*>(target)->expire_stream_deadlines(now_ms);
    }, [](void* target) noexcept {
        static_cast<http3_session*>(target)->request_drain();
    });
    set_inactivity_phase();

    // Registered last: a constructor that throws leaves no table entry behind.
    connection_ids_.reserve(2);
    try {
        // Retransmitted client Initials still carry the Initial packet's ID.
        const auto initial_destination = to_quic_cid(initial.dcid);
        if (!register_connection_id(*source) || (initial_destination != *source && !register_connection_id(initial_destination))) {
            throw std::runtime_error("QUIC connection ID collision");
        }
    } catch (...) {
        unregister_connection_ids();
        throw;
    }
}

http3_session::~http3_session() {
    unregister_connection_ids();
}

quic_timestamp http3_session::now() noexcept {
    return http3_quic_now();
}

http3_quic_path http3_session::path(const asio::ip::udp::endpoint& remote) const noexcept {
    return make_quic_path(path_local_, remote, path_interface_index_);
}

bool http3_session::register_connection_id(const quic_cid& cid) {
    const auto key = http3_cid_key::from(cid);
    if (!endpoint_.register_connection_id(key, *this)) {
        return false;
    }
    try {
        connection_ids_.push_back(key);
    } catch (...) {
        endpoint_.unregister_connection_id(key);
        throw;
    }
    return true;
}

void http3_session::unregister_connection_ids() noexcept {
    for (const auto& key : connection_ids_) {
        endpoint_.unregister_connection_id(key);
    }
    connection_ids_.clear();
}

bool http3_session::new_connection_id(quic_cid& cid, http3_quic_stateless_reset_token& token, std::size_t size, void* user_data) noexcept {
    auto& self = *static_cast<http3_session*>(user_data);
    if (size != quic_routed_cid_bytes) {
        return false;
    }
    try {
        for (int attempt = 0; attempt < 4; ++attempt) {
            const auto minted = make_routed_quic_cid(self.endpoint_.secret(), self.services_.placement_.worker_index_);
            const auto reset_token = minted ? make_quic_stateless_reset_token(self.endpoint_.secret(), minted->bytes()) : std::nullopt;
            if (!reset_token) {
                return false;
            }
            if (self.register_connection_id(*minted)) {
                cid = *minted;
                token = *reset_token;
                return true;
            }
        }
    } catch (...) {
        return false;
    }
    return false;
}

bool http3_session::remove_connection_id(const quic_cid& cid, void* user_data) noexcept {
    auto& self = *static_cast<http3_session*>(user_data);
    const auto key = http3_cid_key::from(cid);
    const auto found = std::ranges::find(self.connection_ids_, key);
    if (found != self.connection_ids_.end()) {
        self.endpoint_.unregister_connection_id(key);
        self.connection_ids_.erase(found);
    }
    return true;
}

const worker_ref& http3_session::worker() const noexcept {
    return services_.worker_;
}

http3_stream* http3_session::find_stream(http_stream_id stream_id) noexcept {
    return streams_.find(stream_id);
}

void http3_session::wake_writer() noexcept {
    write_signal_.notify();
}

void http3_session::reset_stream(http_stream_id stream_id, http3_error_code error) noexcept {
    if (lifecycle_ == lifecycle_type::open) {
        connection_->reset_stream(stream_id, error);
    }
    if (auto* stream = find_stream(stream_id)) {
        stream->mark_aborted();
        if (!stream->dispatched() || stream->handler_done()) {
            stream->mark_request_body_closed();
            (void)stream->discard_inbound();
            remove_stream_if_done(stream_id);
        }
    }
    wake_writer();
}

http3_quic_status http3_session::submit_datagram(http_stream_id stream_id, std::span<const std::byte> payload) {
    const auto status = connection_->submit_datagram(stream_id, payload);
    if (status == http3_quic_status::would_block) {
        datagram_output_blocked_ = true;
    }
    if (status == http3_quic_status::accepted || status == http3_quic_status::would_block) {
        wake_writer();
    }
    return status;
}

void http3_session::on_datagram(const http3_datagram_event& event) {
    auto* stream = find_stream(event.stream_id());
    if (stream == nullptr || stream->aborted() || stream->handler_done() || !stream->head().connect()) {
        return;
    }
    scanner_entry_.touch();
    stream->note_request_body_progress(scanner_entry_.last_active_ms());
    stream->store_datagram(event.text(), services_.options_.server_.max_buffered_body_bytes_);
}

void http3_session::receive(std::span<const std::byte> datagram, const asio::ip::udp::endpoint& remote, const asio::ip::udp::endpoint& local, std::uint32_t interface_index) noexcept {
    connection_lifecycle_.note_read(datagram.size());
    if (lifecycle_ != lifecycle_type::open || connection_->closed()) {
        // The closing period absorbs late packets (RFC 9000 §10.2).
        return;
    }
    const bool initial = !connection_->handshake_completed() || !connection_->http3_started() || !codec().peer_settings().has_value() || codec().header_block_in_progress();
    const auto progress = connection_->http3_started() ? codec().received_stream_progress() : 0;
    path_remote_ = remote;
    path_local_ = local;
    path_interface_index_ = interface_index;
    try {
        const auto result = connection_->receive_datagram(path(path_remote_), NGTCP2_ECN_NOT_ECT, datagram, now());
        if (result.status_ == http3_quic_status::transport_error || result.status_ == http3_quic_status::application_error || (result.transport_error_code_.has_value() && *result.transport_error_code_ != 0) || (result.application_error_code_.has_value() && *result.application_error_code_ != http3_error_code::no_error)) {
            connection_lifecycle_.set_reason(connection_close_reason::protocol_error);
        } else if (result.status_ == http3_quic_status::closed) {
            connection_lifecycle_.set_reason(connection_->stateless_reset_received() ? connection_close_reason::transport_error : connection_close_reason::peer_eof);
        }
    } catch (...) {
        services_.options_.connection_failure_.invoke(remote_address_, std::current_exception());
        connection_->close(http3_error_code::internal_error);
    }
    if (initial || (connection_->http3_started() && codec().received_stream_progress() != progress)) {
        scanner_entry_.touch();
    }
    drain_events();
    // Acknowledgements may have freed stream output budget.
    wake_output_waiters();
    wake_writer();
}

void http3_session::drain_events() noexcept {
    try {
        dispatch_events();
    } catch (...) {
        fail_connection(std::current_exception());
    }
}

void http3_session::fail_connection(std::exception_ptr failure) noexcept {
    // Only allocation fails here; the connection cannot keep its streams
    // consistent without the event or frame it lost.
    services_.options_.connection_failure_.invoke(remote_address_, std::move(failure));
    connection_->close(http3_error_code::internal_error);
    terminate(std::make_error_code(std::errc::not_enough_memory));
}

void http3_session::dispatch_events() {
    start_application();
    while (auto event = connection_->next_event()) {
        if (auto* head = event->request_head()) {
            on_request_head(*head);
        } else if (auto* data = event->data()) {
            on_data(*data);
        } else if (const auto* datagram = event->datagram()) {
            on_datagram(*datagram);
        } else if (auto* end = event->message_end()) {
            on_message_end(*end);
        } else if (const auto* tunnel_end = event->tunnel_end()) {
            on_tunnel_end(*tunnel_end);
        } else if (const auto* action = event->transport_action()) {
            // Either origin abandons the request: a peer RESET_STREAM or
            // STOP_SENDING, or the connection's own stream error (a malformed
            // trailer section, RFC 9114 §4.1.2), already sent.
            on_stream_abort(*action);
        } else if (const auto* closed = event->stream_closed()) {
            on_stream_close(*closed);
        }
        // A client GOAWAY (RFC 9114 §5.2) bounds only server push, which this
        // server never sends.
    }
    set_inactivity_phase();
    if (drain_begun_) {
        finish_drain_if_ready();
    }
}

void http3_session::start_application() {
    if (base_services_.has_value() || !connection_->handshake_completed() || connection_->closed()) {
        return;
    }
    // RFC 9114 §6.2: a client must allow the three server unidirectional
    // streams; one that does not cannot be served.
    if (connection_->start_http3() != http3_quic_status::accepted) {
        connection_->close(http3_error_code::internal_error);
        return;
    }
    std::optional<std::string_view> client_subject;
    if (endpoint_.session_config().tls()->client_certificates_.has_value()) {
        client_subject = extract_tls_client_certificate(&tls_.native(), client_certificate_);
    }
    served_certificate_.emplace(SSL_get_certificate(&tls_.native()));
    base_services_.emplace(services_.capabilities_.make_connection_context_services(services_.stop_token_).with_tls_transport(connection_id_, remote_address_, remote_.port(), tls_connection_transport(client_subject, tls_selected_alpn(tls_.native()), tls_server_name(tls_.native())), *served_certificate_).with_connection_lifecycle(connection_lifecycle_).with_inbound_buffers(inbound_buffers_).with_request_stream(endpoint_.session_config().request_stream_ ? services_.options_.request_stream_ : request_stream_callback_ref{}));
    base_services_->bind_routes(services_.routes_);
    set_inactivity_phase();
    if (drain_begun_) {
        if (codec().begin_drain() != http_submit_status::accepted) {
            connection_->close(http3_error_code::internal_error);
            return;
        }
        arm_drain_timer();
        wake_writer();
    }
    // Authenticate the connection before releasing its bounded 0-RTT requests.
    streams_.for_each([this](http_stream_id stream_id, http3_stream& stream) {
        if (stream.aborted()) {
            return;
        }
        if (stream.dispatch_pending() && !admit_stream(stream_id)) {
            reset_stream(stream_id, http3_error_code::internal_error);
        }
    });
}

void http3_session::on_request_head(http_stream_request_head_event& event) {
    const auto stream_id = event.stream_id();
    if (find_stream(stream_id) != nullptr) {
        reset_stream(stream_id, http3_error_code::internal_error);
        return;
    }
    const auto& server = services_.options_.server_;
    ++accepted_request_heads_;
    connection_lifecycle_.note_request();
    if (!drain_begun_ && server.max_requests_per_connection_.has_value() && accepted_request_heads_ >= *server.max_requests_per_connection_) {
        begin_drain();
    }
    // The connection validated the head; a malformed request never reaches
    // here (RFC 9114 §4.1.2).
    auto& stream = *streams_.try_emplace(stream_id, std::move(event), services_.routes_, endpoint_.session_config().request_stream_, &inbound_buffers_).first;
    // An accepted stream ends the stream-less idle wait (awaiting_stream).
    set_inactivity_phase();
    const auto& head = stream.head();
    if (!head.connect()) {
        stream.prepare_request_body(head.snapshot(), admission_policy_, scanner_entry_.last_active_ms());
    } else if (head.stream_ended()) {
        stream.mark_request_ended();
    }
    if (!admit_stream(stream_id)) {
        reset_stream(stream_id, http3_error_code::internal_error);
    }
}

void http3_session::on_data(http_stream_data_event& event) {
    const auto stream_id = event.stream_id();
    const auto kind = event.kind();
    auto* stream = find_stream(stream_id);
    // Content nobody will read -- of a stream already answered or abandoned,
    // or a failed body -- returns its credit at once.
    if (stream == nullptr || stream->aborted() || stream->handler_done() || reject_early_request(stream->head()) || stream->body_failure().has_value()) {
        if (std::move(event).take_credit().valid()) {
            wake_writer();
        }
        return;
    }
    stream->note_request_body_progress(scanner_entry_.last_active_ms());
    const auto backlog_limit = services_.options_.server_.max_buffered_body_bytes_;
    const auto cancel_stream = [this, stream_id]() noexcept {
        reset_stream(stream_id, http3_error_code::request_cancelled);
    };
    if (kind == http_stream_data_kind::tunnel) {
        // Tunnel bytes, as HTTP/2's on_tunnel_data. A CONNECT that no tunnel
        // or WebSocket route accepts has no reader: its bytes are dropped and
        // their credit returns, so its refusal is still answered.
        if (stream->allows_tunnel_data(endpoint_.session_config().request_stream_)) {
            store_multiplexed_tunnel_bytes(*stream, event, backlog_limit, cancel_stream);
        } else if (std::move(event).take_credit().valid()) {
            wake_writer();
        }
        return;
    }
    const auto wake = [this]() noexcept {
        wake_writer();
    };
    store_multiplexed_request_body_chunk(*stream, event, backlog_limit, cancel_stream, wake);
}

void http3_session::on_message_end(http_stream_message_end_event& event) {
    const auto stream_id = event.stream_id();
    auto* stream = find_stream(stream_id);
    if (stream != nullptr && !stream->aborted() && !stream->handler_done()) {
        const auto trailer_budget = http_stream_event_access::trailer_budget(event);
        if (http_validated_trailers_access::adopt_validated(stream->trailers(), std::move(event).take_trailers(), trailer_budget) != http_request_trailer_status::accepted) {
            // RFC 9114 §4.1.2: a malformed trailer section makes the request
            // malformed.
            reset_stream(stream_id, http3_error_code::message_error);
        }
    }
    on_stream_end(stream_id);
}

void http3_session::on_tunnel_end(const http_stream_tunnel_end_event& tunnel_end) {
    on_stream_end(tunnel_end.stream_id());
}

void http3_session::on_stream_end(http_stream_id stream_id) {
    auto* stream = find_stream(stream_id);
    if (stream == nullptr || stream->request_ended()) {
        return;
    }
    stream->mark_request_ended();
    if (auto* signal = stream->signal()) {
        signal->wake();
    } else if (!stream->aborted() && !stream->dispatch_pending()) {
        if (!admit_stream(stream_id)) {
            reset_stream(stream_id, http3_error_code::internal_error);
        }
    }
}

void http3_session::on_stream_abort(const http3_transport_action_event& event) noexcept {
    const auto stream_id = event.stream_id();
    auto* stream = find_stream(stream_id);
    // The peer abandons a request with RESET_STREAM, including one whose head
    // never decoded; once the request ended it can only STOP_SENDING the
    // response. A tracked stream counts once for both directions.
    const bool abandons = event.action() == http3_transport_action::reset_stream || (stream != nullptr && stream->request_ended());
    // Counted here, where HTTP/2 counts in its core: a QUIC stream reset is a transport action, not an HTTP/3 frame the core reads.
    if (event.origin() == http3_transport_action_origin::peer && abandons && (stream == nullptr || stream->note_peer_abandoned())) {
        ++peer_reset_streams_;
        if (lifecycle_ == lifecycle_type::open && !connection_->closed() && peer_reset_streams_ > saturating_add(completed_responses_, std::uint64_t{max_unprocessed_stream_resets})) {
            connection_lifecycle_.set_reason(connection_close_reason::protocol_error);
            connection_->close(http3_error_code::excessive_load);
            return;
        }
    }
    if (stream != nullptr) {
        // A peer RESET_STREAM only closes the request half. Stop generating
        // new response packets before its handler settles local handoffs.
        if (stream->response_write_pending() && !stream->aborted() && event.origin() == http3_transport_action_origin::peer && event.action() == http3_transport_action::reset_stream) {
            connection_->reset_send_stream(stream_id, http3_error_code::request_cancelled);
        }
        stream->mark_aborted();
        if (!stream->dispatched() || stream->handler_done()) {
            reset_stream(stream_id, http3_error_code::request_cancelled);
        }
    }
}

void http3_session::on_stream_close(const http_stream_closed_event& event) noexcept {
    auto* stream = find_stream(event.stream_id());
    if (stream == nullptr) {
        finish_drain_if_ready();
        return;
    }
    stream->mark_closed();
    // Even H3_NO_ERROR can accompany a cancellation. Clean FIN+FIN
    // retirement never interrupts an outstanding local write.
    if (stream->response_write_pending() || event.try_http3_error().value_or(http3_error_code::no_error) != http3_error_code::no_error) {
        stream->mark_aborted();
    }
    if (auto* signal = stream->signal()) {
        signal->wake();
    }
    remove_stream_if_done(event.stream_id());
}

void http3_session::wake_output_waiters() noexcept {
    if (connection_->closed()) {
        // The writer can still be suspended in wait_writable().
        terminate(std::make_error_code(std::errc::connection_aborted));
        return;
    }
    wake_multiplexed_output_waiters(codec(), streams_, std::exchange(datagram_output_blocked_, false));
}

void http3_session::remove_stream_if_done(http_stream_id stream_id) noexcept {
    auto* stream_ptr = streams_.find(stream_id);
    if (stream_ptr == nullptr) {
        return;
    }
    auto& stream = *stream_ptr;
    // A dispatched handler still borrows the stream until it finishes.
    if (stream.dispatched() ? !stream.handler_done() : (!stream.closed() && !stream.aborted())) {
        return;
    }
    if (stream.discard_inbound()) {
        wake_writer();
    }
    if (stream.tunnel()) {
        --tunnel_streams_;
    }
    streams_.erase(stream_id);
    set_inactivity_phase();
    finish_drain_if_ready();
}

void http3_session::finish_stream_handler(http_stream_id stream_id) noexcept {
    auto* stream = find_stream(stream_id);
    if (stream == nullptr) {
        return;
    }
    if (!stream->aborted()) {
        ++completed_responses_;
    }
    stream->mark_handler_done();
    if (stream->aborted() && lifecycle_ == lifecycle_type::open) {
        connection_->reset_stream(stream_id, http3_error_code::request_cancelled);
    } else if (!stream->request_ended() && lifecycle_ == lifecycle_type::open) {
        // RFC 9114 §4.1.2: once the response is complete the server may stop
        // reading the request with H3_NO_ERROR.
        connection_->stop_receiving(stream_id, http3_error_code::no_error);
    }
    // Content that arrived but was never read holds connection credit.
    stream->mark_request_body_closed();
    (void)stream->discard_inbound();
    remove_stream_if_done(stream_id);
    wake_writer();
}

void http3_session::set_inactivity_phase() noexcept {
    if (lifecycle_ != lifecycle_type::open) {
        return;
    }
    update_multiplexed_inactivity_phase(inactivity_phase_, scanner_entry_, {
                                                                               .peer_settings_received_ = base_services_.has_value() && codec().peer_settings().has_value(),
                                                                               .header_block_in_progress_ = base_services_.has_value() && codec().header_block_in_progress(),
                                                                               .stream_active_ = !streams_.empty() || active_handler_tasks_ != 0,
                                                                               .tunnel_active_ = tunnel_streams_ != 0,
                                                                           });
}

void http3_session::expire_stream_deadlines(std::int64_t now_ms) noexcept {
    expire_multiplexed_stream_deadlines(
        streams_, now_ms, services_.options_.server_,
        [](const http3_stream& stream) noexcept {
        return stream.aborted();
    },
        [this](http_stream_id stream_id) noexcept {
        reset_stream(stream_id, http3_error_code::request_cancelled);
    });
}

bool http3_session::admit_stream(http_stream_id stream_id) {
    auto* stream = find_stream(stream_id);
    if (stream != nullptr && !base_services_) {
        stream->defer_dispatch();
        return true;
    }
    if (stream == nullptr || stream->handler_done()) {
        return false;
    }
    struct admission_adapter final {
        http3_session* session_;
        http_stream_id stream_id_;

        void after_begin_dispatch(multiplexed_stream_signal& signal) const noexcept {
            if (const auto* target = session_->find_stream(stream_id_); target != nullptr && target->aborted()) {
                signal.stop();
            }
        }
        [[nodiscard]] auto executor() const noexcept {
            return session_->services_.io_.get_executor();
        }
        [[nodiscard]] task<void> make_task() const {
            return session_->dispatch_one(stream_id_);
        }
        void on_task_finished(std::exception_ptr exception) const noexcept {
            if (exception != nullptr) {
                // dispatch_one() contains its failures, so this is a broken invariant. The connection is kept, where HTTP/2 ends its session: this stream's state is restored right below, outside the coroutine.
                session_->services_.options_.connection_failure_.invoke(session_->remote_address_, std::move(exception));
            }
            session_->finish_stream_handler(stream_id_);
        }
        void on_launch_failed() const noexcept {
            if (auto* target = session_->find_stream(stream_id_)) {
                target->mark_handler_done();
            }
        }
        void set_inactivity_phase() const noexcept {
            session_->set_inactivity_phase();
        }
        void finish_drain_if_ready() const noexcept {
            session_->finish_drain_if_ready();
        }
        void wake_writer() const noexcept {
            session_->wake_writer();
        }
    };
    return admit_multiplexed_stream(admission_adapter{this, stream_id}, *stream, services_.worker_, termination_, active_handler_tasks_, handler_finished_, services_.options_, remote_address_);
}

task<void> http3_session::dispatch_one(http_stream_id stream_id) {
    const auto& routes = services_.routes_;
    const auto& options = services_.options_;
    try {
        const auto request_start = options.access_log_.callback_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        co_await multiplexed_dispatch_turn(services_.worker_);
        auto* stream = find_stream(stream_id);
        auto* signal = stream != nullptr ? stream->signal() : nullptr;
        if (signal == nullptr) {
            throw std::logic_error("HTTP/3 request dispatched without its stream");
        }
        const auto& head = stream->head();
        http_request request = head.build_request();
        interim_target target{*this, stream_id};
        http_interim_response_output interim_output(&target, [](void* raw, const http_interim_response_head& interim) {
            auto& output = *static_cast<interim_target*>(raw);
            // RFC 9114 §4.1: any number of 1xx heads may precede the final one.
            if (output.session_.codec().submit_interim_response_head(output.stream_id_, interim) != http_submit_status::accepted) {
                throw std::invalid_argument("HTTP/3 interim response rejected");
            }
            output.session_.wake_writer();
        }, services_.worker_);
        http_connection_advertisement_output advertisements(this, [](void* raw, std::span<const std::string_view> origins) -> bool {
            auto& session = *static_cast<http3_session*>(raw);
            const auto notify = [&session]() noexcept {
                session.wake_writer();
            };
            return finish_multiplexed_advertisement_submit(session.codec().submit_origin_advertisement(origins), "HTTP/3 ORIGIN advertisement rejected", notify);
        }, nullptr);
        const auto expectation_plan = head.expectation_plan(http_unsupported_expectation_policy::reject);
        auto admission_services = base_services_->make_request_services();
        auto reset_request = [this, stream_id](request_reset_code error) {
            const auto* code = std::get_if<http3_error_code>(&error);
            reset_stream(stream_id, code != nullptr ? *code : http3_error_code::request_cancelled);
        };
        const auto request_priority = [this, stream]() noexcept {
            // nghttp3 applies complete PRIORITY_UPDATE frames. Keep the last
            // observed value if QUIC retires the stream before the handler exits.
            if (const auto priority = codec().stream_priority(stream->id())) {
                stream->set_priority(priority);
            }
            return stream->priority();
        };
        request_stream_control stream_control{.reset_ = reset_request, .priority_ = request_priority};
        const auto& initial = head.snapshot();
        context_request_transport request_transport;
        context_request_body_binding initial_body_binding;
        bind_multiplexed_request_services(
            admission_services, request_transport, initial_body_binding, *stream, initial, initial.initial_end_stream_, head.early_data(), stream_control,
            {
                .interim_output_ = &interim_output,
                .connection_advertisements_ = &advertisements,
            });

        struct dispatch_adapter final {
            using body_reader_type = http3_request_body_reader;
            using response_sink_type = http3_response_stream_sink;
            using tunnel_transport_type = http3_tunnel_transport;

            http3_session& session_;
            http3_stream& stream_;
            multiplexed_stream_signal& signal_;

            [[nodiscard]] http_stream_id stream_id() const noexcept {
                return stream_.id();
            }
            [[nodiscard]] http3_buffered_response_writer& writer() const noexcept {
                return session_.writer();
            }
            void emplace_body_reader(std::optional<body_reader_binding<body_reader_type>>& storage, http_interim_response_output* continue_output) const {
                storage.emplace(session_.services_.worker_, session_, stream_, signal_, continue_output);
            }
            void emplace_response_sink(std::optional<response_sink_type>& storage, http_known_method method, worker_codecs& codecs, http_response_coding_selection coding, const compression_config* compression, const http_cors_policy* cors) const {
                storage.emplace(session_, stream_, signal_, method, codecs, coding, compression, cors);
            }
            void reset_stream(bool cancelled) const noexcept {
                session_.reset_stream(stream_.id(), cancelled ? http3_error_code::request_cancelled : http3_error_code::internal_error);
            }
            [[nodiscard]] bool stream_aborted() const noexcept {
                return stream_.aborted();
            }
            [[nodiscard]] bool reject_replay_unsafe_early_request() const noexcept {
                return reject_early_request(stream_.head());
            }
            [[nodiscard]] bool can_accept_tunnel() const noexcept {
                return true;
            }
            [[nodiscard]] bool can_accept_websocket() const noexcept {
                return true;
            }
            void submit_connect_head(const http_response& head_response) const {
                if (session_.codec().submit_connect_response_head(stream_.id(), head_response, detail::current_http_date_seconds()) != http_submit_status::accepted) {
                    throw std::invalid_argument("HTTP/3 CONNECT response head rejected");
                }
            }
            [[nodiscard]] auto validate_websocket(const http_request& req, websocket_handshake_validation_options opts) const {
                return session_.codec().validate_websocket_handshake(stream_.id(), req, opts);
            }
            [[nodiscard]] websocket_extended_connect_negotiation submit_websocket(const http_request& req, const websocket_handshake_validation_result& validation, websocket_server_handshake_options opts) const {
                const auto result = session_.codec().submit_websocket_handshake(stream_.id(), req, validation, opts, detail::current_http_date_seconds());
                if (!result) {
                    throw std::invalid_argument("HTTP/3 WebSocket handshake rejected");
                }
                return *result;
            }
            [[nodiscard]] tunnel_transport_type finish_upgrade_commit(http_status_code status, context& context_value, http_response_tail& tail) const {
                if (!stream_.tunnel()) {
                    stream_.mark_tunnel();
                    ++session_.tunnel_streams_;
                }
                const auto set_phase = [this]() noexcept {
                    session_.set_inactivity_phase();
                };
                const auto wake = [this]() noexcept {
                    session_.wake_writer();
                };
                commit_multiplexed_upgrade_common(stream_, context_value, tail, session_.services_.options_.access_log_, status, set_phase, wake);
                return tunnel_transport_type(session_, stream_, signal_);
            }
            void prepare_response_stream_dispatch() const noexcept {}
        };

        co_await dispatch_multiplexed_request_stream(
            dispatch_adapter{
                .session_ = *this,
                .stream_ = *stream,
                .signal_ = *signal,
            },
            *stream, *signal, request, expectation_plan, request_start, head.connect(), admission_policy_, admission_services, interim_output, routes, options, scanner_entry_, inbound_buffers_, remote_address_);
    } catch (...) {
        const auto failure = std::current_exception();
        auto* stream = find_stream(stream_id);
        if (stream != nullptr && !stream->aborted()) {
            reset_stream(stream_id, http3_error_code::internal_error);
        }
        options.connection_failure_.invoke(remote_address_, failure);
    }
}

task<void> http3_session::run() {
    std::exception_ptr failure;
    try {
        while (lifecycle_ != lifecycle_type::ended) {
            co_await flush();
            if (lifecycle_ == lifecycle_type::ended) {
                break;
            }
            co_await write_signal_.wait();
        }
    } catch (...) {
        failure = std::current_exception();
        connection_lifecycle_.note_exception(failure);
    }
    lifecycle_ = lifecycle_type::ended;
    terminate(std::make_error_code(std::errc::connection_aborted));
    drain_timer_.cancel();
    timer_.cancel();
    // Handlers borrow this session until they finish.
    while (active_handler_tasks_ != 0) {
        co_await handler_finished_.wait();
    }
    if (failure != nullptr) {
        std::rethrow_exception(failure);
    }
}

task<void> http3_session::flush() {
    std::size_t burst = 0;
    bool pending_output_wake = false;
    while (lifecycle_ == lifecycle_type::open) {
        // The codec commits offsets while constructing the packet. Retain
        // only values across UDP backpressure: a reset may retire the
        // handler (and its stream) while the socket is blocked.
        http3_quic_output_access::packet_write write{this, [](void* context_value, http_stream_id id) noexcept {
            auto* stream = static_cast<http3_session*>(context_value)->find_stream(id);
            if (stream != nullptr && stream->response_write_pending()) {
                stream->mark_aborted();
            }
        }};
        const auto result = http3_quic_output_access::next_datagram(*connection_, std::span(datagram_bytes_), now(), &write);
        // Writing can close streams (an acknowledged final frame).
        drain_events();
        if (result.status_ == http3_quic_status::accepted && result.written_bytes_ != 0) {
            if (result.path_.remote_.port().value() == 0) {
                throw std::logic_error("QUIC output has no valid remote path");
            }
            const auto destination = to_asio_udp_endpoint(result.path_.remote_);
            const auto source = to_asio_udp_endpoint(result.path_.local_);
            const auto interface_index = static_cast<std::uint32_t>(result.path_.user_data_);
            const auto payload = std::span<const std::byte>(datagram_bytes_.data(), result.written_bytes_);
#if defined(_WIN32)
            auto* stream = write.stream_ ? find_stream(*write.stream_) : nullptr;
            std::shared_ptr<http3_datagram_writes> writes;
            if (stream && stream->response_write_pending() && !stream->aborted()) {
                writes = stream->writes_;
                ++writes->submitted_;
            }
            const auto error = endpoint_.send(destination, payload, source, interface_index, std::move(writes), write.data_bytes_);
#else
            auto error = endpoint_.send(destination, payload, source, interface_index);
            std::optional<connection_scanner::entry::write_scope> write_stall_clock;
            bool awaiting_handoff = false;
            while (error == asio::error::would_block || error == asio::error::try_again) {
                if (pending_output_wake) {
                    pending_output_wake = false;
                    wake_output_waiters();
                }
                // Only a full socket send buffer stalls the writer; the scanner's
                // write clock bounds it like a blocked TCP write.
                if (!write_stall_clock) {
                    write_stall_clock.emplace(scanner_entry_);
                    const auto* pending = write.stream_ ? find_stream(*write.stream_) : nullptr;
                    awaiting_handoff = pending && pending->response_write_pending();
                }
                if (const auto wait_error = co_await endpoint_.wait_writable()) {
                    // The socket closed: the datagram is lost, as UDP may lose any.
                    error = wait_error;
                    break;
                }
                if (lifecycle_ != lifecycle_type::open) {
                    co_return;
                }
                // A reset can finish an awaited send while UDP is blocked.
                // Never hand off that stale packet after reporting its total.
                if (awaiting_handoff) {
                    const auto* pending = find_stream(*write.stream_);
                    if (!pending || pending->aborted()) {
                        error = asio::error::operation_aborted;
                        break;
                    }
                }
                error = endpoint_.send(destination, payload, source, interface_index);
                if (!error) {
                    scanner_entry_.note_write_progress();
                }
            }
            auto* stream = write.stream_ && (write.data_bytes_ != 0 || write.fin_ || error) ? find_stream(*write.stream_) : nullptr;
            if (!error && stream && write.data_bytes_ != 0) {
                stream->note_response_body_written(write.data_bytes_);
            }
#endif
            if (!error) {
                connection_lifecycle_.note_write(payload.size());
            }
            // Ordinary UDP losses are left to QUIC recovery. A handler
            // awaiting this response must see a failed local handoff.
            if ((write.fin_ || error) && stream && stream->response_write_pending() && !stream->aborted()) {
                if (error) {
                    reset_stream(*write.stream_, http3_error_code::internal_error);
                } else {
                    stream->complete_response_write();
                }
            }
            pending_output_wake = true;
            if (++burst == http3_flush_burst) {
                burst = 0;
                pending_output_wake = false;
                wake_output_waiters();
                co_await worker_turn{services_.worker_};
            }
            continue;
        }
        if (result.status_ == http3_quic_status::transport_error || result.status_ == http3_quic_status::application_error) {
            connection_lifecycle_.set_reason(connection_close_reason::protocol_error);
            // The next call writes the CONNECTION_CLOSE.
            continue;
        }
        if (result.status_ == http3_quic_status::closed || connection_->closed()) {
            enter_closing();
        }
        break;
    }
    if (pending_output_wake) {
        wake_output_waiters();
    }
    if (lifecycle_ == lifecycle_type::open) {
        // Nothing is left to write: a queued final GOAWAY went out, unless
        // congestion or flow control holds it, which a drain does not wait for.
        final_goaway_flushed_ = final_goaway_flushed_ || codec().drain_final();
        finish_drain_if_ready();
        arm_timer();
    }
}

void http3_session::arm_timer() noexcept {
    const auto expiry = connection_->expiry();
    if (timer_.registered() && expiry == armed_expiry_) {
        return;
    }
    timer_.cancel();
    armed_expiry_ = expiry;
    if (expiry == UINT64_MAX) {
        return;
    }
    try {
        const bool scheduled = timer_.schedule(services_.worker_, http3_quic_steady_time(expiry), [this](worker_timer_status outcome) noexcept {
            timer_fired(outcome);
        });
        if (!scheduled) {
            close_now();
        }
    } catch (...) {
        services_.options_.connection_failure_.invoke(remote_address_, std::current_exception());
        close_now();
    }
}

void http3_session::timer_fired(worker_timer_status outcome) noexcept {
    armed_expiry_ = UINT64_MAX;
    if (outcome != worker_timer_status::expired) {
        // Only a stopping worker cancels with notification.
        connection_lifecycle_.set_reason(connection_close_reason::cancelled);
        close_now();
        return;
    }
    if (lifecycle_ == lifecycle_type::closing) {
        lifecycle_ = lifecycle_type::ended;
        wake_writer();
        return;
    }
    if (lifecycle_ != lifecycle_type::open) {
        return;
    }
    try {
        const auto result = connection_->expire_timers(now());
        if (result.status_ == http3_quic_status::closed) {
            connection_lifecycle_.set_reason(connection_close_reason::timeout);
        } else if (result.status_ == http3_quic_status::transport_error || result.status_ == http3_quic_status::application_error) {
            connection_lifecycle_.set_reason(connection_close_reason::protocol_error);
        }
    } catch (...) {
        services_.options_.connection_failure_.invoke(remote_address_, std::current_exception());
        connection_->close(http3_error_code::internal_error);
    }
    drain_events();
    wake_output_waiters();
    wake_writer();
}

void http3_session::enter_closing() noexcept {
    if (lifecycle_ != lifecycle_type::open) {
        return;
    }
    lifecycle_ = lifecycle_type::closing;
    terminate(std::make_error_code(std::errc::connection_aborted));
    drain_timer_.cancel();
    timer_.cancel();
    armed_expiry_ = UINT64_MAX;
    try {
        const bool scheduled = timer_.schedule(services_.worker_, deadline_after(connection_->close_period()), [this](worker_timer_status outcome) noexcept {
            timer_fired(outcome);
        });
        if (!scheduled) {
            lifecycle_ = lifecycle_type::ended;
        }
    } catch (...) {
        lifecycle_ = lifecycle_type::ended;
    }
    wake_writer();
}

void http3_session::close_now() noexcept {
    if (lifecycle_ == lifecycle_type::ended) {
        return;
    }
    if (lifecycle_ == lifecycle_type::open && !connection_->closed()) {
        connection_->close(http3_error_code::no_error);
        // Written at once: a stopping worker closes the socket before the
        // writer would run again.
        try {
            std::array<std::byte, http3_max_datagram_bytes> close_packet_bytes{};
            const auto result = connection_->next_datagram(std::span(close_packet_bytes), now());
            if (result.status_ == http3_quic_status::accepted && result.written_bytes_ != 0) {
                if (result.path_.remote_.port().value() != 0) {
                    const auto destination = to_asio_udp_endpoint(result.path_.remote_);
                    const auto source = to_asio_udp_endpoint(result.path_.local_);
                    const auto interface_index = static_cast<std::uint32_t>(result.path_.user_data_);
                    const auto payload = std::span<const std::byte>(close_packet_bytes.data(), result.written_bytes_);
                    if (!endpoint_.send(destination, payload, source, interface_index)) {
                        connection_lifecycle_.note_write(payload.size());
                    }
                }
            }
        } catch (...) {
            // The peer then learns of the close from its idle timeout.
        }
    }
    lifecycle_ = lifecycle_type::ended;
    terminate(std::make_error_code(std::errc::connection_aborted));
    drain_timer_.cancel();
    timer_.cancel();
    wake_writer();
}

void http3_session::terminate(std::error_code error) noexcept {
    if (!termination_.terminate(error)) {
        return;
    }
    streams_.for_each([](http_stream_id, http3_stream& stream) noexcept {
        if (auto* signal = stream.signal()) {
            signal->stop();
        }
    });
    wake_writer();
}

void http3_session::request_drain() noexcept {
    // The scanner asks for a drain only when a connection timeout fired; it
    // recorded the close request before invoking this callback.
    const auto begin = [this]() noexcept {
        try {
            begin_drain();
        } catch (...) {
            fail_connection(std::current_exception());
        }
    };
    const auto finish = [this]() noexcept {
        finish_drain_if_ready();
    };
    drain_timer_.request_timeout_drain(begin, finish);
}

void http3_session::begin_drain() {
    if (lifecycle_ != lifecycle_type::open) {
        return;
    }
    // HTTP/2 has no such phase: its drain starts on a connection that needs no handshake first.
    if (!connection_->http3_started()) {
        if (streams_.empty() && accepted_request_heads_ == 0) {
            // No request can be in flight before the handshake completed.
            connection_->close(http3_error_code::no_error);
            wake_writer();
            return;
        }
        drain_begun_ = true;
        return;
    }
    if (!drain_begun_) {
        drain_begun_ = true;
        // RFC 9114 §5.2: the shutdown notice still admits requests the client
        // already sent; the final GOAWAY follows a round trip later.
        if (codec().begin_drain() != http_submit_status::accepted) {
            connection_->close(http3_error_code::internal_error);
        }
        wake_writer();
    }
    arm_drain_timer();
}

void http3_session::arm_drain_timer() noexcept {
    // HTTP/2 waits its fixed bound alone: TCP gives it no probe timeout to cap the wait with.
    const auto round_trip = std::chrono::ceil<std::chrono::milliseconds>(connection_->close_period());
    const auto bound = (std::min)(multiplexed_drain_round_trip_bound, (std::max)(round_trip, std::chrono::milliseconds(1)));
    drain_timer_.arm_if_needed(
        services_.worker_,
        termination_.terminated(),
        codec().drain_final(),
        bound,
        this,
        +[](void* raw) noexcept {
        static_cast<http3_session*>(raw)->drain_timer_expired();
    },
        +[](void* raw) noexcept {
        static_cast<http3_session*>(raw)->close_now();
    });
}

void http3_session::drain_timer_expired() noexcept {
    const auto finish_protocol = [this]() noexcept {
        try {
            if (codec().finish_drain() != http_submit_status::accepted) {
                connection_->close(http3_error_code::internal_error);
            }
        } catch (...) {
            fail_connection(std::current_exception());
            return false;
        }
        return true;
    };
    // The writer sends the final GOAWAY before the drain may close the
    // connection: its flush re-checks once nothing is left to write.
    const auto wake = [this]() noexcept {
        wake_writer();
    };
    const auto finish = [this]() noexcept {
        finish_drain_if_ready();
    };
    drain_timer_.finish_expired_drain(lifecycle_ == lifecycle_type::open, termination_.terminated(), finish_protocol, wake, finish);
}

void http3_session::finish_drain_if_ready() noexcept {
    // A CONNECTION_CLOSE written ahead of the queued final GOAWAY would
    // replace it, so the close waits for the writer pass that sends it.
    const auto on_clean = [this]() noexcept {
        connection_->close(http3_error_code::no_error);
        wake_writer();
    };
    const auto on_timeout = [this, on_clean]() noexcept {
        terminate(std::make_error_code(std::errc::timed_out));
        on_clean();
    };
    drain_timer_.finish_if_ready(lifecycle_ == lifecycle_type::open && drain_begun_ && !connection_->closed() && codec().drain_final() && final_goaway_flushed_, streams_.empty() && active_handler_tasks_ == 0 && codec().drained(), on_clean, on_timeout);
}

}  // namespace ruvia::detail

#endif
