#include "http3_client_internal.h"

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
#include <asio/ip/udp.hpp>
#include <openssl/ssl.h>

#include "http3_datagram_queue.h"
#include "http3_quic_driver.h"
#include "http_client_multiplexed.h"
#include "http_client_pool.h"
#include "http_client_request_storage.h"
#include "http_client_response_state.h"
#include "http_multiplexed_stream_access.h"
#include "inline_storage.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/asio_ip_endpoint.h"
#include "ruvia/byte_view.h"
#include "ruvia/crypto.h"
#include "ruvia/http3_connection.h"
#include "ruvia/http3_quic_connection.h"
#include "ruvia/http3_quic_tls.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_message.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response_body.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_timer.h"
#include "tls.h"

namespace ruvia::detail {
namespace {

quic_cid random_cid() {
    std::array<std::byte, 18> raw{};
    if (!fill_random_bytes(raw)) {
        throw http_client_error(make_error_code(http_client_errc::tls_failed), "QUIC connection ID generation failed");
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
        throw http_client_error(make_error_code(http_client_errc::protocol_error), "HTTP/3 stream operation rejected");
    }
}

void require_http3_accepted(http_finish_status status) {
    if (status == http_finish_status::invalid_message) {
        throw http_client_error(make_error_code(http_client_errc::invalid_request), "HTTP/3 stream operation rejected");
    }
    if (status != http_finish_status::accepted) {
        throw http_client_error(make_error_code(http_client_errc::protocol_error), "HTTP/3 stream operation rejected");
    }
}

http3_client_connection::session::stream::stream(session& owner, http_client_response_state& response, client_exchange_deadline_tracker deadlines) :
    owner_(owner),
    response_(response),
    deadlines_(deadlines),
    signal_(owner.pool_.worker()),
    input_mark_(owner.input_packets_) {}

void http3_client_connection::session::stream::reset_for_retry() noexcept {
    timer_.cancel();
    input_mark_ = owner_.input_packets_;
    done_ = false;
    early_ = false;
    retry_ = false;
    retry_425_ = false;
    rejected_ = false;
    reset_requested_ = false;
    write_stopped_ = false;
    request_end_submitted_ = false;
    request_end_flushed_ = false;
    stop_sending_error_.reset();
    error_.reset();
    failure_ = nullptr;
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
    active_streams_(),
    endpoint_host_(),
    receive_buffers_{std::vector<std::byte>(), std::vector<std::byte>()},
    socket_{},
    old_socket_{},
    packet_bytes_(pool.config().http3_.max_datagram_bytes_),
    close_packet_bytes_(pool.config().http3_.max_datagram_bytes_) {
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

void http3_client_connection::session::link_unassigned(stream& item) noexcept {
    if (unassigned_.contains(item)) {
        return;
    }
    unlink_owner_idle();
    unassigned_.push_back(item);
}

void http3_client_connection::session::unlink_unassigned(stream& item) noexcept {
    if (unassigned_.contains(item)) {
        unassigned_.erase(item);
    }
}

void http3_client_connection::session::wake_unassigned() noexcept {
    unassigned_.for_each([](stream& item) noexcept {
        item.signal_.notify();
    });
}

void http3_client_connection::session::link_fin_flush(stream& item) noexcept {
    if (fin_flush_.contains(item) || item.request_end_flushed_) {
        return;
    }
    fin_flush_.push_back(item);
}

void http3_client_connection::session::unlink_fin_flush(stream& item) noexcept {
    if (fin_flush_.contains(item)) {
        fin_flush_.erase(item);
    }
}

void http3_client_connection::session::bind_stream_id(stream& item, http_stream_id id) {
    unlink_unassigned(item);
    item.id_ = id;
    (void)active_streams_.try_emplace(id, item);
}

void http3_client_connection::session::release_stream_id(stream& item) noexcept {
    unlink_fin_flush(item);
    if (item.id_) {
        if (auto* const active = active_streams_.find(*item.id_); active == &item) {
            (void)active_streams_.erase(*item.id_);
        }
        item.id_.reset();
    }
    link_unassigned(item);
    wake_unassigned();
    changed_.notify();
}

void http3_client_connection::session::unregister_stream(stream& item) noexcept {
    unlink_unassigned(item);
    unlink_fin_flush(item);
    if (item.id_) {
        if (auto* const active = active_streams_.find(*item.id_); active == &item) {
            (void)active_streams_.erase(*item.id_);
        }
        item.id_.reset();
        if (!unassigned_.empty()) {
            wake_unassigned();
        }
    }
}

void http3_client_connection::session::wake_all_streams() noexcept {
    wake_unassigned();
    active_streams_.for_each([](stream& item) noexcept {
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
    unlink_owner_idle();
    open_ = false;
    if (connecting_ && !connect_error_) {
        connect_error_ = code;
    }
    armed_expiry_ = UINT64_MAX;
    expiry_.cancel();
    idle_timer_.cancel();
    std::error_code ignored;
    if (socket_) {
        socket_->close(ignored);
    }
    if (old_socket_) {
        old_socket_->close(ignored);
    }
    if (code == make_error_code(http_client_errc::closing)) {
        unassigned_.for_each([code](stream& item) noexcept {
            if (item.response_.informational_active()) {
                item.response_.request_informational_stop();
            }
            if (!item.error_) {
                item.error_ = code;
            }
        });
    }
    active_streams_.for_each([code](stream& item) noexcept {
        item.response_.request_informational_stop();
        if (code != make_error_code(http_client_errc::closing)) {
            const auto* output = item.response_.output();
            if ((item.done_ && (!output || output->ended_ || output->stopped_ || item.request_end_flushed_)) || item.retry_) {
                return;
            }
        }
        if (!item.error_) {
            item.error_ = code;
        }
        if (auto* output = item.response_.output()) {
            output->stop();
        }
    });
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

void http3_client_connection::session::begin_idle() noexcept {
    if (!open_ || !has_no_streams() || migrating_ || draining_) {
        return;
    }
    if (owner_connection_ != nullptr && owner_connection_->fresh_) {
        close();
        return;
    }
    arm_http_client_idle(
        pool_,
        idle_timer_,
        owner_connection_ != nullptr ? &owner_connection_->idle_node_ : nullptr,
        owner_connection_ != nullptr && owner_connection_->users_ == 0 && owner_connection_->idle(),
        http_client_idle_kind::multiplexed,
        [this]() noexcept {
        if (has_no_streams()) {
            close();
        }
    },
        [this]() noexcept {
        close();
    });
}

void http3_client_connection::session::check(stream& item) {
    if (item.failure_) {
        std::rethrow_exception(item.failure_);
    }
    if (item.error_) {
        throw http_client_error(*item.error_, http_client_error_message(*item.error_));
    }
    if (item.response_.flags_.abandoned_) {
        throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP/3 response abandoned");
    }
    if (item.deadlines_.active_deadline().expired()) {
        if (multiplexed_client_peer_stalled(input_packets_, item.input_mark_)) {
            close(std::make_error_code(std::errc::timed_out));
        }
        throw http_client_error(std::make_error_code(std::errc::timed_out), "HTTP/3 operation timed out");
    }
    if (retired_) {
        throw http_client_error(make_error_code(http_client_errc::closing), "HTTP/3 client stopped");
    }
}

void http3_client_connection::session::check_connect_state(const operation_deadline& bound, const stop_token& stop, const bool* abandoned) {
    if (failure_) {
        std::rethrow_exception(failure_);
    }
    if (connect_error_) {
        throw http_client_error(*connect_error_, http_client_error_message(*connect_error_));
    }
    if (abandoned != nullptr && *abandoned) {
        throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP/3 response abandoned");
    }
    if (stop.stop_requested()) {
        throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP/3 connect cancelled");
    }
    if (bound.expired()) {
        throw http_client_error(std::make_error_code(std::errc::timed_out), "HTTP/3 operation timed out");
    }
    if (retired_) {
        throw http_client_error(make_error_code(http_client_errc::closing), "HTTP/3 client stopped");
    }
}

void http3_client_connection::session::handle_stream_timeout(stream& item) noexcept {
    handle_multiplexed_client_stream_timeout(
        input_packets_,
        item.input_mark_,
        [this]() noexcept {
        close(std::make_error_code(std::errc::timed_out));
    },
        [this, &item]() noexcept {
        cancel(item, std::make_error_code(std::errc::timed_out));
    });
}

void http3_client_connection::session::schedule(stream& item) {
    item.timer_.schedule_with_retry(
        pool_.worker(),
        item.deadlines_,
        &item,
        +[](void* target) noexcept {
        auto& target_item = *static_cast<stream*>(target);
        target_item.owner_.handle_stream_timeout(target_item);
    },
        +[](void* target, std::exception_ptr failure) noexcept {
        auto& target_item = *static_cast<stream*>(target);
        target_item.owner_.fail_stream(target_item, std::move(failure), http3_error_code::request_cancelled);
    });
}

void http3_client_connection::session::fail_closed_stream(stream& item, http3_error_code error) noexcept {
    item.error_ = error == http3_error_code::message_error ? make_error_code(http_client_errc::protocol_error) : make_error_code(http_client_errc::io_error);
    if (auto* output = item.response_.output()) {
        output->stop();
    }
}

void http3_client_connection::session::reset_transport() noexcept {
    quic_.reset();
    tls_.reset();
    old_socket_.reset();
    socket_.reset();
}

void http3_client_connection::session::read_progress(stream& item) {
    if (item.done_) {
        item.deadlines_.on_receive_complete();
    } else {
        item.deadlines_.on_read_progress(item.response_.read_inactivity_suppressed());
    }
    schedule(item);
}

void http3_client_connection::session::reset_stream(stream& item, http3_error_code code) noexcept {
    const auto* ex = item.response_.exchange_control();
    if (!quic_ || !item.id_ || ex == nullptr || ex->connection_generation_ != generation_ || item.rejected_ || (item.early_ && early_rejected_) || std::exchange(item.reset_requested_, true)) {
        return;
    }
    quic_->reset_stream(*item.id_, code);
    writer_.notify();
}

void http3_client_connection::session::cancel(stream& item, std::error_code code, http3_error_code reset_code) noexcept {
    item.error_ = code;
    reset_stream(item, reset_code);
    item.response_.request_informational_stop();
    if (auto* output = item.response_.output()) {
        output->stop();
    }
    changed_.notify();
    writer_.notify();
    item.signal_.notify();
}

void http3_client_connection::session::fail_stream(stream& item, std::exception_ptr failure, http3_error_code reset_code) noexcept {
    item.failure_ = std::move(failure);
    reset_stream(item, reset_code);
    item.response_.request_informational_stop();
    changed_.notify();
    item.signal_.notify();
}

void http3_client_connection::session::release(http_client_response_state& response) noexcept {
    if (!response.release_data_credit()) {
        return;
    }
    const auto* ex = response.exchange_control();
    if (quic_ && ex != nullptr && ex->connection_generation_ == generation_) {
        writer_.notify();
        if (auto* item = active_streams_.find(ex->stream_id_); item != nullptr && &item->response_ == &response) {
            try {
                read_progress(*item);
            } catch (...) {
                fail_stream(*item, std::current_exception(), http3_error_code::request_cancelled);
            }
        }
    }
}

void http3_client_connection::session::submit_request_head(stream& item, const http_client_request_storage& request, std::string_view alt_used) {
    client_prepared_request_scratch scratch;
    const auto head = pool_.policy().prepare_request(request, item.response_, scratch, alt_used);
    auto& connection = quic_->http3();
    if (item.websocket_) {
        require_http3_accepted(connection.submit_websocket_request_head(*item.id_, item.websocket_->negotiation_, head.scheme_, *head.authority_, head.target_, head.headers_, head.field_source_));
    } else {
        require_http3_accepted(connection.submit_request_head(*item.id_, head));
    }
}

template <typename event_type>
void http3_client_connection::session::consume_event(event_type& value) {
    auto* item = active_streams_.find(value.stream_id());
    if (!item || item->failed()) {
        return;
    }
    try {
        consume_stream_event(*item, value);
    } catch (...) {
        fail_stream(*item, std::current_exception(), http3_error_code::message_error);
        return;
    }
    item->signal_.notify();
}

void http3_client_connection::session::consume_stream_event(stream& item, http_stream_informational_head_event& value) {
    if (item.retry_425_) {
        return;
    }
    const auto content_signal = value.request_content_signal();
    item.response_.retain_informational(std::move(value).take_head(), content_signal);
    queue_multiplexed_client_informational(
        pool_.tasks(),
        item.response_,
        item.deadlines_,
        item.deadlines_.active_deadline(),
        borrowed_operations_,
        multiplexed_client_informational_callbacks{
            .owner_ = this,
            .stream_id_ = *item.id_,
            .release_ = +[](void* owner) noexcept {
        auto& self = *static_cast<session*>(owner);
        self.release_work(self.borrowed_operations_);
    },
            .settle_ = +[](void* owner, http_stream_id stream_id, http_client_response_state& response, std::exception_ptr& failure) noexcept {
        auto& self = *static_cast<session*>(owner);
        auto* current = self.active_streams_.find(stream_id);
        if (current != nullptr && &current->response_ != &response) {
            current = nullptr;
        }
        settle_multiplexed_client_informational_stream(
            current,
            response,
            current != nullptr && current->failed(),
            current != nullptr && current->retry_,
            failure,
            [&self](stream& target) {
            self.read_progress(target);
        },
            [&self, &response](stream& target, const std::exception_ptr& err) noexcept {
            self.fail_stream(target, err, http3_error_code::request_cancelled);
            if (auto* output = response.output()) {
                output->stop();
            }
        },
            [](stream& target) noexcept {
            target.signal_.notify();
        });
    },
        });
    if (!item.failure_) {
        read_progress(item);
    }
}

void http3_client_connection::session::consume_stream_event(stream& item, http_stream_response_head_event& value) {
    if (item.retry_425_) {
        return;
    }
    auto& response = item.response_;
    if (value.head().received_status().value() == 425 && item.early_) {
        item.retry_425_ = true;
        return;
    }
    if (!response.head_.connection_info_.reused_) {
        response.head_.connection_info_.tls_duration_ = tls_duration_;
    }
    publish_multiplexed_client_final_head(
        response,
        value,
        {
            .policy_ = pool_.policy(),
            .deadlines_ = item.deadlines_,
            .websocket_ = item.websocket_,
            .origin_target_ = item.origin_ ? std::optional(item.target_) : std::nullopt,
            .protocol_version_ = http_protocol_version::http3,
            .websocket_error_message_ = "invalid HTTP/3 WebSocket handshake response",
        });
    if (auto* const tunnel = response.accepted_tunnel()) {
        const auto settings = quic_->http3().peer_settings();
        tunnel->http3_native_datagrams_ = settings && settings->h3_datagram_;
    }
    schedule(item);
}

void http3_client_connection::session::consume_stream_event(stream& item, http_stream_data_event& value) {
    auto& response = item.response_;
    const auto byte_count = value.bytes().size();
    auto credit = std::move(value).take_credit();
    pool_.wire_counters().received_ += byte_count;
    if (item.retry_425_) {
        return;
    }
    const auto& body_plan = response.head_.response_body_plan_;
    const bool suppressed = body_plan && (body_plan->body_suppressed() || body_plan->content_semantics() != http_response_content_semantics::with_content);
    if (suppressed && !response.accepted_tunnel()) {
        read_progress(item);
        return;
    }
    dispatch_multiplexed_client_data(
        response,
        item.deadlines_,
        value,
        std::move(credit),
        pool_.config().max_response_bytes_,
        [this, &item] {
        read_progress(item);
    },
        [this, &item] {
        schedule(item);
    },
        [] {
        throw http_client_error(make_error_code(http_client_errc::response_too_large), "HTTP/3 response exceeds byte budget");
    });
}

void http3_client_connection::session::consume_stream_event(stream& item, http_stream_message_end_event& value) {
    auto& response = item.response_;
    if (item.retry_425_) {
        item.retry_ = true;
        item.done_ = true;
        item.deadlines_.on_receive_complete();
    } else {
        finish_multiplexed_client_body(response, item.deadlines_, value);
        if (auto* upload = response.upload(); upload && !upload->output_.ended_ && !item.request_end_submitted_) {
            upload->output_.stop();
        }
        item.done_ = true;
    }
    schedule(item);
    response.body_signal_.notify();
}

void http3_client_connection::session::consume_stream_event(stream& item, const http_stream_tunnel_end_event&) {
    auto& response = item.response_;
    auto* const tunnel = response.accepted_tunnel();
    if (!tunnel) {
        throw http_client_error(make_error_code(http_client_errc::protocol_error), "unexpected HTTP/3 tunnel end");
    }
    tunnel->receive_ended_ = true;
    if (item.websocket_ && item.write_stopped_ && item.stop_sending_error_ == http3_error_code::no_error) {
        item.done_ = true;
        complete_client_websocket_tunnel(response);
    } else if (tunnel->output_.ended_ || tunnel->output_.stopped_ || item.request_end_flushed_) {
        item.done_ = true;
    }
    item.deadlines_.on_receive_complete();
    schedule(item);
    response.body_signal_.notify();
}

void http3_client_connection::session::consume_stream_event(stream& item, const http3_transport_action_event& value) {
    auto& response = item.response_;
    if (value.origin() == http3_transport_action_origin::local) {
        if (!item.done_ && !item.retry_) {
            fail_closed_stream(item, value.error());
        }
    } else if (value.action() == http3_transport_action::stop_sending) {
        item.write_stopped_ = true;
        item.stop_sending_error_ = value.error();
        if (item.websocket_ && response.tunnel_receive_ended() && value.error() == http3_error_code::no_error) {
            item.done_ = true;
            complete_client_websocket_tunnel(response);
        } else if (auto* output = response.output(); output && (!item.request_end_submitted_ || value.error() != http3_error_code::no_error)) {
            output->stop();
        }
    } else if (!item.done_ && !item.retry_) {
        fail_closed_stream(item, value.error());
    }
}

void http3_client_connection::session::consume_stream_event(stream& item, const http_stream_request_unprocessed_event&) {
    item.rejected_ = true;
    auto& response = item.response_;
    if (response.flags_.head_ready_ || (!draining_ && response.has_output())) {
        fail_closed_stream(item, http3_error_code::request_rejected);
        return;
    }
    item.retry_ = true;
    item.error_.reset();
    if (auto* output = response.output()) {
        output->stop();
    }
}

void http3_client_connection::session::consume_stream_event(stream& item, const http_stream_closed_event& value) {
    auto& response = item.response_;
    const auto code = value.try_http3_error().value_or(http3_error_code::no_error);
    const bool failed = code != http3_error_code::no_error;
    if (!failed && item.request_end_submitted_) {
        item.request_end_flushed_ = true;
        unlink_fin_flush(item);
        if (response.tunnel_receive_ended()) {
            item.done_ = true;
        }
    }
    if (failed && item.request_end_submitted_ && !item.request_end_flushed_) {
        fail_closed_stream(item, code);
    } else if (item.websocket_ && response.tunnel_receive_ended() && !failed) {
        item.done_ = true;
        complete_client_websocket_tunnel(response);
    } else if (!item.done_ && !item.retry_) {
        fail_closed_stream(item, code);
    } else if (auto* output = response.output(); output && item.done_ && (!item.request_end_flushed_ || failed)) {
        output->stop();
    }
}

void http3_client_connection::session::consume_stream_event(stream& item, http3_datagram_event& value) {
    auto& response = item.response_;
    auto* const tunnel = response.accepted_tunnel();
    if (!tunnel || !tunnel->http3_datagrams_) {
        return;
    }
    auto& datagrams = *tunnel->http3_datagrams_;
    const auto bytes = value.bytes().size();
    http_client_in_flight_reservation reservation(&response.memory_domain());
    if (!datagrams.can_push(bytes, pool_.config().max_response_bytes_) || !reservation.try_resize_to(bytes)) {
        return;
    }
    datagrams.push(std::move(reservation), std::move(value).take_text());
    read_progress(item);
    response.body_signal_.notify();
}

void http3_client_connection::session::check_pending_fin_flushes() noexcept {
    if (fin_flush_.empty() || !quic_) {
        return;
    }
    fin_flush_.for_each([this](stream& item) noexcept {
        if (!item.id_.has_value() || item.request_end_flushed_ || item.failed() || item.retry_ || item.write_stopped_) {
            unlink_fin_flush(item);
        } else if (!packet_pending_ && quic_->http3().output_flushed(*item.id_)) {
            item.request_end_flushed_ = true;
            unlink_fin_flush(item);
            if (item.response_.tunnel_receive_ended()) {
                item.done_ = true;
                item.signal_.notify();
            }
        }
    });
}

void http3_client_connection::session::dispatch_http3_progress() noexcept {
    if (!quic_) {
        return;
    }
    auto& h3 = quic_->http3();
    const auto progress = http_multiplex_progress_access::peek(h3);
    if (progress.wake_all_) {
        wake_all_streams();
    } else {
        for (const auto stream_id : progress.dirty_streams_) {
            if (auto* const item = active_streams_.find(stream_id)) {
                item->signal_.notify();
            }
        }
    }
    http_multiplex_progress_access::clear(h3);
}

void http3_client_connection::session::consume_events() {
    if (early_started_ && !early_rejected_ && quic_->early_data_rejected()) {
        early_rejected_ = true;
        if (quic_->reject_early_data() != http3_quic_status::accepted) {
            throw http_client_error(make_error_code(http_client_errc::protocol_error), "HTTP/3 early-data reset failed");
        }
        active_streams_.for_each([](stream& item) noexcept {
            if (item.early_) {
                item.retry_ = true;
                item.signal_.notify();
            }
        });
        wake_unassigned();
    }
    while (auto event = quic_->next_event()) {
        if (auto* head = event->informational_head()) {
            consume_event(*head);
        } else if (auto* final_head = event->response_head()) {
            consume_event(*final_head);
        } else if (auto* data = event->data()) {
            consume_event(*data);
        } else if (auto* end = event->message_end()) {
            consume_event(*end);
        } else if (const auto* tunnel_end = event->tunnel_end()) {
            consume_event(*tunnel_end);
        } else if (const auto* action = event->transport_action()) {
            consume_event(*action);
        } else if (const auto* closed = event->stream_closed()) {
            consume_event(*closed);
        } else if (const auto* unprocessed = event->request_unprocessed()) {
            consume_event(*unprocessed);
        } else if (auto* datagram = event->datagram()) {
            consume_event(*datagram);
        } else if (event->goaway()) {
            draining_ = true;
            unlink_owner_idle();
            wake_unassigned();
        } else if (auto* origins = event->origin_advertisement()) {
            pool_.advertisements().retain(index_, http_protocol_version::http3, std::move(*origins));
        }
    }
    check_pending_fin_flushes();
    dispatch_http3_progress();
    if (!unassigned_.empty() && (!usable() || quic_->handshake_completed() || !quic_->http3_started() || quic_->http3().peer_settings().has_value() || active_streams_.size() < pool_.config().http3_.max_concurrent_streams_)) {
        wake_unassigned();
    }
    if (auto* entry = shared_tls_.find(route_); entry != nullptr && entry->session_) {
        if (const auto settings = quic_->http3().peer_settings()) {
            entry->settings_ = *settings;
            entry->settings_valid_ = true;
        }
    }
    changed_.notify();
}

void http3_client_connection::session::check_quic(http3_quic_status status) {
    if (status != http3_quic_status::accepted && status != http3_quic_status::would_block) {
        unlink_owner_idle();
        throw http_client_error(tls_ && SSL_get_verify_result(&tls_->native()) != X509_V_OK ? make_error_code(http_client_errc::tls_failed) : make_error_code(http_client_errc::io_error), "QUIC connection failed");
    }
}

void http3_client_connection::session::step_quic(http3_quic_status status) {
    consume_events();
    if (status == http3_quic_status::transport_error || status == http3_quic_status::application_error) {
        send_close_packet();
    }
    check_quic(status);
}

void http3_client_connection::session::send_close_packet() noexcept {
    if (!quic_ || !socket_ || !socket_->is_open()) {
        return;
    }
    try {
        const auto close_result = quic_->next_datagram(std::span(close_packet_bytes_), http3_quic_now());
        if (close_result.status_ == http3_quic_status::accepted && close_result.written_bytes_ != 0) {
            if (close_result.path_.remote_.port().value() != 0) {
                const auto remote = to_asio_udp_endpoint(close_result.path_.remote_);
                const auto payload = std::span(close_packet_bytes_.data(), close_result.written_bytes_);
                std::error_code error;
                (void)socket_->send_to(asio::buffer(payload), remote, 0, error);
                if (error) {
                    (void)socket_->send(asio::buffer(payload), 0, error);
                }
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
                throw std::system_error(result.code());
            }
            ++input_packets_;
            const auto received = quic_->receive_datagram(path(local, remote), 0, std::span(bytes.data(), result.value()), http3_quic_now());
            step_quic(received.status_);
            writer_.notify();
        }
    } catch (...) {
        if (open_) {
            failure_ = std::current_exception();
            close();
        }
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
    (void)expiry_.schedule(pool_.worker(), http3_quic_steady_time(time), [this](worker_timer_status outcome) noexcept {
        armed_expiry_ = UINT64_MAX;
        if (outcome == worker_timer_status::expired) {
            writer_.notify();
        }
    });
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
                const auto result = quic_->next_datagram(std::span(packet_bytes_), http3_quic_now());
                packet_pending_ = result.status_ == http3_quic_status::accepted;
                step_quic(result.status_);
                if (result.status_ == http3_quic_status::would_block) {
                    break;
                }
                if (result.path_.remote_.port().value() == 0) {
                    throw http_client_error(make_error_code(http_client_errc::protocol_error), "invalid QUIC output path");
                }
                const auto remote = to_asio_udp_endpoint(result.path_.remote_);
                auto* output = socket_.get();
                if (old_local_.port() != 0 && to_asio_udp_endpoint(result.path_.local_) == old_local_) {
                    if (!old_socket_ || !old_socket_->is_open()) {
                        packet_pending_ = false;
                        continue;
                    }
                    output = old_socket_.get();
                }
                sending_socket_ = output;
                const auto payload = std::span(packet_bytes_.data(), result.written_bytes_);
                const auto sent = co_await async_asio<std::size_t>([&](auto handler) {
                    output->async_send_to(asio::buffer(payload), remote, std::move(handler));
                });
                sending_socket_ = nullptr;
                packet_pending_ = false;
                check_pending_fin_flushes();
                changed_.notify();
                if (!open_) {
                    break;
                }
                if (sent.code()) {
                    if (output != socket_.get()) {
                        continue;
                    }
                    throw std::system_error(sent.code());
                }
            }
            if (!open_) {
                break;
            }
            arm_expiry();
            if (burst == 32) {
                co_await worker_turn{pool_.worker()};
            } else {
                co_await writer_.wait();
            }
        }
    } catch (...) {
        sending_socket_ = nullptr;
        packet_pending_ = false;
        if (open_) {
            failure_ = std::current_exception();
            close();
        }
    }
    release_work(io_tasks_);
}

task<void> http3_client_connection::session::drain_and_reset_previous(const operation_deadline& connect_bound, const operation_deadline& acquire_bound, stop_token stop, const bool* abandoned) {
    const auto has_active_streams = [this]() noexcept {
        bool found = false;
        active_streams_.for_each([&found](const stream& existing) noexcept {
            if (!existing.done_ && !existing.retry_) {
                found = true;
            }
        });
        return found;
    };
    if (has_active_streams()) {
        worker_timer_registration drain_timer;
        bool drain_expired = false;
        if (const auto deadline = acquire_bound.deadline()) {
            (void)drain_timer.schedule(pool_.worker(), *deadline, [this, &drain_expired](worker_timer_status outcome) noexcept {
                if (outcome == worker_timer_status::expired) {
                    drain_expired = true;
                    changed_.notify();
                }
            });
        }
        while (open_ && has_active_streams()) {
            if (abandoned != nullptr && *abandoned) {
                throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP/3 response abandoned");
            }
            if (stop.stop_requested()) {
                throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP/3 connection drain wait cancelled");
            }
            if (drain_expired || acquire_bound.expired()) {
                throw http_client_error(std::make_error_code(std::errc::timed_out), "HTTP/3 connection drain wait timed out");
            }
            if (retired_) {
                throw http_client_error(make_error_code(http_client_errc::closing), "HTTP/3 client stopped");
            }
            co_await changed_.wait();
        }
    }
    close(make_error_code(http_client_errc::io_error));
    while (io_tasks_ != 0) {
        if (abandoned != nullptr && *abandoned) {
            throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP/3 response abandoned");
        }
        if (stop.stop_requested()) {
            throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP/3 connect cancelled");
        }
        if (connect_bound.expired()) {
            throw http_client_error(std::make_error_code(std::errc::timed_out), "HTTP/3 operation timed out");
        }
        if (retired_) {
            throw http_client_error(make_error_code(http_client_errc::closing), "HTTP/3 client stopped");
        }
        co_await changed_.wait();
    }
    reset_transport();
    failure_ = nullptr;
    connect_error_.reset();
    draining_ = false;
    early_started_ = false;
    early_rejected_ = false;
}

void http3_client_connection::session::build_quic_and_tls_session(std::string_view host, bool allow_early, const operation_deadline& connect_bound) {
    endpoint_host_.assign(host);
    const auto connect_started = std::chrono::steady_clock::now();
    if (!connect_endpoint_) {
        throw std::logic_error("HTTP/3 connect requires a selected resolver endpoint");
    }
    const auto resolved_peer_ip = to_ip_address(connect_endpoint_->address()).normalized_ipv4();
    if (pool_.config().address_validator_ && !(*pool_.config().address_validator_)(resolved_peer_ip, port_number(connect_endpoint_->port()))) {
        throw http_client_error(make_error_code(http_client_errc::resolve_failed), "HTTP/3 dial address rejected");
    }
    remote_ = *connect_endpoint_;
    socket_ = std::make_unique<asio::ip::udp::socket>(pool_.io_context());
    socket_->open(remote_.protocol());
    socket_->connect(remote_);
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
        throw http_client_error(make_error_code(http_client_errc::tls_failed), "HTTP/3 TLS setup failed");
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
        if (tls_selected_alpn(owner.tls_->native()) != "h3") {
            return false;
        }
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
        .max_udp_payload_size_ = config.http3_.max_datagram_bytes_,
        .callback_context_ = this,
        .http3_ = {
            .max_concurrent_streams_ = config.http3_.max_concurrent_streams_,
            .max_stream_output_bytes_ = config.http3_.max_stream_output_bytes_,
            .enable_h3_datagram_ = true,
            .request_target_policy_ = config.request_target_policy_,
        },
    };
    quic_.emplace(http3_quic_connection::client(options));
    tls_->bind(*quic_);
    if (allow_early && config.http3_.enable_early_data_ && ticket != nullptr && ticket->session_ && ticket->params_size_ != 0 && ticket->settings_valid_ && SSL_SESSION_get_max_early_data(ticket->session_.get()) != 0) {
        if (SSL_set_quic_tls_early_data_enabled(&tls_->native(), 1) != 1) {
            throw http_client_error(make_error_code(http_client_errc::tls_failed), "cannot enable QUIC early data");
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
    if (quic_->handshake_completed() && tls_selected_alpn(tls_->native()) != "h3") {
        throw http_client_error(make_error_code(http_client_errc::protocol_unavailable), "peer did not negotiate HTTP/3");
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

task<void> http3_client_connection::session::connect_handshake(std::string_view host, bool allow_early, const operation_deadline& connect_bound, const operation_deadline& acquire_bound, stop_token stop, const bool* abandoned) {
    const auto slot = co_await connect_slots_.acquire({.timeout_ = acquire_bound.timeout(), .stop_token_ = stop});
    if (!slot.has_value()) {
        throw_http_client_wait_failure(slot.status(), "HTTP/3 connection admission");
    }
    const pool_lease_guard held(connect_slots_, slot.value());
    if (abandoned != nullptr && *abandoned) {
        throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP/3 response abandoned");
    }
    if (stop.stop_requested()) {
        throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP/3 connect cancelled");
    }
    if (retired_) {
        throw http_client_error(make_error_code(http_client_errc::closing), "HTTP/3 client stopped");
    }
    if (usable()) {
        co_return;
    }
    std::optional<http_client_cancellation_guard> stop_guard;
    if (stop.stoppable()) {
        stop_guard.emplace(pool_, this, +[](void* target) noexcept {
            static_cast<session*>(target)->changed_.notify();
        });
        stop_guard->arm(stop);
    }
    co_await drain_and_reset_previous(connect_bound, acquire_bound, stop, abandoned);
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
        (void)timer.schedule(pool_.worker(), *deadline, [this](worker_timer_status outcome) noexcept {
            if (outcome == worker_timer_status::expired) {
                close(std::make_error_code(std::errc::timed_out));
            }
        });
    }
    build_quic_and_tls_session(host, allow_early, connect_bound);
    co_await start_io_and_await_ready(connect_bound, stop, abandoned);
    attempt.completed_ = true;
}

task<void> http3_client_connection::session::flush_stream(stream& item) {
    item.deadlines_.begin_write();
    schedule(item);
    writer_.notify();
    while ((!item.request_end_flushed_ && !quic_->http3().output_flushed(*item.id_)) || packet_pending_) {
        check(item);
        if (item.retry_ || (item.write_stopped_ && (!item.request_end_submitted_ || item.stop_sending_error_ != http3_error_code::no_error))) {
            break;
        }
        co_await changed_.wait();
    }
    check(item);
    if (item.request_end_submitted_ && !item.retry_ && quic_->http3().output_flushed(*item.id_) && !packet_pending_) {
        item.request_end_flushed_ = true;
        unlink_fin_flush(item);
    }
    item.deadlines_.end_write();
    schedule(item);
}

task<bool> http3_client_connection::session::send_body(stream& item, std::string_view bytes) {
    const auto* output = item.response_.output();
    const auto stopped = [&item, output]() noexcept {
        return item.retry_ || item.write_stopped_ || (output && output->stopped_);
    };
    item.deadlines_.begin_write();
    schedule(item);
    while (!bytes.empty()) {
        check(item);
        if (stopped()) {
            item.deadlines_.end_write();
            co_return false;
        }
        const auto sent = quic_->http3().submit_data(*item.id_, bytes);
        if (sent.status_ == http_data_submit_status::invalid_message) {
            throw http_client_error(make_error_code(http_client_errc::invalid_request), "HTTP/3 stream operation rejected");
        }
        if (sent.status_ == http_data_submit_status::closed) {
            if (!output && item.done_) {
                item.deadlines_.end_write();
                co_return false;
            }
            throw http_client_error(make_error_code(http_client_errc::protocol_error), "HTTP/3 stream operation rejected");
        }
        bytes.remove_prefix(sent.consumed_bytes_);
        pool_.wire_counters().sent_ += sent.consumed_bytes_;
        if (sent.consumed_bytes_ != 0) {
            item.deadlines_.on_write_progress();
            item.deadlines_.on_send_progress(item.response_.read_inactivity_suppressed());
            schedule(item);
        }
        writer_.notify();
        if (!bytes.empty()) {
            co_await item.signal_.wait();
        }
    }
    auto outstanding = quic_->http3().unacknowledged_data_bytes(*item.id_);
    while (outstanding != 0 && !stopped()) {
        check(item);
        co_await item.signal_.wait();
        const auto remaining = quic_->http3().unacknowledged_data_bytes(*item.id_);
        if (remaining < outstanding) {
            item.deadlines_.on_write_progress();
            schedule(item);
        }
        outstanding = remaining;
    }
    item.deadlines_.end_write();
    schedule(item);
    co_return true;
}

task<bool> http3_client_connection::session::finish_upload(stream& item) {
    if (const auto* upload = item.response_.upload(); upload && !upload->trailers_.empty()) {
        const inline_http_header_views trailers(upload->trailers_);
        require_http3_accepted(quic_->http3().finish_request(*item.id_, trailers.view()));
    } else {
        require_http3_accepted(quic_->http3().finish_request(*item.id_));
    }
    item.request_end_submitted_ = true;
    link_fin_flush(item);
    co_await flush_stream(item);
    co_return true;
}

}  // namespace ruvia::detail

#endif
