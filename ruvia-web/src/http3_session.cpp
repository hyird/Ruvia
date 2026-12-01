#include "http3_session.h"

#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_ossl.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include <asio/bind_allocator.hpp>
#include <asio/bind_executor.hpp>
#include <asio/buffer.hpp>
#include <asio/error.hpp>
#include <asio/ip/udp.hpp>
#include <asio/socket_base.hpp>
#include <openssl/ssl.h>

#include "connection_lifecycle.h"
#include "connection_scanner.h"
#include "context_access.h"
#include "crypto.h"
#include "event_loop.h"
#include "function_ref.h"
#include "http3_endpoint.h"
#include "http3_quic_connection.h"
#include "http_client_pool.h"
#include "http_content_negotiation.h"
#include "http_error.h"
#include "http_header.h"
#include "http_protocol.h"
#include "http_request_admission.h"
#include "http_request_body_failure.h"
#include "http_response.h"
#include "http_response_stream.h"
#include "inbound_buffer_ops.h"
#include "ip_address_conversion.h"
#include "multiplexed_session.h"
#include "request_stream.h"
#include "response_coding_policy.h"
#include "response_file.h"
#include "route_stream_dispatch.h"
#include "server_listener.h"
#include "server_options.h"
#include "stop_token.h"
#include "streaming.h"
#include "tls.h"
#include "tls_server.h"
#include "transport_stream_end.h"
#include "websocket_handshake.h"
#include "worker_capabilities.h"
#include "worker_ref.h"
#include "worker_wait.h"

namespace ruvia::detail {
namespace {

// Product limit on a drain's wait between the shutdown-notice GOAWAY and the
// final one (a request cap or a connection timeout; a stop closes at once),
// also capped at the connection's closing period, three probe timeouts, which
// a round trip never exceeds.
constexpr std::chrono::milliseconds http3_drain_round_trip_bound{std::chrono::seconds(1)};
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
[[nodiscard]] std::chrono::nanoseconds http3_transport_idle_timeout(const server_config& server) noexcept {
    static_assert(http3_drain_round_trip_bound <= connection_close_grace);
    if (!server.idle_timeout_.has_value()) {
        return std::chrono::nanoseconds{0};
    }
    const auto saturating_add = [](std::chrono::nanoseconds left, std::chrono::nanoseconds right) noexcept {
        constexpr auto max_ns = (std::chrono::nanoseconds::max)();
        return left > max_ns - right ? max_ns : left + right;
    };
    const auto scan_interval = http3_quic_duration(server.connection_scan_interval_);
    const auto slack = saturating_add(saturating_add(scan_interval, scan_interval), http3_quic_duration(timeout_duration(connection_close_grace)));
    return saturating_add(http3_quic_duration(*server.idle_timeout_), slack);
}

[[nodiscard]] bool reject_early_request(const http3_request_head& head) noexcept {
    return head.early_data() && !is_http_method_safe(head.method());
}

struct interim_target final {
    http3_session& session_;
    std::int64_t stream_id_;
};

// Streaming request-body reader of one HTTP/3 request stream; the body_reader
// facade wraps it for the handler. Each read hands out every byte queued
// since the previous read and returns the previous chunk's receive
// flow-control credit (RFC 9000 §4.1): the peer can send more only once the
// handler has consumed what it sent.
class http3_request_body_reader final : public multiplexed_request_body_reader_base<http3_request_body_reader> {
public:
    static constexpr const char* terminated_error_message = "HTTP/3 connection ended during body read";
    static constexpr const char* reset_error_message = "HTTP/3 request stream reset during body read";

    // continue_output is non-null when the request carries a pending
    // 100-continue expectation: the first read sends it, as the HTTP/1 reader
    // does, so content the handler never reads is never solicited.
    http3_request_body_reader(http3_session& session, http3_stream& stream, multiplexed_stream_signal& signal, http_interim_response_output* continue_output) noexcept :
        multiplexed_request_body_reader_base(stream, signal, continue_output),
        session_(session),
        stream_(stream) {}

private:
    friend class multiplexed_request_body_reader_base<http3_request_body_reader>;

    [[nodiscard]] bool stream_aborted() const noexcept {
        return stream_.aborted();
    }

    [[nodiscard]] std::string_view pop_chunk() noexcept {
        auto& queue = stream_.body_queue();
        // The handler consumed the previous chunk: its credit returns before
        // this reader may suspend with the peer blocked on it.
        if (queue.release_active()) {
            session_.wake_writer();
        }
        return queue.pop();
    }

    http3_session& session_;
    http3_stream& stream_;
};

// Streaming response sink of one HTTP/3 request stream, the method set
// dispatch_response_stream_with drives: commit() submits the streaming final
// head (an application Content-Length becomes the exact content total),
// write() submits DATA within the stream's output budget, waiting for
// acknowledgements when it is spent, and end() finishes the content or sends
// the trailer section. The HTTP/3 core owns the field mapping and framing.
class http3_response_stream_sink final : public multiplexed_response_stream_sink_base<http3_response_stream_sink, http3_stream> {
public:
    http3_response_stream_sink(http3_session& session, http3_stream& stream, multiplexed_stream_signal& signal, http_known_method request_method, worker_codecs& codecs, http_response_coding_selection response_coding, const compression_config* compression, const http_cors_policy* cors) noexcept :
        multiplexed_response_stream_sink_base(stream, signal, request_method, codecs, response_coding, compression, cors),
        session_(session) {}

private:
    friend class multiplexed_response_stream_sink_base<http3_response_stream_sink, http3_stream>;

    static constexpr const char* terminated_error_message = "HTTP/3 connection ended during response stream";
    static constexpr const char* sleep_terminated_error_message = "HTTP/3 connection ended during response stream";
    static constexpr const char* reset_error_message = "HTTP/3 response stream reset";
    static constexpr const char* sleep_reset_error_message = "HTTP/3 response stream reset during sleep";

    [[nodiscard]] bool stream_aborted() const noexcept {
        return stream_.aborted();
    }

    void wake_writer() noexcept {
        session_.wake_writer();
    }

    [[nodiscard]] http_response_stream_commit_plan submit_streaming_head(http_response&& response, http_response_trailer_intent trailer_intent) {
        const auto head_result = session_.codec().submit_streaming_response_head(stream_.id(), std::move(response), trailer_intent);
        const auto* submitted_head = std::get_if<http_response_stream_commit_plan>(&head_result);
        if (submitted_head != nullptr) {
            return *submitted_head;
        }
        if (std::get<http_response_head_error>(head_result) == http_response_head_error::closed) {
            throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), reset_error_message);
        }
        throw std::logic_error("HTTP/3 streaming response head submission failed");
    }

    [[nodiscard]] task<http3_data_write_status> write_encoded_data(std::string_view chunk) {
        return write_http3_stream_data(session_, stream_.id(), signal_, chunk);
    }

    void check_encoded_data_write(http3_data_write_status status) {
        if (status == http3_data_write_status::completed) {
            return;
        }
        if (status == http3_data_write_status::terminated) {
            throw inbound_transport_error(signal_.terminal_error(), terminated_error_message);
        }
        throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), reset_error_message);
    }

    void finish_stream_response(const http_response_trailer_section& trailer_section) {
        http_finish_status finished{};
        try {
            finished = session_.codec().finish_response(stream_.id(), trailer_section);
        } catch (...) {
            session_.wake_writer();
            throw;
        }
        session_.wake_writer();
        if (finished == http_finish_status::invalid_message) {
            throw std::invalid_argument("HTTP/3 response ended before its declared Content-Length");
        }
        if (finished != http_finish_status::accepted) {
            throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), reset_error_message);
        }
    }

    http3_session& session_;
};

// One duplex HTTP/3 request stream. The session remains its sole QUIC reader
// and writer; this adapter returns flow credit only after consuming DATA.
class http3_tunnel_transport final : public multiplexed_tunnel_transport_base<http3_tunnel_transport> {
public:
    http3_tunnel_transport(http3_session& session, http3_stream& stream, multiplexed_stream_signal& signal) noexcept :
        multiplexed_tunnel_transport_base(signal),
        session_(session),
        stream_(stream) {}

    // Like read_more(): a cancellation emitted on `slot` wakes the wait and
    // `check` runs before every wait; unread input stays queued.
    template <typename check_type>
    [[nodiscard]] task<std::optional<http_tunnel_input>> read_datagram(check_type check, asio::cancellation_slot slot) {
        const wake_assignment assignment(signal_, slot);
        for (;;) {
            require_live();
            // Reliable input is not starved by a native datagram flood.
            if (auto bytes = stream_.body_queue().take_queued(); !bytes.empty()) {
                session_.wake_writer();
                co_return http_tunnel_input{std::move(bytes), false};
            }
            if (auto payload = stream_.pop_datagram()) {
                co_return http_tunnel_input{std::move(*payload), true};
            }
            if (stream_.request_ended()) {
                co_return std::nullopt;
            }
            check();
            co_await signal_.wait();
        }
    }

    [[nodiscard]] task<bool> write_datagram(std::string_view payload) {
        // The QUIC owner checks the negotiated frame size and current path MTU;
        // invalid_state selects reliable capsule fallback without consuming it.
        multiplexed_stream_signal::output_wait_guard deadline(signal_);
        for (;;) {
            require_live();
            const auto result = session_.submit_datagram(stream_.id(), std::as_bytes(std::span(payload.data(), payload.size())));
            if (result == http3_quic_status::accepted) {
                co_return true;
            }
            if (result == http3_quic_status::invalid_state) {
                co_return false;
            }
            if (result != http3_quic_status::would_block) {
                throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), "HTTP/3 datagram write");
            }
            co_await signal_.wait();
        }
    }

    [[nodiscard]] task<std::error_code> write_bytes(std::string_view bytes, http_stream_end disposition) {
        const auto result = co_await write_http3_stream_data(session_, stream_.id(), signal_, bytes);
        if (result != http3_data_write_status::completed || signal_.stopped() || stream_.aborted()) {
            co_return signal_.terminated() ? signal_.terminal_error() : std::make_error_code(std::errc::connection_reset);
        }
        if (disposition == http_stream_end::end && session_.codec().finish_stream(stream_.id()) != http_finish_status::accepted) {
            co_return std::make_error_code(std::errc::protocol_error);
        }
        session_.wake_writer();
        co_return std::error_code{};
    }

    void abort(bool malformed = false) noexcept {
        session_.reset_stream(stream_.id(), malformed ? http3_error_code::message_error : http3_error_code::request_cancelled);
    }

private:
    friend class multiplexed_tunnel_transport_base<http3_tunnel_transport>;

    void require_live() const {
        if (signal_.stopped() || stream_.aborted()) {
            throw inbound_transport_error(signal_.terminated() ? signal_.terminal_error() : std::make_error_code(std::errc::connection_reset), "HTTP/3 tunnel read");
        }
    }

    template <typename buffer_type>
    [[nodiscard]] bool consume_tunnel_chunk(buffer_type& buffer, inbound_buffer_reservation* reservation) {
        auto& queue = stream_.body_queue();
        const auto chunk = queue.pop();
        if (chunk.empty()) {
            return false;
        }
        if (reservation != nullptr) {
            inbound_append(buffer, *reservation, chunk);
        } else {
            buffer.append(chunk);
        }
        if (queue.release_active()) {
            session_.wake_writer();
        }
        return true;
    }

    [[nodiscard]] bool receive_ended() const noexcept {
        return stream_.request_ended();
    }

    http3_session& session_;
    http3_stream& stream_;
};
}  // namespace
ngtcp2_conn* http3_session::native_connection(ngtcp2_crypto_conn_ref* reference) noexcept {
    return static_cast<http3_session*>(reference->user_data)->connection_->native();
}

http3_session::http3_session(http3_endpoint& endpoint, connection_slot slot, const ngtcp2_pkt_hd& initial, const asio::ip::udp::endpoint& remote, const ngtcp2_cid& original_dcid, std::optional<ngtcp2_cid> retry_scid, std::span<const std::uint8_t> retry_token, connection_lifecycle lifecycle) :
    endpoint_(endpoint),
    services_(endpoint.services()),
    slot_(std::move(slot)),
    connection_lifecycle_(std::move(lifecycle)),
    connection_id_(connection_lifecycle_.connection_id()),
    local_(to_asio_address(connection_lifecycle_.endpoints().local().address()), connection_lifecycle_.endpoints().local().port().value()),
    tls_local_address_(local_.address()),
    remote_(remote),
    path_remote_(remote),
    path_local_(local_),
    path_interface_index_(connection_lifecycle_.interface_index()),
    remote_address_(),
    connection_ids_(),
    datagram_(),
    client_certificate_(),
    inbound_buffers_(*services_.options_.inbound_budget_, services_.options_.server_.max_inbound_buffer_bytes_per_connection_),
    admission_policy_(http_request_admission_policy::server(services_.options_)),
    write_signal_(services_.worker_),
    handler_finished_(services_.worker_),
    streams_(),
    buffered_response_writer_(*this, response_file_io{.worker_ = services_.worker_, .stop_ = services_.stop_token_, .timeout_ = services_.options_.server_.write_timeout_}) {
    assign_peer_address(remote_address_, remote.address());
    auto& quic_context = endpoint.session_config().quic_tls_context_;
    if (!quic_context.has_value()) {
        throw std::logic_error("HTTP/3 listener has no QUIC TLS context");
    }
    tls_.reset(SSL_new(quic_context->native_handle()));
    if (!tls_ || ngtcp2_crypto_ossl_configure_server_session(tls_.get()) != 0) {
        throw std::runtime_error("failed to create the QUIC TLS session");
    }
    bind_tls_local_address(*tls_, tls_local_address_);
    if (const auto callback = services_.options_.tls_client_hello_; callback || tls_certificate_selection_enabled(endpoint.session_config())) {
        client_hello_.emplace(tls_client_hello_observation{.callback_ = callback, .fields_ = {.endpoints_ = connection_lifecycle_.endpoints(), .quic_ = true, .message_ = {}}});
        observe_tls_client_hello(*tls_, *client_hello_);
    }
    connection_reference_.get_conn = native_connection;
    connection_reference_.user_data = this;
    SSL_set_app_data(tls_.get(), &connection_reference_);
    SSL_set_accept_state(tls_.get());
    ngtcp2_crypto_ossl_ctx* crypto = nullptr;
    if (ngtcp2_crypto_ossl_ctx_new(&crypto, tls_.get()) != 0) {
        throw std::runtime_error("failed to create the QUIC crypto context");
    }
    crypto_.reset(crypto);

    ngtcp2_cid source{};
    http3_quic_stateless_reset_token reset_token{};
    if (!make_http3_connection_id(endpoint.secret(), services_.placement_.worker_index_, source) || !make_http3_stateless_reset_token(endpoint.secret(), source, reset_token)) {
        throw std::runtime_error("failed to issue a QUIC connection ID");
    }
    const auto& server = services_.options_.server_;
    const auto handshake_timeout = http3_quic_duration(server.header_completion_timeout_);
    const http3_connection_options http3_options{.max_concurrent_streams_ = static_cast<std::size_t>(http3_max_concurrent_requests), .max_stream_output_bytes_ = http3_stream_output_bytes, .enable_connect_protocol_ = true, .enable_h3_datagram_ = true, .frame_observer_ = services_.options_.http3_frame_ ? +[](void* target, const http3_frame_metadata& metadata) noexcept {
        const auto& self = *static_cast<http3_session*>(target);
        self.services_.options_.http3_frame_(server_observation_access::http3_frame(self.connection_id_, metadata));
    } : nullptr, .field_observer_ = services_.options_.http3_field_ ? +[](void* target, const http3_field_metadata& metadata) noexcept {
        const auto& self = *static_cast<http3_session*>(target);
        self.services_.options_.http3_field_(server_observation_access::http3_field(self.connection_id_, metadata));
    } : nullptr, .observer_context_ = this, .request_target_policy_ = server.request_target_policy_};
    connection_.emplace(http3_quic_connection::server({
        .configure_crypto_callbacks_ = install_http3_quic_server_crypto_callbacks,
        .owner_callbacks_ = {.get_new_connection_id_ = new_connection_id, .remove_connection_id_ = remove_connection_id},
        .source_connection_id_ = to_quic_cid(source),
        .destination_connection_id_ = to_quic_cid(initial.scid),
        .original_destination_connection_id_ = to_quic_cid(original_dcid),
        .retry_source_connection_id_ = retry_scid ? std::optional{to_quic_cid(*retry_scid)} : std::nullopt,
        .retry_token_ = std::as_bytes(retry_token),
        .stateless_reset_token_ = reset_token,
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
    connection_->set_tls_session(crypto_.get());
    configure_http3_server_tls_session(*tls_, *connection_, initial.version, http3_options, endpoint.session_config().http3_->early_data_, tls_resumption_context_);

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
    register_connection_id(source);
    try {
        // Retransmitted client Initials still carry the Initial packet's ID.
        if (ngtcp2_cid_eq(&source, &initial.dcid) == 0) {
            register_connection_id(initial.dcid);
        }
    } catch (...) {
        unregister_connection_ids();
        throw;
    }
}

http3_session::~http3_session() {
    unregister_connection_ids();
    connection_.reset();
    if (tls_) {
        SSL_set_app_data(tls_.get(), nullptr);
    }
}

quic_timestamp http3_session::now() noexcept {
    return http3_quic_now();
}

http3_quic_path http3_session::path(const asio::ip::udp::endpoint& remote) const noexcept {
    return make_quic_path(path_local_, remote, path_interface_index_);
}

void http3_session::register_connection_id(const ngtcp2_cid& cid) {
    const auto key = http3_cid_key::from(cid);
    connection_ids_.push_back(key);
    if (!endpoint_.register_connection_id(key, *this)) {
        connection_ids_.pop_back();
        throw std::runtime_error("QUIC connection ID collision");
    }
}

void http3_session::unregister_connection_ids() noexcept {
    for (const auto& key : connection_ids_) {
        endpoint_.unregister_connection_id(key);
    }
    connection_ids_.clear();
}

bool http3_session::new_connection_id(quic_cid& cid, http3_quic_stateless_reset_token& token, std::size_t size, void* user_data) noexcept {
    auto& self = *static_cast<http3_session*>(user_data);
    if (size != http3_connection_id_length) {
        return false;
    }
    ngtcp2_cid raw_cid{};
    http3_quic_stateless_reset_token reset_token{};
    try {
        for (int attempt = 0; attempt < 4; ++attempt) {
            if (!make_http3_connection_id(self.endpoint_.secret(), self.services_.placement_.worker_index_, raw_cid) || !make_http3_stateless_reset_token(self.endpoint_.secret(), raw_cid, reset_token)) {
                return false;
            }
            const auto key = http3_cid_key::from(raw_cid);
            self.connection_ids_.push_back(key);
            if (self.endpoint_.register_connection_id(key, self)) {
                cid = to_quic_cid(raw_cid);
                token = reset_token;
                return true;
            }
            self.connection_ids_.pop_back();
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

http3_stream* http3_session::find_stream(std::int64_t stream_id) noexcept {
    const auto found = streams_.find(stream_id);
    return found == streams_.end() ? nullptr : found->second.get();
}

void http3_session::wake_writer() noexcept {
    write_signal_.notify();
}

void http3_session::reset_stream(std::int64_t stream_id, http3_error_code error) noexcept {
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

http3_quic_status http3_session::submit_datagram(std::int64_t stream_id, std::span<const std::byte> payload) {
    const auto status = connection_->submit_datagram(stream_id, payload);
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
    stream->store_datagram(event.payload(), services_.options_.server_.max_buffered_body_bytes_);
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
    drain_events(true);
    // Acknowledgements may have freed stream output budget.
    wake_output_waiters();
    wake_writer();
}

void http3_session::drain_events(bool refresh_priorities) noexcept {
    try {
        dispatch_events(refresh_priorities);
    } catch (...) {
        // Only allocation fails here; the connection cannot keep its streams
        // consistent without the event it lost.
        services_.options_.connection_failure_.invoke(remote_address_, std::current_exception());
        connection_->close(http3_error_code::internal_error);
        terminate(std::make_error_code(std::errc::not_enough_memory));
    }
}

void http3_session::dispatch_events(bool refresh_priorities) {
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
    if (refresh_priorities) {
        for (auto& [stream_id, stream] : streams_) {
            if (!stream->aborted() && !stream->handler_done()) {
                if (const auto priority = codec().stream_priority(stream_id)) {
                    stream->set_priority(priority);
                }
            }
        }
    }
    set_inactivity_phase();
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
        client_subject = extract_tls_client_certificate(tls_.get(), client_certificate_);
    }
    served_certificate_.emplace(SSL_get_certificate(tls_.get()));
    base_services_.emplace(services_.capabilities_.make_context_services(services_.stop_token_).with_tls_transport(connection_id_, remote_address_, remote_.port(), tls_connection_transport(client_subject, tls_selected_alpn(*tls_), tls_server_name(*tls_)), *served_certificate_).with_connection_lifecycle(connection_lifecycle_).with_inbound_buffers(inbound_buffers_).with_request_stream(endpoint_.session_config().request_stream_ ? services_.options_.request_stream_ : request_stream_callback_ref{}));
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
    for (auto it = streams_.begin(); it != streams_.end();) {
        const auto stream_id = it->first;
        auto& stream = *it->second;
        ++it;
        if (stream.aborted()) {
            continue;
        }
        if (stream.take_continue_pending() && !stream.request_ended() && !stream.body_failure().has_value()) {
            if (codec().submit_interim_response_head(stream_id, http_interim_response_head(ruvia::http_status::continue_)) != http_submit_status::accepted) {
                reset_stream(stream_id, http3_error_code::internal_error);
                continue;
            }
            wake_writer();
        }
        if (stream.dispatch_pending() && !admit_stream(stream_id)) {
            reset_stream(stream_id, http3_error_code::internal_error);
        }
    }
}

void http3_session::on_request_head(http3_request_head_event& event) {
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
    auto head = std::move(event).take_head();
    const auto connect = head.connect();
    auto [resolution, body_mode] = resolve_multiplexed_stream_route(services_.routes_, endpoint_.session_config().request_stream_, head.method(), head.path(), head.authority(), head.protocol());
    const bool resolved_route = resolution.resolved() != nullptr && !connect;
    const auto expectation_plan = head.expectation_plan(http_unsupported_expectation_policy::reject);
    const bool ended = head.stream_ended();
    auto stream_value = std::make_unique<http3_stream>(std::move(head), std::move(resolution), body_mode, &inbound_buffers_);
    auto& stream = *stream_value;
    stream.set_priority(codec().stream_priority(stream_id));
    streams_.emplace(stream_id, std::move(stream_value));
    // An accepted stream ends the stream-less idle wait (awaiting_stream).
    set_inactivity_phase();
    if (ended) {
        stream.mark_request_ended();
    } else if (!connect) {
        stream.mark_request_body_open(scanner_entry_.last_active_ms());
    }
    // A request that ended with its head, or a replay-unsafe early one, is
    // dispatched with its head.
    const auto plan = plan_multiplexed_request_head(stream, admission_policy_, expectation_plan, resolved_route, stream.head().declared_content_length(), !ended, ended || reject_early_request(stream.head()));
    if (plan.send_continue_) {
        if (!base_services_.has_value()) {
            stream.defer_continue();
        } else {
            if (codec().submit_interim_response_head(stream_id, http_interim_response_head(ruvia::http_status::continue_)) != http_submit_status::accepted) {
                reset_stream(stream_id, http3_error_code::internal_error);
                return;
            }
            wake_writer();
        }
    }
    if (plan.admit_ && !admit_stream(stream_id)) {
        reset_stream(stream_id, http3_error_code::internal_error);
    }
}

void http3_session::on_data(http3_data_event& event) {
    const auto stream_id = event.stream_id();
    // Credit the stream does not keep returns when this scope ends.
    auto credit = std::move(event).take_credit();
    if (credit.valid()) {
        wake_writer();
    }
    auto* stream = find_stream(stream_id);
    // Content nobody will read -- of a stream already answered or abandoned,
    // a failed body, or a buffered body dispatched early -- returns
    // its credit at once. The request borrows a dispatched buffered body, so
    // appending to it would reallocate under that view.
    if (stream == nullptr || stream->aborted() || stream->handler_done() || reject_early_request(stream->head()) || stream->body_failure().has_value() || (stream->body_mode() == request_body_mode::buffered && stream->dispatched())) {
        return;
    }
    stream->note_request_body_progress(scanner_entry_.last_active_ms());
    const auto backlog_limit = services_.options_.server_.max_buffered_body_bytes_;
    if (stream->head().connect()) {
        // Tunnel bytes, as HTTP/2's on_tunnel_data. A CONNECT that no tunnel
        // or WebSocket route accepts has no reader: its bytes are dropped and
        // their credit returns, so its refusal is still answered.
        if (stream->body_mode() == request_body_mode::stream) {
            store_multiplexed_tunnel_bytes(*stream, event.bytes(), std::move(credit), backlog_limit, [this, stream_id]() noexcept {
                reset_stream(stream_id, http3_error_code::request_cancelled);
            });
        }
        return;
    }
    store_multiplexed_request_body_chunk(*stream, event.bytes(), std::move(credit), http_request_body_limit(stream->resolution(), stream->body_mode(), admission_policy_), backlog_limit, [this, stream_id](bool cancelled) noexcept {
        reset_stream(stream_id, cancelled ? http3_error_code::request_cancelled : http3_error_code::internal_error);
    }, [this]() noexcept {
        wake_writer();
    }, [this, stream_id] {
        return admit_stream(stream_id);
    });
}

void http3_session::on_message_end(http3_message_end_event& event) {
    const auto stream_id = event.stream_id();
    auto* stream = find_stream(stream_id);
    if (stream != nullptr && !stream->aborted() && !stream->handler_done() && !event.trailers().empty() && stream->trailers().append_received(std::move(event).take_trailers()).has_value()) {
        // RFC 9114 §4.1.2: a malformed trailer section makes the request
        // malformed.
        reset_stream(stream_id, http3_error_code::message_error);
    }
    on_stream_end(stream_id);
}

void http3_session::on_stream_end(std::int64_t stream_id) {
    auto* stream = find_stream(stream_id);
    if (stream == nullptr || stream->request_ended()) {
        return;
    }
    stream->mark_request_ended();
    if (auto* signal = stream->signal()) {
        signal->wake();
    } else if (!stream->aborted()) {
        if (!stream->dispatch_pending() && stream->body_mode() == request_body_mode::buffered && !stream->body_failure().has_value()) {
            stream->publish_trailers();
        }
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
        stream->mark_aborted();
        if (!stream->dispatched() || stream->handler_done()) {
            reset_stream(stream_id, http3_error_code::request_cancelled);
        }
    }
}

void http3_session::on_stream_close(const http3_stream_closed_event& event) noexcept {
    auto* stream = find_stream(event.stream_id());
    if (stream == nullptr) {
        finish_drain_if_ready();
        return;
    }
    stream->mark_closed();
    if (event.error().has_value()) {
        stream->mark_aborted();
    }
    if (auto* signal = stream->signal()) {
        signal->wake();
    }
    remove_stream_if_done(event.stream_id());
}

void http3_session::wake_output_waiters() noexcept {
    for (auto& [stream_id, stream] : streams_) {
        stream->wake_output_waiter();
    }
}

void http3_session::remove_stream_if_done(std::int64_t stream_id) noexcept {
    const auto found = streams_.find(stream_id);
    if (found == streams_.end()) {
        return;
    }
    auto& stream = *found->second;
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
    streams_.erase(found);
    set_inactivity_phase();
    finish_drain_if_ready();
}

void http3_session::finish_stream_handler(std::int64_t stream_id) noexcept {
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
    scanner_entry_.set_phase(multiplexed_inactivity_phase(base_services_.has_value() && codec().peer_settings().has_value(), base_services_.has_value() && codec().header_block_in_progress(), !streams_.empty() || active_handler_tasks_ != 0, tunnel_streams_ != 0));
}

void http3_session::expire_stream_deadlines(std::int64_t now_ms) noexcept {
    const auto& server = services_.options_.server_;
    for (auto it = streams_.begin(); it != streams_.end();) {
        const auto stream_id = it->first;
        auto& stream = *it->second;
        ++it;
        if (stream.aborted()) {
            continue;
        }
        if (stream.request_body_overdue(now_ms, server.request_body_timeout_, server.body_completion_timeout_)) {
            stream.mark_request_body_closed();
            reset_stream(stream_id, http3_error_code::request_cancelled);
            continue;
        }
        auto* signal = stream.signal();
        if (signal != nullptr && signal->output_wait_expired(now_ms, server.write_timeout_, server.write_completion_timeout_)) {
            reset_stream(stream_id, http3_error_code::request_cancelled);
        }
    }
}

bool http3_session::admit_stream(std::int64_t stream_id) {
    auto* stream = find_stream(stream_id);
    if (stream != nullptr && !base_services_) {
        stream->defer_dispatch();
        return true;
    }
    if (stream == nullptr) {
        return false;
    }
    bool counted = false;
    try {
        if (stream->handler_done()) {
            return false;
        }
        auto* signal = stream->begin_dispatch(services_.worker_, termination_);
        if (signal == nullptr) {
            return false;
        }
        if (stream->aborted()) {
            signal->stop();
        }
        ++active_handler_tasks_;
        counted = true;
        ruvia::async_start(dispatch_one(stream_id), asio::bind_executor(services_.io_.get_executor(), [this, stream_id](std::exception_ptr exception) noexcept {
            if (exception != nullptr) {
                // dispatch_one() contains its failures, so this is a broken invariant. The connection is kept, where HTTP/2 ends its session: this stream's state is restored right below, outside the coroutine.
                services_.options_.connection_failure_.invoke(remote_address_, std::move(exception));
            }
            finish_stream_handler(stream_id);
            --active_handler_tasks_;
            set_inactivity_phase();
            finish_drain_if_ready();
            if (active_handler_tasks_ == 0) {
                handler_finished_.notify();
            }
            wake_writer();
        }));
    } catch (...) {
        if (counted) {
            --active_handler_tasks_;
        }
        stream->mark_handler_done();
        services_.options_.connection_failure_.invoke(remote_address_, std::current_exception());
        return false;
    }
    return true;
}

task<void> http3_session::dispatch_one(std::int64_t stream_id) {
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
        http_request request = head.build_request(stream->body_mode() == request_body_mode::buffered ? stream->buffered_body() : std::string_view{});
        http_response response;
        interim_target target{*this, stream_id};
        http_interim_response_output interim_output(&target, [](void* raw, const http_interim_response_head& interim) {
            auto& output = *static_cast<interim_target*>(raw);
            // RFC 9114 §4.1: any number of 1xx heads may precede the final one.
            if (output.session_.codec().submit_interim_response_head(output.stream_id_, interim) != http_submit_status::accepted) {
                throw std::invalid_argument("HTTP/3 interim response rejected");
            }
            output.session_.wake_writer();
        });
        http_connection_advertisement_output advertisements(this, [](void* raw, std::span<const std::string_view> origins) {
            auto& session = *static_cast<http3_session*>(raw);
            if (session.codec().submit_origin_advertisement(origins) != http_submit_status::accepted) {
                throw std::invalid_argument("HTTP/3 ORIGIN advertisement rejected");
            }
            session.wake_writer();
        }, nullptr);
        const auto expectation_plan = head.expectation_plan(http_unsupported_expectation_policy::reject);
        auto admission_services = *base_services_;
        admission_services.bind_body_state({
            .framing_ = head.connect() || head.stream_ended() ? request_body_framing::none : request_body_framing::multiplexed,
            .content_length_ = head.declared_content_length(),
            .initial_end_stream_ = head.stream_ended(),
        });
        auto reset_request = [this, stream_id](request_reset_code error) {
            const auto* code = std::get_if<http3_error_code>(&error);
            reset_stream(stream_id, code != nullptr ? *code : http3_error_code::request_cancelled);
        };
        request_stream_control stream_control{function_ref<void(request_reset_code)>(reset_request)};
        admission_services.bind_stream_control(stream_control);
        admission_services.bind_early_data(head.early_data());
        admission_services.bind_request_channels({
            .interim_output_ = &interim_output,
            .connection_advertisements_ = &advertisements,
            .priority_update_ = &stream->priority(),
        });
        admission_services.bind_request_trailers(stream->trailers(), &stream->trailers_published());
        auto admission = admit_http_request(
            {
                .request_ = request,
                .resolution_ = stream->resolution(),
                .coding_ = http_response_coding_selection_for(request),
                .expectation_ = &expectation_plan,
                .start_ = request_start,
            },
            admission_policy_, admission_services);
        const auto& request_services = admission.services();
        const auto* resolved = admission.resolved();

        std::optional<body_reader_binding<http3_request_body_reader>> body_reader_storage;
        if (stream->body_mode() == request_body_mode::stream && !head.connect() && !stream->body_failure().has_value()) {
            const bool continue_on_read = expectation_plan == http_server_expectation_plan::send_continue && resolved != nullptr;
            body_reader_storage.emplace(*this, *stream, *signal, continue_on_read ? &interim_output : nullptr);
        }
        auto dispatch_services = request_services;
        if (body_reader_storage) {
            dispatch_services.bind_streaming_request_body(body_reader_storage->facade());
        }
        dispatch_services.bind_lazy_stop_token(signal, &multiplexed_stream_signal::resolve_combined_stop_token);

        const auto reset_dispatch_stream = [this, stream_id](bool cancelled) noexcept {
            reset_stream(stream_id, cancelled ? http3_error_code::request_cancelled : http3_error_code::internal_error);
        };
        const auto finish_upgrade_commit = [this, stream, signal, &admission, &options](http_status_code status, context& context_value) {
            if (!stream->tunnel()) {
                stream->mark_tunnel();
                ++tunnel_streams_;
            }
            stream->mark_response_committed();
            set_inactivity_phase();
            context_access::commit_upgrade(context_value);
            wake_writer();
            admission.tail().record_access(options.access_log_, status);
            return http3_tunnel_transport(*this, *stream, *signal);
        };
        bool body_failure_handled = false;
        if (reject_early_request(head)) {
            body_failure_handled = true;
            admission.tail().disable_response_coding();
            // Replay rejection bypasses application and error handlers alike.
            response.status(ruvia::http_status::too_early);
            response.static_body(static_text{"Replay-unsafe request requires a completed handshake"});
        } else if (const auto& body_failure = stream->body_failure(); body_failure.has_value() && admission.endpoint() != http_request_endpoint::rejection) {
            body_failure_handled = true;
            response = co_await respond_http_request_body_failure(routes, request, *body_failure, request_services, admission.tail());
        } else {
            switch (admission.endpoint()) {
                case http_request_endpoint::rejection:
                    admission.tail().disable_response_coding();
                    response = co_await respond_http_request_rejection(routes, request, *admission.rejection(), request_services);
                    break;
                case http_request_endpoint::tunnel: {
                    auto commit = [this, stream, &finish_upgrade_commit](context& context_value, const http_response& head_response) {
                        if (codec().submit_connect_response_head(stream->id(), head_response) != http_submit_status::accepted) {
                            throw std::invalid_argument("HTTP/3 CONNECT response head rejected");
                        }
                        return finish_upgrade_commit(head_response.status(), context_value);
                    };
                    auto commit_websocket = [this, stream, &request, &finish_upgrade_commit](context& context_value, const websocket_route_endpoint& endpoint, std::span<const http_header_view> headers) -> websocket_upgrade_attempt<http3_tunnel_transport> {
                        const auto validation = codec().validate_websocket_handshake(stream->id(), request, endpoint.handshake_validation());
                        if (const auto* failure = std::get_if<websocket_handshake_error>(&validation)) {
                            return reject_request_stream_websocket(context_value, *failure);
                        }
                        const auto result = codec().submit_websocket_handshake(stream->id(), request, validation, {.supported_subprotocols_ = endpoint.subprotocols(), .response_headers_ = headers, .deflate_ = endpoint.deflate()});
                        const auto* handshake = std::get_if<websocket_extended_connect_negotiation>(&result);
                        if (handshake == nullptr) {
                            throw std::invalid_argument("HTTP/3 WebSocket handshake rejected");
                        }
                        return websocket_upgrade_commit<http3_tunnel_transport>(finish_upgrade_commit(http_status::ok, context_value), handshake->compression(), handshake->subprotocol());
                    };
                    http3_response_stream_sink refusal_sink(*this, *stream, *signal, request.known_method(), *options.codecs_, *admission.tail().coding_policy().selection(), options.compression_ ? &*options.compression_ : nullptr, admission.tail().cors(options));
                    auto buffered = co_await execute_multiplexed_tunnel_endpoint<http3_tunnel_transport>(refusal_sink, routes, request, *resolved, dispatch_services, options, scanner_entry_, inbound_buffers_, admission.udp_tunnel(), admission.tail(), commit, commit_websocket);
                    if (!buffered) {
                        co_return;
                    }
                    response = std::move(*buffered);
                    break;
                }
                case http_request_endpoint::websocket: {
                    const auto& endpoint = *resolved->route().endpoint().websocket();
                    const auto validation = codec().validate_websocket_handshake(stream->id(), request, endpoint.handshake_validation());
                    if (const auto* failure = std::get_if<websocket_handshake_error>(&validation)) {
                        response = co_await respond_websocket_handshake_failure(routes, request, *failure, request_services, admission.tail());
                        break;
                    }
                    auto commit = [this, stream, &request, &validation, &endpoint, &finish_upgrade_commit](context& context_value, std::span<const http_header_view> headers) {
                        const auto result = codec().submit_websocket_handshake(stream->id(), request, validation, {.supported_subprotocols_ = endpoint.subprotocols(), .response_headers_ = headers, .deflate_ = endpoint.deflate()});
                        const auto* handshake = std::get_if<websocket_extended_connect_negotiation>(&result);
                        if (handshake == nullptr) {
                            throw std::invalid_argument("HTTP/3 WebSocket handshake rejected");
                        }
                        return websocket_upgrade_commit<http3_tunnel_transport>(finish_upgrade_commit(http_status::ok, context_value), handshake->compression(), handshake->subprotocol());
                    };
                    auto buffered = co_await execute_websocket_upgrade_session<http3_tunnel_transport>(routes, request, *resolved, dispatch_services, options, scanner_entry_, inbound_buffers_, std::string_view{}, commit);
                    if (!buffered) {
                        co_return;
                    }
                    response = std::move(*buffered);
                    break;
                }
                case http_request_endpoint::response_stream: {
                    // A stream reset or the connection ending stops the
                    // request: context::stop_token() combines it with the
                    // worker's stop.
                    http3_response_stream_sink sink_value(*this, *stream, *signal, request.known_method(), *options.codecs_, *admission.tail().coding_policy().selection(), options.compression_ ? &*options.compression_ : nullptr, admission.tail().cors(options));
                    auto result_value = co_await dispatch_response_stream_with(sink_value, routes, request, *resolved, dispatch_services, [stream]() noexcept {
                        return stream->aborted();
                    });
                    if (complete_multiplexed_response_stream_dispatch(result_value, stream->body_failure().has_value(), options, remote_address_, admission.tail(), response, body_failure_handled, reset_dispatch_stream)) {
                        co_return;
                    }
                    break;
                }
                case http_request_endpoint::buffered:
                    if (resolved == nullptr) {
                        co_await routes.dispatch_buffered_response(request, stream->resolution(), options.document_root_.binding(), dispatch_services, admission.static_file_mode(), response);
                        break;
                    }
                    [[fallthrough]];
                case http_request_endpoint::stream_body: {
                    const auto* const body_failure_ptr = &stream->body_failure();
                    std::exception_ptr dispatch_exception;
                    try {
                        resolved_route_invocation invocation(routes, request, *resolved, dispatch_services);
                        std::exception_ptr route_exception;
                        try {
                            auto route_response = co_await routes.invoke_route(*resolved, invocation.route_context());
                            invocation.complete_response(*resolved, body_failure_ptr, std::move(route_response), response);
                        } catch (...) {
                            route_exception = std::current_exception();
                        }
                        if (route_exception != nullptr) {
                            response = co_await routes.finalize_failure(invocation.route_context(), route_exception);
                        }
                        body_failure_handled = invocation.body_failure_handled(body_failure_ptr);
                    } catch (...) {
                        dispatch_exception = std::current_exception();
                    }
                    if (dispatch_exception != nullptr) {
                        body_failure_handled = body_failure_ptr->has_value();
                        response = co_await routes.respond_exception(request, dispatch_exception, dispatch_services);
                    }
                    break;
                }
            }
        }

        multiplexed_sync_finish_state sync_finish;
        if (!try_finish_multiplexed_buffered_response_sync(stream_id, stream->body_failure(), response, request_services, options, admission.tail(), buffered_response_writer_, reset_dispatch_stream, sync_finish)) {
            co_await finish_multiplexed_buffered_response(stream_id, stream->body_failure(), body_failure_handled, response, request, routes, request_services, options, remote_address_, admission.tail(), buffered_response_writer_, reset_dispatch_stream, std::move(sync_finish));
        }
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
        const auto result = connection_->next_datagram(http3_max_datagram_bytes, now(), datagram_);
        // Writing can close streams (an acknowledged final frame).
        drain_events();
        if (result.status_ == http3_quic_status::accepted && !datagram_.bytes_.empty()) {
            if (datagram_.path_.remote_.port().value() == 0) {
                throw std::logic_error("QUIC output has no valid remote path");
            }
            const auto destination = to_asio_udp_endpoint(datagram_.path_.remote_);
            const auto source = to_asio_udp_endpoint(datagram_.path_.local_);
            const auto interface_index = static_cast<std::uint32_t>(datagram_.path_.user_data_);
#if defined(_WIN32)
            // The acceptor sends it from the listener's socket; a datagram past its
            // bounded queue is lost, as UDP may lose any, and QUIC recovery resends.
            if (!endpoint_.send(destination, datagram_.bytes_, source, interface_index)) {
                connection_lifecycle_.note_write(datagram_.bytes_.size());
            }
#else
            auto error = endpoint_.send(destination, datagram_.bytes_, source, interface_index);
            std::optional<connection_scanner::entry::write_scope> write_stall_clock;
            while (error == asio::error::would_block || error == asio::error::try_again) {
                if (pending_output_wake) {
                    pending_output_wake = false;
                    wake_output_waiters();
                }
                // Only a full socket send buffer stalls the writer; the scanner's
                // write clock bounds it like a blocked TCP write.
                if (!write_stall_clock) {
                    write_stall_clock.emplace(scanner_entry_);
                }
                if (const auto wait_error = co_await endpoint_.wait_writable()) {
                    // The socket closed: the datagram is lost, as UDP may lose any.
                    error = wait_error;
                    break;
                }
                error = endpoint_.send(destination, datagram_.bytes_, source, interface_index);
                if (!error) {
                    scanner_entry_.note_write_progress();
                }
            }
            if (!error) {
                connection_lifecycle_.note_write(datagram_.bytes_.size());
            }
            // Other send errors (an ICMP-reported unreachable peer) lose the datagram
            // too; QUIC recovery and the idle timeout handle the peer.
#endif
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
        const bool scheduled = timer_.schedule(services_.worker_, http3_quic_steady_time(expiry), [this](worker_timer_status outcome) {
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
        const bool scheduled = timer_.schedule(services_.worker_, deadline_after(connection_->close_period()), [this](worker_timer_status outcome) {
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
            http3_quic_datagram close_packet;
            const auto result = connection_->next_datagram(http3_max_datagram_bytes, now(), close_packet);
            if (result.status_ == http3_quic_status::accepted && !close_packet.bytes_.empty()) {
                if (close_packet.path_.remote_.port().value() != 0) {
                    const auto destination = to_asio_udp_endpoint(close_packet.path_.remote_);
                    const auto source = to_asio_udp_endpoint(close_packet.path_.local_);
                    const auto interface_index = static_cast<std::uint32_t>(close_packet.path_.user_data_);
                    if (!endpoint_.send(destination, close_packet.bytes_, source, interface_index)) {
                        connection_lifecycle_.note_write(close_packet.bytes_.size());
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
    for (auto& [stream_id, stream] : streams_) {
        if (auto* signal = stream->signal()) {
            signal->stop();
        }
    }
    wake_writer();
}

void http3_session::request_drain() noexcept {
    // The scanner asks for a drain only when a connection timeout fired; it
    // recorded the close request before invoking this callback.
    drain_timer_.request_timeout();
    begin_drain();
    finish_drain_if_ready();
}

void http3_session::begin_drain() noexcept {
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
    // A final boundary needs no time bound, unless a timeout's drain must
    // still end the connection.
    if (!drain_timer_.needed(termination_.terminated(), codec().drain_final())) {
        return;
    }
    // HTTP/2 waits its fixed bound alone: TCP gives it no probe timeout to cap the wait with.
    const auto round_trip = std::chrono::ceil<std::chrono::milliseconds>(connection_->close_period());
    const auto bound = (std::min)(http3_drain_round_trip_bound, (std::max)(round_trip, std::chrono::milliseconds(1)));
    drain_timer_.arm(services_.worker_, bound, [this]() noexcept {
        drain_timer_expired();
    }, [this]() noexcept {
        close_now();
    });
}

void http3_session::drain_timer_expired() noexcept {
    if (lifecycle_ != lifecycle_type::open || termination_.terminated()) {
        return;
    }
    if (codec().finish_drain() != http_submit_status::accepted) {
        connection_->close(http3_error_code::internal_error);
    }
    drain_timer_.mark_expired();
    // The writer sends the final GOAWAY before the drain may close the
    // connection: its flush re-checks once nothing is left to write.
    wake_writer();
    finish_drain_if_ready();
}

void http3_session::finish_drain_if_ready() noexcept {
    // A CONNECTION_CLOSE written ahead of the queued final GOAWAY would
    // replace it, so the close waits for the writer pass that sends it.
    if (lifecycle_ != lifecycle_type::open || !drain_begun_ || connection_->closed() || !codec().drain_final() || !final_goaway_flushed_) {
        return;
    }
    // Every admitted stream closed -- its response acknowledged -- ends the
    // connection with H3_NO_ERROR (RFC 9114 §5.2). A connection timeout's
    // drain at its bound cancels what is left.
    if ((streams_.empty() && active_handler_tasks_ == 0 && codec().drained()) || drain_timer_.expired()) {
        if (drain_timer_.expired()) {
            terminate(std::make_error_code(std::errc::timed_out));
        }
        connection_->close(http3_error_code::no_error);
        wake_writer();
    }
}

namespace {

[[nodiscard]] bool stream_aborted(http3_session& session, std::int64_t stream_id) noexcept {
    const auto* stream = session.find_stream(stream_id);
    return stream == nullptr || stream->aborted();
}

// Waits until acknowledgements free output budget; false when the stream or
// connection ended first.
[[nodiscard]] task<bool> await_output_budget(http3_session& session, std::int64_t stream_id, multiplexed_stream_signal& signal) {
    std::optional<multiplexed_stream_signal::output_wait_guard> waiting;
    while (session.codec().available_output_bytes(stream_id) == 0) {
        if (!waiting) {
            waiting.emplace(signal);
        }
        if (signal.stopped() || stream_aborted(session, stream_id)) {
            co_return false;
        }
        co_await signal.wait();
    }
    co_return !signal.stopped() && !stream_aborted(session, stream_id);
}

}  // namespace

task<http3_data_write_status> write_http3_stream_data(http3_session& session, std::int64_t stream_id, multiplexed_stream_signal& signal, std::string_view bytes) {
    const multiplexed_stream_signal::output_operation_guard operation(signal);
    while (!bytes.empty()) {
        if (signal.terminated()) {
            co_return http3_data_write_status::terminated;
        }
        if (session.codec().available_output_bytes(stream_id) == 0) {
            if (!(co_await await_output_budget(session, stream_id, signal))) {
                co_return signal.terminated() ? http3_data_write_status::terminated : http3_data_write_status::stream_aborted;
            }
        } else if (signal.stopped() || stream_aborted(session, stream_id)) {
            co_return signal.terminated() ? http3_data_write_status::terminated : http3_data_write_status::stream_aborted;
        }
        const auto submitted = session.codec().submit_data(stream_id, bytes);
        if (submitted.status_ == http_data_submit_status::invalid_message) {
            throw std::length_error("HTTP/3 response exceeds Content-Length");
        }
        if (submitted.status_ == http_data_submit_status::closed) {
            // The stream no longer accepts content: it was reset, or the
            // connection ended.
            co_return signal.terminated() || session.codec().connection_error().has_value() ? http3_data_write_status::terminated : http3_data_write_status::stream_aborted;
        }
        // backpressured keeps the unconsumed suffix for the next budget wait.
        bytes.remove_prefix(submitted.consumed_bytes_);
        session.wake_writer();
    }
    co_return http3_data_write_status::completed;
}

http3_buffered_response_writer::http3_buffered_response_writer(http3_session& session, response_file_io file_io) noexcept :
    session_(session),
    file_io_(std::move(file_io)),
    file_reads_(file_io_.worker_, multiplexed_file_read_slots) {}
bool http3_buffered_response_writer::stream_ended(std::int64_t stream_id) noexcept {
    auto* stream = session_.find_stream(stream_id);
    if (stream == nullptr || stream->aborted()) {
        return true;
    }
    auto* signal = stream->signal();
    return signal != nullptr && signal->stopped();
}

task<multiplexed_buffered_response_write_result> http3_buffered_response_writer::write_file_body(std::int64_t stream_id, multiplexed_stream_signal& signal, response_file_source& source, http_status_code committed_status) {
    for (;;) {
        std::optional<multiplexed_file_read_limiter::slot> slot;
        std::size_t max_bytes = response_file_read_ahead_bytes;
        if (source.file_bytes_pending()) {
            // Read only what the stream may submit: a stream whose peer stopped
            // acknowledging holds neither a read buffer nor a pool task.
            if (!(co_await await_output_budget(session_, stream_id, signal))) {
                co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
            }
            auto acquired = co_await file_reads_.acquire([this, stream_id]() noexcept {
                return stream_ended(stream_id);
            });
            if (!acquired) {
                co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
            }
            slot.emplace(std::move(*acquired));
            if (stream_ended(stream_id)) {
                co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
            }
            const auto budget = session_.codec().available_output_bytes(stream_id);
            if (budget == 0) {
                continue;
            }
            max_bytes = budget;
        }
        const auto chunk = co_await source.next(max_bytes);
        if (chunk.kind() == response_body_chunk::kind_type::failed) {
            // The committed Content-Length can no longer be honoured.
            session_.reset_stream(stream_id, http3_error_code::internal_error);
            co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status, .file_failure_ = *source.failure()};
        }
        if (chunk.kind() == response_body_chunk::kind_type::end) {
            if (stream_ended(stream_id)) {
                co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
            }
            if (session_.codec().finish_stream(stream_id) != http_finish_status::accepted) {
                session_.reset_stream(stream_id, http3_error_code::internal_error);
            }
            session_.wake_writer();
            co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
        }
        const auto status = co_await write_http3_stream_data(session_, stream_id, signal, chunk.bytes());
        source.release_buffer();
        if (status != http3_data_write_status::completed) {
            co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
        }
    }
}

bool http3_buffered_response_writer::try_write_prepared_sync(std::int64_t stream_id, const http_response& response, http_buffered_response_write_plan write_plan, std::optional<std::string_view>& remaining_body, std::optional<http_status_code>& committed_status) {
    if (stream_ended(stream_id)) {
        return true;
    }
    if (!write_plan.body_plan().body_suppressed() && (response.file_body() || response.has_multipart_file_body())) {
        return false;
    }
    const auto head_result = session_.codec().submit_response_head(stream_id, response, std::move(write_plan));
    const auto* submitted_head = std::get_if<http_buffered_response_write_plan>(&head_result);
    if (submitted_head == nullptr) {
        if (std::get<http_response_head_error>(head_result) != http_response_head_error::closed) {
            session_.reset_stream(stream_id, http3_error_code::internal_error);
        }
        return true;
    }
    auto* stream = session_.find_stream(stream_id);
    auto* signal = stream != nullptr ? stream->signal() : nullptr;
    if (stream == nullptr || signal == nullptr) {
        throw std::logic_error("HTTP/3 response written for an undispatched stream");
    }
    stream->mark_response_committed();
    committed_status = submitted_head->body_plan().response_status();
    if (!submitted_head->send_body()) {
        session_.wake_writer();
        return true;
    }
    auto body = response.body();
    if (signal->terminated()) {
        session_.wake_writer();
        return true;
    }
    while (!body.empty()) {
        if (session_.codec().available_output_bytes(stream_id) == 0) {
            session_.wake_writer();
            remaining_body = body;
            return false;
        }
        if (signal->stopped() || stream->aborted()) {
            session_.wake_writer();
            return true;
        }
        const auto submitted = session_.codec().submit_data(stream_id, body);
        if (submitted.status_ == http_data_submit_status::invalid_message) {
            throw std::length_error("HTTP/3 response exceeds Content-Length");
        }
        if (submitted.status_ == http_data_submit_status::closed) {
            session_.wake_writer();
            return true;
        }
        body.remove_prefix(submitted.consumed_bytes_);
        if (submitted.status_ != http_data_submit_status::complete && !body.empty()) {
            session_.wake_writer();
            remaining_body = body;
            return false;
        }
    }
    if (session_.codec().finish_stream(stream_id) != http_finish_status::accepted) {
        session_.reset_stream(stream_id, http3_error_code::internal_error);
    }
    session_.wake_writer();
    return true;
}

task<multiplexed_buffered_response_write_result> http3_buffered_response_writer::finish_remaining_body(std::int64_t stream_id, std::string_view remaining_body, http_status_code committed_status) {
    auto* stream = session_.find_stream(stream_id);
    auto* signal = stream != nullptr ? stream->signal() : nullptr;
    if (stream == nullptr || signal == nullptr) {
        co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
    }
    const auto status = co_await write_http3_stream_data(session_, stream_id, *signal, remaining_body);
    if (status == http3_data_write_status::completed) {
        if (session_.codec().finish_stream(stream_id) != http_finish_status::accepted) {
            session_.reset_stream(stream_id, http3_error_code::internal_error);
        }
        session_.wake_writer();
    }
    co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
}

task<multiplexed_buffered_response_write_result> http3_buffered_response_writer::write(std::int64_t stream_id, const http_response& response, http_buffered_response_write_plan write_plan) {
    if (stream_ended(stream_id)) {
        co_return multiplexed_buffered_response_write_result{};
    }
    std::optional<response_file_source> source;
    // Open and validate the file before the head, without reading it: a file
    // that cannot be served still gets an error response. HEAD and
    // status-suppressed bodies do not transfer a representation.
    if (!write_plan.body_plan().body_suppressed() && (response.file_body() || response.has_multipart_file_body())) {
        if (const auto open_failure = co_await file_reads_.open_file_body(source, response, file_io_, [this, stream_id]() noexcept {
            return stream_ended(stream_id);
        })) {
            co_return *open_failure;
        }
    }

    const auto head_result = session_.codec().submit_response_head(stream_id, response, std::move(write_plan));
    const auto* submitted_head = std::get_if<http_buffered_response_write_plan>(&head_result);
    if (submitted_head == nullptr) {
        if (std::get<http_response_head_error>(head_result) != http_response_head_error::closed) {
            // Invalid final metadata cannot leave the peer's request waiting
            // for a response the head submission rejected.
            session_.reset_stream(stream_id, http3_error_code::internal_error);
        }
        co_return multiplexed_buffered_response_write_result{};
    }
    auto* stream = session_.find_stream(stream_id);
    auto* signal = stream != nullptr ? stream->signal() : nullptr;
    if (stream == nullptr || signal == nullptr) {
        throw std::logic_error("HTTP/3 response written for an undispatched stream");
    }
    stream->mark_response_committed();
    session_.wake_writer();
    const auto committed_status = submitted_head->body_plan().response_status();
    if (!submitted_head->send_body()) {
        co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
    }
    if (source) {
        co_return co_await write_file_body(stream_id, *signal, *source, committed_status);
    }
    const auto status = co_await write_http3_stream_data(session_, stream_id, *signal, response.body());
    if (status == http3_data_write_status::completed) {
        if (session_.codec().finish_stream(stream_id) != http_finish_status::accepted) {
            session_.reset_stream(stream_id, http3_error_code::internal_error);
        }
        session_.wake_writer();
    }
    co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
}

}  // namespace ruvia::detail
