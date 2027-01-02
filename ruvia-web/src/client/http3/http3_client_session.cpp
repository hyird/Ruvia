#include "client/http3/http3_client_internal.h"

#ifdef RUVIA_ENABLE_HTTP3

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
#include <vector>

#include <asio/buffer.hpp>
#include <asio/error.hpp>
#include <asio/ip/udp.hpp>
#include <asio/socket_base.hpp>
#include <ngtcp2/ngtcp2.h>
#include <openssl/ssl.h>

#include "client/exchange/http_client_execution.h"
#include "client/exchange/http_client_multiplexed.h"
#include "client/exchange/http_client_request_storage.h"
#include "client/http3/http3_client_stream.h"
#include "client/pool/http_client_pool.h"
#include "client/response/http_client_response_state.h"
#include "context/inline_storage.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/byte_view.h"
#include "ruvia/crypto.h"
#include "ruvia/detail/http_multiplexed_stream_access.h"
#include "ruvia/http3_connection.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_message.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response_body.h"
#include "ruvia/http_status.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "transport/asio_ip_endpoint.h"
#include "transport/quic/http3_datagram_queue.h"
#include "transport/quic/http3_quic_connection.h"
#include "transport/quic/http3_quic_driver.h"
#include "transport/quic/http3_quic_tls.h"

namespace ruvia::detail {
namespace {

quic_cid random_cid() {
    std::array<std::byte, 18> raw{};
    if (!fill_random_bytes(raw)) {
        throw client_failure_exception(make_error_code(http_client_errc::tls_failed), "QUIC connection ID generation failed");
    }
    return quic_cid(raw);
}

bool new_cid(quic_cid& cid, http3_quic_stateless_reset_token& token, std::size_t size, void*) noexcept {
    std::array<std::byte, quic_max_cid_bytes> raw{};
    if (size == 0 || size > raw.size() || !fill_random_bytes(std::span<std::byte>(raw.data(), size)) || !fill_random_bytes(token)) {
        return false;
    }
    cid = quic_cid(byte_view(raw.data(), size));
    return true;
}

}  // namespace

void require_http3_accepted(http_submit_status status) {
    if (status != http_submit_status::accepted) {
        throw client_failure_exception(make_error_code(http_client_errc::protocol_error), "HTTP/3 stream operation rejected");
    }
}

void require_http3_accepted(http_finish_status status) {
    if (status == http_finish_status::invalid_message) {
        throw client_failure_exception(make_error_code(http_client_errc::invalid_request), "HTTP/3 stream operation rejected");
    }
    if (status != http_finish_status::accepted) {
        throw client_failure_exception(make_error_code(http_client_errc::protocol_error), "HTTP/3 stream operation rejected");
    }
}

http3_client_stream::http3_client_stream(http3_client_connection::session& owner, http_client_response_state& response, const client_exchange_deadline_tracker& deadlines) :
    multiplexed_client_stream(response, deadlines),
    owner_(owner) {
    owner_.streams_.attach(*this);
}

http3_client_stream::~http3_client_stream() {
    if (!done_) {
        owner_.reset_stream(*this);
    }
    owner_.streams_.detach(*this);
    if (id_) {
        owner_.wake_unassigned();
    }
    owner_.changed_.notify();
    if (owner_.race_signal_) {
        owner_.race_signal_->notify();
    }
    if (owner_.draining_ && owner_.streams_.empty() && owner_.open_) {
        owner_.close();
    }
}

http3_client_connection::session::session(http_client_pool& pool, http3_client_connection* owner_connection, http3_client_tls& shared_tls, const http3_client_route& route, std::size_t index) :
    pool_(pool),
    owner_connection_(owner_connection),
    shared_tls_(shared_tls),
    route_(route),
    index_(index),
    connect_slots_(1, pool.worker()),
    changed_(pool.worker()),
    writer_(pool.worker()),
    endpoint_host_(),
    receive_buffers_{std::vector<std::byte>(), std::vector<std::byte>()},
    socket_{},
    old_socket_{},
    packet_bytes_(pool.config().http3_.max_datagram_bytes_.value()),
    close_packet_bytes_(pool.config().http3_.max_datagram_bytes_.value()) {
    if (!shared_tls_.ticket_cb_installed_) {
        SSL_CTX_sess_set_new_cb(shared_tls_.context_.native_handle(), save_ticket);
        shared_tls_.ticket_cb_installed_ = true;
    }
}

http3_client_connection::session::~session() {
    quic_.reset();
}

void http3_client_connection::session::unlink_owner_idle() noexcept {
    if (owner_connection_ != nullptr) {
        owner_connection_->unlink_idle();
    }
}

void http3_client_connection::session::wake_unassigned() noexcept {
    streams_.waiting_.for_each([](http3_client_stream& item) noexcept {
        item.signal_.notify();
    });
}

void http3_client_connection::session::wake_all_streams() noexcept {
    streams_.for_each([](http3_client_stream& item) noexcept {
        item.signal_.notify();
    });
}

int http3_client_connection::session::save_ticket(SSL* tls, SSL_SESSION* ticket) noexcept {
    auto* const connection = http3_quic_tls_session::bound_connection(*tls);
    if (connection == nullptr || SSL_get_verify_result(tls) != X509_V_OK) {
        return 0;
    }
    auto& self = *static_cast<session*>(connection->callback_context());
    http3_client_tls::ticket* entry = nullptr;
    try {
        entry = &self.shared_tls_.store(self.route_);
    } catch (...) {
        return 0;
    }
    const auto size = connection->encode_early_transport_parameters(std::as_writable_bytes(std::span(entry->params_)));
    if (!size) {
        entry->session_.reset();
        entry->params_size_ = 0;
        return 0;
    }
    auto* saved = SSL_SESSION_dup(ticket);
    if (saved == nullptr) {
        entry->session_.reset();
        entry->params_size_ = 0;
        return 0;
    }
    entry->session_.reset(saved);
    entry->endpoint_ = self.remote_;
    entry->params_size_ = *size;
    entry->settings_valid_ = false;
    if (const auto settings = connection->http3().peer_settings()) {
        entry->settings_ = *settings;
        entry->settings_valid_ = true;
    }
    return 0;
}

http3_quic_path http3_client_connection::session::path(const asio::ip::udp::endpoint& local, const asio::ip::udp::endpoint& remote) const noexcept {
    return make_quic_path(local, remote);
}

void http3_client_connection::session::capture_connection_info(http_client_response_state& response, bool reused) const {
    capture_http_client_connection_info(response, connection_id_, peer_ip_, remote_.port(), connect_duration_, tls_duration_, reused);
}

void http3_client_connection::session::wake() noexcept {
    changed_.notify();
    writer_.notify();
    wake_all_streams();
}

void http3_client_connection::session::close(std::error_code code) noexcept {
    // A failed dial can own a socket before open_ is published. Shutdown
    // must also reach unassigned streams waiting for a previous dial to retire.
    if (!open_ && !connecting_ && (!socket_ || !socket_->is_open()) && code != http_client_errc::closing) {
        return;
    }
    unlink_owner_idle();
    open_ = false;
    if (connecting_ && !connect_error_) {
        connect_error_ = code;
    }
    armed_expiry_ = UINT64_MAX;
    expiry_.cancel();
    std::error_code ignored;
    if (socket_) {
        socket_->close(ignored);
    }
    if (old_socket_) {
        old_socket_->close(ignored);
    }
    if (code == make_error_code(http_client_errc::closing)) {
        streams_.waiting_.for_each([code](http3_client_stream& item) noexcept {
            if (item.response_.informational_active()) {
                item.response_.request_informational_stop();
            }
            if (!item.error_) {
                item.error_ = code;
            }
        });
    }
    streams_.active_.for_each([this, code](http3_client_stream& item) noexcept {
        item.response_.request_informational_stop();
        if (code != make_error_code(http_client_errc::closing) && !item.response_.informational_active()) {
            const auto* output = item.response_.output();
            if ((item.done_ && (!output || output->ended_ || output->stopped_ || item.request_end_flushed())) || item.retry_) {
                return;
            }
        }
        if (!item.failed()) {
            item.error_ = code;
            if (code == http_client_errc::io_error) {
                item.connection_lost_ = true;
                item.response_.attempt().response_started_ = http_multiplex_progress_access::receiving_headers(quic_->http3(), *item.id_);
            }
        }
    });
    // Wake the driver, not the queued producer. Exchange retirement stops
    // output after publishing the failure, even before stream admission.
    wake();
    if (race_signal_) {
        race_signal_->notify();
    }
}

void http3_client_connection::session::release_work(std::size_t& count) noexcept {
    --count;
    changed_.notify();
    if (race_signal_) {
        race_signal_->notify();
    }
    if (count == 0) {
        pool_.connection_retired();
    }
}

void http3_client_connection::session::fail_io() noexcept {
    if (!open_) {
        return;
    }
    // A TLS callback may already have captured the original exception.
    if (!failure_) {
        failure_ = std::current_exception();
    }
    if (const auto code = http_client_failure_code(failure_)) {
        close(*code);
        return;
    }
    // A codec or allocation failure is not a lost socket.
    streams_.for_each([this](http3_client_stream& item) noexcept {
        if (!item.failed() && !item.done_ && !item.retry_) {
            item.failure_ = failure_;
        }
    });
    close();
}

void http3_client_connection::session::check(http3_client_stream& item) {
    if (item.failure_) {
        std::rethrow_exception(item.failure_);
    }
    if (item.error_) {
        throw client_failure_exception(*item.error_, http_client_error_message(*item.error_));
    }
    if (item.response_.flags_.abandoned_) {
        throw client_failure_exception(std::make_error_code(std::errc::operation_canceled), "HTTP/3 response abandoned");
    }
    if (item.deadlines_.active_deadline().expired()) {
        item.timeout();
        throw client_failure_exception(std::make_error_code(std::errc::timed_out), "HTTP/3 operation timed out");
    }
    if (retired_) {
        throw client_failure_exception(make_error_code(http_client_errc::closing), "HTTP/3 client stopped");
    }
}

void http3_client_connection::session::check_connect_state(const operation_deadline& bound, const stop_token& stop, const bool* abandoned) {
    if (failure_) {
        std::rethrow_exception(failure_);
    }
    if (connect_error_) {
        throw client_failure_exception(*connect_error_, http_client_error_message(*connect_error_));
    }
    if (abandoned != nullptr && *abandoned) {
        throw client_failure_exception(std::make_error_code(std::errc::operation_canceled), "HTTP/3 response abandoned");
    }
    if (stop.stop_requested()) {
        throw client_failure_exception(std::make_error_code(std::errc::operation_canceled), "HTTP/3 connect cancelled");
    }
    if (bound.expired()) {
        throw client_failure_exception(std::make_error_code(std::errc::timed_out), "HTTP/3 operation timed out");
    }
    if (retired_) {
        throw client_failure_exception(make_error_code(http_client_errc::closing), "HTTP/3 client stopped");
    }
}

void http3_client_stream::timeout() noexcept {
    const auto error = std::make_error_code(std::errc::timed_out);
    if (peer_stalled(owner_.input_packets_)) {
        owner_.close(error);
    } else {
        owner_.cancel(*this, error);
    }
}

void http3_client_stream::abandon(bool malformed) noexcept {
    owner_.cancel(*this, std::make_error_code(std::errc::operation_canceled), malformed ? http3_error_code::message_error : http3_error_code::request_cancelled);
}

void http3_client_stream::fail_closed(http3_error_code error) noexcept {
    error_ = error == http3_error_code::message_error ? make_error_code(http_client_errc::protocol_error) : make_error_code(http_client_errc::io_error);
}

void http3_client_connection::session::reset_transport() noexcept {
    quic_.reset();
    tls_.reset();
    old_socket_.reset();
    old_local_ = {};
    socket_.reset();
    failure_ = nullptr;
    connect_error_.reset();
    draining_ = false;
    early_started_ = false;
    early_rejected_ = false;
}

void http3_client_connection::session::reset_stream(http3_client_stream& item, http3_error_code code) noexcept {
    if (!quic_ || !item.id_ || item.connection_generation_ != generation_ || item.retry_ || std::exchange(item.reset_requested_, true)) {
        return;
    }
    quic_->reset_stream(*item.id_, code);
    writer_.notify();
}

void http3_client_connection::session::cancel(http3_client_stream& item, std::error_code code, http3_error_code reset_code) noexcept {
    if (item.failed()) {
        return;
    }
    item.error_ = code;
    reset_stream(item, reset_code);
    item.response_.request_informational_stop();
    changed_.notify();
    item.signal_.notify();
}

void http3_client_stream::fail(std::exception_ptr failure, client_stream_failure source) noexcept {
    failure_ = std::move(failure);
    owner_.reset_stream(*this, source == client_stream_failure::response ? http3_error_code::message_error : http3_error_code::request_cancelled);
    response_.request_informational_stop();
    owner_.changed_.notify();
    signal_.notify();
}

void http3_client_stream::wake_writer() noexcept {
    if (connection_generation_ == owner_.generation_) {
        owner_.writer_.notify();
    }
}

void http3_client_connection::session::submit_request_head(http3_client_stream& item, const http_client_request_storage& request, std::string_view alt_used) {
    client_prepared_request_scratch scratch;
    const auto* upload = item.response_.upload();
    const auto head = pool_.policy().prepare_request(request, upload ? &upload->config_ : nullptr, scratch, alt_used);
    auto& connection = *quic_;
    if (item.websocket_) {
        require_http3_accepted(connection.submit_websocket_request_head(*item.id_, item.websocket_->negotiation_, head.scheme_, *head.authority_, head.target_, head.headers_, head.field_source_));
    } else {
        require_http3_accepted(connection.submit_request_head(*item.id_, head));
    }
}

void http3_client_stream::receive(http_stream_informational_head_event& event) {
    if (!retry_425_) {
        multiplexed_client_stream::receive(event);
    }
}

void http3_client_stream::receive(http_stream_response_head_event& event) {
    const auto status = event.head().received_status().status();
    if (early_ && status == http_status::too_early) {
        retry_425_ = true;
        return;
    }
    // RFC 7838 §6 applies even when a rejected WebSocket handshake never publishes a head.
    if (alternative_ && status == http_status::misdirected_request) {
        owner_.pool_.remove_alt_svc(response_.exchange_control()->request_->route(), *alternative_);
    }
    if (!response_.head_.connection_info_.reused_) {
        response_.head_.connection_info_.tls_duration_ = owner_.tls_duration_;
    }
    multiplexed_client_stream::receive(event);
    if (auto* tunnel = response_.accepted_tunnel()) {
        const auto settings = owner_.quic_->http3().peer_settings();
        tunnel->http3_native_datagrams_ = settings && settings->h3_datagram_;
    }
}

void http3_client_stream::receive(http_stream_data_event& event) {
    owner_.pool_.wire_counters().received_ += event.bytes().size();
    if (retry_425_) {
        return;
    }
    if (response_.attempt().suppress_http3_data_) {
        read_progress();
        return;
    }
    multiplexed_client_stream::receive(event);
}

void http3_client_stream::receive(http_stream_message_end_event& event) {
    if (retry_425_) {
        retry_ = client_attempt_status::unprocessed;
        done_ = true;
        deadlines_.on_receive_complete();
        schedule();
        return;
    }
    multiplexed_client_stream::receive(event);
    if (auto* upload = response_.upload(); upload && !upload->output_.ended_ && !request_end_submitted()) {
        upload->output_.stop();
    }
}

void http3_client_stream::receive(const http_stream_tunnel_end_event& event) {
    multiplexed_client_stream::receive(event);
    const auto& output = response_.accepted_tunnel()->output_;
    if (websocket_ && stop_sending_error_ == http3_error_code::no_error) {
        complete_websocket();
    } else if (output.ended_ || output.stopped_ || request_end_flushed()) {
        done_ = true;
    }
}

void http3_client_stream::receive(const http3_transport_action_event& event) {
    if (event.origin() == http3_transport_action_origin::peer && event.action() == http3_transport_action::stop_sending) {
        stop_sending_error_ = event.error();
        if (websocket_ && response_.tunnel_receive_ended() && stop_sending_error_ == http3_error_code::no_error) {
            complete_websocket();
        } else if (auto* output = response_.output(); output && (!request_end_flushed() || stop_sending_error_ != http3_error_code::no_error)) {
            output->stop();
        }
    } else if (!done_ && !retry_) {
        fail_closed(event.error());
    }
}

void http3_client_stream::receive(const http_stream_request_unprocessed_event&) {
    retry_ = client_attempt_status::unprocessed;
}

void http3_client_stream::receive(const http_stream_closed_event<http3_error_code>& event) {
    const auto code = event.error();
    const bool clean = code == http3_error_code::no_error;
    if (!clean && output_ == output_phase::finishing) {
        fail_closed(code);
    } else if (websocket_ && response_.tunnel_receive_ended() && clean) {
        complete_websocket();
    } else if (!done_ && !retry_) {
        fail_closed(code);
    } else if (auto* output = response_.output(); output && done_ && (!request_end_flushed() || !clean)) {
        output->stop();
    }
}

void http3_client_stream::receive(http3_datagram_event& event) {
    auto* const tunnel = response_.accepted_tunnel();
    if (!tunnel || !tunnel->http3_datagrams_) {
        return;
    }
    auto& datagrams = *tunnel->http3_datagrams_;
    const auto bytes = event.bytes().size();
    http_client_in_flight_reservation reservation(&response_.memory_domain());
    if (!datagrams.can_push(bytes, owner_.pool_.config().max_response_bytes_) || !reservation.try_resize_to(bytes)) {
        return;
    }
    datagrams.push(std::move(reservation), std::move(event).take_text());
    read_progress();
    response_.body_signal_.notify();
}

http3_client_stream* http3_client_connection::session::writable_stream(http_stream_id id) noexcept {
    auto* item = streams_.active_.find(id);
    return item && !item->failed() && !item->retry_ && !item->stop_sending_error_ ? item : nullptr;
}

void http3_client_stream::packet_sent(const http3_quic_output_access::packet_write& write) {
    if (write.data_bytes_ != 0) {
        write_progress();
    }
    if (write.fin_) {
        output_ = output_phase::finished;
        if (response_.tunnel_receive_ended()) {
            done_ = true;
        }
    } else if (output_ == output_phase::flushing && owner_.quic_->http3().output_flushed(*id_)) {
        output_ = output_phase::idle;
    } else {
        return;
    }
    signal_.notify();
}

void http3_client_connection::session::dispatch_http3_progress() noexcept {
    if (!quic_) {
        return;
    }
    auto& connection = *quic_;
    const auto progress = connection.peek_progress();
    if (progress.wake_all_) {
        wake_all_streams();
    } else {
        for (const auto stream_id : progress.dirty_streams_) {
            if (auto* const item = streams_.active_.find(stream_id)) {
                item->signal_.notify();
            }
        }
    }
    connection.clear_progress();
}

void http3_client_connection::session::consume_events() {
    if (early_started_ && !early_rejected_ && quic_->early_data_rejected()) {
        early_rejected_ = true;
        if (quic_->reject_early_data() != http3_quic_status::accepted) {
            throw client_failure_exception(make_error_code(http_client_errc::protocol_error), "HTTP/3 early-data reset failed");
        }
        // QUIC rolls back the stream ID space. Remove every rejected ID
        // before any woken request can allocate it again on the new codec.
        streams_.active_.for_each([this](http3_client_stream& item) noexcept {
            if (item.early_) {
                streams_.revoke(item);
                item.retry_ = client_attempt_status::unprocessed;
            }
        });
        wake_unassigned();
    }
    while (auto event = quic_->next_event()) {
        if (dispatch_client_response(streams_.active_, *event)) {
            continue;
        }
        if (const auto* action = event->transport_action()) {
            dispatch_client_stream_event(streams_.active_, *action);
        } else if (auto* datagram = event->datagram()) {
            dispatch_client_stream_event(streams_.active_, *datagram);
        } else if (event->goaway()) {
            draining_ = true;
            unlink_owner_idle();
            if (streams_.empty() && !connecting_) {
                close();
            } else {
                wake_unassigned();
            }
        } else if (auto* origins = event->origin_advertisement()) {
            pool_.advertisements().retain(index_, http_protocol_version::http3, std::move(*origins));
        }
    }
    dispatch_http3_progress();
    if (auto* entry = shared_tls_.find(route_); entry != nullptr && entry->session_) {
        if (const auto settings = quic_->http3().peer_settings()) {
            entry->settings_ = *settings;
            entry->settings_valid_ = true;
        }
    }
}

void http3_client_connection::session::check_quic(http3_quic_status status) {
    if (status != http3_quic_status::accepted && status != http3_quic_status::would_block) {
        unlink_owner_idle();
        if (quic_->transport_error() == (NGTCP2_CRYPTO_ERROR | SSL_AD_NO_APPLICATION_PROTOCOL)) {
            throw client_failure_exception(make_error_code(http_client_errc::protocol_unavailable), "peer did not negotiate HTTP/3");
        }
        throw client_failure_exception(tls_ && SSL_get_verify_result(&tls_->native()) != X509_V_OK ? make_error_code(http_client_errc::tls_failed) : make_error_code(http_client_errc::io_error), "QUIC connection failed");
    }
}

void http3_client_connection::session::step_quic(http3_quic_status status) {
    consume_events();
    if (status == http3_quic_status::transport_error || status == http3_quic_status::application_error) {
        send_close_packet();
    }
    check_quic(status);
    // Drain codec events even on a blocked write, but an empty output poll
    // is not a new opportunity for migration or stream admission.
    if (status == http3_quic_status::accepted) {
        changed_.notify();
        if (!streams_.waiting_.empty()) {
            wake_unassigned();
        }
    }
}

void http3_client_connection::session::send_close_packet() noexcept {
    if (!quic_ || !socket_ || !socket_->is_open()) {
        return;
    }
    try {
        const auto close_result = quic_->next_datagram(std::span(close_packet_bytes_), http3_quic_now());
        if (close_result.status_ == http3_quic_status::accepted && close_result.written_bytes_ != 0) {
            if (to_asio_udp_endpoint(close_result.path_.remote_) == remote_) {
                const auto payload = std::span(close_packet_bytes_.data(), close_result.written_bytes_);
                std::error_code error;
                (void)socket_->send(asio::buffer(payload), 0, error);
            }
        }
    } catch (...) {
    }
}

task<void> http3_client_connection::session::receive(asio::ip::udp::socket& socket, asio::ip::udp::endpoint local, std::vector<std::byte>& bytes) {
    try {
        while (open_ && socket.is_open()) {
            asio::ip::udp::endpoint remote;
            const auto result = co_await async_asio<std::size_t>([&](auto handler) {
                socket.async_receive_from(asio::buffer(bytes), remote, std::move(handler));
            });
            if (!open_ || !socket.is_open()) {
                break;
            }
            if (result.code()) {
                if (http3_ignorable_receive_error(result.code())) {
                    continue;
                }
                throw client_failure_exception(make_error_code(http_client_errc::io_error), error_code_text(result.code()));
            }
            ++input_packets_;
            const auto received = quic_->receive_datagram(path(local, remote), 0, std::span(bytes.data(), result.value()), http3_quic_now());
            step_quic(received.status_);
            writer_.notify();
        }
    } catch (...) {
        fail_io();
    }
    release_work(io_tasks_);
}

void http3_client_connection::session::arm_expiry() {
    const auto time = quic_->expiry();
    if (expiry_.registered() && time == armed_expiry_) {
        return;
    }
    expiry_.cancel();
    armed_expiry_ = time;
    if (time == UINT64_MAX) {
        return;
    }
    const bool scheduled = expiry_.schedule(pool_.worker(), http3_quic_steady_time(time), [this](worker_timer_status outcome) noexcept {
        armed_expiry_ = UINT64_MAX;
        if (outcome == worker_timer_status::expired) {
            writer_.notify();
        } else {
            close(make_error_code(http_client_errc::closing));
        }
    });
    if (!scheduled) {
        close(make_error_code(http_client_errc::closing));
    }
}

task<void> http3_client_connection::session::write_packets() {
    try {
        while (open_) {
            if (quic_->expiry() <= http3_quic_now()) {
                const auto expired = quic_->expire_timers(http3_quic_now());
                step_quic(expired.status_);
            }
            std::size_t burst = 0;
            for (; open_ && burst != 32; ++burst) {
                // Retain no stream pointer across UDP backpressure: a reset
                // can retire a stream and a 0-RTT rollback can reuse its ID.
                const bool rejected_before_send = early_rejected_;
                http3_quic_output_access::packet_write write{this, [](void* context, http_stream_id id) noexcept {
                    if (auto* item = static_cast<session*>(context)->writable_stream(id)) {
                        item->fail_closed(http3_error_code::request_cancelled);
                        item->signal_.notify();
                    }
                }};
                const auto result = http3_quic_output_access::next_datagram(*quic_, std::span(packet_bytes_), http3_quic_now(), &write);
                step_quic(result.status_);
                if (result.status_ == http3_quic_status::would_block) {
                    if (write.datagram_released_) {
                        changed_.notify();
                    }
                    break;
                }
                // Both sockets are connected to this peer, including during
                // local migration. Darwin rejects sendto on a connected socket.
                if (to_asio_udp_endpoint(result.path_.remote_) != remote_) {
                    throw client_failure_exception(make_error_code(http_client_errc::protocol_error), "invalid QUIC output path");
                }
                const bool old_path = old_local_.port() != 0 && to_asio_udp_endpoint(result.path_.local_) == old_local_;
                auto* output = old_path ? old_socket_.get() : socket_.get();
                const auto payload = asio::buffer(packet_bytes_.data(), result.written_bytes_);
                // Send and publish the handoff on the same worker turn. A peer
                // can reset the stream as soon as the kernel accepts this packet.
                std::error_code error = asio::error::operation_aborted;
                while (output && output->is_open()) {
                    (void)output->send(payload, 0, error);
                    if (error != asio::error::would_block && error != asio::error::try_again) {
                        break;
                    }
                    sending_socket_ = output;
                    const auto ready = co_await async_asio([output](auto handler) {
                        output->async_wait(asio::socket_base::wait_write, std::move(handler));
                    });
                    sending_socket_ = nullptr;
                    changed_.notify();
                    if (ready.code() || !open_ || rejected_before_send != early_rejected_) {
                        error = ready.code();
                        break;
                    }
                }
                if (!open_) {
                    break;
                }
                if (error && output == socket_.get()) {
                    throw client_failure_exception(make_error_code(http_client_errc::io_error), error_code_text(error));
                }
                if (write.stream_ && rejected_before_send == early_rejected_) {
                    if (error) {
                        write.rejected_(this, *write.stream_);
                    } else if (auto* item = writable_stream(*write.stream_)) {
                        item->packet_sent(write);
                    }
                }
            }
            if (!open_) {
                break;
            }
            arm_expiry();
            if (!open_) {
                break;
            }
            if (burst == 32) {
                co_await yield(pool_.worker());
            } else {
                co_await writer_.wait();
            }
        }
    } catch (...) {
        sending_socket_ = nullptr;
        fail_io();
    }
    release_work(io_tasks_);
}

task<void> http3_client_connection::session::drain_and_reset_previous(const operation_deadline& acquire_bound, stop_token stop, const bool* abandoned) {
    // A completed wire stream can still own a suspended upload or callback.
    // Never reuse its ID or replace its codec until the driver detaches.
    bool worker_stopping = false;
    worker_timer_registration drain_timer;
    if (!streams_.active_.empty() || io_tasks_ != 0 || borrowed_operations_ != 0) {
        if (const auto deadline = acquire_bound.deadline()) {
            worker_stopping = !drain_timer.schedule(pool_.worker(), *deadline, [this, &worker_stopping](worker_timer_status outcome) noexcept {
                worker_stopping = outcome == worker_timer_status::cancelled;
                changed_.notify();
            });
        }
    }
    const auto check_wait = [&] {
        if ((abandoned && *abandoned) || stop.stop_requested()) {
            throw client_failure_exception(std::make_error_code(std::errc::operation_canceled), "HTTP/3 connection drain wait cancelled");
        }
        if (acquire_bound.expired()) {
            throw client_failure_exception(std::make_error_code(std::errc::timed_out), "HTTP/3 connection drain wait timed out");
        }
        if (retired_ || worker_stopping) {
            throw client_failure_exception(make_error_code(http_client_errc::closing), "HTTP/3 client stopped");
        }
    };
    while (!streams_.active_.empty()) {
        check_wait();
        co_await changed_.wait();
    }
    close(make_error_code(http_client_errc::io_error));
    // A migration can still be retiring its old socket after both I/O loops exit.
    while (io_tasks_ != 0 || borrowed_operations_ != 0) {
        check_wait();
        co_await changed_.wait();
    }
    reset_transport();
}

void http3_client_connection::session::build_quic_and_tls_session(std::string_view host, bool allow_early, const operation_deadline& connect_bound) {
    endpoint_host_.assign(host);
    const auto connect_started = std::chrono::steady_clock::now();
    if (!connect_endpoint_) {
        throw std::logic_error("HTTP/3 connect requires a selected resolver endpoint");
    }
    const auto resolved_peer_ip = to_ip_address(connect_endpoint_->address()).normalized_ipv4();
    if (pool_.config().address_validator_ && !(*pool_.config().address_validator_)(resolved_peer_ip, port_number(connect_endpoint_->port()))) {
        throw client_failure_exception(make_error_code(http_client_errc::resolve_failed), "HTTP/3 dial address rejected");
    }
    remote_ = *connect_endpoint_;
    socket_ = std::make_unique<asio::ip::udp::socket>(pool_.io_context());
    socket_->open(remote_.protocol());
    socket_->connect(remote_);
    socket_->non_blocking(true);
    peer_ip_ = resolved_peer_ip;
    local_ = socket_->local_endpoint();
    connect_duration_ = std::chrono::steady_clock::now() - connect_started;
    tls_started_at_ = std::chrono::steady_clock::now();
    tls_duration_ = {};
    quic_.reset();
    tls_.reset();
    try {
        tls_.emplace(http3_quic_tls_session::client(*shared_tls_.context_.native_handle(), route_.server_name_));
    } catch (const std::runtime_error&) {
        throw client_failure_exception(make_error_code(http_client_errc::tls_failed), "HTTP/3 TLS setup failed");
    }
    auto* const ticket = shared_tls_.find(route_);
    if (ticket != nullptr && ticket->session_) {
        std::unique_ptr<SSL_SESSION, free_http3_tls_ticket> restored(SSL_SESSION_dup(ticket->session_.get()));
        if (!restored || SSL_set_session(&tls_->native(), restored.get()) != 1) {
            ticket->session_.reset();
        }
    }
    const auto& config = pool_.config();
    http3_quic_owner_callbacks owner_callbacks{.get_new_connection_id_ = new_cid};
    owner_callbacks.handshake_completed_ = [](void* target) noexcept {
        auto& owner = *static_cast<session*>(target);
        owner.tls_duration_ = std::chrono::steady_clock::now() - owner.tls_started_at_;
        if (owner.early_started_ && SSL_get_early_data_status(&owner.tls_->native()) != SSL_EARLY_DATA_ACCEPTED) {
            try {
                return owner.quic_->reject_early_data() == http3_quic_status::accepted;
            } catch (...) {
                owner.failure_ = std::current_exception();
                return false;
            }
        }
        return true;
    };
    handshake_confirmed_ = false;
    owner_callbacks.handshake_confirmed_ = [](void* target) noexcept {
        auto& owner = *static_cast<session*>(target);
        owner.handshake_confirmed_ = true;
        owner.changed_.notify();
        return true;
    };
    const auto receive_window = (std::max)(std::uint64_t{64 * 1024}, (std::min)(std::uint64_t{16 * 1024 * 1024}, static_cast<std::uint64_t>(config.max_response_bytes_)));
    const auto remaining = connect_bound.remaining();
    const auto handshake_timeout = remaining ? std::optional{(std::max)(http3_quic_duration(timeout_duration(*remaining)), std::chrono::nanoseconds{1})} : std::nullopt;
    // Pool idle eviction is enforced by idle_timer_ once all streams close,
    // and dead-peer active streams retire the connection on stream timeout
    // when no packets arrived; do not clamp QUIC max_idle_timeout to the
    // pool idle timeout, which can be shorter than slow in-flight requests.
    const http3_quic_client_options options{
        .transport_ = {
            .configure_crypto_callbacks_ = install_http3_quic_client_crypto_callbacks,
            .owner_callbacks_ = owner_callbacks,
            .source_connection_id_ = random_cid(),
            .destination_connection_id_ = random_cid(),
            .initial_path_ = path(local_, remote_),
            .initial_timestamp_ = http3_quic_now(),
            .handshake_timeout_ = handshake_timeout,
            .idle_timeout_ = std::nullopt,
            .initial_max_data_ = receive_window,
            .initial_max_stream_data_ = 64 * 1024,
            .max_udp_payload_size_ = config.http3_.max_datagram_bytes_.value(),
            .callback_context_ = this,
        },
        .http3_ = {
            .settings_ = {
                .max_concurrent_streams_ = config.http3_.max_concurrent_streams_.value(),
                .max_stream_output_bytes_ = config.http3_.max_stream_output_bytes_.value(),
                .enable_h3_datagram_ = true,
                .request_target_policy_ = config.request_target_policy_,
            },
            .receive_origin_advertisements_ = config.advertisements_.receive_origins_,
        },
    };
    quic_.emplace(http3_quic_connection::client(options));
    tls_->bind(*quic_);
    if (allow_early && config.http3_.enable_early_data_ && ticket != nullptr && ticket->session_ && ticket->params_size_ != 0 && ticket->settings_valid_ && SSL_SESSION_get_max_early_data(ticket->session_.get()) != 0) {
        if (SSL_set_quic_tls_early_data_enabled(&tls_->native(), 1) != 1) {
            throw client_failure_exception(make_error_code(http_client_errc::tls_failed), "cannot enable QUIC early data");
        }
        early_started_ = quic_->start_early_http3(std::as_bytes(std::span(ticket->params_.data(), ticket->params_size_)), ticket->settings_) == http3_quic_status::accepted;
    }
    next_nonzero_id(generation_);
    connection_id_ = pool_.next_connection_id();
    requests_ = 0;
    open_ = true;
}

task<void> http3_client_connection::session::start_io_and_await_ready(const operation_deadline& connect_bound, stop_token stop, const bool* abandoned) {
    active_receive_buffer_ = 0;
    receive_buffers_[0].resize(http3_max_udp_payload_bytes);
    ++io_tasks_;
    try {
        pool_.tasks().spawn(receive(*socket_, local_, receive_buffers_[0]));
    } catch (...) {
        --io_tasks_;
        throw;
    }
    ++io_tasks_;
    try {
        pool_.tasks().spawn(write_packets());
    } catch (...) {
        --io_tasks_;
        close();
        throw;
    }
    while (!quic_->handshake_completed() && !early_started_) {
        check_connect_state(connect_bound, stop, abandoned);
        co_await changed_.wait();
    }
    if (!early_started_) {
        while (!quic_->http3_started()) {
            check_connect_state(connect_bound, stop, abandoned);
            check_quic(quic_->start_http3());
            if (!quic_->http3_started()) {
                co_await changed_.wait();
            }
        }
    }
    writer_.notify();
}

task<void> http3_client_connection::session::ensure_connected(std::string_view host, bool allow_early, http3_client_stream& item, stop_token stop) {
    auto& deadlines = item.deadlines_;
    const auto* abandoned = &item.response_.flags_.abandoned_;
    auto slot = co_await connect_slots_.acquire({.timeout_ = deadlines.active_deadline().timeout(), .stop_token_ = stop});
    if (!slot.has_value()) {
        throw_http_client_wait_failure(slot.status(), "HTTP/3 connection admission");
    }
    if (*abandoned) {
        throw client_failure_exception(std::make_error_code(std::errc::operation_canceled), "HTTP/3 response abandoned");
    }
    if (stop.stop_requested()) {
        throw client_failure_exception(std::make_error_code(std::errc::operation_canceled), "HTTP/3 connect cancelled");
    }
    if (retired_) {
        throw client_failure_exception(make_error_code(http_client_errc::closing), "HTTP/3 client stopped");
    }
    if (usable()) {
        co_return;
    }
    const auto wake_connect = [this]() noexcept {
        changed_.notify();
    };
    worker_cancellation_registration stop_guard(pool_.worker(), stop, wake_connect);
    co_await drain_and_reset_previous(deadlines.active_deadline(), stop, abandoned);
    co_await connect_handshake(host, allow_early, deadlines.begin_connect(), stop, abandoned);
    deadlines.begin_acquire();
}

task<void> http3_client_connection::session::connect_handshake(std::string_view host, bool allow_early, const operation_deadline& connect_bound, stop_token stop, const bool* abandoned) {
    connecting_ = true;
    struct connect_attempt final {
        session& owner_;
        bool completed_{false};
        ~connect_attempt() {
            owner_.connecting_ = false;
            if (!completed_) {
                owner_.close();
            }
        }
    } attempt{*this};
    check_connect_state(connect_bound, stop, abandoned);
    worker_timer_registration timer;
    if (const auto deadline = connect_bound.deadline()) {
        if (!timer.schedule(pool_.worker(), *deadline, [this](worker_timer_status outcome) noexcept {
            close(outcome == worker_timer_status::expired ? std::make_error_code(std::errc::timed_out) : make_error_code(http_client_errc::closing));
        })) {
            throw_http_client_wait_failure(wait_status::worker_stopping, "HTTP/3 connect");
        }
    }
    build_quic_and_tls_session(host, allow_early, connect_bound);
    co_await start_io_and_await_ready(connect_bound, stop, abandoned);
    // Cancellation or close can win the same wake as handshake completion.
    check_connect_state(connect_bound, stop, abandoned);
    attempt.completed_ = true;
}

task<bool> http3_client_stream::flush_output(http_stream_end end) {
    // A write finishes at local UDP handoff. ACKs only release the codec's
    // retransmission storage; waiting for one can race a peer reset.
    output_ = http_stream_ends(end) ? output_phase::finishing : output_phase::flushing;
    owner_.writer_.notify();
    const auto* output = response_.output();
    while (output_ == output_phase::flushing || output_ == output_phase::finishing) {
        owner_.check(*this);
        if (!owner_.open_ || retry_ || stop_sending_error_ || (output && output->stopped_)) {
            co_return false;
        }
        co_await signal_.wait();
    }
    const auto* upload = response_.upload();
    co_return !upload || !upload->abandoned_;
}

bool http3_client_stream::release_content() noexcept {
    return owner_.quic_->release_request_content(*id_) != http_request_content_release_status::closed;
}

task<bool> http3_client_stream::send_body(std::string_view bytes) {
    const auto* output = response_.output();
    const auto stopped = [this, output]() noexcept {
        // A completed early response survives peer disconnect. Its buffered
        // request body must not wait for credit from the retired I/O loops.
        return !owner_.open_ || retry_ || stop_sending_error_ || (output && output->stopped_);
    };
    begin_write();
    auto& quic = *owner_.quic_;
    while (!bytes.empty()) {
        owner_.check(*this);
        if (stopped()) {
            end_write();
            co_return false;
        }
        const auto sent = quic.submit_data(*id_, bytes);
        if (sent.status_ == http_data_submit_status::invalid_message) {
            throw client_failure_exception(make_error_code(http_client_errc::invalid_request), "HTTP/3 stream operation rejected");
        }
        if (sent.status_ == http_data_submit_status::closed) {
            if (!output && done_) {
                end_write();
                co_return false;
            }
            throw client_failure_exception(make_error_code(http_client_errc::protocol_error), "HTTP/3 stream operation rejected");
        }
        bytes.remove_prefix(sent.consumed_bytes_);
        owner_.pool_.wire_counters().sent_ += sent.consumed_bytes_;
        if (!bytes.empty()) {
            if (sent.consumed_bytes_ != 0) {
                owner_.writer_.notify();
            }
            co_await signal_.wait();
        }
    }
    const bool flushed = co_await flush_output(http_stream_end::keep_open);
    end_write();
    co_return flushed;
}

task<bool> http3_client_stream::finish_upload() {
    if (response_.tunnel() != nullptr) {
        require_http3_accepted(owner_.quic_->finish_stream(*id_));
    } else if (const auto* upload = response_.upload(); upload && !upload->trailers_.empty()) {
        const inline_http_header_views trailers(upload->trailers_);
        require_http3_accepted(owner_.quic_->finish_request(*id_, trailers.view()));
    } else {
        require_http3_accepted(owner_.quic_->finish_request(*id_));
    }
    begin_write();
    const bool flushed = co_await flush_output(http_stream_end::end_stream);
    end_write();
    co_return flushed;
}

}  // namespace ruvia::detail

#endif
